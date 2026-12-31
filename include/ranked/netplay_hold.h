#pragma once
// NETPLAY 側の対戦（ロビー・PLAYER ROOMS・HOST / JOIN・観戦）の間は、ランク／フリーの探索を休む（純粋な判定。ゲームに依存しない。試験: ranked_tests）。
//  - 探索のスイッチは変えない。対戦が終わって落ち着いたら、同じモードで探し直す
//  - ロビーの一覧を見ているだけ・HOST で相手を待っているだけの間は、休まない（成立したら、待ち受けを取り消してランクマへ進む、これまでの動きのまま）
//  - ロビーで申し込んで返事を待っている間は、休む。相手は、こちらの待ち受けの宛先を受け取っていて、いつでも応じてくる。
//    待ち受けを黙って取り消すと、応じた相手が、つながらないまま待たされる
#include "ranked/ranked_session.h"

#include <cstdint>

namespace ranked
{
struct NetplaySession
{
    int phase = 0;               // NetbridgePhase（0 = 無し、1 = 接続中、2 = 遅延の設定、3 = 対戦中、4 = 失敗、5 = 終わった）
    bool hostRole = false;
    bool hostWaiting = false;    // HOST の待ち受け中で、まだ相手が来ていない
    bool lobbyChallenge = false; // その待ち受けが、ロビーの申し込みのもの
    bool ranked = false;         // ランクマの対戦が始めたセッション（NETPLAY 側のものではない）
};

// NETPLAY 側の対戦が、いま進んでいるか（＝探索を休むか）
inline bool HoldsSearch(const NetplaySession& s)
{
    if (s.ranked || s.phase < 1 || s.phase > 3) { return false; }
    if (s.phase == 1 && s.hostRole && s.hostWaiting && !s.lobbyChallenge) { return false; }
    return true;
}

class NetplayHold
{
public:
    enum class Act
    {
        None,
        LeaveQueue,   // 列から抜ける（終わったら探し直す）
        Decline,      // 休み始めと行き違いに届いた成立を、辞退する
        Abort,        // 同じく、開始まで進んでしまったものを、やめる
        Resume,       // 休みが終わった（探し直してよい）
    };
    static constexpr uint64_t kSettleMs = 3000;         // つながらなかった・取り消したとき
    static constexpr uint64_t kAfterMatchMs = 10000;    // 対戦のあと（ランクマのあとの待ちと同じ。スイッチを切る間を残す）

    bool Holding() const { return m_on; }

    // rankedRunning: ランクマの対戦が動いている（始めるために画面を戻している間も含む）。returning: 対戦の画面から、メニューへ戻している途中
    Act Update(uint64_t nowMs, const NetplaySession& s, SessionPhase phase, bool rankedRunning, bool returning)
    {
        const bool offered = phase == SessionPhase::Found || phase == SessionPhase::Accepted || phase == SessionPhase::Starting;
        const bool busy = offered || phase == SessionPhase::Playing;
        const bool wasBusy = m_wasBusy;
        m_wasBusy = busy;
        if (rankedRunning) { m_on = false; m_played = false; m_wasBusy = true; return Act::None; }
        const bool live = HoldsSearch(s);
        bool began = false;
        if (live)
        {
            // 成立が先に届いていて、そのあとで HOST に相手が来た: これまでどおり、ランクマを優先する
            if (!m_on && busy && wasBusy) { return Act::None; }
            began = !m_on;
            m_on = true;
            m_played = m_played || s.phase == 3;
            m_lastMs = nowMs;
        }
        if (!m_on) { return Act::None; }
        if (phase == SessionPhase::Starting) { m_wasBusy = false; return Act::Abort; }
        if (offered) { m_wasBusy = false; return Act::Decline; }
        if (live)
        {
            // Connected でも、休み始めには一度知らせる: 相手の辞退などのあとは、サーバーが、こちらを列へ戻していることがある
            return phase == SessionPhase::Queued || (began && phase == SessionPhase::Connected) ? Act::LeaveQueue : Act::None;
        }
        if (returning) { m_lastMs = nowMs; return Act::None; }
        if (nowMs - m_lastMs < (m_played ? kAfterMatchMs : kSettleMs)) { return Act::None; }
        m_on = false;
        m_played = false;
        return Act::Resume;
    }

private:
    bool m_on = false;
    bool m_played = false;
    bool m_wasBusy = false;
    uint64_t m_lastMs = 0;
};
}
