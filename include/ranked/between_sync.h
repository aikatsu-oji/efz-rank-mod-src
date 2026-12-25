#pragma once
// Continue / quit between two games: keeps both sides waiting until the two answers are known. Pure logic (unit-tested); the times are GetTickCount-like milliseconds.
//   Both sides repeat their state (choosing / continue / quit) over the UDP bridge while the prompt is open, and for a few seconds after it closes
//   (UDP can drop, and the opponent may still be waiting for our answer).
//   An opponent on an older version never sends a state: then we do not wait for it.
#include <cstdint>

namespace ranked
{
enum BetweenChoice : int { kBetweenUnknown = -1, kBetweenChoosing = 0, kBetweenContinue = 1, kBetweenQuit = 2 };

class BetweenSync
{
public:
    static constexpr uint32_t kLimitMs = 20000;        // time to answer (time up = quit)
    static constexpr uint32_t kOldPeerWaitMs = 3000;   // nothing heard for this long after our answer: the opponent does not support this
    static constexpr uint32_t kMaxWaitMs = 35000;      // never hold the game longer than this
    static constexpr uint32_t kLingerMs = 5000;
    static constexpr uint32_t kSendEveryMs = 150;

    void Reset() { *this = BetweenSync(); }
    void Open(int round, uint32_t now) { *this = BetweenSync(); m_open = true; m_used = true; m_round = round; m_openedAt = now; m_lastSend = now - kSendEveryMs; }
    void Choose(BetweenChoice c, uint32_t now)
    {
        if (!m_open || m_mine != kBetweenChoosing) { return; }
        m_mine = c;
        m_mineAt = now;
        m_lastSend = now - kSendEveryMs;   // tell the opponent right away
    }
    void Close(uint32_t now) { if (m_open) { m_open = false; m_closedAt = now; } }

    // peerRound / peerChoice: the newest state received from the opponent (peerRound 0 = none)
    void Step(uint32_t now, int peerRound, int peerChoice)
    {
        if (!m_open) { return; }
        if (peerRound == m_round) { m_peer = static_cast<BetweenChoice>(peerChoice); }
        else if (peerRound > m_round) { m_peer = kBetweenContinue; }   // already past this prompt
        if (m_mine != kBetweenContinue) { return; }
        const bool oldPeer = m_peer == kBetweenUnknown && now - m_mineAt >= kOldPeerWaitMs;
        if (m_peer == kBetweenContinue || oldPeer || now - m_openedAt >= kMaxWaitMs) { Close(now); }
    }
    bool TakeSend(uint32_t now)
    {
        const bool active = m_open || (m_used && now - m_closedAt < kLingerMs);
        if (!active || now - m_lastSend < kSendEveryMs) { return false; }
        m_lastSend = now;
        return true;
    }

    bool IsOpen() const { return m_open; }
    int Round() const { return m_round; }
    BetweenChoice Mine() const { return m_mine; }
    BetweenChoice Peer() const { return m_peer; }
    uint32_t SinceMineMs(uint32_t now) const { return m_mine == kBetweenChoosing ? 0 : now - m_mineAt; }
    int MsLeft(uint32_t now) const { const uint32_t used = now - m_openedAt; return used >= kLimitMs ? 0 : static_cast<int>(kLimitMs - used); }
    int SecondsLeft(uint32_t now) const
    {
        const uint32_t used = now - m_openedAt;
        return used >= kLimitMs ? 0 : static_cast<int>((kLimitMs - used + 999) / 1000);
    }

private:
    bool m_open = false, m_used = false;
    int m_round = 0;
    uint32_t m_openedAt = 0, m_mineAt = 0, m_closedAt = 0, m_lastSend = 0;
    BetweenChoice m_mine = kBetweenChoosing, m_peer = kBetweenUnknown;
};
}
