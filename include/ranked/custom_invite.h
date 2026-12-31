#pragma once
// カスタムマッチ（プロフィールから申し込む対戦）の決まり。画面・通信に触れない（単体テストあり）
#include "ranked/friends.h"
#include "ranked/ranked_session.h"
#include <string>

namespace ranked
{
// 1 試合の決まり。ランク・フリーは先取。カスタムは、本数制限なし（どちらかがやめるまで）
struct MatchRules
{
    int winsNeeded = 2;   // 0 = 決着がない
    int maxGames = 3;     // サーバーが受け付ける本数の上限
    static MatchRules For(bool custom, int winsNeeded)
    {
        MatchRules r;
        r.winsNeeded = custom ? 0 : winsNeeded;
        r.maxGames = custom ? 999 : 3;
        return r;
    }
    bool CanReport(int gamesSoFar) const { return gamesSoFar < maxGames; }
    bool Decided(int hostWins, int guestWins) const { return winsNeeded > 0 && (hostWins >= winsNeeded || guestWins >= winsNeeded); }
};

// 「カスタムマッチを申し込む」を押せない理由。None = 押せる
enum class InviteRefusal { None, Hidden, NotFriend, Blocking, SelfBusy, Offline, OpponentBusy };

// presence: サーバーの値（offline / online / searching / in_match）。空 = まだ分からない・古いサーバー → 押せるままにして、サーバーに任せる
// netplay: NETPLAY 側で対戦・HOST・観戦をしている
// 相手にブロックされていることは、ここにも、サーバーの返事にも出ない（返事がないように見える）
inline InviteRefusal RefuseInvite(bool isMe, Relation relation, const std::string& presence, SessionPhase phase, bool netplay)
{
    if (isMe) { return InviteRefusal::Hidden; }
    if (relation == Relation::Blocked) { return InviteRefusal::Blocking; }
    if (relation != Relation::Friend) { return InviteRefusal::NotFriend; }
    if (netplay || phase == SessionPhase::Found || phase == SessionPhase::Accepted || phase == SessionPhase::Starting || phase == SessionPhase::Playing) { return InviteRefusal::SelfBusy; }
    if (presence == "offline") { return InviteRefusal::Offline; }
    if (presence == "in_match") { return InviteRefusal::OpponentBusy; }
    return InviteRefusal::None;
}

// 届いた申し込みを、画面に出す前にふるいにかける: フレンドでない人からのものは、何も出さずに断る。
// 一覧は、相手が解除しても知らせが来ないので、届いてから読み始めた一覧だけで決める（フレンドになった直後の申し込みを、間違って断らないためにも）。
// 読めなかった・時間がかかる・古いサーバー（フレンド機能がない）なら、これまでどおり画面に出して、本人に決めてもらう
class InviteScreening
{
public:
    enum class Verdict { Check, Ask, Refuse };   // Check = まだ決まらない（一覧を読む）
    static constexpr uint64_t kPatienceMs = 3000;
    struct Lists   // いま手元にある、フレンドの一覧
    {
        FriendSupport support = FriendSupport::Unknown;
        bool loading = false;
        uint64_t startedMs = 0;   // 最後に読み始めた時刻
        bool ok = false;          // 最後の読み込みに成功した
        Relation relation = Relation::None;   // 申し込んだ人との関係
    };
    void Arrive(uint64_t nowMs) { m_sinceMs = nowMs; m_verdict = Verdict::Check; m_on = true; }
    void End() { m_on = false; }
    bool Checking() const { return m_on && m_verdict == Verdict::Check; }
    // 一度決めたら変えない（窓が出たあとで、一覧が届いても、消さない）
    Verdict Update(const Lists& l, uint64_t nowMs)
    {
        if (m_verdict != Verdict::Check) { return m_verdict; }
        const bool fresh = !l.loading && l.startedMs != 0 && l.startedMs >= m_sinceMs;
        if (l.support == FriendSupport::No) { m_verdict = Verdict::Ask; }
        else if (fresh) { m_verdict = l.ok && l.relation != Relation::Friend ? Verdict::Refuse : Verdict::Ask; }
        else if (nowMs - m_sinceMs >= kPatienceMs) { m_verdict = Verdict::Ask; }
        return m_verdict;
    }

private:
    bool m_on = false;
    uint64_t m_sinceMs = 0;
    Verdict m_verdict = Verdict::Check;
};

// 画面に出す文（英語の鍵。%s = 相手の名前）
inline const char* OutcomeText(InviteOutcome o)
{
    switch (o)
    {
    case InviteOutcome::None:        return "";
    case InviteOutcome::Declined:    return "%s declined the invitation";
    case InviteOutcome::TimedOut:    return "No answer from %s";
    case InviteOutcome::Busy:        return "%s cannot play right now";
    case InviteOutcome::Offline:     return "%s is not online";
    case InviteOutcome::Maintenance: return "The server is under maintenance";
    case InviteOutcome::Blocked:     return "Unblock %s first";
    case InviteOutcome::InMatch:     return "You cannot invite during a match";
    case InviteOutcome::Cancelled:   return "%s cancelled the invitation";
    default:                         return "The custom match could not be started";
    }
}
inline const char* RefusalText(InviteRefusal r)
{
    switch (r)
    {
    case InviteRefusal::NotFriend:    return "Friends only";
    case InviteRefusal::Blocking:     return "You are blocking them";
    case InviteRefusal::SelfBusy:     return "Not possible during a match";
    case InviteRefusal::Offline:      return "They are offline";
    case InviteRefusal::OpponentBusy: return "They are in a match";
    default:                          return "";
    }
}
}
