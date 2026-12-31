// 対戦のあと、探索を始めたトレーニングへ自動で戻す（対戦設定の「トレーニングに戻る」）。
// タイトル → PRACTICE → キャラクター選択を、入力の差し替えだけで進める（人が押すのと同じ道すじ。コンボトライアルの trial_launch.cpp と同じやり方）。
// その間は、debug_overlay が画面を隠す。番地は、すべてこのリポジトリに前からあるもの（trial_launch.cpp、netplay/core/constants.h、frontend_return.cpp）。
#include "netplay/hooks/origin_return.h"

#include "ranked/origin_return.h"
#include "netplay/bridge/frontend_return.h"
#include "netplay/bridge/gameplay_exit_recovery.h"
#include "netplay/core/constants.h"
#include "netplay/core/ranked_match.h"
#include "netplay/core/ranked_menu.h"
#include "netplay/hooks/menu_query.h"
#include "netplay/hooks/return_mute.h"
#include "trial/combo_trial.h"
#include "trial/trial_runtime.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace netplay::origin_return
{
namespace
{
namespace fr = netplay::bridge::frontend_return;
namespace nc = netplay::constants;
constexpr uintptr_t kAddrScreenTable = 0x00790110u;
constexpr int kOffMode = 4964, kOffStageCursor = 3890, kOffSelectStage = 1182;
constexpr int kTitlePractice = 3;
constexpr int kInH = 12, kInV = 14, kInOk = 16;

ranked::OriginSnapshot g_snap;
std::atomic<bool> g_requested{false};
std::atomic<bool> g_enabled{false};
ULONGLONG g_startMs = 0;
bool g_sawSelect = false;          // こちらで進めて、キャラクター選択に入った（このあとの対戦画面が、着いた先）
int g_colorPresses = 0;
unsigned g_pickedFrame = 0;         // 相手のキャラを決めたフレーム（0 = まだ）
constexpr unsigned kPressEvery = 6, kPressHold = 2;   // 2 フレーム押して、4 フレーム離す
constexpr unsigned kPortraitFrames = 20;              // 決めたあと、立ち絵が出て、カラーを選べるようになるまで（自分側の段階 1 が 19 フレーム）
int g_lastStage = -1, g_lastScreen = -1;
unsigned g_screenFrames = 0, g_frames = 0;
ranked::OriginStep g_lastStep = ranked::OriginStep::Idle;
int g_testDone = 0;
bool g_testRestart = false;

bool Read(uintptr_t addr, void* dst, size_t n)
{
    __try { std::memcpy(dst, reinterpret_cast<const void*>(addr), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
int Rd8(uintptr_t addr) { uint8_t v = 0; return Read(addr, &v, 1) ? v : -1; }
uint32_t ScreenObject(int index) { uint32_t p = 0; return Read(kAddrScreenTable + index * 4, &p, 4) && p >= 0x10000u ? p : 0; }
uint32_t GameSystem() { uint32_t sel = ScreenObject(1), gs = 0; return sel != 0 && Read(sel + nc::kOffsetGameSystem, &gs, 4) && gs >= 0x10000u ? gs : 0; }
int Screen() { return Rd8(nc::kVaCurrentScreenIndex); }
void Put(void* gameSystem, int index, int value)
{
    __try { reinterpret_cast<volatile uint8_t*>(gameSystem)[index] = static_cast<uint8_t>(value); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int TestCount()
{
    static const int n = [] { char b[16] = {}; return GetEnvironmentVariableA("EFZ_RANK_TEST_ORIGIN_RETURN", b, sizeof(b)) > 0 ? std::atoi(b) : 0; }();
    return n;
}

// 試験: 着いたあと、次に出るまでの時間（ミリ秒）
unsigned Dwell()
{
    static const unsigned n = [] { char b[16] = {}; return GetEnvironmentVariableA("EFZ_RANK_TEST_ORIGIN_DWELL", b, sizeof(b)) > 0 ? static_cast<unsigned>(std::atoi(b)) : 2500u; }();
    return n;
}

ranked::OriginSnapshot ReadSnapshot()
{
    ranked::OriginSnapshot s;
    const uint32_t sel = ScreenObject(1), gs = GameSystem();
    if (sel == 0 || gs == 0) { return s; }
    s.valid = true;
    s.screen = Screen();
    s.mode = Rd8(gs + kOffMode);
    for (int i = 0; i < 2; ++i)
    {
        const trial::SelectCell* const cell = trial::FindSelectCellByNumber(Rd8(sel + nc::kOffsetCharSelectP1CharId + i));
        if (cell != nullptr) { s.col[i] = cell->col; s.row[i] = cell->row; }
        s.color[i] = Rd8(sel + nc::kOffsetCharSelectP1Color + i);
    }
    s.stage = Rd8(gs + kOffStageCursor);
    return s;
}

void LogSnapshot(const char* tag, const ranked::OriginSnapshot& s)
{
    mod::Log("origin_return: %s screen=%d mode=%d p1 cell=%d,%d color=%d p2 cell=%d,%d color=%d stage=%d", tag, s.screen, s.mode, s.col[0], s.row[0], s.color[0],
             s.col[1], s.row[1], s.color[1], s.stage);
}

ranked::OriginStep Step()
{
    if (!g_requested.load()) { return ranked::OriginStep::Idle; }
    ranked::OriginContext c;
    c.enabled = Enabled();
    c.requested = true;
    c.matchActive = netplay::ranked_match::Active();
    c.returning = fr::IsReturningToFrontend() || fr::HasPendingReturn() || fr::HasNetplayMenuContinuationPending() || netplay::ranked_menu::ExitRecoveryPending()
        || netplay::bridge::recovery::IsGameplayExitRecoveryInProgress() || netplay::bridge::recovery::HasPendingGameplayExitMenuEntry();
    c.sessionBusy = !netplay::ranked_menu::TrialAllowed() || trial::runtime::SelectPending() || trial::runtime::AwaitingBattle();
    if (c.matchActive) { g_startMs = GetTickCount64(); }
    c.elapsedMs = static_cast<unsigned>(GetTickCount64() - g_startMs);
    const ranked::OriginStep step = ranked::DecideOrigin(g_snap, c);
    if (step != g_lastStep)
    {
        g_lastStep = step;
        mod::Log("origin_return: step %d (0 idle, 1 wait, 2 drive, 3 give up) match=%d returning=%d busy=%d screen=%d netplay menu=%d after %u ms", static_cast<int>(step), c.matchActive ? 1 : 0,
                 c.returning ? 1 : 0, c.sessionBusy ? 1 : 0, Screen(), netplay::hooks::IsNetplayMenuActive() ? 1 : 0, c.elapsedMs);
    }
    return step;
}

void Finish(const char* why)
{
    mod::Log("origin_return: %s after %u ms", why, static_cast<unsigned>(GetTickCount64() - g_startMs));
    g_requested = false;
    g_testRestart = true;
    g_snap = ranked::OriginSnapshot();
}

// 試験の台本: EFZ_RANK_TEST_ORIGIN_RETURN=回数。タイトルから、決まったキャラとカラーでトレーニングを始め、6 秒ごとに「出る → 戻す」を繰り返す。
// 奇数回は NETPLAY メニューへ（対戦のあとと同じ行き先）、偶数回はタイトルへ出る
void TestTick()
{
    static ULONGLONG s_since = 0;
    static int s_screen = -1;
    if (g_testRestart) { g_testRestart = false; s_screen = -1; }   // 着いてから、数え直す
    if (TestCount() <= 0) { return; }
    if (g_requested.load() || g_testDone > TestCount() + 1) { return; }
    const int screen = Screen();
    const ULONGLONG now = GetTickCount64();
    if (screen != s_screen) { s_screen = screen; s_since = now; return; }
    if (now - s_since < (screen == 0 ? 6000u : Dwell())) { return; }
    s_since = now;
    if (g_testDone == 0 && screen == 0)
    {
        g_testDone = 1;
        g_snap = ranked::OriginSnapshot();
        g_snap.valid = true; g_snap.screen = ranked::kOriginScreenBattle; g_snap.mode = ranked::kOriginModePractice;
        g_snap.col[0] = 2; g_snap.row[0] = 1; g_snap.color[0] = 3; g_snap.col[1] = 1; g_snap.row[1] = 2; g_snap.color[1] = 2; g_snap.stage = 5;
        RequestRestore("test: first entry");
        return;
    }
    if (g_testDone == 0 || screen != ranked::kOriginScreenBattle) { return; }
    if (g_testDone > TestCount()) { ++g_testDone; mod::Log("origin_return: TEST finished"); return; }
    mod::Log("origin_return: TEST round %d", g_testDone);
    const bool toMenu = g_testDone % 2 == 1;
    ++g_testDone;
    OnMatchStart(true);
    fr::ReturnRequest req;
    req.target = toMenu ? fr::ReturnTarget::NetplayMenu : fr::ReturnTarget::Title;
    req.owner = fr::ReturnOwner::UserMenuExit;
    req.reason = "origin_return_test";
    req.enterNetplayMenuAfterTitle = toMenu;
    req.allowNativeBattleExit = req.allowNativeResultExit = req.allowForcedFallback = true;
    const fr::ReturnResult r = fr::BeginReturnToFrontend(req);
    if (g_testDone > 3)   // はじめの 2 回は、いまの対戦のまま（実際と同じ）。そのあとは、組み合わせを替えて、選び直しを試す
    {
        static const int kCase[8][7] = {{0, 0, 1, 2, 7, 4, 22}, {1, 2, 5, 1, 2, 0, 12}, {2, 5, 0, 0, 3, 3, 1}, {0, 7, 2, 1, 0, 5, 17}, {1, 4, 4, 2, 2, 1, 9}, {0, 6, 3, 0, 6, 1, 14}, {2, 3, 1, 1, 5, 2, 3}, {1, 1, 0, 0, 1, 0, 19}};
        const int* const k = kCase[(g_testDone - 4) % 8];
        for (int i = 0; i < 2; ++i) { g_snap.col[i] = k[i * 3]; g_snap.row[i] = k[i * 3 + 1]; g_snap.color[i] = k[i * 3 + 2]; }
        g_snap.stage = k[6];
        LogSnapshot("TEST wants", g_snap);
    }
    mod::Log("origin_return: TEST leaving to the %s accepted=%d", toMenu ? "netplay menu" : "title", r.accepted ? 1 : 0);
    RequestRestore("test");
}
}

void SetEnabled(bool on) { g_enabled = on; }

bool Enabled()
{
    static const bool forced = [] { char b[8] = {}; return (GetEnvironmentVariableA("EFZ_RANK_ORIGIN_RETURN", b, sizeof(b)) > 0 && b[0] == '1') || TestCount() > 0; }();
    return forced || g_enabled.load();
}

void OnMatchStart(bool inGame)
{
    const ranked::OriginStart what = ranked::OriginOnMatchStart(Enabled(), g_requested.exchange(false), inGame);
    if (what == ranked::OriginStart::Keep) { mod::Log("origin_return: a new match started on the way back - keeping the snapshot for after it"); return; }
    g_snap = ranked::OriginSnapshot();
    if (what == ranked::OriginStart::Drop) { return; }
    const ranked::OriginSnapshot s = ReadSnapshot();
    const bool ok = ranked::OriginRestorable(s);
    LogSnapshot(ok ? "captured" : "not a training match, not captured", s);
    if (ok) { g_snap = s; }
}

void RequestRestore(const char* why)
{
    if (!Enabled() || !g_snap.valid || g_requested.load()) { return; }
    mod::Log("origin_return: going back to the training (%s)", why);
    g_startMs = GetTickCount64();
    g_sawSelect = false;
    g_lastScreen = g_lastStage = -1;
    g_lastStep = ranked::OriginStep::Idle;
    g_requested = true;
}

bool WantsTitle() { return g_requested.load() && Step() == ranked::OriginStep::Drive; }

bool Covering()
{
    static const bool noCover = [] { char b[8] = {}; return GetEnvironmentVariableA("EFZ_RANK_TEST_ORIGIN_NOCOVER", b, sizeof(b)) > 0; }();
    return g_requested.load() && !netplay::ranked_match::Active() && !noCover;
}

void InputTick(void* gameSystem)
{
    if (gameSystem == nullptr || !g_requested.load() || Step() != ranked::OriginStep::Drive || netplay::hooks::IsNetplayMenuActive()) { return; }
    const int screen = Screen();
    if (screen != g_lastScreen)
    {
        mod::Log("origin_return: screen %d -> %d after %u ms", g_lastScreen, screen, static_cast<unsigned>(GetTickCount64() - g_startMs));
        g_lastScreen = screen;
        g_screenFrames = 0;
        g_lastStage = -1;
        if (screen == 1) { g_sawSelect = true; }
    }
    ++g_screenFrames;
    if (screen != 0 && screen != 1) { return; }
    for (int i = kInH; i <= 23; ++i) { Put(gameSystem, i, 0); }   // 進めている間は、利用者のキーを通さない
    const unsigned phase = ++g_frames % kPressEvery;
    const bool press = phase < kPressHold;
    if (screen == 0)
    {
        const uint32_t obj = ScreenObject(0);
        if (obj == 0 || g_screenFrames < 20 || !press) { return; }   // 画面が出きるまで待つ
        const int p = ranked::NextTitlePress(Rd8(obj + nc::kOffsetMenuSelection), kTitlePractice);
        if (p == 2) { Put(gameSystem, kInOk, 1); } else { Put(gameSystem, kInV, p); }
        return;
    }
    const uint32_t obj = ScreenObject(1);
    if (obj == 0) { return; }
    ranked::SelectView v;
    v.stage = Rd8(obj + kOffSelectStage);
    for (int i = 0; i < 2; ++i)
    {
        v.col[i] = Rd8(obj + nc::kOffsetCharSelectP1GridCol + i);
        v.row[i] = Rd8(obj + nc::kOffsetCharSelectP1GridRow + i);
        v.color[i] = Rd8(obj + nc::kOffsetCharSelectP1Color + i);
    }
    if (v.stage != g_lastStage)
    {
        g_lastStage = v.stage;
        if (v.stage != 10 && !(v.stage == 4 && g_pickedFrame == 0xFFFFFFFFu)) { g_colorPresses = 0; }   // 背景選びは 4 と 10 を行き来する: 数え続ける
        g_pickedFrame = v.stage == 4 || v.stage == 10 ? 0xFFFFFFFFu : 0;
        mod::Log("origin_return: select stage %d p1 %d,%d color %d p2 %d,%d color %d frame %u at %u ms", v.stage, v.col[0], v.row[0], v.color[0], v.col[1], v.row[1], v.color[1], g_screenFrames,
                 static_cast<unsigned>(GetTickCount64() - g_startMs));
    }
    static int s_colors[2] = {-1, -1};
    if (v.color[0] != s_colors[0] || v.color[1] != s_colors[1])
    {
        mod::Log("origin_return: colors %d,%d -> %d,%d at stage %d frame %u (press phase %u)", s_colors[0], s_colors[1], v.color[0], v.color[1], v.stage, g_screenFrames, phase);
        s_colors[0] = v.color[0]; s_colors[1] = v.color[1];
    }
    {
        // 相手のキャラを決めたあと、カーソルがずれたら、まだ決まっていなかった: 選び直す
        if (v.stage == 6 && g_pickedFrame != 0 && (v.col[1] != g_snap.col[1] || v.row[1] != g_snap.row[1])) { g_pickedFrame = 0; mod::Log("origin_return: the opponent was not picked yet - again"); }
        v.opponentPicked = v.stage == 6 && g_pickedFrame != 0;
        v.background = Rd8(reinterpret_cast<uintptr_t>(gameSystem) + kOffStageCursor);
        if (v.opponentPicked && g_screenFrames - g_pickedFrame < kPortraitFrames) { return; }
    }
    if (!press) { return; }
    const ranked::SelectPress p = ranked::NextSelectPress(g_snap, v, g_colorPresses);
    if (phase == 0 && p.h[0] != 0) { ++g_colorPresses; }
    if (phase == kPressHold - 1 && v.stage == 6 && !v.opponentPicked && p.ok) { g_pickedFrame = g_screenFrames; g_colorPresses = 0; }
    for (int i = 0; i < 2; ++i) { Put(gameSystem, kInH + i, p.h[i]); Put(gameSystem, kInV + i, p.v[i]); }
    if (p.ok) { Put(gameSystem, kInOk, 1); }
}

void RenderTick()
{
    netplay::return_mute::Tick(g_requested.load() && !netplay::ranked_match::Active());   // 隠している間は、音も消す。前の起動で消したままなら、この機能が OFF でも戻す
    if (g_requested.load())
    {
        if (Step() == ranked::OriginStep::GiveUp) { Finish("gave up (staying on the usual screen)"); return; }
        if (g_sawSelect && Screen() == ranked::kOriginScreenBattle)
        {
            const ranked::OriginSnapshot now = ReadSnapshot();
            bool same = now.mode == g_snap.mode && now.stage == g_snap.stage;
            for (int i = 0; i < 2; ++i) { same = same && now.col[i] == g_snap.col[i] && now.row[i] == g_snap.row[i] && now.color[i] == g_snap.color[i]; }
            LogSnapshot(same ? "ARRIVED ok" : "ARRIVED DIFFERENT", now);
            Finish("back in the training");
        }
        return;
    }
    TestTick();
}
}
