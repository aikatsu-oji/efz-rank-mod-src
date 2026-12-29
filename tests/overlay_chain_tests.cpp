// 描画フックと窓のメッセージ処理が、同じ所に重なる別の MOD（efz_training_mode など）と輪にならないこと。
// 本体（battle_log_menu.cpp / debug_overlay.cpp）と同じ部品（draw_hook.h / wndproc_chain.h）を、本物の MinHook と本物の窓で動かす。
#include "netplay/core/draw_hook.h"
#include "netplay/core/wndproc_chain.h"
#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace netplay;
using Fn = int(WINAPI*)(int);
static uint8_t* g_target;
static draw_hook::Slot g_ours;
static Fn g_peerNext;
static int g_depth, g_calls, g_draws, g_failed;
static bool g_loop;
#define CHECK(x) do { if (!(x)) { ++g_failed; std::printf("FAILED %s (line %d)\n", #x, __LINE__); } } while (0)

static int WINAPI Ours(int v)
{
    const draw_hook::Reentry entry(&g_depth);
    if (g_depth > 100) { g_loop = true; return -1; }
    if (entry.Looping()) { return -2; }
    ++g_calls;
    if (!g_ours.Idle() && !entry.Nested()) { ++g_draws; }
    return g_ours.original != nullptr ? reinterpret_cast<Fn>(g_ours.original)(v) : 0;
}
static int WINAPI Peer(int v) { return g_peerNext(v); }

static void WriteJump(void* to)
{
    DWORD old = 0;
    VirtualProtect(g_target, 5, PAGE_EXECUTE_READWRITE, &old);
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uint8_t*>(to) - (g_target + 5));
    g_target[0] = 0xE9;
    std::memcpy(g_target + 1, &rel, 4);
    FlushInstructionCache(GetCurrentProcess(), g_target, 5);
}
static bool Install() { return draw_hook::Install(g_ours, g_target, reinterpret_cast<void*>(&Ours)) == MH_OK; }
static void PeerAttachOverOurs() { g_peerNext = &Ours; WriteJump(reinterpret_cast<void*>(&Peer)); }   // 入口の JMP（こちら行き）を「元の処理」として覚える
static void PeerRepair() { WriteJump(reinterpret_cast<void*>(&Peer)); }                              // 消された自分の書き換えだけを直す
static int Call() { g_calls = g_draws = 0; g_loop = false; return reinterpret_cast<Fn>(g_target)(7); }

static void Fresh()
{
    static const uint8_t code[] = {0xB8, 0x2A, 0, 0, 0, 0xC2, 0x04, 0x00};   // mov eax,42 / ret 4
    MH_Uninitialize();
    g_ours = {};
    g_target = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    std::memcpy(g_target, code, sizeof(code));
    CHECK(MH_Initialize() == MH_OK);
}

static void TestDrawHook()
{
    Fresh();   // 相手がいないとき: 休ませて起こしても、1 回だけ描く
    CHECK(Install()); CHECK(Call() == 42 && g_draws == 1);
    draw_hook::Suspend(g_ours);
    CHECK(Call() == 42 && g_draws == 0);
    CHECK(Install()); CHECK(Call() == 42 && g_draws == 1 && g_calls == 1);

    Fresh();   // 回帰: 相手が重なったあと、対戦に入って、1 本目のあとのカードで起こす
    CHECK(Install());
    PeerAttachOverOurs();
    for (int game = 0; game < 50; ++game)
    {
        draw_hook::Suspend(g_ours);
        PeerRepair();
        const int during = Call();
        CHECK(during == 42 && g_draws == 0);     // 対戦中: 描かずに、元の処理まで届く
        CHECK(Install());
        const int r = Call();
        CHECK(!g_loop);
        CHECK(r == 42 && g_draws == 1 && g_calls == 1);
        if (g_failed != 0) { break; }
    }

    Fresh();   // 休ませても、入口は書き換えない（相手の書き換えを消さない）
    CHECK(Install());
    PeerAttachOverOurs();
    uint8_t before[8], after[8];
    std::memcpy(before, g_target, 8);
    draw_hook::Suspend(g_ours); (void)Install();
    std::memcpy(after, g_target, 8);
    CHECK(std::memcmp(before, after, 8) == 0);

    Fresh();   // 相手の側の重ね直しで輪になっても、落ちずに戻る。描くのは 1 回だけ
    g_peerNext = nullptr;
    WriteJump(reinterpret_cast<void*>(&Peer));
    CHECK(Install());                // こちらは、相手を「元の処理」として覚える
    PeerAttachOverOurs();            // 相手が、さらに上に重ね直す
    (void)Call();
    CHECK(!g_loop);
    CHECK(g_draws == 1 && g_depth == 0);

    Fresh();   // DLL を外すとき: 入口が元どおり
    std::memcpy(before, g_target, 8);
    CHECK(Install());
    CHECK(draw_hook::Uninstall(g_ours) == MH_OK && !g_ours.Installed());
    CHECK(std::memcmp(before, g_target, 8) == 0 && Call() == 42 && g_calls == 0);
}

// ---- 窓のメッセージ処理 ----
static WNDPROC g_selfNext, g_overNext;
static HWND g_chained;
static int g_wndDepth;
static bool g_wndLoop;
static LRESULT CALLBACK Base(HWND, UINT, WPARAM, LPARAM) { return 77; }
static LRESULT CALLBACK Self(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (g_wndDepth > 100) { g_wndLoop = true; return -1; }
    ++g_wndDepth;
    const LRESULT r = CallWindowProcA(g_selfNext, h, m, w, l);
    --g_wndDepth;
    return r;
}
static LRESULT CALLBACK Over(HWND h, UINT m, WPARAM w, LPARAM l) { return CallWindowProcA(g_overNext, h, m, w, l); }

static void TestWndProc()
{
    const HWND hwnd = CreateWindowExA(0, "STATIC", "t", 0, 0, 0, 8, 8, HWND_MESSAGE, nullptr, GetModuleHandleA(nullptr), nullptr);
    CHECK(hwnd != nullptr);
    SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Base));
    g_selfNext = wndproc_chain::Attach(hwnd, &Self, nullptr, &g_chained);
    g_overNext = reinterpret_cast<WNDPROC>(SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Over)));   // 別の MOD が、上に重なる
    // 重ねの描画を片づけた（上に人がいるので、外せていない）あと、もう一度用意する
    g_selfNext = wndproc_chain::Attach(hwnd, &Self, g_selfNext, &g_chained);
    const LRESULT r = SendMessageA(hwnd, WM_APP + 1, 0, 0);
    CHECK(!g_wndLoop);
    CHECK(r == 77);
    SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Base));
    // 外せていたとき・別の窓のときは、ふつうに重ねる
    g_selfNext = wndproc_chain::Attach(hwnd, &Self, nullptr, &g_chained);
    CHECK(g_selfNext == &Base && reinterpret_cast<WNDPROC>(GetWindowLongPtrA(hwnd, GWLP_WNDPROC)) == &Self);
    const HWND other = CreateWindowExA(0, "STATIC", "u", 0, 0, 0, 8, 8, HWND_MESSAGE, nullptr, GetModuleHandleA(nullptr), nullptr);
    const WNDPROC next = wndproc_chain::Attach(other, &Self, g_selfNext, &g_chained);
    CHECK(next != &Base && g_chained == other && reinterpret_cast<WNDPROC>(GetWindowLongPtrA(other, GWLP_WNDPROC)) == &Self);
    SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Base));
    SetWindowLongPtrA(other, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(next));
    DestroyWindow(other);
    DestroyWindow(hwnd);
}

int main()
{
    TestDrawHook();
    TestWndProc();
    std::printf("overlay_chain_tests: %s (%d)\n", g_failed == 0 ? "OK" : "NG", g_failed);
    return g_failed == 0 ? 0 : 1;
}
