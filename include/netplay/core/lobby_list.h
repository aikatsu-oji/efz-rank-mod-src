#pragma once
// NETPLAY のロビーの一覧の決まり（並び・見出し・送り・選択）。ゲームに依存しない（試験: ranked_tests）。
// windows.h を読むので、winsock2.h より後に読むこと。
// 一覧は LobbyStatus::displayEntries のまま（申し込み → 待っている人 → 対戦中の組の順に並んでいる）。
// 選択は、番号ではなく相手の ID で追う: 人の出入りで、別の人に申し込まないようにする。
#include <string>
#include <vector>

#include "netplay/core/lobby_client.h"

namespace netplay::lobby_list
{
using Entry = netplay::lobby::LobbyDisplayEntry;
constexpr int kVisible = 6;   // 画面に出る行の数（netplay::menu::kLobbyMaxDisplayPlayers と同じ）

enum class Action { Self, Spectate, Accept, Challenge };
enum class Section { Challenge, Waiting, Playing };

struct Key
{
    int id = 0;
    bool pair = false;   // 対戦中の組
    std::string name;    // 組と、ID の無い行は、名前で見分ける
    bool operator==(const Key& o) const { return id == o.id && pair == o.pair && name == o.name; }
};

struct Selection
{
    Key key;
    bool hasKey = false;
    bool lost = false;   // 選んでいた相手がいなくなった（どの行も選んでいない。決定しても何もしない）
    bool back = false;   // 「戻る」を選んでいる
    int index = 0;       // 一覧の中の位置
    int offset = 0;      // 送り
    std::string person;  // 選んでいた人の名前（いなくなったあと、対戦中の組に入ったのかを見る）
};

// 順番は、決定の処理の順番と同じ（自分が、何よりも先）
inline Action ActionFor(const Entry& e)
{
    if (e.isSelf) { return Action::Self; }
    if (e.isPlaying && !e.isChallenge) { return Action::Spectate; }
    return e.isChallenge ? Action::Accept : Action::Challenge;
}

inline Section SectionOf(const Entry& e)
{
    if (e.isChallenge) { return Section::Challenge; }
    return e.isPlaying ? Section::Playing : Section::Waiting;
}

inline Key KeyOf(const Entry& e)
{
    Key k;
    k.id = e.playerId;
    k.pair = e.isPlaying && !e.isChallenge;
    if (k.pair || k.id == 0) { k.name = e.name; }
    return k;
}

inline int Count(const std::vector<Entry>& v) { return static_cast<int>(v.size()); }

inline int Find(const std::vector<Entry>& v, const Key& key)
{
    for (int i = 0; i < Count(v); ++i)
    {
        if (KeyOf(v[i]) == key) { return i; }
    }
    return -1;
}

// 行 i の上に見出しを出すか（first: いちばん上に見えている行）
inline bool HasHeader(const std::vector<Entry>& v, int i, int first)
{
    return i == first || SectionOf(v[i]) != SectionOf(v[i - 1]);
}

namespace detail
{
inline void Adopt(Selection& s, const std::vector<Entry>& v)
{
    s.key = KeyOf(v[s.index]);
    s.person = s.key.pair ? std::string() : v[s.index].name;
    s.hasKey = true;
    s.lost = false;
}

inline void Scroll(Selection& s, int count)
{
    if (!s.back)
    {
        if (s.index < s.offset) { s.offset = s.index; }
        if (s.index >= s.offset + kVisible) { s.offset = s.index - kVisible + 1; }
    }
    const int max = count > kVisible ? count - kVisible : 0;
    if (s.offset > max) { s.offset = max; }
    if (s.offset < 0) { s.offset = 0; }
}
}

// 一覧が届くたびに呼ぶ。ready = false（接続中・入り直し中）の間は、何も変えない
inline void Sync(Selection& s, const std::vector<Entry>& v, bool ready)
{
    if (!ready) { return; }
    const int count = Count(v);
    if (count == 0)
    {
        s = Selection{};
        s.back = true;
        return;
    }
    if (s.back && !s.hasKey && s.offset == 0 && s.index == 0) { s.back = false; }   // 空だった一覧に人が来た: 先頭を選ぶ
    if (!s.back)
    {
        const int found = s.hasKey ? Find(v, s.key) : -1;
        if (found >= 0) { s.index = found; s.lost = false; }
        else
        {
            if (s.index >= count) { s.index = count - 1; }
            if (s.hasKey) { s.lost = true; }
            else { detail::Adopt(s, v); }
        }
    }
    detail::Scroll(s, count);
}

// 上下（delta: -1 / +1）。行の下は「戻る」、その下は先頭へ回る
inline void Move(Selection& s, const std::vector<Entry>& v, int delta)
{
    const int count = Count(v);
    if (count == 0) { return; }
    if (s.lost)   // どの行も選んでいないときは、その場の行を選び直すだけ
    {
        detail::Adopt(s, v);
        detail::Scroll(s, count);
        return;
    }
    const int at = s.back ? count : s.index;
    const int next = (at + (delta > 0 ? 1 : -1) + count + 1) % (count + 1);
    s.back = next == count;
    if (!s.back)
    {
        s.index = next;
        detail::Adopt(s, v);
    }
    detail::Scroll(s, count);
}

// 決定の相手の位置。-1 = いない（戻る / いなくなった）。いまの一覧から、ID で引き直す
inline int Target(const Selection& s, const std::vector<Entry>& v)
{
    if (s.back || s.lost || !s.hasKey) { return -1; }
    return Find(v, s.key);
}

// 選んでいた人がいなくなったときの案内（英語の文 = 訳の鍵）。無ければ空。delayWindow = 遅延を決める窓が出ている（対戦が決まっている）
inline const char* LostText(const Selection& s, const std::vector<Entry>& v, bool delayWindow)
{
    if (delayWindow) { return "Set the delay and confirm.\nThe match starts after that."; }
    if (!s.lost) { return ""; }
    for (const Entry& e : v)
    {
        if (!e.isPlaying || s.person.empty()) { continue; }
        const std::string head = s.person + " vs ", tail = " vs " + s.person;
        if (e.name.compare(0, head.size(), head) == 0
            || (e.name.size() >= tail.size() && e.name.compare(e.name.size() - tail.size(), tail.size(), tail) == 0))
        {
            return "That player is now in a match.\nUse Up/Down to choose again.";
        }
    }
    return "That player has left.\nUse Up/Down to choose again.";
}

// ゲームのメニューの選択番号（0〜5 = 見えている行、その次 = 戻る）
inline int MenuSlot(const Selection& s, int count)
{
    const int rows = count < kVisible ? count : kVisible;
    if (s.back) { return rows; }
    const int slot = s.index - s.offset;
    return slot < 0 ? 0 : (slot >= rows ? (rows > 0 ? rows - 1 : 0) : slot);
}

namespace detail
{
// UTF-8 の 1 文字の長さ
inline size_t CharLen(unsigned char c) { return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1; }
}

// 幅に入らない名前は「…」で切る。measure(文字列) は描いたときの幅
template <class M> std::string Trim(const std::string& s, float maxW, M measure, const std::string& more = "\xE2\x80\xA6")
{
    if (measure(s) <= maxW) { return s; }
    std::string out;
    for (size_t i = 0; i < s.size();)
    {
        const size_t n = detail::CharLen(static_cast<unsigned char>(s[i]));
        const std::string next = out + s.substr(i, n);
        if (measure(next + more) > maxW) { break; }
        out = next;
        i += n;
    }
    return out + more;
}

// 右の欄: 折り返して、全部出す
template <class M> std::vector<std::string> Wrap(const std::string& s, float maxW, M measure)
{
    std::vector<std::string> lines;
    std::string line;
    for (size_t i = 0; i < s.size();)
    {
        const size_t n = detail::CharLen(static_cast<unsigned char>(s[i]));
        const std::string c = s.substr(i, n);
        if (!line.empty() && measure(line + c) > maxW)
        {
            lines.push_back(line);
            line.clear();
        }
        line += c;
        i += n;
    }
    if (!line.empty()) { lines.push_back(line); }
    return lines;
}
}
