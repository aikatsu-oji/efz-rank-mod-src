#pragma once
// 対戦履歴の一覧の選び方と、勝ち負けの向き。ゲームに依存しない（試験: ranked_tests）。
// 上から順に: 上の操作（top。無ければ -1）→ 行 0..rows-1 → 戻る（back）。
#include <string>

namespace netplay::log_list
{
enum class Outcome { None, Win, Lose };

inline int Step(int selection, int delta, int rows, int top, int back)
{
    const int lead = top >= 0 ? 1 : 0;
    const int count = lead + rows + 1;
    int at = 0;
    if (top >= 0 && selection == top) { at = 0; }
    else if (selection == back) { at = count - 1; }
    else if (selection >= 0 && selection < rows) { at = lead + selection; }
    at = (at + (delta > 0 ? 1 : -1) + count) % count;
    if (top >= 0 && at == 0) { return top; }
    if (at == count - 1) { return back; }
    return at - lead;
}

// 選べない位置なら、近いところへ寄せる
inline int Clamp(int selection, int rows, int top, int back)
{
    if ((top >= 0 && selection == top) || selection == back) { return selection; }
    if (rows <= 0) { return back; }
    if (selection < 0) { return 0; }
    return selection < rows ? selection : rows - 1;
}

// me が 1 側なら 1、2 側なら 2、どちらでもなければ 0
inline int SideOf(const std::string& p1, const std::string& p2, const std::string& me)
{
    if (me.empty()) { return 0; }
    if (p1 == me) { return 1; }
    return p2 == me ? 2 : 0;
}

inline Outcome Judge(int own, int other)
{
    return own > other ? Outcome::Win : (own < other ? Outcome::Lose : Outcome::None);
}
}
