#pragma once
// 対戦の開始直後の突き合わせ（同期ズレの検知）。両側が、対戦画面で、「何本目か・自分の役割・P1/P2 のキャラ」を伝え合い、
// 同じ本について、値が食い違ったまま続くときだけ、「ずれた」と判定する。
// 誤検知を避けるため、(1) 値が読めない・相手から届かない・古いときは、判定しない（ログだけ）、(2) 食い違いが、
// 3 回の評価（1 秒以上あけて）かつ 5 秒以上、同じ値のまま続いたときだけ「ずれた」とする、(3) 値が変われば、数え直す。
// 相手が応答しない版（ランチャー・古い MOD）のときは、何も届かないので、永久に「待ち」のまま（今までどおり続ける）。
#include <cstdint>
#include <string>

namespace ranked
{
class SyncCheck
{
public:
    enum class Verdict { Waiting, Match, Mismatch };

    static constexpr uint32_t kFreshMs = 4000;      // 相手の値は、この時間より古ければ使わない
    static constexpr uint32_t kEvalGapMs = 1000;    // 食い違いの評価の間隔
    static constexpr int kNeedEvals = 3;            // 食い違いを、続けて確かめる回数
    static constexpr uint32_t kPersistMs = 5000;    // 食い違いが続いた、最短の時間

    void Reset()
    {
        for (Slot& s : m_slots) { s = Slot(); }
        m_badSince = 0; m_badEvals = 0; m_lastEval = 0; m_badKey = 0; m_game = 0; m_mismatch = false; m_heard = false;
        m_confirmedGame = 0;
    }

    // 相手の報告（Y 制御パケット）。gameNo ごとに、新しいほうを残す。role は 'h'（ホスト = P1）か 'g'（ゲスト = P2）
    void OnPeer(int gameNo, char role, int p1, int p2, uint32_t now)
    {
        if (gameNo < 1) { return; }
        m_heard = true;
        Slot* s = Find(gameNo);
        if (s == nullptr) { s = Oldest(); *s = Slot(); s->gameNo = gameNo; }
        s->role = role; s->p1 = p1; s->p2 = p2; s->seen = now == 0 ? 1 : now;
    }

    // 自分の値で、判定する。localReady = 自分が対戦画面にいて、値を送れる状態か（そうでなければ判定しない）。
    Verdict Step(uint32_t now, int gameNo, char role, int p1, int p2, bool localReady)
    {
        if (m_mismatch) { return Verdict::Mismatch; }
        if (gameNo != m_game) { m_game = gameNo; m_badSince = 0; m_badEvals = 0; m_lastEval = 0; m_badKey = 0; }
        if (!localReady || !Known(p1) || !Known(p2)) { ResetBad(); return Verdict::Waiting; }
        const Slot* s = Find(gameNo);
        if (s == nullptr || now - s->seen > kFreshMs || !Known(s->p1) || !Known(s->p2)) { ResetBad(); return Verdict::Waiting; }
        const bool same = s->p1 == p1 && s->p2 == p2 && s->role != role && (s->role == 'h' || s->role == 'g');
        if (same)
        {
            ResetBad();
            m_confirmedGame = gameNo;
            return Verdict::Match;
        }
        const uint32_t key = (static_cast<uint32_t>(p1 & 0xFF) << 24) | (static_cast<uint32_t>(p2 & 0xFF) << 16)
            | (static_cast<uint32_t>(s->p1 & 0xFF) << 8) | static_cast<uint32_t>(s->p2 & 0xFF);
        const uint32_t k2 = key ^ (static_cast<uint32_t>(s->role == role ? 1 : 0) << 31) ^ 0x5A5A0000u;
        if (m_badEvals == 0 || k2 != m_badKey)
        {
            m_badKey = k2; m_badEvals = 1; m_badSince = now == 0 ? 1 : now; m_lastEval = now;   // 値が変わった: 数え直す
            return Verdict::Waiting;
        }
        if (now - m_lastEval >= kEvalGapMs) { ++m_badEvals; m_lastEval = now; }
        if (m_badEvals >= kNeedEvals && now - m_badSince >= kPersistMs) { m_mismatch = true; return Verdict::Mismatch; }
        return Verdict::Waiting;
    }

    bool Heard() const { return m_heard; }                   // 相手から、1 度でも報告が届いたか（届かなければ、古い版・ランチャー）
    int ConfirmedGame() const { return m_confirmedGame; }    // 直近に、両側が一致した本
    bool Mismatched() const { return m_mismatch; }

private:
    struct Slot { int gameNo = 0; char role = 0; int p1 = 255, p2 = 255; uint32_t seen = 0; };
    static bool Known(int v) { return v >= 0 && v < 255; }
    Slot* Find(int gameNo) { for (Slot& s : m_slots) { if (s.gameNo == gameNo) { return &s; } } return nullptr; }
    const Slot* Find(int gameNo) const { for (const Slot& s : m_slots) { if (s.gameNo == gameNo) { return &s; } } return nullptr; }
    Slot* Oldest() { Slot* o = &m_slots[0]; for (Slot& s : m_slots) { if (s.gameNo < o->gameNo) { o = &s; } } return o; }
    void ResetBad() { m_badSince = 0; m_badEvals = 0; m_badKey = 0; }

    Slot m_slots[4];
    uint32_t m_badSince = 0, m_lastEval = 0, m_badKey = 0;
    int m_badEvals = 0, m_game = 0, m_confirmedGame = 0;
    bool m_mismatch = false, m_heard = false;
};
inline const char* AbortNotice(const std::string& reason, const std::string& detail)   // 中断のあと、画面に出す文。理由の後ろに値が付いていても、同じ文にする
{
    if (reason == "quit") { return "MATCH ENDED"; }
    return detail.compare(0, 13, "sync_mismatch") == 0 ? "MATCH VOID - THE SCREENS DIFFERED" : "MATCH ABORTED";
}

// 食い違いで対戦を無効にしたとき、サーバーへ送る理由。両側の値を入れて、前の対戦の値が残っていたのか、本当にずれたのかを見分ける。
//   sync_mismatch_<自分: 何本目_P1_P2>_<相手: 何本目_P1_P2>[r]   （40字以内。キャラは番号で、255 = 不明。r = 両側が同じ役割を名乗った）
inline std::string SyncMismatchDetail(int game, char role, int p1, int p2, int peerGame, char peerRole, int peerP1, int peerP2)
{
    const auto num = [](int v) { return "_" + std::to_string(v < 0 ? 0 : (v > 99 ? 99 : v)); };
    const auto chr = [](int v) { return "_" + std::to_string(v < 0 || v > 255 ? 255 : v); };
    return "sync_mismatch" + num(game) + chr(p1) + chr(p2) + num(peerGame) + chr(peerP1) + chr(peerP2) + (role == peerRole ? "r" : "");
}
}
