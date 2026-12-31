#pragma once
// Friends and blocks: what a screen needs to decide (pure logic, no I/O).
#include "ranked/rank_api.h"

namespace ranked
{
enum class Relation { None, Friend, Incoming, Outgoing, Blocked };
enum class FriendAction { Request, Cancel, Accept, Reject, Remove, Block, Unblock };
enum class FriendSupport { Unknown, Yes, No };   // does the server have the API? The entries are shown only when Yes

inline bool HasPerson(const std::vector<Person>& v, const std::string& id)
{
    for (const Person& p : v) { if (p.id == id) { return true; } }
    return false;
}

// What this player is to me. A block wins over everything else (the server drops the rest when blocking).
inline Relation RelationOf(const FriendList& f, const std::vector<Person>& blocks, const std::string& id)
{
    if (id.empty()) { return Relation::None; }
    if (HasPerson(blocks, id)) { return Relation::Blocked; }
    if (HasPerson(f.friends, id)) { return Relation::Friend; }
    if (HasPerson(f.incoming, id)) { return Relation::Incoming; }
    if (HasPerson(f.outgoing, id)) { return Relation::Outgoing; }
    return Relation::None;
}

// The buttons on that player's profile, in the order they are shown.
inline std::vector<FriendAction> ActionsFor(Relation r)
{
    using A = FriendAction;
    switch (r)
    {
    case Relation::Friend:   return {A::Remove, A::Block};
    case Relation::Incoming: return {A::Accept, A::Reject, A::Block};
    case Relation::Outgoing: return {A::Cancel, A::Block};
    case Relation::Blocked:  return {A::Unblock};
    default:                 return {A::Request, A::Block};
    }
}

// The line shown when the server refused (translated by the screen). Nothing here may hint that the other side blocked us.
inline const char* FriendErrorText(const std::string& code)
{
    if (code == "request_limit") { return "Too many requests are waiting for an answer"; }
    if (code == "friend_limit") { return "The friend list is full"; }
    if (code == "blocked") { return "Unblock this player first"; }
    if (code == "not_found") { return "Player not found"; }
    return "Could not update. Try again later";
}

// the line under the lists. A failed reload keeps the old lists on screen, so it has to be said
inline std::string FriendNoteKey(bool acting, const std::string& note, bool failed, bool loaded)
{
    if (acting) { return "..."; }
    if (!note.empty()) { return note; }
    return failed && loaded ? "Could not load the list" : "";
}

// status of GET /me/friends: an older server answers 404. Anything else that is not 200 keeps what was known.
inline FriendSupport NextSupport(FriendSupport known, int status)
{
    if (status == 200) { return FriendSupport::Yes; }
    if (status == 404) { return FriendSupport::No; }
    return known;
}

// ---- the Friends screen and the buttons on a profile: what each key does ----
enum class FriendSection { Friends, Incoming, Outgoing, Blocked };
enum class FriendKey { Up, Down, Left, Right, Ok };
struct FriendCommand { enum Kind { None, OpenProfile, Act, ToBack, Invite }; Kind kind = None; FriendAction action = FriendAction::Request; std::string id; };
struct FriendCursor { int section = 0; bool onHeads = false; int row = 0; int col = 0; };   // col 0 = the name (opens the profile), 1.. = buttons
struct ProfileBar { bool focused = false; int sel = 0; bool confirm = false; bool confirmYes = false; FriendAction asking = FriendAction::Block;
    bool onInvite = false;    // the cursor is on the upper row ("invite to a custom match")
    bool askInvite = false;   // the question is about the invite
};

inline std::vector<FriendAction> RowActions(FriendSection s)
{
    using A = FriendAction;
    switch (s)
    {
    case FriendSection::Incoming: return {A::Accept, A::Reject};
    case FriendSection::Outgoing: return {A::Cancel};
    case FriendSection::Blocked:  return {A::Unblock};
    default:                      return {A::Remove};
    }
}

inline const std::vector<Person>& SectionList(const FriendList& f, const std::vector<Person>& blocks, int section)
{
    return section == 1 ? f.incoming : section == 2 ? f.outgoing : section == 3 ? blocks : f.friends;
}

// Keeps the cursor on something that exists (the lists change under it after an action or a refresh).
inline void ClampCursor(FriendCursor& c, const FriendList& f, const std::vector<Person>& blocks)
{
    const int n = static_cast<int>(SectionList(f, blocks, c.section).size());
    if (n == 0) { c.onHeads = true; c.row = 0; c.col = 0; return; }
    if (c.row >= n) { c.row = n - 1; }
    if (c.row < 0) { c.row = 0; }
    const int buttons = static_cast<int>(RowActions(static_cast<FriendSection>(c.section)).size());
    if (c.col > buttons) { c.col = buttons; }
}

inline FriendCommand FriendScreenKey(FriendCursor& c, FriendKey k, const FriendList& f, const std::vector<Person>& blocks)
{
    FriendCommand cmd;
    ClampCursor(c, f, blocks);
    const std::vector<Person>& list = SectionList(f, blocks, c.section);
    const int n = static_cast<int>(list.size());
    if (c.onHeads)
    {
        if (k == FriendKey::Left || k == FriendKey::Right) { c.section = (c.section + (k == FriendKey::Left ? 3 : 1)) % 4; c.row = 0; c.col = 0; }
        else if ((k == FriendKey::Down || k == FriendKey::Ok) && n > 0) { c.onHeads = false; c.row = 0; c.col = 0; }
        else if (k == FriendKey::Down) { cmd.kind = FriendCommand::ToBack; }
        return cmd;
    }
    const std::vector<FriendAction> buttons = RowActions(static_cast<FriendSection>(c.section));
    switch (k)
    {
    case FriendKey::Up:    if (c.row > 0) { --c.row; c.col = 0; } else { c.onHeads = true; c.col = 0; } break;
    case FriendKey::Down:  if (c.row + 1 < n) { ++c.row; c.col = 0; } else { cmd.kind = FriendCommand::ToBack; } break;
    case FriendKey::Left:  if (c.col > 0) { --c.col; } break;
    case FriendKey::Right: if (c.col < static_cast<int>(buttons.size())) { ++c.col; } break;
    case FriendKey::Ok:
        cmd.id = list[static_cast<size_t>(c.row)].id;
        if (c.col == 0) { cmd.kind = FriendCommand::OpenProfile; }
        else { cmd.kind = FriendCommand::Act; cmd.action = buttons[static_cast<size_t>(c.col - 1)]; }
        break;
    }
    return cmd;
}

// The buttons under a profile. A friend request and Block ask first, with the cursor on "cancel".
// If the relation changed while the question was open, the answer does nothing (that button is gone).
inline FriendCommand ProfileBarKey(ProfileBar& b, FriendKey k, Relation relation, bool inviteRow = false, bool canInvite = false)
{
    FriendCommand cmd;
    if (!inviteRow) { b.onInvite = false; }
    if (!b.confirm) { b.askInvite = false; }   // 確認が、取り消しのキーで閉じられた
    if (b.confirm && b.askInvite)
    {
        if (k == FriendKey::Left || k == FriendKey::Right) { b.confirmYes = !b.confirmYes; }
        else if (k == FriendKey::Ok)
        {
            if (b.confirmYes && inviteRow && canInvite) { cmd.kind = FriendCommand::Invite; }
            b.confirm = false; b.confirmYes = false; b.askInvite = false;
        }
        return cmd;
    }
    if (b.confirm)
    {
        if (k == FriendKey::Left || k == FriendKey::Right) { b.confirmYes = !b.confirmYes; }
        else if (k == FriendKey::Ok)
        {
            bool still = false;
            for (FriendAction x : ActionsFor(relation)) { still = still || x == b.asking; }
            if (b.confirmYes && still) { cmd.kind = FriendCommand::Act; cmd.action = b.asking; }
            b.confirm = false; b.confirmYes = false;
        }
        return cmd;
    }
    const std::vector<FriendAction> a = ActionsFor(relation);
    const int n = static_cast<int>(a.size());
    if (b.sel >= n) { b.sel = 0; }
    if (b.onInvite)
    {
        if (k == FriendKey::Down) { b.onInvite = false; }
        else if (k == FriendKey::Ok && canInvite) { b.confirm = true; b.confirmYes = false; b.askInvite = true; }
        return cmd;
    }
    switch (k)
    {
    case FriendKey::Left:  if (b.sel > 0) { --b.sel; } break;
    case FriendKey::Right: if (b.sel + 1 < n) { ++b.sel; } break;
    case FriendKey::Down:  b.focused = false; cmd.kind = FriendCommand::ToBack; break;
    case FriendKey::Up:    b.onInvite = inviteRow; break;
    case FriendKey::Ok:
    {
        const FriendAction act = a[static_cast<size_t>(b.sel)];
        if (act == FriendAction::Block || act == FriendAction::Request) { b.confirm = true; b.confirmYes = false; b.asking = act; }
        else { cmd.kind = FriendCommand::Act; cmd.action = act; }
        break;
    }
    }
    return cmd;
}

// The headings of the Friends screen (English keys). No counts: only new requests get a badge.
inline const char* SectionLabel(int section)
{
    return section == 1 ? "Requests" : section == 2 ? "Pending" : section == 3 ? "Blocked" : "Friends";
}

// English keys (translated by the screen). onRow: the short form used in a list row.
inline const char* ActionLabel(FriendAction a, bool onRow)
{
    switch (a)
    {
    case FriendAction::Request: return "Send friend request";
    case FriendAction::Cancel:  return "Cancel request";
    case FriendAction::Accept:  return "Accept";
    case FriendAction::Reject:  return "Reject";
    case FriendAction::Remove:  return onRow ? "Remove" : "Remove friend";
    case FriendAction::Block:   return "Block";
    default:                    return "Unblock";
    }
}

// Blocking: call from a worker thread.
inline ApiResult RunFriendAction(const std::string& url, const std::string& token, FriendAction a, const std::string& id)
{
    switch (a)
    {
    case FriendAction::Request:
    case FriendAction::Accept:  return PutFriend(url, token, id);
    case FriendAction::Block:   return PutBlock(url, token, id);
    case FriendAction::Unblock: return DeleteBlock(url, token, id);
    default:                    return DeleteFriend(url, token, id);
    }
}
}
