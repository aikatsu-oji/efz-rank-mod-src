// コンボトライアルの、ゲームに依存しない部分（判定・記録・JSON）。
#include "trial/combo_trial.h"

#include "ranked/json_lite.h"

#include <algorithm>
#include <cstdio>

namespace trial
{
namespace
{
// 「当たった」を決める。コンボ数が分かるときは、その増加。分からないときは、体力の減少。
// 戻り値: 当たった回数（0 = 当たっていない）。damage には、体力の減った量（分からなければ 0）
int DetectHit(const Frame& f, int* prevHp, int* prevHitCount, int* damage)
{
    int hits = 0;
    *damage = 0;
    const bool hpKnown = f.defHp >= 0 && *prevHp >= 0;
    if (hpKnown && f.defHp < *prevHp) { *damage = *prevHp - f.defHp; }
    if (f.hitCount >= 0 && *prevHitCount >= 0)
    {
        if (f.hitCount > *prevHitCount) { hits = f.hitCount - *prevHitCount; }
    }
    else if (*damage > 0)
    {
        hits = 1;
    }
    if (f.defHp >= 0) { *prevHp = f.defHp; }
    *prevHitCount = f.hitCount;
    return hits;
}

// コンボが切れたか。stunned が分かるときは、動ける状態が freeFrames 続いたら。分からないときは、dropFrames 当たらなければ
bool ComboEnded(const Frame& f, const JudgeOptions& o, int* sinceHit, int* freeRun)
{
    ++*sinceHit;
    if (f.defStunned == 0) { ++*freeRun; }
    else { *freeRun = 0; }
    if (f.defStunned >= 0) { return *freeRun >= o.freeFrames; }
    return *sinceHit >= o.dropFrames;
}

std::string EscapeJson(const std::string& s)
{
    std::string r;
    for (const char c : s)
    {
        if (c == '"' || c == '\\') { r += '\\'; r += c; }
        else if (c == '\n') { r += "\\n"; }
        else if (static_cast<unsigned char>(c) < 0x20) { r += ' '; }
        else { r += c; }
    }
    return r;
}
}

void Judge::Reset(const Trial* trial, const JudgeOptions& options)
{
    m_trial = trial;
    m_options = options;
    m_prevHp = -1;
    m_prevHitCount = -1;
    m_success = false;
    m_successCount = 0;
    m_failReason = "";
    ClearCombo();
}

void Judge::ClearCombo()
{
    m_index = 0;
    m_stepHits = 0;
    m_comboHits = 0;
    m_comboDamage = 0;
    m_sinceHit = 0;
    m_freeRun = 0;
    m_inCombo = false;
    SkipInfo();
}

// 表示だけの段は、当たりを待たずに、通りすぎる
void Judge::SkipInfo()
{
    if (m_trial == nullptr) { return; }
    while (m_index < static_cast<int>(m_trial->steps.size()) && m_trial->steps[static_cast<size_t>(m_index)].info) { ++m_index; }
}

bool Judge::StepMatches(size_t index, int move) const
{
    if (m_trial == nullptr || index >= m_trial->steps.size()) { return false; }
    const Step& s = m_trial->steps[index];
    if (s.info) { return false; }
    if (s.moves.empty()) { return true; }
    return std::find(s.moves.begin(), s.moves.end(), move) != s.moves.end();
}

Event Judge::Fail(const char* reason)
{
    const bool hadProgress = m_index > 0 || m_stepHits > 0;
    ClearCombo();
    if (!hadProgress) { return Event::None; }   // まだ、何も決めていない: 失敗として知らせない
    m_failReason = reason;
    return Event::Failed;
}

Event Judge::Feed(const Frame& f)
{
    if (m_trial == nullptr || m_trial->steps.empty()) { return Event::None; }
    int damage = 0;
    const int hits = DetectHit(f, &m_prevHp, &m_prevHitCount, &damage);
    const int total = static_cast<int>(m_trial->steps.size());

    if (hits == 0)
    {
        if (!m_inCombo) { return Event::None; }
        m_comboDamage += damage;   // コンボ数だけ増えないダメージ（削りなど）も、合計に入れる
        if (!ComboEnded(f, m_options, &m_sinceHit, &m_freeRun)) { return Event::None; }
        // コンボが終わった
        if (m_success) { m_success = false; ClearCombo(); return Event::None; }   // 成功のあと: 次の挑戦へ
        return Fail(m_index >= total ? "damage" : "dropped");
    }

    // 当たった
    if (m_success)
    {
        // 成功のあとの、おまけの攻撃は、数えない（コンボが終わるまで待つ）
        m_sinceHit = 0;
        m_freeRun = 0;
        return Event::None;
    }
    m_inCombo = true;
    m_sinceHit = 0;
    m_freeRun = 0;
    m_comboHits += hits;
    m_comboDamage += damage;

    Event ev = Event::Hit;
    for (int i = 0; i < hits; ++i)
    {
        if (m_index >= total) { break; }   // 段は全部決めた（ダメージ待ち）: どの技が当たってもよい
        if (m_index < total && StepMatches(static_cast<size_t>(m_index), f.atkMove))
        {
            ++m_stepHits;
            if (m_stepHits >= std::max(1, m_trial->steps[static_cast<size_t>(m_index)].hits))
            {
                ++m_index;
                m_stepHits = 0;
                SkipInfo();
                ev = Event::StepDone;
            }
            continue;
        }
        // 直前の、当たりで決める段（表示だけの段は、飛ばして数える）
        int prev = m_index - 1;
        while (prev >= 0 && m_trial->steps[static_cast<size_t>(prev)].info) { --prev; }
        if (prev >= 0 && StepMatches(static_cast<size_t>(prev), f.atkMove) && m_stepHits == 0)
        {
            // 直前の段の技が、余分に当たった（多段技）: そのまま
        }
        else
        {
            return Fail("wrong_move");
        }
    }
    if (m_index >= total)
    {
        if (m_trial->minDamage > 0 && m_comboDamage < m_trial->minDamage)
        {
            // 段は全部決めたが、ダメージが足りない: コンボが続く間は、まだ待つ（あとの攻撃で、届くことがある）
            m_index = total;
            return ev;
        }
        m_success = true;
        ++m_successCount;
        m_failReason = "";
        return Event::Success;
    }
    return ev;
}

void ComboStats::Reset()
{
    m_info = ComboInfo();
    m_havePrev = false;
    m_sinceHit = 0;
    m_freeRun = 0;
}

void ComboStats::Break()
{
    m_info.live = false;
    m_havePrev = false;
}

void ComboStats::Feed(const StatsFrame& f, const JudgeOptions& options)
{
    if (f.defHp < 0) { return; }
    m_info.untech = f.untech;
    if (m_havePrev && f.defHp < m_prev.defHp)
    {
        // 当たった
        if (!m_info.live)
        {
            m_info.live = true;
            m_info.hits = 0;
            m_info.damage = 0;
            m_info.hpBefore = m_prev.defHp;
            m_info.correction = -1.0;
            m_base = m_prev;
        }
        const int damage = m_prev.defHp - f.defHp;
        ++m_info.hits;
        m_info.lastDamage = damage;
        m_info.damage += damage;
        m_info.hpAfter = f.defHp;
        if (m_info.damage > m_info.maxDamage) { m_info.maxDamage = m_info.damage; }
        m_sinceHit = 0;
        m_freeRun = 0;
    }
    else if (m_info.live)
    {
        Frame frame;
        frame.defStunned = f.defStunned;
        // 体力が増えた（戻された）とき、または、相手が動けるようになったとき: コンボは終わり。数字は、次のコンボまで残す
        if ((m_havePrev && f.defHp > m_prev.defHp) || ComboEnded(frame, options, &m_sinceHit, &m_freeRun)) { m_info.live = false; }
    }
    // 補正: コンボの間だけ、ゲームの値を写す（IC で、当たりと当たりの間にも変わる）。ゲームが先にコンボを終わらせて、値を戻したあとは、写さない（負の値で来る）
    if (m_info.live && f.correction >= 0.0) { m_info.correction = f.correction; }
    if (m_info.live)
    {
        // ゲージの増減は、コンボの始まり（最初の1発の、直前）から
        m_info.gauges = true;
        for (int k = 0; k < 2; ++k)
        {
            if (m_base.sp[k] < 0 || f.sp[k] < 0 || m_base.rf[k] < 0.0 || f.rf[k] < 0.0) { m_info.gauges = false; continue; }
            m_info.sp[k] = f.sp[k] - m_base.sp[k];
            m_info.rf[k] = f.rf[k] - m_base.rf[k];
        }
    }
    m_prev = f;
    m_havePrev = true;
}

void Recorder::Start(const JudgeOptions& options)
{
    m_options = options;
    m_active = true;
    m_inCombo = false;
    m_prevHp = -1;
    m_prevHitCount = -1;
    m_sinceHit = 0;
    m_freeRun = 0;
    m_hits = 0;
    m_damage = 0;
    m_current = Trial();
    m_result = Trial();
}

void Recorder::Finish()
{
    m_current.minDamage = 0;
    m_result = m_current;
    m_current = Trial();
    m_inCombo = false;
    m_hits = 0;
    m_damage = 0;
}

bool Recorder::Feed(const Frame& f)
{
    if (!m_active) { return false; }
    int damage = 0;
    const int hits = DetectHit(f, &m_prevHp, &m_prevHitCount, &damage);
    if (hits == 0)
    {
        if (!m_inCombo) { return false; }
        m_damage += damage;
        if (!ComboEnded(f, m_options, &m_sinceHit, &m_freeRun)) { return false; }
        const bool keep = m_hits >= 2;   // 1回当てただけのものは、コンボとして残さない
        if (keep) { Finish(); }
        else { m_current = Trial(); m_inCombo = false; m_hits = 0; m_damage = 0; }
        return keep;
    }
    m_inCombo = true;
    m_sinceHit = 0;
    m_freeRun = 0;
    m_hits += hits;
    m_damage += damage;
    if (!m_current.steps.empty() && m_current.steps.back().moves.size() == 1 && m_current.steps.back().moves[0] == f.atkMove)
    {
        m_current.steps.back().hits += hits;
    }
    else
    {
        Step s;
        s.moves.push_back(f.atkMove);
        s.hits = hits;
        char label[32];
        std::snprintf(label, sizeof(label), "move %d", f.atkMove);
        s.label = label;
        m_current.steps.push_back(s);
    }
    return false;
}

namespace
{
std::string LowerAscii(std::string v)
{
    for (char& ch : v) { if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch - 'A' + 'a'); } }
    return v;
}
}

const std::string* TrialPack::Find(const std::string& name) const
{
    const std::string want = LowerAscii(name);
    for (const auto& f : files) { if (f.first == want) { return &f.second; } }
    return nullptr;
}

bool ParseTrialPack(const std::string& text, TrialPack* out)
{
    *out = TrialPack();
    size_t at = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) { at = 3; }
    static const char kHead[] = "efz-trial-pack 1";
    const size_t headLen = sizeof(kHead) - 1;
    if (text.compare(at, headLen, kHead) != 0) { return false; }
    size_t eol = text.find('\n', at);
    if (eol == std::string::npos) { eol = text.size(); }
    long long revision = 0;
    for (size_t i = at + headLen; i < eol; ++i)
    {
        const char ch = text[i];
        if (ch >= '0' && ch <= '9') { if (revision < 100000000000000LL) { revision = revision * 10 + (ch - '0'); } }
        else if (ch != ' ' && ch != '\r' && ch != '\t') { return false; }
    }
    TrialPack pack;
    pack.revision = revision;
    at = eol < text.size() ? eol + 1 : eol;
    std::string* body = nullptr;
    while (at < text.size())
    {
        size_t end = text.find('\n', at);
        const bool last = end == std::string::npos;
        if (last) { end = text.size(); }
        size_t lineEnd = end;
        if (lineEnd > at && text[lineEnd - 1] == '\r') { --lineEnd; }
        if (lineEnd - at >= 3 && text.compare(at, 3, "@@ ") == 0)
        {
            std::string name = text.substr(at + 3, lineEnd - at - 3);
            while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) { name.pop_back(); }
            if (name.empty() || pack.files.size() >= 4000) { return false; }
            pack.files.emplace_back(LowerAscii(name), std::string());
            body = &pack.files.back().second;
        }
        else if (body != nullptr)
        {
            body->append(text, at, lineEnd - at);
            body->push_back('\n');
        }
        at = last ? end : end + 1;
    }
    *out = pack;
    return true;
}

bool FindNewestPackInListing(const std::string& html, long long* revision, std::string* fileId)
{
    // 一覧の1件は、<div class="flip-entry" id="entry-<ID>" ...> ... <div class="flip-entry-title">名前</div> ... の形
    static const char kEntry[] = "id=\"entry-";
    static const char kTitle[] = "flip-entry-title\">";
    long long best = -1;
    std::string bestId;
    size_t at = 0;
    while ((at = html.find(kEntry, at)) != std::string::npos)
    {
        at += sizeof(kEntry) - 1;
        size_t idEnd = at;
        while (idEnd < html.size() && idEnd - at < 100)
        {
            const char ch = html[idEnd];
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) { break; }
            ++idEnd;
        }
        if (idEnd >= html.size() || html[idEnd] != '"' || idEnd - at < 10 || idEnd - at > 80) { continue; }
        const std::string id = html.substr(at, idEnd - at);
        const size_t next = html.find(kEntry, idEnd);
        size_t t = html.find(kTitle, idEnd);
        if (t == std::string::npos || (next != std::string::npos && t > next)) { continue; }
        t += sizeof(kTitle) - 1;
        const size_t tEnd = html.find('<', t);
        if (tEnd == std::string::npos) { continue; }
        const std::string name = html.substr(t, tEnd - t);
        // "trials-<数字>.pack" だけ（数字は 1〜15 桁）
        static const char kHead[] = "trials-";
        static const char kTail[] = ".pack";
        const size_t headLen = sizeof(kHead) - 1, tailLen = sizeof(kTail) - 1;
        if (name.size() <= headLen + tailLen || name.size() > headLen + tailLen + 15) { continue; }
        if (name.compare(0, headLen, kHead) != 0 || name.compare(name.size() - tailLen, tailLen, kTail) != 0) { continue; }
        long long rev = 0;
        bool digits = true;
        for (size_t i = headLen; i < name.size() - tailLen; ++i)
        {
            if (name[i] < '0' || name[i] > '9') { digits = false; break; }
            rev = rev * 10 + (name[i] - '0');
        }
        if (!digits) { continue; }
        if (rev > best) { best = rev; bestId = id; }
    }
    if (best < 0) { return false; }
    *revision = best;
    *fileId = bestId;
    return true;
}

bool ParseTrials(const std::string& jsonText, std::vector<Trial>* out, std::string* error)
{
    auto fail = [&](const char* why) { if (error != nullptr) { *error = why; } return false; };
    if (out == nullptr) { return fail("no output"); }
    ranked::json::Value root;
    if (!ranked::json::Parse(jsonText, &root) || !root.IsObject()) { return fail("not a JSON object"); }
    const ranked::json::Value* list = root.Find("trials");
    if (list == nullptr || !list->IsArray()) { return fail("\"trials\" is missing"); }
    const std::string fileChar = root.StringOr("character");
    const std::string fileOpponent = root.StringOr("opponent");
    std::vector<Trial> result;
    for (const ranked::json::Value& t : list->array)
    {
        if (!t.IsObject()) { return fail("a trial is not an object"); }
        Trial trial;
        trial.id = t.StringOr("id");
        trial.title = t.StringOr("title", trial.id);
        trial.character = t.StringOr("character", fileChar);
        trial.minDamage = static_cast<int>(t.NumberOr("minDamage", 0.0));
        if (trial.minDamage < 0) { trial.minDamage = 0; }
        trial.note = t.StringOr("note");
        trial.start = t.StringOr("start");
        trial.opponent = t.StringOr("opponent", fileOpponent);
        {
            const ranked::json::Value* lv = t.Find("level");
            if (lv != nullptr && lv->type == ranked::json::Value::Type::Number) { trial.level = static_cast<int>(lv->number); }
            else
            {
                const std::string name = t.StringOr("level");
                trial.level = name == "advanced" ? 3 : name == "intermediate" ? 2 : 1;
            }
            if (trial.level < 1) { trial.level = 1; }
            if (trial.level > 3) { trial.level = 3; }
        }
        const ranked::json::Value* steps = t.Find("steps");
        if (steps == nullptr || !steps->IsArray() || steps->array.empty()) { return fail("a trial has no steps"); }
        if (steps->array.size() > 64) { return fail("too many steps"); }
        for (const ranked::json::Value& s : steps->array)
        {
            if (!s.IsObject()) { return fail("a step is not an object"); }
            Step step;
            step.label = s.StringOr("label");
            step.info = s.BoolOr("info", false);
            step.hits = static_cast<int>(s.NumberOr("hits", 1.0));
            if (step.hits < 1) { step.hits = 1; }
            if (step.hits > 99) { step.hits = 99; }
            const ranked::json::Value* one = s.Find("move");
            if (one != nullptr && one->type == ranked::json::Value::Type::Number) { step.moves.push_back(static_cast<int>(one->number)); }
            const ranked::json::Value* many = s.Find("moves");
            if (many != nullptr && many->IsArray())
            {
                for (const ranked::json::Value& m : many->array)
                {
                    if (m.type != ranked::json::Value::Type::Number) { return fail("a move is not a number"); }
                    step.moves.push_back(static_cast<int>(m.number));
                }
            }
            if (step.label.empty())
            {
                char label[32];
                if (step.moves.empty()) { std::snprintf(label, sizeof(label), "any"); }
                else { std::snprintf(label, sizeof(label), "move %d", step.moves[0]); }
                step.label = label;
            }
            trial.steps.push_back(step);
        }
        result.push_back(trial);
    }
    *out = result;
    return true;
}

std::string SerializeTrialFile(const Trial& trial)
{
    std::string s = "{\n";
    s += "  \"character\": \"" + EscapeJson(trial.character) + "\",\n";
    s += "  \"trials\": [\n    {\n";
    s += "      \"id\": \"" + EscapeJson(trial.id) + "\",\n";
    s += "      \"title\": \"" + EscapeJson(trial.title) + "\",\n";
    s += "      \"minDamage\": " + std::to_string(trial.minDamage) + ",\n";
    s += std::string("      \"level\": \"") + (trial.level >= 3 ? "advanced" : trial.level == 2 ? "intermediate" : "beginner") + "\",\n";
    if (!trial.note.empty()) { s += "      \"note\": \"" + EscapeJson(trial.note) + "\",\n"; }
    if (!trial.start.empty()) { s += "      \"start\": \"" + EscapeJson(trial.start) + "\",\n"; }
    s += "      \"steps\": [\n";
    for (size_t i = 0; i < trial.steps.size(); ++i)
    {
        const Step& st = trial.steps[i];
        s += "        { \"label\": \"" + EscapeJson(st.label) + "\", ";
        if (st.info) { s += "\"info\": true }"; s += (i + 1 < trial.steps.size()) ? ",\n" : "\n"; continue; }
        if (st.moves.size() == 1) { s += "\"move\": " + std::to_string(st.moves[0]); }
        else
        {
            s += "\"moves\": [";
            for (size_t k = 0; k < st.moves.size(); ++k) { if (k > 0) { s += ", "; } s += std::to_string(st.moves[k]); }
            s += "]";
        }
        if (st.hits > 1) { s += ", \"hits\": " + std::to_string(st.hits); }
        s += " }";
        s += (i + 1 < trial.steps.size()) ? ",\n" : "\n";
    }
    s += "      ]\n    }\n  ]\n}\n";
    return s;
}

bool ParseCommandSheet(const std::string& jsonText, CommandSheet* out, std::string* error)
{
    auto fail = [&](const char* why) { if (error != nullptr) { *error = why; } return false; };
    if (out == nullptr) { return fail("no output"); }
    ranked::json::Value root;
    if (!ranked::json::Parse(jsonText, &root) || !root.IsObject()) { return fail("not a JSON object"); }
    CommandSheet sheet;
    sheet.character = root.StringOr("character");
    if (sheet.character.empty()) { return fail("\"character\" is missing"); }
    sheet.name = root.StringOr("name_ja", root.StringOr("name"));
    sheet.draft = root.BoolOr("draft", false);
    const ranked::json::Value* sections = root.Find("sections");
    if (sections == nullptr || !sections->IsArray()) { return fail("\"sections\" is missing"); }
    if (sections->array.size() > 16) { return fail("too many sections"); }
    for (const ranked::json::Value& sec : sections->array)
    {
        if (!sec.IsObject()) { return fail("a section is not an object"); }
        CommandSection section;
        section.title = sec.StringOr("title");
        const ranked::json::Value* moves = sec.Find("moves");
        if (moves == nullptr || !moves->IsArray()) { return fail("a section has no moves"); }
        if (moves->array.size() > 80) { return fail("too many moves"); }
        for (const ranked::json::Value& m : moves->array)
        {
            if (!m.IsObject()) { return fail("a move is not an object"); }
            CommandMove move;
            move.name = m.StringOr("name");
            move.input = m.StringOr("input");
            move.note = m.StringOr("note");
            if (move.name.empty() && move.input.empty()) { continue; }
            section.moves.push_back(move);
        }
        if (!section.moves.empty()) { sheet.sections.push_back(section); }
    }
    *out = sheet;
    return true;
}

std::vector<InputToken> TokenizeInput(const std::string& input)
{
    std::vector<InputToken> out;
    auto pushText = [&](const std::string& t)
    {
        if (t.empty()) { return; }
        if (!out.empty() && out.back().kind == InputToken::Kind::Text && t != "+" && t != "/" && out.back().text != "+" && out.back().text != "/") { out.back().text += t; return; }
        InputToken tok;
        tok.kind = InputToken::Kind::Text;
        tok.text = t;
        out.push_back(tok);
    };
    auto isAsciiLetter = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); };
    const size_t n = input.size();
    size_t i = 0;
    bool hold = false;
    if (n >= 2 && input[0] == 'j' && input[1] == '.')
    {
        InputToken tok;
        tok.kind = InputToken::Kind::Air;
        out.push_back(tok);
        i = 2;
    }
    while (i < n)
    {
        const char ch = input[i];
        if (ch == ' ') { ++i; continue; }
        if (ch == '[') { hold = true; ++i; continue; }
        if (ch == ']') { hold = false; ++i; continue; }
        if (ch >= '0' && ch <= '9')
        {
            size_t j = i;
            while (j < n && input[j] >= '0' && input[j] <= '9') { ++j; }
            const std::string run = input.substr(i, j - i);
            if (run.find('0') != std::string::npos)
            {
                // 360 / 720: 回転。数字のまま並べると読めないので、言葉にする
                pushText(run == "360" ? "1回転" : run == "720" ? "2回転" : run);
            }
            else
            {
                for (char d : run)
                {
                    InputToken tok;
                    tok.kind = hold ? InputToken::Kind::HoldDir : InputToken::Kind::Dir;
                    tok.dir = d - '0';
                    out.push_back(tok);
                }
            }
            i = j;
            continue;
        }
        if ((ch == 'A' || ch == 'B' || ch == 'C' || ch == 'S') && !(i > 0 && isAsciiLetter(input[i - 1])) && !(i + 1 < n && isAsciiLetter(input[i + 1])))
        {
            InputToken tok;
            tok.kind = InputToken::Kind::Button;
            tok.button = ch;
            out.push_back(tok);
            ++i;
            continue;
        }
        if (ch == '+' || ch == '/') { pushText(std::string(1, ch)); ++i; continue; }
        // そのほか（日本語など）: UTF-8 の1文字ぶんを、まとめて文字として足す
        size_t len = 1;
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 0xF0) { len = 4; } else if (u >= 0xE0) { len = 3; } else if (u >= 0xC0) { len = 2; }
        if (i + len > n) { len = n - i; }
        pushText(input.substr(i, len));
        i += len;
    }
    return out;
}

const PadKey* FindPadKey(const std::string& name)
{
    static const PadKey kKeys[] = {
        {"LB", 0x0100, 5, "L"}, {"RB", 0x0200, 6, "R"}, {"BACK", 0x0020, 7, "BACK"}, {"X", 0x4000, 3, "X"}, {"Y", 0x8000, 4, "Y"},
        {"L3", 0x0040, 9, "L3"}, {"R3", 0x0080, 10, "R3"}, {"LT", 0x10000, 11, "LT"}, {"RT", 0x20000, 12, "RT"}, {"None", 0, 0, ""},
    };
    std::string up;
    for (char ch : name) { up.push_back(ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch); }
    if (up == "L" || up == "L1") { up = "LB"; }
    if (up == "R" || up == "R1") { up = "RB"; }
    if (up == "L2") { up = "LT"; }
    if (up == "R2") { up = "RT"; }
    if (up == "SELECT") { up = "BACK"; }
    if (up == "NONE") { up = "None"; }
    for (const PadKey& k : kKeys) { if (up == k.name) { return &k; } }
    return nullptr;
}

TrialKeyPlan PlanTrialKeys(const TrialKeyWish& wish, const std::function<int(const std::string&)>& dikOf, const uint8_t* boundDik, int boundCount, uint32_t boundPadMask)
{
    TrialKeyPlan plan;
    plan.keyPrev = wish.keyPrev; plan.keyNext = wish.keyNext; plan.keyReset = wish.keyReset; plan.keyDemo = wish.keyDemo;
    const std::string none = "None";
    // --- キーボード ---
    auto keyBound = [&](const std::string& name)
    {
        if (name == none || name.empty()) { return false; }
        const int dik = dikOf ? dikOf(name) : 0;
        if (dik <= 0 || dik > 255 || boundDik == nullptr) { return false; }
        for (int i = 0; i < boundCount; ++i) { if (boundDik[i] != 0 && boundDik[i] == dik) { return true; } }
        return false;
    };
    std::vector<std::string> usedKeys;   // ほかの操作が使うキー（そのまま残すもの・移した先）
    auto keyFree = [&](const std::string& name)
    {
        if (keyBound(name)) { return false; }
        for (const std::string& u : usedKeys) { if (u == name) { return false; } }
        return true;
    };
    const bool keyPair = wish.keyPrev != none && wish.keyNext != none;
    const bool movePair = keyPair && (keyBound(wish.keyPrev) || keyBound(wish.keyNext));
    const bool movePrev = !keyPair && keyBound(wish.keyPrev), moveNext = !keyPair && keyBound(wish.keyNext);
    const bool moveReset = keyBound(wish.keyReset), moveDemo = keyBound(wish.keyDemo);
    if (!movePair && !movePrev && wish.keyPrev != none) { usedKeys.push_back(wish.keyPrev); }
    if (!movePair && !moveNext && wish.keyNext != none) { usedKeys.push_back(wish.keyNext); }
    if (!moveReset && wish.keyReset != none) { usedKeys.push_back(wish.keyReset); }
    if (!moveDemo && wish.keyDemo != none) { usedKeys.push_back(wish.keyDemo); }
    static const char* const kKeyPairs[][2] = {{"DIK_7", "DIK_8"}, {"DIK_COMMA", "DIK_PERIOD"}, {"DIK_N", "DIK_M"}};
    static const char* const kKeySingles[] = {"DIK_9", "DIK_6", "DIK_U", "DIK_V", "DIK_C", "DIK_MINUS"};   // 記号（/ など）は、案内の区切りと紛らわしいので、文字を先に
    if (movePair)
    {
        plan.keyPrev = none; plan.keyNext = none; plan.moved |= 3u;
        for (const auto& pr : kKeyPairs)
        {
            if (keyFree(pr[0]) && keyFree(pr[1])) { plan.keyPrev = pr[0]; plan.keyNext = pr[1]; usedKeys.push_back(pr[0]); usedKeys.push_back(pr[1]); break; }
        }
    }
    auto moveKey = [&](std::string* slot, unsigned bit)
    {
        *slot = none; plan.moved |= bit;
        for (const char* k : kKeySingles) { if (keyFree(k)) { *slot = k; usedKeys.push_back(k); break; } }
    };
    if (movePrev) { moveKey(&plan.keyPrev, 1u); }
    if (moveNext) { moveKey(&plan.keyNext, 2u); }
    if (moveReset) { moveKey(&plan.keyReset, 4u); }
    if (moveDemo) { moveKey(&plan.keyDemo, 8u); }
    // --- パッド ---
    const PadKey padNone = *FindPadKey(none);
    auto padOf = [&](const std::string& name) { const PadKey* k = FindPadKey(name); return k != nullptr ? *k : padNone; };
    auto padBound = [&](const PadKey& k) { return k.xinput != 0 && k.code >= 1 && k.code <= 16 && (boundPadMask & (1u << (k.code - 1))) != 0; };
    unsigned usedPad = 0;
    auto padFree = [&](const PadKey& k) { return k.xinput != 0 && !padBound(k) && (usedPad & k.xinput) == 0; };
    plan.padPrev = padOf(wish.padPrev); plan.padNext = padOf(wish.padNext); plan.padReset = padOf(wish.padReset);
    const bool padPair = plan.padPrev.xinput != 0 && plan.padNext.xinput != 0;
    const bool movePadPair = padPair && (padBound(plan.padPrev) || padBound(plan.padNext));
    const bool movePadPrev = !padPair && padBound(plan.padPrev), movePadNext = !padPair && padBound(plan.padNext);
    const bool movePadReset = padBound(plan.padReset);
    if (!movePadPair && !movePadPrev) { usedPad |= plan.padPrev.xinput; }
    if (!movePadPair && !movePadNext) { usedPad |= plan.padNext.xinput; }
    if (!movePadReset) { usedPad |= plan.padReset.xinput; }
    static const char* const kPadPairs[][2] = {{"LB", "RB"}, {"LT", "RT"}, {"L3", "R3"}};
    static const char* const kPadSingles[] = {"BACK", "L3", "R3", "LT", "RT"};
    if (movePadPair)
    {
        plan.padPrev = padNone; plan.padNext = padNone; plan.moved |= 0x30u;
        for (const auto& pr : kPadPairs)
        {
            const PadKey a = padOf(pr[0]), b = padOf(pr[1]);
            if (padFree(a) && padFree(b)) { plan.padPrev = a; plan.padNext = b; usedPad |= a.xinput | b.xinput; break; }
        }
    }
    auto movePad = [&](PadKey* slot, unsigned bit)
    {
        *slot = padNone; plan.moved |= bit;
        for (const char* n : kPadSingles) { const PadKey k = padOf(n); if (padFree(k)) { *slot = k; usedPad |= k.xinput; break; } }
    };
    if (movePadPrev) { movePad(&plan.padPrev, 0x10u); }
    if (movePadNext) { movePad(&plan.padNext, 0x20u); }
    if (movePadReset) { movePad(&plan.padReset, 0x40u); }
    return plan;
}

namespace
{
// マスの並びと、キャラ番号は、実機のキャラクター選択で読んだもの（2026-12-24）
const SelectCell kSelectCells[] = {
    {"nagamori", 6, 0, 0}, {"nanase", 0, 1, 0},    {"akane", 4, 2, 0},
    {"misaki", 7, 0, 1},   {"mayu", 5, 1, 1},      {"mio", 11, 2, 1},
    {"ayu", 1, 0, 2},      {"nayuki", 10, 1, 2},   {"makoto", 3, 2, 2},
    {"shiori", 8, 0, 3},   {"mai", 2, 1, 3},       {"sayuri", 9, 2, 3},
    {"misuzu", 23, 0, 4},  {"kano", 20, 1, 4},     {"minagi", 21, 2, 4},
    {"ikumi", 14, 0, 5},   {"exnanase", 12, 1, 5}, {"mizukab", 18, 2, 5},
    {"nayukib", 17, 0, 6}, {"mishio", 15, 1, 6},   {"kaori", 13, 2, 6},
    {"akiko", 16, 0, 7},                           {"kanna", 19, 2, 7},
};
}

const SelectCell* FindSelectCellByName(const std::string& name)
{
    std::string low;
    for (char ch : name) { low.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch); }
    for (const SelectCell& c : kSelectCells) { if (low == c.name) { return &c; } }
    return nullptr;
}

const SelectCell* FindSelectCellByNumber(int number)
{
    for (const SelectCell& c : kSelectCells) { if (number == c.number) { return &c; } }
    return nullptr;
}

const SelectCell* FindSelectCellAt(int col, int row)
{
    for (const SelectCell& c : kSelectCells) { if (col == c.col && row == c.row) { return &c; } }
    return nullptr;
}

const SelectCell* OpponentOf(const Trial& trial)
{
    const SelectCell* const named = trial.opponent.empty() ? nullptr : FindSelectCellByName(trial.opponent);
    return named != nullptr ? named : FindSelectCellByName("nagamori");
}
}
