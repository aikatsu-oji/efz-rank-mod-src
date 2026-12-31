#include "ranked/rank_api.h"
#include "ranked/json_lite.h"
#include "netplay/core/tls_http_client.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace ranked
{
namespace
{
constexpr uint32_t kConnectTimeoutMs = 8000;
constexpr uint32_t kReceiveTimeoutMs = 12000;

int AsInt(const json::Value& v, const char* key)
{
    return static_cast<int>(v.NumberOr(key, 0.0));
}

RankInfo ParseRankInfo(const json::Value& v)
{
    RankInfo r;
    r.placement = v.BoolOr("placement", false);
    r.placementGamesLeft = AsInt(v, "placementGamesLeft");
    r.games = AsInt(v, "games");
    const json::Value* rank = v.Find("rank");
    if (rank != nullptr && rank->IsObject())
    {
        r.hasRank = true;
        r.tier = AsInt(*rank, "tier");
        r.tierName = rank->StringOr("name");
        r.points = AsInt(*rank, "points");
    }
    const json::Value* free = v.Find("free");
    if (free != nullptr && free->IsObject())
    {
        r.freeGames = AsInt(*free, "games");
        r.freeWins = AsInt(*free, "wins");
    }
    return r;
}

// 開発サーバー（手元の 127.0.0.1 へのトンネル）だけは、平文の http を許す。本番は、https だけ。
bool IsLoopbackHttp(const std::string& url)
{
    return url.compare(0, 17, "http://127.0.0.1:") == 0 || url.compare(0, 17, "http://127.0.0.1/") == 0
        || url.compare(0, 17, "http://localhost:") == 0 || url.compare(0, 17, "http://localhost/") == 0;
}

std::string DecodeChunked(const std::string& in)
{
    std::string out;
    size_t pos = 0;
    while (pos < in.size())
    {
        const size_t eol = in.find("\r\n", pos);
        if (eol == std::string::npos) { break; }
        const unsigned long n = std::strtoul(in.c_str() + pos, nullptr, 16);
        if (n == 0) { break; }
        pos = eol + 2;
        if (pos + n > in.size()) { break; }
        out.append(in, pos, n);
        pos += n + 2;
    }
    return out;
}

bool GetLoopbackHttp(const std::string& url, const std::string& token, std::string* body, std::string* error)
{
    const size_t hostStart = url.find("://") + 3;
    size_t pathStart = url.find('/', hostStart);
    const std::string hostPort = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
    const std::string path = pathStart == std::string::npos ? "/" : url.substr(pathStart);
    const size_t colon = hostPort.find(':');
    const std::string host = hostPort.substr(0, colon);
    const std::string port = colon == std::string::npos ? "80" : hostPort.substr(colon + 1);

    netplay::tls::SecureSocket sock;
    std::string err;
    if (!sock.Connect(host, port, false, kConnectTimeoutMs, &err)) { *error = err; return false; }
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + hostPort + "\r\nUser-Agent: EFZRankMod/0.1\r\nAccept-Encoding: identity\r\n";
    if (!token.empty()) { req += "Authorization: Bearer " + token + "\r\n"; }
    req += "Connection: close\r\n\r\n";
    if (!sock.WriteAll(reinterpret_cast<const uint8_t*>(req.data()), req.size(), &err)) { *error = err; return false; }
    std::string raw;
    uint8_t buf[4096];
    for (int idle = 0; idle < 60;)    // 最大で 60 x 200ms = 12 秒、無音なら諦める
    {
        const int n = sock.Read(buf, sizeof(buf), 200, &err);
        if (n < 0) { break; }
        if (n == 0) { ++idle; continue; }
        idle = 0;
        raw.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
        if (raw.size() > 1024 * 1024) { *error = "response too large"; return false; }
    }
    const size_t end = raw.find("\r\n\r\n");
    if (end == std::string::npos || raw.compare(0, 9, "HTTP/1.1 ") != 0) { *error = "bad response"; return false; }
    if (raw.compare(9, 3, "200") != 0) { *error = "http " + raw.substr(9, 3); return false; }
    std::string head = raw.substr(0, end);
    for (char& c : head) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    std::string b = raw.substr(end + 4);
    if (head.find("transfer-encoding: chunked") != std::string::npos) { b = DecodeChunked(b); }
    *body = std::move(b);
    return true;
}

bool Get(const std::string& url, const std::string& token, std::string* body, std::string* error)
{
    std::string err;
    if (IsLoopbackHttp(url))
    {
        const bool ok = GetLoopbackHttp(url, token, body, &err);
        if (!ok && error != nullptr) { *error = err.empty() ? "request failed" : err; }
        return ok;
    }
    const bool ok = token.empty()
        ? netplay::tls::HttpGet(url, true, kConnectTimeoutMs, kReceiveTimeoutMs, body, &err)
        : netplay::tls::HttpGetBearer(url, token, true, kConnectTimeoutMs, kReceiveTimeoutMs, body, &err);
    if (!ok && error != nullptr) { *error = err.empty() ? "request failed" : err; }
    return ok;
}

// POST (JSON) over SecureSocket: https is verified TLS, plain http only for loopback. Returns true on HTTP 200.
bool PostJson(const std::string& url, const std::string& token, const std::string& json, std::string* error, const char* method = "POST")
{
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) { *error = "bad url"; return false; }
    const bool tls = url.compare(0, 8, "https://") == 0;
    const size_t hostStart = schemeEnd + 3;
    const size_t pathStart = url.find('/', hostStart);
    const std::string hostPort = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
    const std::string path = pathStart == std::string::npos ? "/" : url.substr(pathStart);
    const size_t colon = hostPort.find(':');
    const std::string host = hostPort.substr(0, colon);
    const std::string port = colon == std::string::npos ? (tls ? "443" : "80") : hostPort.substr(colon + 1);

    netplay::tls::SecureSocket sock;
    std::string err;
    if (!sock.Connect(host, port, tls, kConnectTimeoutMs, &err)) { *error = err; return false; }
    std::string req = std::string(method) + " " + path + " HTTP/1.1\r\nHost: " + hostPort + "\r\nUser-Agent: EFZRankMod/0.1\r\nAccept-Encoding: identity\r\n";
    req += "Authorization: Bearer " + token + "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json;
    if (!sock.WriteAll(reinterpret_cast<const uint8_t*>(req.data()), req.size(), &err)) { *error = err; return false; }
    std::string raw;
    uint8_t buf[2048];
    for (int idle = 0; idle < 60 && raw.size() < 65536;)
    {
        const int n = sock.Read(buf, sizeof(buf), 200, &err);
        if (n < 0) { break; }
        if (n == 0) { ++idle; continue; }
        idle = 0;
        raw.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
        if (raw.find("\r\n\r\n") != std::string::npos && raw.size() >= 12) { break; }   // 状態行が読めれば十分
    }
    if (raw.size() < 12 || raw.compare(0, 9, "HTTP/1.1 ") != 0) { *error = "bad response"; return false; }
    if (raw.compare(9, 3, "200") != 0) { *error = "http " + raw.substr(9, 3); return false; }
    return true;
}

// JSON request (POST unless method says otherwise, token optional); returns the whole response body. https is verified TLS, plain http only for loopback.
// True on HTTP 200. body and status are filled for a refusal too (status 0 = no answer).
bool PostJsonForBody(const std::string& url, const std::string& json, std::string* body, std::string* error, const std::string& token = std::string(),
    const char* method = "POST", int* status = nullptr)
{
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) { *error = "bad url"; return false; }
    const bool tls = url.compare(0, 8, "https://") == 0;
    const size_t hostStart = schemeEnd + 3;
    const size_t pathStart = url.find('/', hostStart);
    const std::string hostPort = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
    const std::string path = pathStart == std::string::npos ? "/" : url.substr(pathStart);
    const size_t colon = hostPort.find(':');
    const std::string host = hostPort.substr(0, colon);
    const std::string port = colon == std::string::npos ? (tls ? "443" : "80") : hostPort.substr(colon + 1);

    netplay::tls::SecureSocket sock;
    std::string err;
    if (!sock.Connect(host, port, tls, kConnectTimeoutMs, &err)) { *error = err; return false; }
    std::string req = std::string(method) + " " + path + " HTTP/1.1\r\nHost: " + hostPort + "\r\nUser-Agent: EFZRankMod/0.1\r\nAccept-Encoding: identity\r\n";
    if (!token.empty()) { req += "Authorization: Bearer " + token + "\r\n"; }
    req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json;
    if (!sock.WriteAll(reinterpret_cast<const uint8_t*>(req.data()), req.size(), &err)) { *error = err; return false; }
    std::string raw;
    uint8_t buf[2048];
    for (int idle = 0; idle < 60 && raw.size() < 65536;)
    {
        const int n = sock.Read(buf, sizeof(buf), 200, &err);
        if (n < 0) { break; }   // Connection: close なので、切れたら、読み終わり
        if (n == 0) { ++idle; continue; }
        idle = 0;
        raw.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
    }
    if (raw.size() < 12 || raw.compare(0, 9, "HTTP/1.1 ") != 0) { *error = "bad response"; return false; }
    const size_t end = raw.find("\r\n\r\n");
    if (end == std::string::npos) { *error = "bad response"; return false; }
    std::string head = raw.substr(0, end);
    std::string b = raw.substr(end + 4);
    for (char& ch : head) { ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); }
    if (head.find("transfer-encoding: chunked") != std::string::npos) { b = DecodeChunked(b); }
    *body = std::move(b);
    if (status != nullptr) { *status = std::atoi(raw.substr(9, 3).c_str()); }
    if (raw.compare(9, 3, "200") != 0) { *error = "http " + raw.substr(9, 3); return false; }
    return true;
}

std::string JsonEscape(const std::string& in)
{
    std::string out;
    for (const char ch : in)
    {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (ch == '"') { out += "\\\""; }
        else if (ch == '\\') { out += "\\\\"; }
        else if (u < 0x20) { char tmp[8] = {}; std::snprintf(tmp, sizeof(tmp), "\\u%04x", u); out += tmp; }
        else { out += ch; }   // UTF-8 は、そのまま
    }
    return out;
}

bool IdOk(const std::string& s)
{
    if (s.empty() || s.size() > 64) { return false; }
    for (const char c : s) { if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '-')) { return false; } }
    return true;
}

bool UrlOk(const std::string& serverUrl, std::string* error)
{
    if (serverUrl.compare(0, 8, "https://") == 0 || IsLoopbackHttp(serverUrl)) { return true; }
    if (error != nullptr) { *error = "server url must be https"; }   // 本番は https のみ（トークンを平文で送らない）。例外は、手元の開発サーバーだけ
    return false;
}
}

bool ParseStats(const std::string& body, ServerStats* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject()) { return false; }
    ServerStats s;
    s.online = AsInt(root, "online");
    s.matches = AsInt(root, "matches");
    const json::Value* queue = root.Find("queue");
    if (queue != nullptr && queue->IsObject())
    {
        s.queueRanked = AsInt(*queue, "ranked");
        s.queueFree = AsInt(*queue, "free");
    }
    const json::Value* lobby = root.Find("lobby");
    if (lobby != nullptr && lobby->IsObject()) { s.lobbyUsers = AsInt(*lobby, "users"); }
    const json::Value* totals = root.Find("totals");
    if (totals != nullptr && totals->IsObject())
    {
        s.playersTotal = AsInt(*totals, "players");
        s.done24h = AsInt(*totals, "done24h");
    }
    const json::Value* maint = root.Find("maintenance");
    if (maint != nullptr && maint->IsObject())
    {
        s.maintenance = true;
        s.maintenanceMessage = maint->StringOr("message");
    }
    const json::Value* notice = root.Find("notice");
    if (notice != nullptr && notice->IsObject()) { s.notice = notice->StringOr("message"); }
    s.ok = true;
    *out = std::move(s);
    return true;
}

TitleRef ParseTitleRef(const json::Value& v)
{
    TitleRef t;
    t.id = v.StringOr("title");
    t.chr = v.StringOr("titleChar");
    t.years = AsInt(v, "titleYears");
    return t;
}

bool ParseLeaderboard(const std::string& body, std::vector<LeaderRow>* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsArray()) { return false; }
    std::vector<LeaderRow> rows;
    rows.reserve(root.array.size());
    for (const json::Value& item : root.array)
    {
        if (!item.IsObject()) { return false; }
        LeaderRow row;
        { const std::string rid = item.StringOr("id"); if (IdOk(rid)) { row.id = rid; } }
        row.position = AsInt(item, "position");
        row.name = item.StringOr("name");
        row.title = ParseTitleRef(item);
        row.rank = ParseRankInfo(item);
        { const std::string pr = item.StringOr("presence"); if (pr.size() <= 16) { row.presence = pr; } }
        rows.push_back(std::move(row));
    }
    *out = std::move(rows);
    return true;
}

bool ParseProfile(const std::string& body, Profile* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject()) { return false; }
    Profile p;
    { const std::string pid = root.StringOr("id"); if (IdOk(pid)) { p.id = pid; } }   // only a plain id string (the same check as other ids)
    p.name = root.StringOr("name");
    p.title = ParseTitleRef(root);
    const json::Value* owned = root.Find("titles");
    if (owned != nullptr && owned->IsArray())
    {
        for (const json::Value& t : owned->array) { if (t.type == json::Value::Type::String && t.string.size() <= 64) { p.titles.push_back(t.string); } }
    }
    p.rank = ParseRankInfo(root);
    p.ok = true;
    *out = std::move(p);
    return true;
}

namespace
{
WinLoss ParseWinLoss(const json::Value* v)
{
    WinLoss r;
    if (v != nullptr && v->IsObject())
    {
        r.wins = AsInt(*v, "wins");
        r.losses = AsInt(*v, "losses");
        r.draws = AsInt(*v, "draws");
    }
    return r;
}
}

bool ParseProfileDetail(const std::string& body, ProfileDetail* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject()) { return false; }
    ProfileDetail d;
    d.games = AsInt(root, "games");
    const json::Value* rating = root.Find("rating");
    if (rating != nullptr && rating->type == json::Value::Type::Number) { d.hasRating = true; d.rating = static_cast<int>(rating->number); }
    const json::Value* rec = root.Find("record");
    if (rec != nullptr && rec->IsObject())
    {
        d.rankedRecord = ParseWinLoss(rec->Find("ranked"));
        d.freeRecord = ParseWinLoss(rec->Find("free"));
        d.customRecord = ParseWinLoss(rec->Find("custom"));
    }
    const json::Value* recent = root.Find("recent");
    if (recent != nullptr && recent->IsArray())
    {
        for (const json::Value& item : recent->array)
        {
            if (!item.IsObject()) { continue; }
            RecentMatch m;
            m.mode = item.StringOr("mode");
            m.opponent = item.StringOr("opponent");
            { const std::string oid = item.StringOr("opponentId"); if (IdOk(oid)) { m.opponentId = oid; } }
            m.result = item.StringOr("result");
            const json::Value* score = item.Find("score");
            if (score != nullptr && score->IsObject()) { m.scoreMe = AsInt(*score, "me"); m.scoreOpp = AsInt(*score, "opp"); }
            const json::Value* delta = item.Find("ratingDelta");
            if (delta != nullptr && delta->type == json::Value::Type::Number) { m.hasDelta = true; m.delta = static_cast<int>(delta->number); }
            d.recent.push_back(std::move(m));
            if (d.recent.size() >= 20) { break; }
        }
    }
    const json::Value* chars = root.Find("characters");
    if (chars != nullptr && chars->IsArray())
    {
        for (const json::Value& c : chars->array)
        {
            if (!c.IsObject()) { continue; }
            ProfileDetail::CharStat cs;
            cs.name = c.StringOr("name");
            cs.games = AsInt(c, "games");
            cs.wins = AsInt(c, "wins");
            if (!cs.name.empty()) { d.characters.push_back(std::move(cs)); }
            if (d.characters.size() >= 12) { break; }
        }
    }
    d.presence = root.StringOr("presence");
    d.ok = true;
    *out = std::move(d);
    return true;
}

bool ParseMyReplays(const std::string& body, std::vector<ReplayRow>* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsArray()) { return false; }
    std::vector<ReplayRow> rows;
    for (const json::Value& item : root.array)
    {
        if (!item.IsObject()) { return false; }
        ReplayRow r;
        r.mode = item.StringOr("mode");
        r.opponent = item.StringOr("opponent");
        r.at = static_cast<long long>(item.NumberOr("at", 0.0));
        const json::Value* won = item.Find("won");
        r.result = (won != nullptr && won->type == json::Value::Type::Bool) ? (won->boolean ? 1 : 0) : -1;
        const json::Value* games = item.Find("games");
        if (games != nullptr && games->IsArray())
        {
            for (const json::Value& g : games->array)
            {
                if (!g.IsObject()) { continue; }
                ++r.games;
                const json::Value* rid = g.Find("replayId");
                if (rid != nullptr && rid->type == json::Value::Type::String && !rid->string.empty())
                {
                    ++r.replays;
                    if (IdOk(rid->string)) { r.replayIds.emplace_back(AsInt(g, "gameNo"), rid->string); }
                }
                if (g.BoolOr("video", false)) { ++r.videos; }
            }
        }
        rows.push_back(std::move(r));
        if (rows.size() >= 30) { break; }
    }
    *out = std::move(rows);
    return true;
}

bool ParseReplaySearch(const std::string& body, ReplaySearch* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject()) { return false; }
    const json::Value* items = root.Find("items");
    if (items == nullptr || !items->IsArray()) { return false; }
    ReplaySearch res;
    res.total = AsInt(root, "total");
    for (const json::Value& it : items->array)
    {
        if (!it.IsObject()) { continue; }
        ReplayMatch m;
        m.matchId = it.StringOr("matchId");
        m.mode = it.StringOr("mode");
        m.host = it.StringOr("host");
        m.guest = it.StringOr("guest");
        m.role = it.StringOr("role");
        m.winner = it.StringOr("winner");
        m.at = static_cast<long long>(it.NumberOr("at", 0.0));
        if (const json::Value* t = it.Find("hostTitle"); t != nullptr && t->IsObject()) { m.hostTitle = ParseTitleRef(*t); }
        if (const json::Value* t = it.Find("guestTitle"); t != nullptr && t->IsObject()) { m.guestTitle = ParseTitleRef(*t); }
        const json::Value* games = it.Find("games");
        if (games != nullptr && games->IsArray())
        {
            for (const json::Value& g : games->array)
            {
                if (!g.IsObject()) { continue; }
                ReplayGame rg;
                rg.no = AsInt(g, "gameNo");
                rg.winner = g.StringOr("winner");
                rg.hostChar = g.StringOr("hostChar");
                rg.guestChar = g.StringOr("guestChar");
                const std::string rid = g.StringOr("replayId");
                if (IdOk(rid)) { rg.replayId = rid; }
                rg.video = g.BoolOr("video", false);
                m.games.push_back(std::move(rg));
            }
        }
        if (!m.games.empty()) { res.items.push_back(std::move(m)); }
        if (res.items.size() >= 100) { break; }
    }
    *out = std::move(res);
    return true;
}

bool FetchReplaySearch(const std::string& serverUrl, const std::string& token, const std::string& mode, bool mine, bool videoOnly, int offset, int limit, ReplaySearch* out, std::string* error)
{
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (out == nullptr) { return false; }
    *out = ReplaySearch();
    if (!UrlOk(serverUrl, err)) { return false; }
    if (token.empty()) { *err = "not registered"; return false; }
    std::string q = "?limit=" + std::to_string(limit < 1 ? 1 : limit > 100 ? 100 : limit) + "&offset=" + std::to_string(offset < 0 ? 0 : offset);
    if (mode == "ranked" || mode == "free") { q += "&mode=" + mode; }
    if (mine) { q += "&mine=1"; }
    if (videoOnly) { q += "&video=1"; }
    std::string body;
    if (!Get(serverUrl + "/replays" + q, token, &body, err)) { return false; }
    if (!ParseReplaySearch(body, out)) { *err = "unexpected response"; return false; }
    return true;
}

bool FetchVideoInfo(const std::string& serverUrl, const std::string& token, const std::string& replayId, std::string* url, long long* size, std::string* error)
{
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (url == nullptr) { return false; }
    url->clear();
    if (size != nullptr) { *size = 0; }
    if (!UrlOk(serverUrl, err)) { return false; }
    if (token.empty() || !IdOk(replayId)) { *err = "invalid argument"; return false; }
    std::string body;
    if (!Get(serverUrl + "/replays/" + replayId + "/video", token, &body, err)) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject()) { *err = "unexpected response"; return false; }
    const std::string u = root.StringOr("url");
    const std::string prefix = "https://drive.usercontent.google.com/download?";
    if (u.compare(0, prefix.size(), prefix) != 0 || u.size() > 300) { *err = "bad video address"; return false; }
    for (const char c : u) { if (static_cast<unsigned char>(c) < 33 || c == '"' || c == '<' || c == '>') { *err = "bad video address"; return false; } }
    *url = u;
    if (size != nullptr) { *size = static_cast<long long>(root.NumberOr("size", 0.0)); }
    return true;
}

bool DownloadReplay(const std::string& serverUrl, const std::string& token, const std::string& replayId, std::string* bytes, std::string* error)
{
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (bytes == nullptr) { return false; }
    bytes->clear();
    if (!UrlOk(serverUrl, err)) { return false; }
    if (token.empty() || !IdOk(replayId)) { *err = "invalid argument"; return false; }
    std::string body;
    if (!Get(serverUrl + "/replays/" + replayId, token, &body, err)) { return false; }
    if (body.empty() || body.size() > 2u * 1024u * 1024u) { *err = "unexpected size"; return false; }
    *bytes = std::move(body);
    return true;
}

bool FetchMyReplays(const std::string& serverUrl, const std::string& token, std::vector<ReplayRow>* out)
{
    if (out == nullptr) { return false; }
    out->clear();
    if (token.empty()) { return false; }
    std::string err;
    if (!UrlOk(serverUrl, &err)) { return false; }
    std::string body;
    if (!Get(serverUrl + "/me/replays", token, &body, &err)) { return false; }
    return ParseMyReplays(body, out);
}

bool FetchPlayerProfile(const std::string& serverUrl, const std::string& token, const std::string& id, Profile* prof, ProfileDetail* detail, std::string* error)
{
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (prof == nullptr || detail == nullptr) { return false; }
    if (!UrlOk(serverUrl, err)) { return false; }
    if (token.empty() || !IdOk(id)) { *err = "invalid argument"; return false; }
    std::string body;
    if (!Get(serverUrl + "/players/" + id + "/profile", token, &body, err)) { return false; }
    Profile p; ProfileDetail d;
    if (!ParseProfile(body, &p) || !ParseProfileDetail(body, &d)) { *err = "unexpected response"; return false; }
    *prof = std::move(p);
    *detail = std::move(d);
    return true;
}

bool FetchMyProfileDetail(const std::string& serverUrl, const std::string& token, ProfileDetail* out)
{
    if (out == nullptr) { return false; }
    *out = ProfileDetail();
    if (token.empty()) { out->error = "not registered"; return false; }
    if (!UrlOk(serverUrl, &out->error)) { return false; }
    std::string body;
    if (!Get(serverUrl + "/me/profile", token, &body, &out->error)) { return false; }
    ProfileDetail parsed;
    if (!ParseProfileDetail(body, &parsed)) { out->error = "unexpected response"; return false; }
    *out = std::move(parsed);
    return true;
}

bool PostGameResult(const std::string& serverUrl, const std::string& token, const std::string& matchId, int gameNo,
    const std::string& winner, std::string* error, const std::string& hostChar, const std::string& guestChar)
{
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (!UrlOk(serverUrl, err)) { return false; }
    if (!IdOk(matchId) || gameNo < 1 || gameNo > 99 || (winner != "host" && winner != "guest") || token.empty())
    {
        *err = "invalid argument";
        return false;
    }
    // キャラ名は、固定の表の文字（英数字・空白・括弧）だけを通す。それ以外は、null（不明）にする
    auto charJson = [](const std::string& n) -> std::string {
        if (n.empty() || n.size() > 24) { return "null"; }
        for (char ch : n)
        {
            const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == ' ' || ch == '(' || ch == ')';
            if (!ok) { return "null"; }
        }
        return "\"" + n + "\"";
    };
    const std::string body = "{\"game_no\":" + std::to_string(gameNo) + ",\"winner\":\"" + winner + "\",\"host_char\":" + charJson(hostChar) + ",\"guest_char\":" + charJson(guestChar) + ",\"replay_hash\":null}";
    return PostJson(serverUrl + "/matches/" + matchId + "/games", token, body, err);
}

namespace
{
// person = { id, name, rank: {tier,name,points} | null, title, titleChar, titleYears } plus presence / since / at. A bad id drops the row.
bool ParsePeople(const json::Value* list, std::vector<Person>* out)
{
    if (list == nullptr || !list->IsArray()) { return false; }
    out->clear();
    for (const json::Value& item : list->array)
    {
        if (!item.IsObject()) { return false; }
        Person p;
        p.id = item.StringOr("id");
        if (!IdOk(p.id)) { continue; }
        p.name = item.StringOr("name");
        p.rank = ParseRankInfo(item);
        p.title = ParseTitleRef(item);
        const std::string pr = item.StringOr("presence");
        if (pr == "in_match" || pr == "searching" || pr == "online" || pr == "offline") { p.presence = pr; }
        p.at = static_cast<long long>(item.NumberOr("since", item.NumberOr("at", 0.0)));
        out->push_back(std::move(p));
    }
    return true;
}

// One list request. method GET / PUT / DELETE; path under the server url.
ApiResult Call(const char* method, const std::string& serverUrl, const std::string& path, const std::string& token, std::string* body)
{
    ApiResult r;
    if (!UrlOk(serverUrl, &r.error)) { return r; }
    if (token.empty()) { r.error = "not registered"; return r; }
    std::string got;
    r.ok = PostJsonForBody(serverUrl + path, std::string(), &got, &r.error, token, method, &r.status);
    json::Value root;
    if (json::Parse(got, &root) && root.IsObject())
    {
        r.code = root.StringOr("error");
        r.state = root.StringOr("state");
    }
    if (body != nullptr) { *body = std::move(got); }
    return r;
}

ApiResult Change(const char* method, const std::string& serverUrl, const std::string& list, const std::string& token, const std::string& id)
{
    if (!IdOk(id)) { ApiResult r; r.error = "invalid id"; return r; }
    return Call(method, serverUrl, list + id, token, nullptr);
}
}

bool ParseFriends(const std::string& body, FriendList* out)
{
    json::Value root;
    if (out == nullptr || !json::Parse(body, &root) || !root.IsObject()) { return false; }
    FriendList f;
    if (!ParsePeople(root.Find("friends"), &f.friends) || !ParsePeople(root.Find("incoming"), &f.incoming) || !ParsePeople(root.Find("outgoing"), &f.outgoing)) { return false; }
    const json::Value* limits = root.Find("limits");
    if (limits != nullptr && limits->IsObject())
    {
        f.maxFriends = static_cast<int>(limits->NumberOr("friends", f.maxFriends));
        f.maxOutgoing = static_cast<int>(limits->NumberOr("outgoing", f.maxOutgoing));
    }
    *out = std::move(f);
    return true;
}

bool ParseBlocks(const std::string& body, std::vector<Person>* out)
{
    json::Value root;
    if (out == nullptr || !json::Parse(body, &root) || !root.IsObject()) { return false; }
    std::vector<Person> v;
    if (!ParsePeople(root.Find("blocks"), &v)) { return false; }
    *out = std::move(v);
    return true;
}

bool FetchFriends(const std::string& serverUrl, const std::string& token, FriendList* out, int* status)
{
    std::string body;
    const ApiResult r = Call("GET", serverUrl, "/me/friends", token, &body);
    if (status != nullptr) { *status = r.status; }
    return r.ok && ParseFriends(body, out);
}

bool FetchBlocks(const std::string& serverUrl, const std::string& token, std::vector<Person>* out, int* status)
{
    std::string body;
    const ApiResult r = Call("GET", serverUrl, "/me/blocks", token, &body);
    if (status != nullptr) { *status = r.status; }
    return r.ok && ParseBlocks(body, out);
}

ApiResult PutFriend(const std::string& serverUrl, const std::string& token, const std::string& id) { return Change("PUT", serverUrl, "/me/friends/", token, id); }
ApiResult DeleteFriend(const std::string& serverUrl, const std::string& token, const std::string& id) { return Change("DELETE", serverUrl, "/me/friends/", token, id); }
ApiResult PutBlock(const std::string& serverUrl, const std::string& token, const std::string& id) { return Change("PUT", serverUrl, "/me/blocks/", token, id); }
ApiResult DeleteBlock(const std::string& serverUrl, const std::string& token, const std::string& id) { return Change("DELETE", serverUrl, "/me/blocks/", token, id); }

bool FetchStats(const std::string& serverUrl, ServerStats* out)
{
    if (out == nullptr) { return false; }
    *out = ServerStats();
    if (!UrlOk(serverUrl, &out->error)) { return false; }
    std::string body;
    if (!Get(serverUrl + "/stats", std::string(), &body, &out->error)) { return false; }
    ServerStats parsed;
    if (!ParseStats(body, &parsed)) { out->error = "unexpected response"; return false; }
    *out = std::move(parsed);
    return true;
}

bool FetchLeaderboard(const std::string& serverUrl, int page, std::vector<LeaderRow>* out, std::string* error)
{
    if (out == nullptr) { return false; }
    out->clear();
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (!UrlOk(serverUrl, err)) { return false; }
    if (page < 0 || page > 1000) { *err = "bad page"; return false; }
    std::string body;
    if (!Get(serverUrl + "/leaderboard?page=" + std::to_string(page), std::string(), &body, err)) { return false; }
    if (!ParseLeaderboard(body, out)) { *err = "unexpected response"; return false; }
    return true;
}

bool FetchPlayers(const std::string& serverUrl, int page, std::vector<LeaderRow>* out, std::string* error)
{
    if (out == nullptr) { return false; }
    out->clear();
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (!UrlOk(serverUrl, err)) { return false; }
    if (page < 0 || page > 1000) { *err = "bad page"; return false; }
    std::string body;
    if (!Get(serverUrl + "/players?page=" + std::to_string(page), std::string(), &body, err)) { return false; }
    if (!ParseLeaderboard(body, out)) { *err = "unexpected response"; return false; }
    return true;
}

bool ParseTitleCatalog(const std::string& body, TitleCatalog* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject()) { return false; }
    const json::Value* titles = root.Find("titles");
    if (titles == nullptr || !titles->IsArray()) { return false; }
    TitleCatalog cat;
    cat.version = root.StringOr("version");
    for (const json::Value& t : titles->array)
    {
        if (!t.IsObject()) { continue; }
        const std::string id = t.StringOr("id");
        const json::Value* name = t.Find("name");
        if (id.empty() || name == nullptr || !name->IsObject()) { continue; }
        TitleName n;
        n.ja = name->StringOr("ja");
        n.en = name->StringOr("en");
        n.param = t.StringOr("param");
        if (n.ja.size() > 96 || n.en.size() > 96) { continue; }     // a name this long is not a title
        cat.titles[id] = std::move(n);
        cat.order.push_back(id);
        // Plate images (optional). Ids that do not look like Drive file ids are dropped (the text is shown instead).
        TitleImages im;
        if (const json::Value* image = t.Find("image"); image != nullptr && image->IsObject())
        {
            im.ja = image->StringOr("ja");
            im.en = image->StringOr("en");
            if (!ImageIdOk(im.ja)) { im.ja.clear(); }
            if (!ImageIdOk(im.en)) { im.en.clear(); }
        }
        if (const json::Value* images = t.Find("images"); images != nullptr && images->IsObject())
        {
            auto read = [images](const char* lang, std::map<std::string, std::string>* out) {
                const json::Value* m = images->Find(lang);
                if (m == nullptr || !m->IsObject()) { return; }
                for (const auto& kv : m->object)
                {
                    if (kv.first.empty() || kv.first.size() > 40 || kv.second.type != json::Value::Type::String || !ImageIdOk(kv.second.string) || out->size() >= 200) { continue; }
                    (*out)[kv.first] = kv.second.string;
                }
            };
            read("ja", &im.byParamJa);
            read("en", &im.byParamEn);
        }
        if (!im.ja.empty() || !im.en.empty() || !im.byParamJa.empty() || !im.byParamEn.empty()) { cat.images[id] = std::move(im); }
    }
    if (cat.titles.empty()) { return false; }
    // Images of the ranks themselves (optional): [{ "tier": 20, "image": { "ja": id, "en": id } }]
    if (const json::Value* ranks = root.Find("ranks"); ranks != nullptr && ranks->IsArray())
    {
        for (const json::Value& r : ranks->array)
        {
            const json::Value* image = r.IsObject() ? r.Find("image") : nullptr;
            const int tier = r.IsObject() ? static_cast<int>(r.NumberOr("tier", -1.0)) : -1;
            if (image == nullptr || !image->IsObject() || tier < 0 || tier > 99) { continue; }
            std::pair<std::string, std::string> im(image->StringOr("ja"), image->StringOr("en"));
            if (!ImageIdOk(im.first)) { im.first.clear(); }
            if (!ImageIdOk(im.second)) { im.second.clear(); }
            if (!im.first.empty() || !im.second.empty()) { cat.rankImages[tier] = std::move(im); }
        }
    }
    cat.imageUrl = root.StringOr("imageUrl");
    if (!ImageUrlOk(cat.imageUrl)) { cat.imageUrl.clear(); cat.images.clear(); cat.rankImages.clear(); }
    const json::Value* chars = root.Find("characters");
    if (chars != nullptr && chars->IsArray())
    {
        for (const json::Value& c : chars->array)
        {
            if (!c.IsObject()) { continue; }
            const std::string id = c.StringOr("id");
            const json::Value* name = c.Find("name");
            if (id.empty() || name == nullptr || !name->IsObject()) { continue; }
            cat.chars[id] = std::make_pair(name->StringOr("ja"), name->StringOr("en"));
            cat.charOrder.push_back(id);
        }
    }
    *out = std::move(cat);
    return true;
}

bool PutMyTitle(const std::string& serverUrl, const std::string& token, const std::string& id, const std::string& chr, int years, std::string* error)
{
    std::string localError;
    std::string* err = error != nullptr ? error : &localError;
    if (!UrlOk(serverUrl, err)) { return false; }
    if (token.empty()) { *err = "not registered"; return false; }
    auto plain = [](const std::string& v) { for (const char c : v) { if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) { return false; } } return v.size() <= 64; };
    if (!plain(id) || !TitleCharOk(chr) || years < 0 || years > 99) { *err = "invalid argument"; return false; }
    std::string body = "{\"title\":";
    body += id.empty() ? std::string("null") : "\"" + id + "\"";
    body += ",\"char\":" + (chr.empty() ? std::string("null") : "\"" + chr + "\"");
    body += ",\"years\":" + (years > 0 ? std::to_string(years) : std::string("null")) + "}";
    return PostJson(serverUrl + "/me/title", token, body, err, "PUT");
}

bool FetchTitles(const std::string& serverUrl, TitleCatalog* out)
{
    if (out == nullptr) { return false; }
    std::string err, body;
    if (!UrlOk(serverUrl, &err)) { return false; }
    if (!Get(serverUrl + "/titles", std::string(), &body, &err)) { return false; }
    return ParseTitleCatalog(body, out);
}

bool FetchChatPhrases(const std::string& serverUrl, ChatCatalog* out)
{
    if (out == nullptr) { return false; }
    std::string err, body;
    if (!UrlOk(serverUrl, &err)) { return false; }
    if (!Get(serverUrl + "/chat/phrases", std::string(), &body, &err)) { return false; }
    json::Value v;
    if (!json::Parse(body, &v) || !v.IsObject()) { return false; }
    const json::Value* cats = v.Find("categories");
    const json::Value* phrases = v.Find("phrases");
    if (cats == nullptr || phrases == nullptr || !cats->IsArray() || !phrases->IsArray()) { return false; }
    ChatCatalog c;
    c.version = v.StringOr("version");
    for (const json::Value& x : cats->array)
    {
        ChatCat cc;
        cc.id = x.StringOr("id");
        if (const json::Value* n = x.Find("name")) { cc.ja = n->StringOr("ja"); cc.en = n->StringOr("en"); }
        if (!cc.id.empty()) { c.cats.push_back(std::move(cc)); }
    }
    for (const json::Value& x : phrases->array)
    {
        ChatPhrase p;
        p.id = static_cast<int>(x.NumberOr("id", 0));
        p.cat = x.StringOr("category");
        if (const json::Value* t = x.Find("text")) { p.ja = t->StringOr("ja"); p.en = t->StringOr("en"); }
        if (p.id > 0 && !p.en.empty()) { c.phrases.push_back(std::move(p)); }
    }
    if (c.cats.empty() || c.phrases.empty()) { return false; }
    *out = std::move(c);
    return true;
}

bool RegisterPlayer(const std::string& serverUrl, const std::string& name, std::string* token, std::string* error)
{
    std::string err;
    if (token == nullptr) { return false; }
    if (!UrlOk(serverUrl, &err)) { if (error != nullptr) { *error = err; } return false; }
    std::string body;
    if (!PostJsonForBody(serverUrl + "/auth/register", "{\"name\":\"" + JsonEscape(name) + "\"}", &body, &err))
    {
        if (error != nullptr) { *error = err.empty() ? "request failed" : err; }
        return false;
    }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject() || root.StringOr("token").empty())
    {
        if (error != nullptr) { *error = "bad response"; }
        return false;
    }
    *token = root.StringOr("token");
    return true;
}

bool IssueClaimCode(const std::string& serverUrl, const std::string& token, std::string* code, long long* expiresAtMs, std::string* error)
{
    std::string err;
    if (code == nullptr) { return false; }
    code->clear();
    if (expiresAtMs != nullptr) { *expiresAtMs = 0; }
    if (token.empty()) { if (error != nullptr) { *error = "not registered"; } return false; }
    if (!UrlOk(serverUrl, &err)) { if (error != nullptr) { *error = err; } return false; }
    std::string body;
    if (!PostJsonForBody(serverUrl + "/me/claim-code", "{}", &body, &err, token))
    {
        if (error != nullptr) { *error = (err == "http 429") ? "rate_limited" : (err.empty() ? "request failed" : err); }
        return false;
    }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject() || root.StringOr("code").empty() || root.StringOr("code").size() > 32)
    {
        if (error != nullptr) { *error = "bad response"; }
        return false;
    }
    *code = root.StringOr("code");
    if (expiresAtMs != nullptr) { *expiresAtMs = static_cast<long long>(root.NumberOr("expiresAt", 0)); }
    return true;
}

bool RedeemClaimCode(const std::string& serverUrl, const std::string& code, ClaimResult* out, std::string* error)
{
    std::string err;
    if (out == nullptr) { return false; }
    *out = ClaimResult();
    if (!UrlOk(serverUrl, &err)) { if (error != nullptr) { *error = err; } return false; }
    std::string clean;   // 英数字だけ（ハイフン・空白は捨てる）
    for (const char ch : code) { if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) { clean.push_back(ch); } }
    if (clean.size() != 10) { if (error != nullptr) { *error = "invalid_code"; } return false; }
    std::string body;
    if (!PostJsonForBody(serverUrl + "/auth/claim", "{\"code\":\"" + clean + "\"}", &body, &err))
    {
        if (error != nullptr) { *error = (err == "http 429") ? "rate_limited" : (err == "http 400") ? "invalid_code" : (err.empty() ? "request failed" : err); }
        return false;
    }
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsObject() || root.StringOr("token").empty() || root.StringOr("name").empty())
    {
        if (error != nullptr) { *error = "bad response"; }
        return false;
    }
    out->id = root.StringOr("id");
    out->name = root.StringOr("name");
    out->token = root.StringOr("token");
    return true;
}

bool RenamePlayer(const std::string& serverUrl, const std::string& token, const std::string& name, std::string* error)
{
    std::string err;
    if (token.empty()) { if (error != nullptr) { *error = "not registered"; } return false; }
    if (!UrlOk(serverUrl, &err)) { if (error != nullptr) { *error = err; } return false; }
    if (!PostJson(serverUrl + "/me", token, "{\"name\":\"" + JsonEscape(name) + "\"}", &err, "PATCH"))
    {
        if (error != nullptr) { *error = err.empty() ? "request failed" : err; }
        return false;
    }
    return true;
}

bool FetchMe(const std::string& serverUrl, const std::string& token, Profile* out)
{
    if (out == nullptr) { return false; }
    *out = Profile();
    if (token.empty()) { out->error = "not registered"; return false; }
    if (!UrlOk(serverUrl, &out->error)) { return false; }
    std::string body;
    if (!Get(serverUrl + "/me", token, &body, &out->error)) { return false; }
    Profile parsed;
    if (!ParseProfile(body, &parsed)) { out->error = "unexpected response"; return false; }
    *out = std::move(parsed);
    return true;
}
}
