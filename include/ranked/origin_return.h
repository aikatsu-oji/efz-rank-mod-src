// 探索を始めたトレーニングへ、対戦のあとに戻す（対戦設定の「トレーニングに戻る」）。タイトル → PRACTICE → キャラクター選択を自動で進め、その間は画面を隠す。
// ここは、ゲームに触らない判断だけ（テストから使う）。読み書きと入力は src/netplay/hooks/origin_return.cpp。
// 番号の意味は、コンボトライアル（src/trial/trial_launch.cpp）で実機確認済みのものと同じ
#pragma once

#include <cstdint>

namespace ranked
{
constexpr int kOriginScreenBattle = 3;
constexpr int kOriginModePractice = 1;       // 実機のログ（trial_launch: screen 0 -> 1 (mode 1)）
constexpr unsigned kOriginLimitMs = 40000;   // 戻し始めてから、あきらめるまで
constexpr int kOriginColorPresses = 40;      // カラーが合わないとき、押すのをやめる回数

struct OriginSnapshot
{
    bool valid = false;
    int screen = 0, mode = 0;
    int col[2] = {-1, -1}, row[2] = {-1, -1};   // キャラクター選択のマス（キャラ番号から引いたもの。分からなければ -1）
    int color[2] = {-1, -1};                    // -1 = 分からない（そのまま決定する）
    int stage = -1;                             // 背景の番号（0〜22）。-1 = 分からない
};

enum class OriginStep { Idle, Wait, Drive, GiveUp };

struct OriginContext
{
    bool enabled = true;       // 対戦設定の「トレーニングに戻る」
    bool requested = false;    // 対戦が終わって、戻すことを頼まれた
    bool matchActive = false;  // 見つかった・握手中・対戦中・リザルトの確認中
    bool returning = false;    // メニューへの戻りの途中
    bool sessionBusy = false;  // 接続の後始末が済んでいない
    unsigned elapsedMs = 0;    // 戻し始めてからの時間（対戦中は数えない）
};

// キャラクター選択の、いまの状態
struct SelectView
{
    int stage = -1;               // 段階（+1182）
    int col[2] = {0, 0}, row[2] = {0, 0}, color[2] = {0, 0};
    bool opponentPicked = false;  // 段階 6 の中で、相手のキャラを決め終えた（同じ段階のまま、カラー選びになる）
    int background = -1;          // 背景の番号
};
constexpr int kOriginBackgrounds = 23;
// 入れる入力。h・v は -1 / 0 / +1、[1] は 2P 側
struct SelectPress { int h[2] = {0, 0}, v[2] = {0, 0}; bool ok = false; };

inline bool OriginRestorable(const OriginSnapshot& s)
{
    if (!s.valid || s.screen != kOriginScreenBattle || s.mode != kOriginModePractice) { return false; }
    for (int i = 0; i < 2; ++i) { if (s.col[i] < 0 || s.col[i] > 2 || s.row[i] < 0 || s.row[i] > 15) { return false; } }
    return true;
}

inline OriginStep DecideOrigin(const OriginSnapshot& s, const OriginContext& c)
{
    if (!c.requested) { return OriginStep::Idle; }
    if (!c.enabled || !OriginRestorable(s)) { return OriginStep::GiveUp; }
    if (c.matchActive) { return OriginStep::Wait; }          // 次の対戦が決まった: 控えたまま、終わるのを待つ
    if (c.elapsedMs > kOriginLimitMs) { return OriginStep::GiveUp; }
    if (c.returning || c.sessionBusy) { return OriginStep::Wait; }
    return OriginStep::Drive;
}

// 成立したときに、控えをどうするか。midway = 戻る途中だった（控えたものを、次の対戦のあとまで持ち越す）
enum class OriginStart { Drop, Capture, Keep };
inline OriginStart OriginOnMatchStart(bool enabled, bool midway, bool inGame)
{
    if (!enabled) { return OriginStart::Drop; }
    return midway ? OriginStart::Keep : (inGame ? OriginStart::Capture : OriginStart::Drop);
}

inline int OriginToward(int now, int want) { return now == want ? 0 : (now > want ? -1 : 1); }

// 段階（実機のログ 2026-12-31）: 0 = 自キャラ、3 = 自分のカラー、6 = 相手のキャラと、続けて相手のカラー（どちらも 1P の入力）、4 = 背景（決定すると始まる）。
// 1・7 = 決めたあとの演出、5 = 画面が出るところ、10 = 背景の一覧が動いているところ。演出は、入力に関係なく進むので待つ
inline SelectPress NextSelectPress(const OriginSnapshot& s, const SelectView& v, int colorPresses)
{
    SelectPress p;
    auto cell = [&](int who, int side) -> bool {   // マスへ寄せる。着いていたら true
        p.h[side] = OriginToward(v.col[who], s.col[who]);
        if (p.h[side] == 0) { p.v[side] = OriginToward(v.row[who], s.row[who]); }
        return p.h[side] == 0 && p.v[side] == 0;
    };
    auto color = [&](int who) {
        if (s.color[who] >= 0 && colorPresses < kOriginColorPresses) { p.h[0] = OriginToward(v.color[who], s.color[who]); }
        p.ok = p.h[0] == 0;
    };
    switch (v.stage)
    {
    case 0: p.ok = cell(0, 0); cell(1, 1); break;   // 相手のカーソルは、2P 側の入力で、先に寄せておく
    case 1: cell(1, 1); break;
    case 3: color(0); cell(1, 1); break;
    case 6: if (v.opponentPicked) { color(1); } else { p.ok = cell(1, 0); } break;
    case 4:
        if (s.stage >= 0 && s.stage < kOriginBackgrounds && v.background >= 0 && v.background < kOriginBackgrounds && colorPresses < kOriginColorPresses && s.stage != v.background)
        {
            const int up = (s.stage - v.background + kOriginBackgrounds) % kOriginBackgrounds;
            p.h[0] = up <= kOriginBackgrounds / 2 ? -1 : 1;   // 右で 1 つ減る
        }
        p.ok = p.h[0] == 0;
        break;
    default: break;
    }
    return p;
}

// タイトルの行（want = PRACTICE）。-1 = 上、+1 = 下、2 = 決定、0 = 読めていない
inline int NextTitlePress(int sel, int want)
{
    if (sel < 0 || sel > 7) { return 0; }
    return sel == want ? 2 : OriginToward(sel, want);
}

// 対戦設定の行（画面の高さに対する割合）
constexpr int kPanelRows = 5;
constexpr float kPanelRowH = 0.072f, kPanelRowGap = 0.011f, kPanelRowSplit = 2.2f;   // Split: 探す 2 行と、そのほかの間（Gap の何倍か）
constexpr float PanelRowsHeight() { return kPanelRowH * kPanelRows + kPanelRowGap * (kPanelRows - 1 + kPanelRowSplit); }
}
