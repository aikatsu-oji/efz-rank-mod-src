#pragma once
// プレイヤー部屋の画面（公開部屋の一覧と、作る・コード・更新・戻るを 1 画面に並べる）の選択の決まり。
// ゲームに依存しない（試験: ranked_tests）。部屋は、番号ではなくコードで追う: 一覧が変わっても、別の部屋に入らないようにする。
#include <algorithm>
#include <string>
#include <vector>

namespace netplay::rooms_list
{
constexpr int kVisible = 5;   // 画面に出る部屋の数

// ゲームのメニューの選択番号も、この順
enum class Item { Room, Create, Code, Refresh, Back };

struct Selection
{
    Item item = Item::Room;
    std::string code;       // 選んでいる部屋
    int index = 0;          // 一覧の中の位置
    int offset = 0;         // 送り
    bool loaded = false;    // 一覧が 1 回は届いた
    bool touched = false;   // 利用者が、上下を押した
    bool lost = false;      // 選んでいた部屋が消えた（どの部屋も選んでいない。決定しても、何もしない）
};

namespace detail
{
inline int Count(const std::vector<std::string>& codes) { return static_cast<int>(codes.size()); }

inline void Adopt(Selection& s, const std::vector<std::string>& codes, int index)
{
    s.item = Item::Room;
    s.index = (std::max)(0, (std::min)(index, Count(codes) - 1));
    s.code = codes[static_cast<size_t>(s.index)];
    s.lost = false;
}

inline void Scroll(Selection& s, int count)
{
    if (s.item == Item::Room)
    {
        if (s.index < s.offset) { s.offset = s.index; }
        if (s.index >= s.offset + kVisible) { s.offset = s.index - kVisible + 1; }
    }
    s.offset = (std::max)(0, (std::min)(s.offset, count - kVisible));
}
}

// 一覧が届くたびに呼ぶ
inline void Sync(Selection& s, const std::vector<std::string>& codes)
{
    const int count = detail::Count(codes);
    if (!s.loaded)
    {
        s.loaded = true;
        if (!s.touched)
        {
            if (count > 0) { detail::Adopt(s, codes, 0); }
            else { s.item = Item::Create; }
        }
    }
    else if (s.item == Item::Room)
    {
        if (count == 0)
        {
            s.item = Item::Create;
            s.lost = false;
        }
        else
        {
            const auto found = std::find(codes.begin(), codes.end(), s.code);
            if (found != codes.end()) { detail::Adopt(s, codes, static_cast<int>(found - codes.begin())); }
            else
            {
                s.index = (std::min)(s.index, count - 1);
                s.lost = true;
            }
        }
    }
    detail::Scroll(s, count);
}

// 上下（delta: -1 / +1）。部屋 → 作る → コード → 更新 → 戻る → 先頭の部屋、と回る
inline void Move(Selection& s, const std::vector<std::string>& codes, int delta)
{
    const int count = detail::Count(codes);
    const int step = delta > 0 ? 1 : -1;
    s.touched = true;
    if (s.item == Item::Room && s.lost && count > 0) { detail::Adopt(s, codes, s.index); }
    else
    {
        const int total = count + 4;   // 部屋 + 4 項目
        int at = s.item == Item::Room
            ? ((s.code.empty() || count == 0) ? (step > 0 ? count - 1 : count) : s.index)
            : count + static_cast<int>(s.item) - 1;
        at = (at + step + total) % total;
        if (at < count) { detail::Adopt(s, codes, at); }
        else
        {
            s.item = static_cast<Item>(at - count + 1);
            s.lost = false;
        }
    }
    detail::Scroll(s, count);
}

// 決定で入る部屋の位置。-1 = 部屋を選んでいない
inline int Target(const Selection& s, const std::vector<std::string>& codes)
{
    if (s.item != Item::Room || s.lost || s.code.empty()) { return -1; }
    const auto found = std::find(codes.begin(), codes.end(), s.code);
    return found == codes.end() ? -1 : static_cast<int>(found - codes.begin());
}
}
