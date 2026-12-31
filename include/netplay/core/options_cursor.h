#pragma once
// オプション画面の選択の決まり。ゲームに依存しない（試験: ranked_tests）。
// 上の段にタブと「戻る」、下に見出しつきの一覧。headers は一覧の各行が見出しかどうか。
#include <algorithm>
#include <vector>

namespace netplay::options_cursor
{
// 小窓（説明・保存の確認・終了の確認・割り当て）の Esc。was は、オプションの画面と共通の「前に押されていたか」。
// 押した瞬間だけ true（小窓が閉じる）。押しっぱなしのまま画面に戻っても、もう一度は数えない
inline bool ModalEscape(bool* was, bool down, bool focused)
{
    const bool pressed = focused && down && !*was;
    *was = down;
    return pressed;
}

enum class Zone { Tab, Row, Back };
enum class Result { None, Value, TabChanged, Moved };

struct Cursor
{
    Zone zone = Zone::Row;
    int tab = 0;
    int row = -1;     // 一覧の中の位置
    int offset = 0;   // 送り
};

namespace detail
{
inline int Find(const std::vector<bool>& headers, int from, int step)
{
    for (int i = from; i >= 0 && i < static_cast<int>(headers.size()); i += step)
    {
        if (!headers[static_cast<size_t>(i)]) { return i; }
    }
    return -1;
}

inline void Scroll(Cursor& c, const std::vector<bool>& headers, int visible)
{
    const int count = static_cast<int>(headers.size());
    if (c.row >= 0)
    {
        const int top = (c.row > 0 && headers[static_cast<size_t>(c.row - 1)]) ? c.row - 1 : c.row;
        if (c.offset > top) { c.offset = top; }
        if (c.offset < c.row - (visible - 1)) { c.offset = c.row - (visible - 1); }
    }
    c.offset = (std::max)(0, (std::min)(c.offset, count - visible));
}
}

// ページを開き直す（タブは変えない）。一覧の先頭を選ぶ
inline void Reset(Cursor& c, const std::vector<bool>& headers, int visible)
{
    c.offset = 0;
    c.row = detail::Find(headers, 0, 1);
    c.zone = c.row >= 0 ? Zone::Row : Zone::Tab;
    detail::Scroll(c, headers, visible);
}

// 上下（delta: -1 / +1）。端の先は上の段、上の段の先は一覧の端
inline void Vertical(Cursor& c, const std::vector<bool>& headers, int visible, int delta)
{
    const int step = delta > 0 ? 1 : -1;
    const int from = c.zone == Zone::Row ? c.row + step : (step > 0 ? 0 : static_cast<int>(headers.size()) - 1);
    const int found = detail::Find(headers, from, step);
    if (found < 0)
    {
        if (c.zone == Zone::Row) { c.zone = Zone::Tab; }
        return;
    }
    c.zone = Zone::Row;
    c.row = found;
    detail::Scroll(c, headers, visible);
}

// 左右。一覧の行では値を変える合図。上の段では、タブ → 戻る → 先頭のタブ
inline Result Horizontal(Cursor& c, int tabCount, int delta)
{
    if (c.zone == Zone::Row) { return Result::Value; }
    if (tabCount <= 0) { return Result::None; }
    const int total = tabCount + 1;
    const int at = c.zone == Zone::Back ? tabCount : c.tab;
    const int next = (at + (delta > 0 ? 1 : -1) + total) % total;
    if (next == tabCount)
    {
        c.zone = Zone::Back;
        return Result::Moved;
    }
    c.zone = Zone::Tab;
    c.tab = next;
    return Result::TabChanged;
}
}
