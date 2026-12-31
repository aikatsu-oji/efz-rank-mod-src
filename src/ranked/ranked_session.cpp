#include "ranked/ranked_session.h"
#include "ranked/sync_check.h"
#include "ranked/json_lite.h"
#include "ranked/rank_api.h"
#include "ranked/chat_phrases.h"

#include <algorithm>
#include <cstdio>

namespace ranked
{
namespace
{
std::string Quote(const std::string& s)
{
    // matchId は、サーバーが作る UUID。念のため、引用符・制御文字は、取り除く。
    std::string out = "\"";
    for (const char c : s)
    {
        if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) { continue; }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

bool EndpointHostOk(const std::string& s)
{
    if (s.empty() || s.size() > 15) { return false; }
    for (const char c : s) { if (!((c >= '0' && c <= '9') || c == '.')) { return false; } }
    return true;
}

constexpr uint64_t kInviteWaitMs = 30000;    // the server's INVITE_WAIT_MS
constexpr uint64_t kInviteGraceMs = 4000;    // サーバーの知らせが届かなくても、少し待って、自分で終える
constexpr uint64_t kInviteStartMs = 10000;   // 受けてから、match.start が来るまで

InviteOutcome OutcomeOf(const std::string& code)   // custom.declined の reason と、error の code
{
    if (code == "declined") return InviteOutcome::Declined;
    if (code == "timeout") return InviteOutcome::TimedOut;
    if (code == "busy") return InviteOutcome::Busy;
    if (code == "offline") return InviteOutcome::Offline;
    if (code == "maintenance") return InviteOutcome::Maintenance;
    if (code == "blocked") return InviteOutcome::Blocked;
    if (code == "in_match") return InviteOutcome::InMatch;
    return InviteOutcome::Failed;
}

const char* CancelReasonText(const std::string& reason)
{
    if (reason == "declined") return "DECLINED";
    if (reason == "expired") return "TIMED OUT";
    if (reason == "opponent_declined") return "OPPONENT DECLINED";
    if (reason == "opponent_timeout") return "OPPONENT DID NOT ANSWER";
    if (reason == "opponent_disconnected") return "OPPONENT LEFT";
    return "MATCH CANCELLED";
}
}

int SearchPause::MinutesLeft(uint64_t nowMs) const
{
    return Active(nowMs) ? static_cast<int>((untilMs - nowMs + 59999) / 60000) : 0;
}

SearchPause ParseSearchPause(const json::Value& v, uint64_t nowMs)
{
    constexpr double kMaxMs = 24.0 * 3600.0 * 1000.0;   // けた外れの値が来ても、ずっと探せなくならないように
    SearchPause p;
    p.reason = v.StringOr("reason");
    const double ms = v.NumberOr("retryAfterMs", 0.0);
    p.untilMs = nowMs + (ms > 0.0 ? static_cast<uint64_t>(ms < kMaxMs ? ms : kMaxMs) : 0);
    // サーバーから来た文字を、そのまま画面に出すので、1 行の短い文字（80 字まで）だけにする
    const std::string raw = v.StringOr("contact");
    int chars = 0;
    for (const char c : raw)
    {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((c == '\n' || c == '\r') && !p.contact.empty()) { break; }
        if (u < 0x20 || u == 0x7F || (c == ' ' && p.contact.empty())) { continue; }
        if ((u & 0xC0) != 0x80 && ++chars > 80) { break; }   // 文字の先頭だけを数える（途中で切らない）
        p.contact += c;
    }
    while (!p.contact.empty() && p.contact.back() == ' ') { p.contact.pop_back(); }
    return p;
}

std::vector<std::string> PauseLines(const SearchPause& p, uint64_t nowMs, PauseText kind, const std::function<std::string(const char*)>& tr)
{
    std::vector<std::string> lines;
    lines.push_back(tr(kind == PauseText::Still ? "The search is on hold for now."
        : p.reason == "repeated_failures" ? "Matches kept failing to start, so the search has been stopped."
        : "The server has stopped your search."));
    const auto fill = [](std::string text, const std::string& value) {   // 訳文の %s を、値に替える
        const size_t at = text.find("%s");
        return at == std::string::npos ? text : text.replace(at, 2, value);
    };
    const int minutes = p.MinutesLeft(nowMs);
    lines.push_back(minutes > 0 ? fill(tr("You can search again in about %s min."), std::to_string(minutes)) : tr("You can search again now."));
    if (!p.contact.empty()) { lines.push_back(fill(tr("If this keeps happening, please contact: %s"), p.contact)); }
    return lines;
}

void PauseNotice::Tick(uint64_t nowMs, bool visible, bool input)
{
    if (!m_on) { return; }
    const uint64_t step = m_lastMs == 0 ? 0 : nowMs - m_lastMs;
    m_lastMs = nowMs;
    if (!visible) { return; }
    m_visibleMs += step < 500 ? step : 500;   // 画面が止まっていた時間は、数えない
    if (input && m_inputMs == 0) { m_inputMs = nowMs; }
    if (m_inputMs != 0 && nowMs - m_inputMs >= kAfterInputMs && m_visibleMs >= kMinVisibleMs) { m_on = false; }
}

void Session::Reset()
{
    const bool keepAbort = m_abortOnStart;
    const SearchPause pause = m_pause;   // 探索の休止は、つなぎ直しても続く
    const bool pausedNew = m_pausedNew;
    const InviteOutcome outcome = m_inviteOutcome;   // まだ見せていない、招待の結果
    const std::string outcomeName = m_inviteOutcomeName;
    *this = Session();
    m_abortOnStart = keepAbort;
    m_pause = pause;
    m_pausedNew = pausedNew;
    m_inviteOutcome = outcome;
    m_inviteOutcomeName = outcomeName;
}

// 対戦の結果の知らせに入っている、自分の段位（profile.rank）
void Session::NoteProfile(const json::Value& v)
{
    if (const json::Value* nt = v.Find("newTitles"); nt != nullptr && nt->IsArray())
    {
        for (const json::Value& t : nt->array)
        {
            if (t.type != json::Value::Type::String || t.string.empty() || t.string.size() > 64) { continue; }
            if (m_newTitles.size() < 32 && std::find(m_newTitles.begin(), m_newTitles.end(), t.string) == m_newTitles.end()) { m_newTitles.push_back(t.string); }
        }
    }
    const json::Value* prof = v.Find("profile");
    if (prof == nullptr || !prof->IsObject()) { return; }
    const json::Value* rank = prof->Find("rank");
    m_myRankKnown = true;
    m_myPlacement = prof->BoolOr("placement", false) || rank == nullptr || !rank->IsObject();
    if (!m_myPlacement)
    {
        m_myRankName = rank->StringOr("name");
        m_myTier = static_cast<int>(rank->NumberOr("tier", -1.0));
        m_myPoints = static_cast<int>(rank->NumberOr("points", 0.0));
    }
}

void Session::OnConnecting()
{
    m_phase = SessionPhase::Connecting;
    m_notice.clear();
}

void Session::OnConnected()
{
    if (m_phase == SessionPhase::Connecting || m_phase == SessionPhase::Offline)
    {
        m_phase = SessionPhase::Connected;
    }
}

void Session::OnClosed(int closeCode, const std::string& error)
{
    (void)error;
    // 4001（同じアカウントが、ほかから（ランチャーなど）つないだ）では、遊んでいる試合を、止めない。サーバーは、試合を続けている
    if ((m_phase == SessionPhase::Starting || m_phase == SessionPhase::Playing) && closeCode != 4001) { m_ended = true; }
    m_phase = SessionPhase::Failed;
    if (m_invite != InviteState::None) { EndInvite(InviteOutcome::Failed); }
    m_matchReady = false;
    m_notice = (closeCode == 4001) ? "SIGNED IN ELSEWHERE (LAUNCHER?)" : (closeCode == 4002) ? "IN A MATCH ELSEWHERE" : (closeCode == 4003) ? "TOKEN REPLACED" : (closeCode == 4004) ? "ACCOUNT DISABLED" : "DISCONNECTED";
}

bool Session::Search(const std::string& mode, uint64_t nowMs)
{
    if (m_phase != SessionPhase::Connected || (mode != "ranked" && mode != "free" && mode != "both"))
    {
        return false;
    }
    if (m_pause.Active(nowMs)) { return false; }   // サーバーが、探索を休ませている
    if (m_invite == InviteState::Waiting || m_invite == InviteState::Answered) { return false; }   // 招待の返事・開始を待っている
    m_mode = mode;
    m_phase = SessionPhase::Queued;
    m_queuedAtMs = nowMs;
    m_notice.clear();
    m_matchReady = false;
    std::string join = "{\"type\":\"queue.join\",\"mode\":\"" + mode + "\"";
    join += EndpointField();
    join += std::string(",\"replayConsent\":") + (m_replayConsent ? "true" : "false");
    join += "}";
    m_outbox.push_back(join);
    return true;
}

std::string Session::EndpointField() const
{
    if (m_endpointPort <= 0 || m_endpointPort >= 65536 || !EndpointHostOk(m_endpointHost)) { return std::string(); }
    return ",\"endpoint\":{\"host\":\"" + m_endpointHost + "\",\"port\":" + std::to_string(m_endpointPort) + "}";
}

void Session::EndInvite(InviteOutcome outcome)
{
    if (outcome != InviteOutcome::None) { m_inviteOutcome = outcome; m_inviteOutcomeName = m_inviteName; }
    m_invite = InviteState::None;
    m_inviteId.clear();
    m_inviteName.clear();
    m_inviteAlert = false;
}

void Session::SendInviteAnswer(const std::string& fromId, bool accept)
{
    m_outbox.push_back("{\"type\":\"custom.respond\",\"fromId\":" + Quote(fromId) + ",\"accept\":" +
        (accept ? "true" + EndpointField() : std::string("false")) + "}");
}

bool Session::Invite(const std::string& targetId, const std::string& name, uint64_t nowMs)
{
    if (targetId.empty() || m_invite != InviteState::None) { return false; }
    if (m_phase != SessionPhase::Connected && m_phase != SessionPhase::Queued) { return false; }
    m_phase = SessionPhase::Connected;   // サーバーは、申し込んだ人を列から外す
    m_notice.clear();
    m_invite = InviteState::Waiting;
    m_inviteId = targetId;
    m_inviteName = name;
    m_inviteDeadlineMs = nowMs + kInviteWaitMs;
    m_inviteOutcome = InviteOutcome::None;
    m_outbox.push_back("{\"type\":\"custom.invite\",\"targetId\":" + Quote(targetId) + EndpointField() + "}");
    return true;
}

bool Session::CancelInvite()
{
    if (m_invite != InviteState::Waiting) { return false; }
    m_outbox.push_back("{\"type\":\"custom.cancel\"}");
    EndInvite(InviteOutcome::None);
    return true;
}

bool Session::RespondInvite(bool accept, uint64_t nowMs)
{
    if (m_invite != InviteState::Incoming) { return false; }
    SendInviteAnswer(m_inviteId, accept);
    m_inviteAlert = false;
    if (!accept) { EndInvite(InviteOutcome::None); return true; }
    m_invite = InviteState::Answered;
    m_inviteDeadlineMs = nowMs + kInviteStartMs;
    return true;
}

bool Session::TakeInviteOutcome(InviteOutcome* outcome, std::string* name)
{
    if (m_inviteOutcome == InviteOutcome::None) { return false; }
    if (outcome != nullptr) { *outcome = m_inviteOutcome; }
    if (name != nullptr) { *name = m_inviteOutcomeName; }
    m_inviteOutcome = InviteOutcome::None;
    m_inviteOutcomeName.clear();
    return true;
}

void Session::SetEndpoint(const std::string& host, int port)
{
    m_endpointHost = host;
    m_endpointPort = port;
}

bool Session::TakeStart(MatchStart* out)
{
    if (!m_startPending) { return false; }
    m_startPending = false;
    if (out != nullptr) { *out = m_start; }
    return true;
}

bool Session::MatchConnected()
{
    if (m_phase != SessionPhase::Starting) { return false; }
    m_phase = SessionPhase::Playing;
    m_outbox.push_back("{\"type\":\"match.connected\",\"matchId\":" + Quote(m_start.matchId) + ",\"perGame\":" + (m_start.custom ? "true" : "false") + "}");
    return true;
}

bool Session::MatchAbort(const std::string& reason, const std::string& detail)
{
    if (m_phase != SessionPhase::Starting && m_phase != SessionPhase::Playing) { return false; }
    const std::string r = (reason == "quit") ? "quit" : "self";
    // detail: short failure code for the server log (a-z, 0-9, _ only; max 40) - never personal data
    std::string d;
    for (char ch : detail)
    {
        if (d.size() >= 40) { break; }
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_') { d += ch; }
    }
    m_outbox.push_back("{\"type\":\"match.abort\",\"matchId\":" + Quote(m_start.matchId) + ",\"reason\":\"" + r + "\"" +
        (d.empty() ? std::string() : ",\"detail\":\"" + d + "\"") + "}");
    m_phase = SessionPhase::Connected;
    m_notice = AbortNotice(r, d);
    m_ended = true;
    m_endKind = (r == "quit") ? 3 : 0;   // quit = この側がやめた。それ以外（中断）は、結果による終わりではない
    if (r == "quit") { m_lastEndKind = 3; }
    return true;
}

bool Session::MatchLeave()
{
    if (m_phase != SessionPhase::Playing) { return false; }
    m_outbox.push_back("{\"type\":\"match.leave\",\"matchId\":" + Quote(m_start.matchId) + "}");
    m_phase = SessionPhase::Connected;
    m_notice = "MATCH ENDED";
    m_ended = true;
    m_endKind = m_lastEndKind = 3;   // この側がやめた（サーバーの結果を待たずに、ここで終わりとする）
    return true;
}

bool Session::TakeMatchEnded()
{
    const bool e = m_ended;
    m_ended = false;
    m_endKind = 0;
    return e;
}

bool Session::Cancel()
{
    if (m_phase != SessionPhase::Queued) { return false; }
    m_phase = SessionPhase::Connected;
    m_notice = "SEARCH CANCELLED";
    m_carriedNotice.clear();
    m_outbox.push_back("{\"type\":\"queue.leave\"}");
    return true;
}

bool Session::LeaveQueue()
{
    if (m_phase == SessionPhase::Queued) { return Cancel(); }
    if (m_phase != SessionPhase::Connected) { return false; }
    m_outbox.push_back("{\"type\":\"queue.leave\"}");
    return true;
}

bool Session::Accept()
{
    if (m_phase != SessionPhase::Found) { return false; }
    m_phase = SessionPhase::Accepted;
    m_missedOffers = 0;   // 答えた
    m_outbox.push_back("{\"type\":\"match.accept\",\"matchId\":" + Quote(m_offer.matchId) + "}");
    return true;
}

bool Session::Decline()
{
    if (m_phase != SessionPhase::Found && m_phase != SessionPhase::Accepted) { return false; }
    m_phase = SessionPhase::Connected;
    m_notice = "DECLINED";
    m_outbox.push_back("{\"type\":\"match.decline\",\"matchId\":" + Quote(m_offer.matchId) + "}");
    return true;
}

void Session::SayPhrase(int phraseId)
{
    m_outbox.push_back("{\"type\":\"chat.say\",\"phrase\":" + std::to_string(phraseId) + "}");
}

void Session::RequestChatHistory()
{
    m_outbox.push_back("{\"type\":\"chat.history\"}");
}

void Session::OnMessage(const std::string& text, uint64_t nowMs)
{
    json::Value v;
    if (!json::Parse(text, &v) || !v.IsObject()) { return; }
    const std::string type = v.StringOr("type");

    if (type == "match.found")
    {
        if (m_invite == InviteState::Incoming) { SendInviteAnswer(m_inviteId, false); EndInvite(InviteOutcome::None); }   // 成立が先
        m_offer = MatchOffer();
        m_offer.matchId = v.StringOr("matchId");
        m_offer.role = v.StringOr("role");
        m_offer.mode = v.StringOr("mode");
        m_offer.replayBoth = v.BoolOr("replayBoth", false);
        const int within = static_cast<int>(v.NumberOr("acceptWithinMs", 20000.0));
        m_offer.acceptWithinMs = (within > 0 && within <= 120000) ? within : 20000;
        const json::Value* opp = v.Find("opponent");
        if (opp != nullptr && opp->IsObject())
        {
            m_offer.opponentName = opp->StringOr("name");
            m_offer.opponentRank = opp->StringOr("rank");
            m_offer.opponentTier = static_cast<int>(opp->NumberOr("rankTier", -1.0));
            m_offer.opponentTitle = ParseTitleRef(*opp);
        }
        if (m_offer.matchId.empty()) { return; }
        m_phase = SessionPhase::Found;
        m_carriedNotice.clear();
        m_foundAtMs = nowMs;
        m_notice.clear();
        m_alert = true;
    }
    else if (type == "match.start")
    {
        if (v.BoolOr("custom", false))
        {
            // 招待から始まる試合: match.found は来ない。取り消しと行き違ったときなど、待っていない開始は、相手をすぐ放す
            const std::string id = v.StringOr("matchId");
            if (id.empty()) { return; }
            if ((m_invite != InviteState::Waiting && m_invite != InviteState::Answered) || (m_phase != SessionPhase::Connected && m_phase != SessionPhase::Queued))
            {
                m_outbox.push_back("{\"type\":\"match.abort\",\"matchId\":" + Quote(id) + ",\"reason\":\"quit\"}");
                return;
            }
            m_offer = MatchOffer();
            m_offer.matchId = id;
            m_offer.role = v.StringOr("role");
            m_offer.mode = v.StringOr("mode");
            m_offer.opponentName = m_inviteName;
            EndInvite(InviteOutcome::None);
        }
        else if (m_invite != InviteState::None && v.StringOr("matchId") == m_offer.matchId)
        {
            // ランクマ・フリーが先に始まった: 招待は、ここで終える
            if (m_invite == InviteState::Incoming) { SendInviteAnswer(m_inviteId, false); }
            else if (m_invite == InviteState::Waiting) { m_outbox.push_back("{\"type\":\"custom.cancel\"}"); }
            EndInvite(InviteOutcome::None);
        }
        m_matchReady = true;
        if (!m_abortOnStart)
        {
            MatchStart st;
            st.matchId = v.StringOr("matchId");
            if (st.matchId.empty() || st.matchId != m_offer.matchId) { return; }
            st.role = v.StringOr("role");
            st.mode = v.StringOr("mode");
            st.relayKey = v.StringOr("relayKey");
            st.custom = v.BoolOr("custom", false);
            st.replayBoth = v.BoolOr("replayBoth", false);
            const json::Value* peer = v.Find("peer");
            if (peer != nullptr && peer->IsObject())
            {
                st.peerHost = peer->StringOr("host");
                st.peerPort = static_cast<int>(peer->NumberOr("port", 0.0));
                if (!EndpointHostOk(st.peerHost) || st.peerPort <= 0 || st.peerPort > 65535) { st.peerHost.clear(); st.peerPort = 0; }
            }
            if ((st.role != "host" && st.role != "guest") || st.relayKey.empty()) { return; }
            m_start = st;
            m_gamesSettled = 0;
            m_myRankKnown = m_myPlacement = m_deltaKnown = false;
            m_endKind = m_lastEndKind = 0;
            m_myRankName.clear();
            m_myTier = -1;
            m_myPoints = m_pointsDelta = 0;
            m_startPending = true;
            m_resultLine.clear();
            m_phase = SessionPhase::Starting;
            m_notice = "CONNECTING";
            return;
        }
        if (m_abortOnStart)
        {
            m_outbox.push_back("{\"type\":\"match.abort\",\"matchId\":" + Quote(m_offer.matchId) + ",\"reason\":\"quit\"}");
            m_phase = SessionPhase::Connected;
            m_notice = "MATCH READY (NOT CONNECTED YET)";
        }
    }
    else if (type == "game.result")
    {
        if (v.StringOr("matchId") == m_start.matchId)
        {
            const int gameNo = static_cast<int>(v.NumberOr("gameNo", 0.0));
            NoteProfile(v);
            const json::Value* ch = v.Find("change");
            if (gameNo > m_gamesSettled && ch != nullptr && ch->IsObject())   // 同じ本の知らせが2回来ても、足すのは1回
            {
                const double d = ch->NumberOr("pointsDelta", 1e9);
                if (d < 1e8) { m_pointsDelta += static_cast<int>(d); m_deltaKnown = true; }
            }
            m_gamesSettled = gameNo;
        }
    }
    else if (type == "match.result")
    {
        if (v.StringOr("matchId") != m_start.matchId || (m_phase != SessionPhase::Starting && m_phase != SessionPhase::Playing)) { return; }
        const json::Value* games = v.Find("games");
        const bool won = v.BoolOr("won", false);
        const json::Value* score = v.Find("score");
        const json::Value* wonValue = v.Find("won");
        const bool draw = wonValue != nullptr && wonValue->type == json::Value::Type::Null;   // 勝ち数が同じまま、どちらかがやめた
        std::string line = draw ? "MATCH ENDED" : won ? "YOU WON" : "YOU LOST";
        if (score != nullptr && score->IsObject())
        {
            char buf[40] = {};
            const int host = static_cast<int>(score->NumberOr("host", 0.0));
            const int guest = static_cast<int>(score->NumberOr("guest", 0.0));
            const bool iAmHost = (m_start.role == "host");
            std::snprintf(buf, sizeof(buf), " %d-%d", iAmHost ? host : guest, iAmHost ? guest : host);
            line += buf;
        }
        (void)games;
        NoteProfile(v);
        const json::Value* results = v.Find("gameResults");
        if (results != nullptr && results->IsArray())
        {
            // 全部の本の増減が入っている: こちらを正とする（途中の知らせを、取りこぼしていても合う）
            int sum = 0;
            bool any = false;
            for (const json::Value& g : results->array)
            {
                const json::Value* ch = g.IsObject() ? g.Find("change") : nullptr;
                if (ch == nullptr || !ch->IsObject()) { continue; }
                const double d = ch->NumberOr("pointsDelta", 1e9);
                if (d < 1e8) { sum += static_cast<int>(d); any = true; }
            }
            if (any) { m_pointsDelta = sum; m_deltaKnown = true; }
        }
        m_resultLine = line;
        m_notice = (v.StringOr("leftBy") == "opponent") ? "OPPONENT LEFT" : line;   // 相手が、途中でやめた
        m_phase = SessionPhase::Connected;
        m_ended = true;
        m_endKind = v.StringOr("leftBy") == "opponent" ? 2 : (v.StringOr("ended") == "left" || !v.StringOr("leftBy").empty()) ? 3 : 1;
        m_lastEndKind = m_endKind;
    }
    else if (type == "match.cancelled")
    {
        const std::string reason = v.StringOr("reason");
        if ((m_phase == SessionPhase::Starting || m_phase == SessionPhase::Playing) && v.StringOr("matchId") == m_start.matchId)
        {
            m_phase = SessionPhase::Connected;
            m_notice = CancelReasonText(reason);
            m_ended = true;
            return;
        }
        // 自分が取りやめた（match.abort を送った）試合についての知らせは、「MATCH READY」の表示を、上書きしない。
        if (m_matchReady && v.StringOr("matchId") == m_offer.matchId && m_phase == SessionPhase::Connected)
        {
            return;
        }
        // サーバーは、答えなかった側にも、辞退と同じ 'declined' を送る（Concerto 版の動きを変えないため）。
        // 自分が答えていない（Found のまま）なら、期限切れとして、表示する。
        const bool timedOut = (reason == "declined" && m_phase == SessionPhase::Found);
        if (m_phase == SessionPhase::Found || m_phase == SessionPhase::Accepted || m_phase == SessionPhase::Queued)
        {
            m_phase = SessionPhase::Connected;
        }
        if (timedOut) { ++m_missedOffers; }
        m_notice = timedOut ? "TIMED OUT" : CancelReasonText(reason);
        // 相手のせいで消えたとき: すぐに探し直すので、知らせを、少しの間、持ち越す
        const bool byOpponent = reason == "opponent_declined" || reason == "opponent_timeout" || reason == "opponent_disconnected";
        m_carriedNotice = byOpponent ? m_notice : std::string();
        m_carriedAtMs = nowMs;
    }
    else if (type == "chat.msg" || type == "chat.history")
    {
        auto parseOne = [](const json::Value& o) {
            ChatEntry e;
            e.serverId = static_cast<int64_t>(o.NumberOr("id", 0));
            e.phrase = static_cast<int>(o.NumberOr("phrase", 0));
            e.charId = static_cast<int>(o.NumberOr("charId", -1));
            e.mine = o.BoolOr("mine", false);
            if (const json::Value* from = o.Find("from"))
            {
                e.name = from->StringOr("name");
                e.title = ParseTitleRef(*from);
            }
            return e;
        };
        if (type == "chat.msg") { ChatLog::Get().Push(parseOne(v)); }
        else if (const json::Value* items = v.Find("items"); items != nullptr && items->IsArray())
        {
            std::vector<ChatEntry> list;
            for (const json::Value& it : items->array) { list.push_back(parseOne(it)); }
            ChatLog::Get().ReplaceHistory(list);
        }
    }
    else if (type == "custom.invited")
    {
        const std::string from = v.StringOr("fromId");
        if (from.empty()) { return; }
        if (m_invite == InviteState::Waiting && from == m_inviteId) { SendInviteAnswer(from, true); return; }   // 互いに申し込んだ: そのまま始める
        if ((m_phase != SessionPhase::Connected && m_phase != SessionPhase::Queued)
            || m_invite == InviteState::Waiting || m_invite == InviteState::Answered)
        {
            SendInviteAnswer(from, false);   // 対戦の準備中・対戦中・ほかの招待の途中: 窓を出さずに断る
            return;
        }
        const double within = v.NumberOr("withinMs", 30000.0);
        m_invite = InviteState::Incoming;
        m_inviteId = from;
        m_inviteName = v.StringOr("from");
        m_inviteDeadlineMs = nowMs + ((within > 0.0 && within <= 120000.0) ? static_cast<uint64_t>(within) : kInviteWaitMs);
        m_inviteAlert = true;
    }
    else if (type == "custom.declined")
    {
        if (m_invite == InviteState::Waiting) { EndInvite(OutcomeOf(v.StringOr("reason"))); }
    }
    else if (type == "custom.cancelled")
    {
        if ((m_invite == InviteState::Incoming || m_invite == InviteState::Answered) && v.StringOr("fromId") == m_inviteId) { EndInvite(InviteOutcome::Cancelled); }
    }
    else if (type == "friends.changed")
    {
        m_friendsChanged = true;   // no content: the screen reads GET /me/friends again
    }
    else if (type == "queue.paused")
    {
        // 本人側の失敗が続いたので、サーバーが、探索を休ませた。列から抜けて、探すのをやめる（対戦中・成立中の試合は、そのまま）
        m_pause = ParseSearchPause(v, nowMs);
        m_pausedNew = true;
        m_missedOffers = 0;   // 「承諾なし 3 回」の知らせと、二重に出さない
        m_outbox.push_back("{\"type\":\"queue.leave\"}");
        if (m_phase == SessionPhase::Queued) { m_phase = SessionPhase::Connected; }
        if (m_phase == SessionPhase::Connected) { m_notice.clear(); }
    }
    else if (type == "maintenance")
    {
        m_maintenance = v.BoolOr("on", false);
        m_maintenanceMessage = m_maintenance ? v.StringOr("message") : std::string();
    }
    else if (type == "error")
    {
        const std::string code = v.StringOr("code");
        if (m_invite == InviteState::Waiting && (code == "invalid" || code == "not_found" || OutcomeOf(code) != InviteOutcome::Failed))
        {
            EndInvite(OutcomeOf(code));
            return;
        }
        m_notice = "ERROR: " + (code.empty() ? std::string("unknown") : code);
        if (m_phase == SessionPhase::Queued || m_phase == SessionPhase::Found || m_phase == SessionPhase::Accepted)
        {
            m_phase = SessionPhase::Connected;
        }
    }
}

void Session::Tick(uint64_t nowMs)
{
    if (m_invite == InviteState::Answered ? nowMs >= m_inviteDeadlineMs : (m_invite != InviteState::None && nowMs >= m_inviteDeadlineMs + kInviteGraceMs))
    {
        if (m_invite == InviteState::Waiting) { m_outbox.push_back("{\"type\":\"custom.cancel\"}"); }
        EndInvite(m_invite == InviteState::Waiting ? InviteOutcome::TimedOut : m_invite == InviteState::Answered ? InviteOutcome::Failed : InviteOutcome::Cancelled);
    }
    // サーバーの「期限切れ」の知らせが届かなくても、画面が固まらないように、少し待って、自分で戻る。
    if (m_phase == SessionPhase::Found || m_phase == SessionPhase::Accepted)
    {
        if (nowMs >= m_foundAtMs + static_cast<uint64_t>(m_offer.acceptWithinMs) + 4000)
        {
            m_phase = SessionPhase::Connected;
            m_notice = "TIMED OUT";
        }
    }
}

std::vector<std::string> Session::TakeOutbox()
{
    std::vector<std::string> out;
    out.swap(m_outbox);
    return out;
}

bool Session::TakeAlert()
{
    const bool a = m_alert;
    m_alert = false;
    return a;
}

SessionView Session::View(uint64_t nowMs) const
{
    SessionView v;
    v.phase = m_phase;
    v.searchMode = m_mode;
    v.offer = m_offer;
    v.maintenance = m_maintenance;
    v.maintenanceMessage = m_maintenanceMessage;
    v.notice = m_notice;
    if (m_phase == SessionPhase::Queued && nowMs < m_carriedAtMs + 4000) { v.carriedNotice = m_carriedNotice; }
    v.missedOffers = m_missedOffers;
    v.matchReady = m_matchReady;
    v.matchActive = (m_phase == SessionPhase::Starting || m_phase == SessionPhase::Playing);
    v.resultLine = m_resultLine;
    v.custom = m_start.custom && m_start.matchId == m_offer.matchId;
    v.invite.state = m_invite;
    v.invite.id = m_inviteId;
    v.invite.name = m_inviteName;
    if ((m_invite == InviteState::Waiting || m_invite == InviteState::Incoming) && nowMs < m_inviteDeadlineMs)
    {
        v.invite.secondsLeft = static_cast<int>((m_inviteDeadlineMs - nowMs + 999) / 1000);
    }
    v.myRankKnown = m_myRankKnown;
    v.myPlacement = m_myPlacement;
    v.myRankName = m_myRankName;
    v.myTier = m_myTier;
    v.myPoints = m_myPoints;
    v.pointsDeltaKnown = m_deltaKnown;
    v.pointsDelta = m_pointsDelta;
    if (m_phase == SessionPhase::Queued && nowMs >= m_queuedAtMs)
    {
        v.queuedSeconds = static_cast<int>((nowMs - m_queuedAtMs) / 1000);
    }
    if (m_phase == SessionPhase::Found || m_phase == SessionPhase::Accepted)
    {
        const uint64_t deadline = m_foundAtMs + static_cast<uint64_t>(m_offer.acceptWithinMs);
        v.acceptSecondsLeft = nowMs >= deadline ? 0 : static_cast<int>((deadline - nowMs + 999) / 1000);
    }
    return v;
}
}
