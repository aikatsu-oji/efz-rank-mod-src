#include "netplay/core/key_ini.h"
#include "mod_identity.h"

#include "netplay/core/options_keybinds.h"
#include "ranked/ranked_guard.h"

#include <windows.h>
#include <mmsystem.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

namespace netplay::key_ini
{
namespace
{
std::wstring KeyIniPath()
{
    wchar_t exe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { return L""; }
    std::wstring dir(exe, n);
    const size_t sep = dir.find_last_of(L"\\/");
    if (sep == std::wstring::npos) { return L""; }
    dir.resize(sep + 1);
    return dir + L"KEY.ini";
}

constexpr size_t kPresetBytes = 39;

// ジョイスティック 0 / 1（= PAD1 / PAD2）の、いまの状態: ボタン（bit0-15）と、スティックの向き（bit16-19: 上・下・左・右）。
// スティックは、軸の全幅の中心から 3/4 倒したら「倒した」、1/3 まで戻ったら「離した」（ゆらぎで、勝手に入らないように）。
// 読み取りに失敗したときは、前回の状態のまま（0 にしない）。
// XInput（Xbox 系）のコントローラーの、トリガーと右スティック。ゲームは、この軸を見ない（ControllsFix の mod が、ボタンの11〜16に見せる）。
// 標準のボタン（A/B/X/Y/LB/RB/Back/Start/スティック押し込み）は、winmm が、ゲームと同じ番号で返す。
struct XState { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XState*);
XInputGetStateFn LoadXInput()
{
    static XInputGetStateFn fn = nullptr;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (m == nullptr) { m = LoadLibraryA("xinput9_1_0.dll"); }
        if (m != nullptr) { fn = reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState")); }
    }
    return fn;
}

uint32_t ReadXExtra(int user, uint32_t prev)
{
    XInputGetStateFn fn = LoadXInput();
    XState st = {};
    if (fn == nullptr || fn(static_cast<DWORD>(user), &st) != ERROR_SUCCESS) { return 0; }
    auto held = [&](uint32_t bit, int v, int on, int off) { return v > on || (v > off && (prev & bit) != 0); };
    uint32_t bits = 0;
    if (held(1u << 0, st.lt, 190, 80)) { bits |= 1u << 0; }
    if (held(1u << 1, st.rt, 190, 80)) { bits |= 1u << 1; }
    if (held(1u << 2, st.ry, 24000, 10800)) { bits |= 1u << 2; }
    if (held(1u << 3, -st.ry, 24000, 10800)) { bits |= 1u << 3; }
    if (held(1u << 4, -st.rx, 24000, 10800)) { bits |= 1u << 4; }
    if (held(1u << 5, st.rx, 24000, 10800)) { bits |= 1u << 5; }
    return bits;
}

struct AxisRange { bool ok = false; DWORD lo = 0, hi = 65535; };

AxisRange RangeOf(int id, bool yAxis)
{
    static AxisRange cache[16][2];
    if (id < 0 || id >= 16) { static AxisRange none; return none; }
    AxisRange& r = cache[id][yAxis ? 1 : 0];
    if (!r.ok)
    {
        JOYCAPSW caps = {};
        if (joyGetDevCapsW(static_cast<UINT_PTR>(id), &caps, sizeof(caps)) == JOYERR_NOERROR)
        {
            r.lo = yAxis ? caps.wYmin : caps.wXmin;
            r.hi = yAxis ? caps.wYmax : caps.wXmax;
            r.ok = r.hi > r.lo;
        }
        if (!r.ok) { r.lo = 0; r.hi = 65535; }
    }
    return r;
}

// 軸の位置を、-1（最小）〜 +1（最大）で
float AxisDist(int id, bool yAxis, DWORD pos)
{
    const AxisRange r = RangeOf(id, yAxis);
    const float span = static_cast<float>(r.hi - r.lo);
    if (span <= 0.0f) { return 0.0f; }
    float frac = (static_cast<float>(pos) - static_cast<float>(r.lo)) / span;
    if (frac < 0.0f) { frac = 0.0f; } else if (frac > 1.0f) { frac = 1.0f; }
    return (frac - 0.5f) * 2.0f;
}

// ゲームは、つながっているパッドを、見つかった順に PAD1・PAD2 と数える（Windows の番号 0 が空いていても、先頭が PAD1）。
// ここでも同じに数える: ordinal（0 = PAD1, 1 = PAD2）を、Windows の番号に直す。
int WinmmIdOfOrdinal(int ordinal)
{
    // 毎フレーム呼ばれるので、探した結果を、1秒間、覚えておく（探すたびに、16台分を問い合わせると、重い）
    static int cache[2] = {-2, -2};
    static DWORD cachedAt = 0;
    const DWORD nowMs = GetTickCount();
    if (ordinal >= 0 && ordinal < 2 && cache[ordinal] != -2 && nowMs - cachedAt < 1000) { return cache[ordinal]; }
    if (ordinal >= 0 && ordinal < 2 && nowMs - cachedAt >= 1000) { cache[0] = cache[1] = -2; cachedAt = nowMs; }
    const int found = [&]() -> int {
    int n = 0;
    for (int wid = 0; wid < 16; ++wid)
    {
        JOYINFOEX probe = {};
        probe.dwSize = sizeof(probe);
        probe.dwFlags = JOY_RETURNBUTTONS;
        if (joyGetPosEx(static_cast<UINT>(wid), &probe) == JOYERR_NOERROR)
        {
            if (n == ordinal) { return wid; }
            ++n;
        }
    }
    return -1;
    }();
    if (ordinal >= 0 && ordinal < 2) { cache[ordinal] = found; }
    return found;
}

uint32_t ReadPad(int ordinal, uint32_t prev)
{
    const int id = WinmmIdOfOrdinal(ordinal);
    if (id < 0)
    {
        // Windows の標準経路（winmm）に見えないパッド（XInput だけのもの）: XInput から、winmm と同じ番号・向きの形に直して返す。
        // （マルチメニューは XInput を直接読むので動くのに、ゲームの操作には効かない、という食い違いをなくす）
        XInputGetStateFn xfn = LoadXInput();
        XState xs = {};
        if (xfn == nullptr || ordinal < 0 || ordinal > 1 || xfn(static_cast<DWORD>(ordinal), &xs) != ERROR_SUCCESS) { return prev; }
        uint32_t xb = 0;
        const WORD w = xs.buttons;
        if (w & 0x1000) { xb |= 1u << 0; }   // A
        if (w & 0x2000) { xb |= 1u << 1; }   // B
        if (w & 0x4000) { xb |= 1u << 2; }   // X
        if (w & 0x8000) { xb |= 1u << 3; }   // Y
        if (w & 0x0100) { xb |= 1u << 4; }   // LB
        if (w & 0x0200) { xb |= 1u << 5; }   // RB
        if (w & 0x0020) { xb |= 1u << 6; }   // Back
        if (w & 0x0010) { xb |= 1u << 7; }   // Start
        if (w & 0x0040) { xb |= 1u << 8; }   // 左スティック押し込み
        if (w & 0x0080) { xb |= 1u << 9; }   // 右スティック押し込み
        auto xheld = [&](uint32_t bit, int v) { return v > 24000 || (v > 10800 && (prev & bit) != 0); };
        if ((w & 0x0001) || xheld(1u << 16, xs.ly)) { xb |= 1u << 16; }    // 上
        if ((w & 0x0002) || xheld(1u << 17, -xs.ly)) { xb |= 1u << 17; }   // 下
        if ((w & 0x0004) || xheld(1u << 18, -xs.lx)) { xb |= 1u << 18; }   // 左
        if ((w & 0x0008) || xheld(1u << 19, xs.lx)) { xb |= 1u << 19; }    // 右
        return xb;
    }
    JOYINFOEX ji = {};
    ji.dwSize = sizeof(ji);
    ji.dwFlags = JOY_RETURNBUTTONS | JOY_RETURNX | JOY_RETURNY | JOY_RETURNPOV;
    if (joyGetPosEx(static_cast<UINT>(id), &ji) != JOYERR_NOERROR) { return prev; }
    uint32_t bits = ji.dwButtons & 0xFFFFu;
    const float dy = AxisDist(id, true, ji.dwYpos);
    const float dx = AxisDist(id, false, ji.dwXpos);
    auto held = [&](uint32_t bit, float d) { return d > 0.75f || (d > 0.33f && (prev & bit) != 0); };
    if (held(1u << 16, -dy)) { bits |= 1u << 16; }   // 上
    if (held(1u << 17, dy)) { bits |= 1u << 17; }    // 下
    if (held(1u << 18, -dx)) { bits |= 1u << 18; }   // 左
    if (held(1u << 19, dx)) { bits |= 1u << 19; }    // 右
    // 十字キー（ハット）: Xbox 系のパッドは、十字キーを、軸ではなく、ハット（角度 × 100、中央 = 65535）で返す
    const DWORD pov = ji.dwPOV;
    if (pov != JOY_POVCENTERED && (pov & 0xFFFFu) != 0xFFFFu)
    {
        if (pov >= 31500 || pov <= 4500) { bits |= 1u << 16; }   // 上（斜めを含む）
        if (pov >= 4500 && pov <= 13500) { bits |= 1u << 19; }   // 右
        if (pov >= 13500 && pov <= 22500) { bits |= 1u << 17; }  // 下
        if (pov >= 22500 && pov <= 31500) { bits |= 1u << 18; }  // 左
    }
    return bits;
}
}

Binding KeyConfig::Get(int player, int slot) const
{
    const size_t o = static_cast<size_t>(Selected()) * kPresetBytes + static_cast<size_t>(player * kSlots + slot) * 2;
    Binding b;
    b.device = raw[o];
    b.code = raw[o + 1];
    return b;
}

void KeyConfig::Set(int player, int slot, Binding b)
{
    // 1つの割り当ては、1か所だけ（同じものが、同じ設定の中に、ほかにあれば、そちらを空にする）
    const size_t base = static_cast<size_t>(Selected()) * kPresetBytes;
    if (b.code != 0)
    {
        for (int i = 0; i < 16; ++i)
        {
            const size_t o = base + static_cast<size_t>(i) * 2;
            if (raw[o] == b.device && raw[o + 1] == b.code) { raw[o] = 0; raw[o + 1] = 0; }
        }
    }
    const size_t o = base + static_cast<size_t>(player * kSlots + slot) * 2;
    raw[o] = b.code != 0 ? b.device : 0;
    raw[o + 1] = b.code;
}

bool Load(KeyConfig* out)
{
    if (out == nullptr) { return false; }
    const std::wstring path = KeyIniPath();
    if (path.empty()) { return false; }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD got = 0;
    KeyConfig cfg;
    const BOOL ok = ReadFile(h, cfg.raw.data(), static_cast<DWORD>(cfg.raw.size()), &got, nullptr);
    CloseHandle(h);
    if (!ok || got < cfg.raw.size()) { return false; }
    *out = cfg;
    return true;
}

bool Save(const KeyConfig& cfg)
{
    const std::wstring path = KeyIniPath();
    if (path.empty()) { return false; }
    const std::wstring backup = path + L".bak_mod";
    if (GetFileAttributesW(backup.c_str()) == INVALID_FILE_ATTRIBUTES) { CopyFileW(path.c_str(), backup.c_str(), TRUE); }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD put = 0;
    const BOOL ok = WriteFile(h, cfg.raw.data(), static_cast<DWORD>(cfg.raw.size()), &put, nullptr);
    CloseHandle(h);
    return ok && put == cfg.raw.size();
}

std::string Describe(Binding b)
{
    if (b.code == 0) { return "-"; }
    if (b.device == 0) { return netplay::options::keybinds::DisplayNameForDik(b.code); }
    char buf[48] = {};
    const int pad = b.device == 2 ? 2 : 1;
    if (b.code >= 1 && b.code <= 16) { std::snprintf(buf, sizeof(buf), "PAD%d Button %d", pad, static_cast<int>(b.code)); }
    else
    {
        const char* dir = b.code == 17 ? "Up" : b.code == 18 ? "Down" : b.code == 19 ? "Left" : b.code == 20 ? "Right" : "?";
        std::snprintf(buf, sizeof(buf), "PAD%d Stick %s", pad, dir);
    }
    return buf;
}

namespace
{
std::wstring ModIniPath()
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&ModIniPath), &self)) { return L""; }
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { return L""; }
    std::wstring dir(path, n);
    const size_t sep = dir.find_last_of(L"\\/");
    if (sep == std::wstring::npos) { return L""; }
    dir.resize(sep + 1);
    return dir + EFZ_MOD_NAME_W L".ini";
}

Binding g_activePad[2][8];
bool g_activePadAny = false;
bool g_synthInstalled = false;
uint32_t g_polledPad[2] = {0, 0}, g_polledX[2] = {0, 0};

bool PadHeldNow(const Binding& b)
{
    if (b.device < 1 || b.device > 2 || b.code == 0) { return false; }
    const int o = b.device - 1;
    if (b.code >= 1 && b.code <= 16)
    {
        if ((g_polledPad[o] & (1u << (b.code - 1))) != 0) { return true; }
        if (b.code >= 11 && (g_polledX[o] & (1u << (b.code - 11))) != 0) { return true; }   // トリガー・右スティック（ControllsFix の番号）
        return false;
    }
    if (b.code >= 17 && b.code <= 20) { return (g_polledPad[o] & (1u << (16 + b.code - 17))) != 0; }
    return false;
}
}

bool LoadPadMap(PadMap* out)
{
    if (out == nullptr) { return false; }
    const std::wstring path = ModIniPath();
    *out = PadMap();
    if (path.empty()) { return false; }
    for (int p = 0; p < 2; ++p)
    {
        for (int s = 0; s < 8; ++s)
        {
            wchar_t key[16] = {};
            std::swprintf(key, 16, L"P%d_%d", p + 1, s);
            wchar_t val[32] = {};
            GetPrivateProfileStringW(L"PadBindings", key, L"", val, 32, path.c_str());
            int d = 0, c = 0;
            if (std::swscanf(val, L"%d:%d", &d, &c) == 2 && d >= 1 && d <= 2 && c >= 1 && c <= 20)
            {
                out->b[p][s].device = static_cast<uint8_t>(d);
                out->b[p][s].code = static_cast<uint8_t>(c);
            }
        }
    }
    return true;
}

bool SavePadMap(const PadMap& map)
{
    const std::wstring path = ModIniPath();
    if (path.empty()) { return false; }
    bool ok = true;
    for (int p = 0; p < 2; ++p)
    {
        for (int s = 0; s < 8; ++s)
        {
            wchar_t key[16] = {};
            std::swprintf(key, 16, L"P%d_%d", p + 1, s);
            wchar_t val[32] = {};
            const Binding& b = map.b[p][s];
            if (b.code != 0) { std::swprintf(val, 32, L"%d:%d", static_cast<int>(b.device), static_cast<int>(b.code)); }
            if (!WritePrivateProfileStringW(L"PadBindings", key, b.code != 0 ? val : L"", path.c_str())) { ok = false; }
        }
    }
    if (g_synthInstalled) { RefreshSynthKeys(); }
    return ok;
}

int AnyInputSource()
{
    // Only input given to this game counts: keys typed in another window do not.
    {
        DWORD fgPid = 0;
        const HWND fg = GetForegroundWindow();
        if (fg == nullptr) { return 0; }
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid != GetCurrentProcessId()) { return 0; }
    }
    // VK 0xE0 and above are IME / OEM special keys (a Japanese keyboard's half/full-width key reads as held): not typing.
    for (int vk = 8; vk < 0xE0; ++vk)
    {
        if (vk == VK_NUMLOCK || vk == VK_CAPITAL || vk == VK_SCROLL) { continue; }   // state keys, not "held down"
        if ((GetAsyncKeyState(vk) & 0x8000) != 0) { return (vk << 8) | 1; }
    }
    for (int o = 0; o < 2; ++o)
    {
        if (ReadPad(o, 0) != 0) { return (o << 8) | 2; }
        if (ReadXExtra(o, 0) != 0) { return (o << 8) | 3; }
    }
    return 0;
}

bool AnyInputActive() { return AnyInputSource() != 0; }

void SetActivePadMap(const PadMap& map)
{
    bool any = false;
    for (int p = 0; p < 2; ++p) { for (int s = 0; s < 8; ++s) { g_activePad[p][s] = map.b[p][s]; if (map.b[p][s].code != 0) { any = true; } } }
    g_activePadAny = any;
    if (g_synthInstalled) { RefreshSynthKeys(); }
}

uint32_t BoundPadButtons()
{
    static std::atomic<uint32_t> s_mask{0};
    static std::atomic<ULONGLONG> s_at{0};
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG at = s_at.load();
    if (at != 0 && now - at < 1000) { return s_mask.load(); }
    s_at = now;
    uint32_t mask = 0;
    auto add = [&](Binding b) { if (b.device != 0 && b.code >= 1 && b.code <= 16) { mask |= 1u << (b.code - 1); } };
    KeyConfig cfg;
    if (Load(&cfg)) { for (int p = 0; p < 2; ++p) { for (int s = 0; s < kSlots; ++s) { add(cfg.Get(p, s)); } } }
    for (int p = 0; p < 2; ++p) { for (int s = 0; s < 8; ++s) { add(g_activePad[p][s]); } }
    s_mask = mask;
    return mask;
}

namespace
{
// ゲームの入力に割り当ててあるもの（1 秒おきに読み直す）: キーボードの走査コードと、パッドのボタン番号（KEY.ini / [PadBindings]）
std::atomic<uint8_t> g_boundDik[16], g_boundPadIni[16], g_boundPadLayer[16];
std::atomic<ULONGLONG> g_boundAt{0};
void RefreshBound()
{
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG at = g_boundAt.load();
    if (at != 0 && now - at < 1000) { return; }
    g_boundAt = now;
    KeyConfig cfg;
    const bool ok = Load(&cfg);
    for (int p = 0; p < 2; ++p)
    {
        for (int s = 0; s < kSlots; ++s)
        {
            const Binding b = ok ? cfg.Get(p, s) : Binding{};
            g_boundDik[p * 8 + s] = b.device == 0 ? b.code : static_cast<uint8_t>(0);
            g_boundPadIni[p * 8 + s] = b.device != 0 ? b.code : static_cast<uint8_t>(0);
            g_boundPadLayer[p * 8 + s] = g_activePad[p][s].device != 0 ? g_activePad[p][s].code : static_cast<uint8_t>(0);
        }
    }
}
}

int BoundKeyboardSlot(int dik)
{
    if (dik <= 0 || dik > 255) { return -1; }
    RefreshBound();
    for (int i = 0; i < 16; ++i) { if (g_boundDik[i].load() == static_cast<uint8_t>(dik)) { return i; } }
    return -1;
}

void BoundKeyboardKeys(uint8_t* out16)
{
    if (out16 == nullptr) { return; }
    RefreshBound();
    for (int i = 0; i < 16; ++i) { out16[i] = g_boundDik[i].load(); }
}

int BoundPadSlot(int code)
{
    if (code < 1 || code > 16) { return -1; }
    RefreshBound();
    for (int i = 0; i < 16; ++i) { if (g_boundPadIni[i].load() == static_cast<uint8_t>(code) || g_boundPadLayer[i].load() == static_cast<uint8_t>(code)) { return i; } }
    return -1;
}

void ApplyPadLayer(void* gameSystem)
{
    if (gameSystem == nullptr || !g_activePadAny) { return; }
    for (int o = 0; o < 2; ++o)
    {
        g_polledPad[o] = ReadPad(o, g_polledPad[o]);
        g_polledX[o] = ReadXExtra(o, g_polledX[o]);
    }
    __try
    {
        volatile uint8_t* const g = reinterpret_cast<volatile uint8_t*>(gameSystem);
        for (int p = 0; p < 2; ++p)
        {
            const bool up = PadHeldNow(g_activePad[p][0]), down = PadHeldNow(g_activePad[p][1]);
            const bool left = PadHeldNow(g_activePad[p][2]), right = PadHeldNow(g_activePad[p][3]);
            // 方向: 横 = 0x0C(1P)/0x0D(2P)、縦 = 0x0E/0x0F。+1 = 右・下、-1 = 左・上。キーボードが先に入っていれば、そちらのまま
            if (g[0x0C + p] == 0) { if (right && !left) { g[0x0C + p] = 1; } else if (left && !right) { g[0x0C + p] = 0xFF; } }
            if (g[0x0E + p] == 0) { if (down && !up) { g[0x0E + p] = 1; } else if (up && !down) { g[0x0E + p] = 0xFF; } }
            // ボタン A/B/C/D: 処理済み = 0x10 + 2*i + p、押している間の値 = 0x18 + 8*i + 4*p
            for (int i = 0; i < 4; ++i)
            {
                if (PadHeldNow(g_activePad[p][4 + i]))
                {
                    g[0x10 + 2 * i + p] = 1;
                    g[0x18 + 8 * i + 4 * p] = 1;
                }
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

uint8_t ReservedDik(int player, int slot) { return static_cast<uint8_t>(0x64 + player * 8 + slot); }
bool IsReservedDik(uint8_t code) { return code >= 0x64 && code <= 0x73; }

namespace
{
uint8_t g_synthDik[2][8] = {};
using GetDeviceStateFn = HRESULT(WINAPI*)(void*, DWORD, LPVOID);
GetDeviceStateFn g_origGetDeviceState = nullptr;

void (*g_synthLog)(int, int, int, bool) = nullptr;

// フックは、DirectInput の機器の「クラス共通」の関数表に入れているので、同じプロセスの、ほかの mod（トレモなど）が作った
// キーボードの機器の読み取りも、ここを通る。パッドの押下を足すのは、ゲーム自身のキーボードの機器だけ（ほかの機器は、素通し）
uintptr_t g_gameKeyboardDevice = 0;
uintptr_t g_inputManager = 0;                 // +0x1EC / +0x1F0 = PAD1 / PAD2 の機器
std::atomic<bool> g_maskLocal{false};
std::atomic<bool> g_maskTrial{false};         // コンボトライアルの一覧が開いている間（対戦画面でも、キャラが動かないように）
std::atomic<uint32_t> g_pressUntil{0};
std::atomic<bool> g_localUp{false}, g_localDown{false}, g_localOk{false};
std::atomic<uint32_t> g_localAtTick{0};       // 控えを最後に更新した時刻（ゲームがキーボードを読んだ時刻）

// コンボトライアルのお手本（1P の入力の、記録と再生）
constexpr size_t kTapeMax = 64 * 5 * 40;      // 約40秒（ゲームは、1フレームに5回、キーボードを読む。実機で数えた）
std::mutex g_tapeMutex;
std::vector<uint8_t> g_tapeRec, g_tapePlay, g_tapePlay2;   // g_tapePlay2 = 相手（2P）の入力。空でもよい
size_t g_tapePos = 0;
bool g_tapeRecording = false, g_tapeOverflow = false;
std::atomic<bool> g_tapePlaying{false};
std::atomic<uint8_t> g_tapeRealBits{0};
std::atomic<uint32_t> g_keyboardReads{0};

// お手本の再生の間だけの、割り当ての差し替え。
// ゲームは、1つの項目に、キーボードかパッドの、どちらか1つしか持てない（KEY.ini）。お手本は、キーボードのキーを押した形で再生するので、
// パッドに置いた項目（攻撃だけパッド、など）や、空の項目があると、そのままでは再生できない。
// そこで、再生の間だけ、ゲームの中の割り当ての表の、その項目を、予約のキー（F13〜）に書き替え、終わったら元に戻す（KEY.ini には、触らない）。
// 表の場所は、入力マネージャー +0x1C0: 2 バイト × 16（下位 = コード、上位 = 機器。1P の 右 左 下 上 A B C D、続けて 2P。パッドのボタンは 0 から数える）。
// 実機（Revival 1.02h）のメモリを、KEY.ini の中身と見比べて、見つけた（2026-12-26）。表が KEY.ini と食い違うときは、書き替えない。
constexpr uintptr_t kOffLiveBindings = 0x1C0;
uint8_t g_playDik[2][8] = {};                 // 再生で押すキー（割り当てのキー、または、予約のキー）
Binding g_playPadOrig[8];                     // 書き替えた 1P の項目の、元のパッドの割り当て（再生を止めるボタンを読む用）
uint16_t g_playSaved[16] = {};                // 書き替える前の、表の中身
uint32_t g_playPatched = 0;                   // 書き替えた項目: bit (player * 8 + slot)
int LiveIndex(int player, int slot) { return player * 8 + (slot < 4 ? 3 - slot : slot); }

bool ReadLiveBindings(uint16_t* out)
{
    if (g_inputManager == 0) { return false; }
    __try { std::memcpy(out, reinterpret_cast<const void*>(g_inputManager + kOffLiveBindings), 16 * sizeof(uint16_t)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

bool WriteLiveBinding(int index, uint16_t value)
{
    if (g_inputManager == 0 || index < 0 || index >= 16) { return false; }
    __try { *reinterpret_cast<volatile uint16_t*>(g_inputManager + kOffLiveBindings + static_cast<uintptr_t>(index) * 2) = value; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

// ゲームの中の表が、KEY.ini（選んでいる設定）と、16 個とも同じか。同じときだけ、場所と並びを信用して、書き替える
bool LiveBindingsMatch(const KeyConfig& cfg, uint16_t* live)
{
    if (!ReadLiveBindings(live)) { return false; }
    for (int p = 0; p < 2; ++p)
    {
        for (int s = 0; s < 8; ++s)
        {
            // キーボード（機器 0）は、コードまで同じこと。パッドは、機器の番号だけを見る（表の中のパッドのコードは、KEY.ini と数え方が違う: ボタン 1 が 0）
            const Binding b = cfg.Get(p, s);
            const uint16_t v = live[LiveIndex(p, s)];
            if ((v >> 8) != b.device) { return false; }
            if (b.device == 0 && (v & 0xFF) != b.code) { return false; }
        }
    }
    return true;
}

// 再生で押すキーを決める。足りない項目は、表を書き替える。1P の方向と A B C がそろわなければ、false（g_tapeMutex の中から呼ぶ）
bool BeginPlayKeysLocked(bool withP2)
{
    std::memcpy(g_playDik, g_synthDik, sizeof(g_playDik));
    for (Binding& b : g_playPadOrig) { b = Binding(); }
    g_playPatched = 0;
    bool missing = false;
    for (int p = 0; p < (withP2 ? 2 : 1); ++p) { for (int s = 0; s < 7; ++s) { if (g_playDik[p][s] == 0) { missing = true; } } }
    if (missing)
    {
        KeyConfig cfg;
        uint16_t live[16] = {};
        if (Load(&cfg) && LiveBindingsMatch(cfg, live))
        {
            std::memcpy(g_playSaved, live, sizeof(g_playSaved));
            for (int p = 0; p < (withP2 ? 2 : 1); ++p)
            {
                for (int s = 0; s < 8; ++s)
                {
                    if (g_playDik[p][s] != 0) { continue; }
                    const uint8_t dik = ReservedDik(p, s);
                    if (!WriteLiveBinding(LiveIndex(p, s), dik)) { continue; }
                    g_playDik[p][s] = dik;
                    g_playPatched |= 1u << (p * 8 + s);
                    if (p == 0) { g_playPadOrig[s] = cfg.Get(p, s); }
                }
            }
        }
    }
    for (int s = 0; s < 7; ++s) { if (g_playDik[0][s] == 0) { return false; } }
    return true;
}

// 書き替えた項目を、元に戻す（g_tapeMutex の中から呼ぶ）
void EndPlayKeysLocked()
{
    for (int i = 0; i < 16; ++i)
    {
        const int p = i / 8, s = i % 8;
        if ((g_playPatched & (1u << i)) != 0) { WriteLiveBinding(LiveIndex(p, s), g_playSaved[LiveIndex(p, s)]); }
    }
    g_playPatched = 0;
}

// ゲームのキーボードの読み取りの最後に: 1P のメニュー用のキーを控え、止めているときは、全部を消し、決定の合成だけを残す
void FinishKeyboardState(uint8_t* keys)
{
    auto held = [&](int slot) { const uint8_t d = g_synthDik[0][slot]; return d != 0 && (keys[d] & 0x80) != 0; };
    g_localUp = held(0) || held(2);
    g_localDown = held(1) || held(3);
    g_localOk = held(4);
    g_localAtTick = GetTickCount();
    uint8_t realBits = 0;
    for (int s = 0; s < 8; ++s) { if (held(s)) { realBits = static_cast<uint8_t>(realBits | (1u << s)); } }
    g_tapeRealBits = realBits;
    ++g_keyboardReads;
    const bool masked = g_maskLocal.load() || g_maskTrial.load();
    if (masked) { std::memset(keys, 0, 256); }
    {
        std::lock_guard<std::mutex> lock(g_tapeMutex);
        if (g_tapePlaying.load())
        {
            // 再生: この PC の入力は、全部消して、記録の1コマを、1P のキーとして置く
            std::memset(keys, 0, 256);
            if ((g_playPatched & 0xF0u) != 0)
            {
                // パッドに置いてある攻撃ボタン（再生の間は、ゲームには届かない）: 押したら再生を止められるように、ここで読む（数回に1回）
                static uint8_t s_padBits = 0;
                if ((g_tapePos & 3u) == 0)
                {
                    for (int o = 0; o < 2; ++o) { g_polledPad[o] = ReadPad(o, g_polledPad[o]); g_polledX[o] = ReadXExtra(o, g_polledX[o]); }
                    s_padBits = 0;
                    for (int s = 4; s < 8; ++s) { if (PadHeldNow(g_playPadOrig[s])) { s_padBits = static_cast<uint8_t>(s_padBits | (1u << s)); } }
                }
                g_tapeRealBits = static_cast<uint8_t>(realBits | s_padBits);
            }
            if (g_tapePos < g_tapePlay.size())
            {
                const uint8_t b = g_tapePlay[g_tapePos++];
                for (int s = 0; s < 8; ++s) { const uint8_t d = g_playDik[0][s]; if (d != 0 && ((b >> s) & 1u) != 0) { keys[d] = 0x80; } }
                if (g_tapePos - 1 < g_tapePlay2.size())
                {
                    // 相手（2P）の入力（位置を合わせるために歩く・跳ぶ、など）。押せるキーが無いボタンは、押せない
                    const uint8_t b2 = g_tapePlay2[g_tapePos - 1];
                    for (int s = 0; s < 8; ++s) { const uint8_t d = g_playDik[1][s]; if (d != 0 && ((b2 >> s) & 1u) != 0) { keys[d] = 0x80; } }
                }
            }
            if (g_tapePos >= g_tapePlay.size()) { g_tapePlaying = false; EndPlayKeysLocked(); }
            return;
        }
        if (g_tapeRecording)
        {
            if (g_tapeRec.size() < kTapeMax) { g_tapeRec.push_back(masked ? static_cast<uint8_t>(0) : realBits); }
            else { g_tapeRecording = false; g_tapeOverflow = true; }
        }
    }
    const uint32_t until = g_pressUntil.load();
    if (until != 0)
    {
        if (static_cast<int32_t>(until - GetTickCount()) > 0) { if (g_synthDik[0][4] != 0) { keys[g_synthDik[0][4]] = 0x80; } }
        else { g_pressUntil = 0; }
    }
}

// パッドの機器を、ゲームが直接読むとき: 止めている間は、ボタンだけを消す（リザルト画面を閉じるのは、ボタンだけ）
void MaskPadState(uintptr_t self, DWORD cb, void* data)
{
    if (!(g_maskLocal.load() || g_maskTrial.load()) || g_inputManager == 0 || (cb != 80 && cb != 272)) { return; }
    uintptr_t pad1 = 0, pad2 = 0;
    __try
    {
        pad1 = *reinterpret_cast<const volatile uintptr_t*>(g_inputManager + 0x1EC);
        pad2 = *reinterpret_cast<const volatile uintptr_t*>(g_inputManager + 0x1F0);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (self != 0 && (self == pad1 || self == pad2)) { std::memset(static_cast<uint8_t*>(data) + 48, 0, cb == 80 ? 32 : 128); }
}

void (*g_escFilter)(uint8_t*) = nullptr;
bool (*g_escBlocked)() = nullptr;

// 試験用（ふだんは無効）: EFZ_TEST_ESC_FILE のファイルに「押す ms 離す ms 押す ms …」を書くと、ゲームの読み取りの中でだけ、Esc を押したことにする。
// EFZ_TEST_ESC_OFF があれば、Esc を消す処理を切る（消さないと、ゲームが終了することを確かめる対照）
std::atomic<bool> g_testEsc{false};
void AddTestEsc(uint8_t* keys)
{
    static const char* const path = std::getenv("EFZ_TEST_ESC_FILE");
    if (path == nullptr) { return; }
    static std::vector<int> s_steps;
    static size_t s_at = 0;
    static ULONGLONG s_until = 0, s_nextLook = 0;
    const ULONGLONG now = GetTickCount64();
    if (s_at < s_steps.size() && now >= s_until) { if (++s_at < s_steps.size()) { s_until = now + static_cast<ULONGLONG>(s_steps[s_at]); } }
    if (s_at >= s_steps.size() && now >= s_nextLook)
    {
        s_nextLook = now + 50;
        s_steps.clear(); s_at = 0;
        std::ifstream in(path);
        for (int ms = 0; in >> ms;) { s_steps.push_back(ms); }
        in.close();
        if (!s_steps.empty()) { s_until = now + static_cast<ULONGLONG>(s_steps[0]); DeleteFileA(path); }
    }
    g_testEsc = s_at < s_steps.size() && s_at % 2 == 0;
    if (g_testEsc.load()) { keys[1] = 0x80; }
}

}
bool TestEscOff();
namespace
{
void HandleRealEsc(uint8_t* keys)
{
    AddTestEsc(keys);
    if (g_escFilter != nullptr && !TestEscOff()) { g_escFilter(keys); }
}

HRESULT WINAPI HookedGetDeviceState(void* self, DWORD cb, LPVOID data)
{
    HRESULT hr = g_origGetDeviceState(self, cb, data);
    if (FAILED(hr) && cb == 256 && data != nullptr && reinterpret_cast<uintptr_t>(self) == g_gameKeyboardDevice && g_tapePlaying.load())
    {
        // 窓が前面でないと、DirectInput はキーボードの読み取りを断る。お手本の再生中は、空の状態に、記録の入力を置いて、
        // 成功として返す（窓を離れても、再生が途中で止まらない）
        std::memset(data, 0, 256);
        hr = S_OK;
    }
    // 本物の Esc だけを見る（パッドの B から足す Esc より前。パッドが無くても、通る）
    if (SUCCEEDED(hr) && cb == 256 && data != nullptr && reinterpret_cast<uintptr_t>(self) == g_gameKeyboardDevice) { HandleRealEsc(static_cast<uint8_t*>(data)); }
    if (SUCCEEDED(hr) && cb == 256 && data != nullptr && g_activePadAny && reinterpret_cast<uintptr_t>(self) == g_gameKeyboardDevice)
    {
        for (int o = 0; o < 2; ++o)
        {
            g_polledPad[o] = ReadPad(o, g_polledPad[o]);
            g_polledX[o] = ReadXExtra(o, g_polledX[o]);
        }
        uint8_t* const keys = static_cast<uint8_t*>(data);
        for (int p = 0; p < 2; ++p)
        {
            for (int s = 0; s < 8; ++s)
            {
                const uint8_t dik = g_synthDik[p][s];
                const bool held = dik != 0 && PadHeldNow(g_activePad[p][s]);
                if (held) { keys[dik] = 0x80; }
                static bool s_prevHeld[2][8] = {};
                static int s_logged = 0;
                if (held != s_prevHeld[p][s] && s_logged < 300)
                {
                    ++s_logged;
                    if (g_synthLog != nullptr) { g_synthLog(p, s, dik, held); }
                }
                s_prevHeld[p][s] = held;
            }
        }
        // メニュー（対戦中以外）では、パッドの B（ボタン 2）を、「中」（取り消し）としても扱う。割り当てを、A→X→Y→B の順で設定すると、「中」が X、SP が B になり、B で戻れなくなるため。
        // 対戦中（画面の番号 3）は、割り当てのとおり（B = SP など）。
        {
            uint8_t idxMenu = 0xFF;
            __try { idxMenu = *reinterpret_cast<const volatile uint8_t*>(0x00790148); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            Binding padB;
            padB.device = 1;
            padB.code = 2;
            const uint8_t cancelDik = g_synthDik[0][5];
            if (idxMenu != 3 && cancelDik != 0 && PadHeldNow(padB)) { keys[cancelDik] = 0x80; }
        }
        // キャラ選択（画面の番号 1）の階層を、A / B の押下で数える: A で 1 段進む（決定・ステージ選択）、B で 1 段戻る。0 段（最初の状態）で B を押したときだけ、Esc を足す
        // （最初の状態では「中」では戻れず、Esc でしか戻れない。それ以外は「中」だけで、1 つ手前に戻れる）。キーボードの押下も、同じ入力から数える。
        {
            static ranked::SelectBack s_back;
            uint8_t idx = 0xFF;
            __try { idx = *reinterpret_cast<const volatile uint8_t*>(0x00790148); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            const uint8_t dikA = g_synthDik[0][4], dikB = g_synthDik[0][5];
            const bool aNow = dikA != 0 && (keys[dikA] & 0x80) != 0;
            const bool bNow = dikB != 0 && (keys[dikB] & 0x80) != 0;
            bool pressed = false;
            if (s_back.Tick(GetTickCount(), idx, aNow, bNow, g_escBlocked != nullptr && g_escBlocked(), &pressed)) { keys[0x01] = 0x80; }
            if (pressed && g_synthLog != nullptr) { g_synthLog(0, 5, 0x01, true); }
        }
    }
    if (SUCCEEDED(hr) && data != nullptr)
    {
        if (cb == 256 && reinterpret_cast<uintptr_t>(self) == g_gameKeyboardDevice) { FinishKeyboardState(static_cast<uint8_t*>(data)); }
        else { MaskPadState(reinterpret_cast<uintptr_t>(self), cb, data); }
    }
    return hr;
}
}

void MaskLocalInput(bool on) { g_maskLocal = on; }
void MaskTrialInput(bool on) { g_maskTrial = on; }
void TapeRecordStart() { std::lock_guard<std::mutex> lock(g_tapeMutex); g_tapeRec.clear(); g_tapeRecording = true; g_tapeOverflow = false; }
void TapeRecordStop() { std::lock_guard<std::mutex> lock(g_tapeMutex); g_tapeRecording = false; }
std::vector<uint8_t> TapeRecorded() { std::lock_guard<std::mutex> lock(g_tapeMutex); return g_tapeRec; }
bool TapeRecordOverflowed() { std::lock_guard<std::mutex> lock(g_tapeMutex); return g_tapeOverflow; }
namespace
{
// その人の項目（方向と A B C）を、お手本で押せるか: キーボードのキーがある。無い項目があっても、ゲームの中の表を、書き替えられる
bool CanPlayPlayer(int player)
{
    if (g_gameKeyboardDevice == 0) { return false; }
    bool all = true;
    for (int s = 0; s < 7; ++s) { if (g_synthDik[player][s] == 0) { all = false; } }
    if (all) { return true; }
    KeyConfig cfg;
    uint16_t live[16] = {};
    return Load(&cfg) && LiveBindingsMatch(cfg, live);
}
}
bool TapeCanPlay() { return CanPlayPlayer(0); }
bool TapeCanPlayP2() { return CanPlayPlayer(1); }
bool TapePlay(const std::vector<uint8_t>& frames, const std::vector<uint8_t>& framesP2)
{
    if (frames.empty() || g_gameKeyboardDevice == 0) { return false; }
    std::lock_guard<std::mutex> lock(g_tapeMutex);
    if (g_tapePlaying.load()) { g_tapePlaying = false; EndPlayKeysLocked(); }
    if (!BeginPlayKeysLocked(!framesP2.empty())) { EndPlayKeysLocked(); return false; }
    g_tapePlay = frames;
    g_tapePlay2 = framesP2;
    g_tapePos = 0;
    g_tapeRecording = false;
    g_tapePlaying = true;
    return true;
}
void TapeStop() { std::lock_guard<std::mutex> lock(g_tapeMutex); g_tapePlaying = false; EndPlayKeysLocked(); }
uint32_t TapePatchedSlots() { std::lock_guard<std::mutex> lock(g_tapeMutex); return g_playPatched; }
bool TapePlaying() { return g_tapePlaying.load(); }
uint8_t TapeRealBits() { return g_tapeRealBits.load(); }
uint32_t KeyboardReads() { return g_keyboardReads.load(); }
void PressLocalConfirm(uint32_t ms) { const uint32_t t = GetTickCount() + ms; g_pressUntil = t == 0 ? 1 : t; }
// 控えは、ゲームがキーボードを読んだときにしか更新されない。ゲームの窓が前面に無い間は、ゲームはキーボードを読まないので、
// 最後に読んだ「押されている」が、残り続ける。古い控え（0.2 秒より前）は、「押されていない」として扱う。
// （リザルト画面を残して、ゲームの更新を止めている間も、入力の処理は mod が回しているので、ゲームはキーボードを読み続ける。実機で確認済み）
uint32_t LocalMenuKeysAgeMs() { return GetTickCount() - g_localAtTick.load(); }
void LocalMenuKeys(bool* prev, bool* next, bool* ok)
{
    const bool fresh = LocalMenuKeysAgeMs() <= 200u;
    *prev = fresh && g_localUp.load();
    *next = fresh && g_localDown.load();
    *ok = fresh && g_localOk.load();
}

void RefreshSynthKeys()
{
    KeyConfig cfg;
    const bool ok = Load(&cfg);
    uint8_t table[2][8] = {};
    for (int p = 0; p < 2; ++p)
    {
        for (int s = 0; s < 8; ++s)
        {
            if (!ok) { continue; }
            const Binding k = cfg.Get(p, s);
            if (k.device == 0 && k.code != 0) { table[p][s] = k.code; }
        }
    }
    std::memcpy(g_synthDik, table, sizeof(table));
}

void SetSynthLogger(void (*fn)(int, int, int, bool)) { g_synthLog = fn; }

bool TestEscDown() { return g_testEsc.load(); }
bool TestEscOff() { static const bool off = std::getenv("EFZ_TEST_ESC_FILE") != nullptr && std::getenv("EFZ_TEST_ESC_OFF") != nullptr; return off; }

void SetEscHandler(void (*filter)(uint8_t*), bool (*blocked)()) { g_escFilter = filter; g_escBlocked = blocked; }

bool InstallKeyboardSynth(uintptr_t inputManager)
{
    if (g_synthInstalled) { return true; }
    if (inputManager == 0) { return false; }
    // 入力マネージャーの +0x1E8 が、キーボードの機器（+0x1EC / +0x1F0 が、PAD1 / PAD2）。機器は DirectInput のオブジェクトで、先頭の 4 バイトが、メソッド表（vtable）を指す。GetDeviceState は、9 番目。
    bool ok = false;
    __try
    {
        const uintptr_t device = *reinterpret_cast<const volatile uintptr_t*>(inputManager + 0x1E8);
        if (device != 0)
        {
            g_gameKeyboardDevice = device;
            g_inputManager = inputManager;
            void** const vtable = *reinterpret_cast<void***>(device);
            if (vtable != nullptr)
            {
                void** const slot = &vtable[9];
                DWORD oldProtect = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect))
                {
                    g_origGetDeviceState = reinterpret_cast<GetDeviceStateFn>(*slot);
                    *slot = reinterpret_cast<void*>(&HookedGetDeviceState);
                    DWORD ignore = 0;
                    VirtualProtect(slot, sizeof(void*), oldProtect, &ignore);
                    ok = g_origGetDeviceState != nullptr;
                }
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ok = false;
    }
    g_synthInstalled = ok;
    if (ok) { RefreshSynthKeys(); }
    return ok;
}

void PrimeCapture(CaptureState* st)
{
    if (st == nullptr) { return; }
    int dik = 0;
    while (netplay::options::keybinds::TryCaptureDik(&st->keys, &dik, nullptr)) {}   // いま押しているキーを、読み飛ばす
    st->padDown[0] = ReadPad(0, 0);
    st->padDown[1] = ReadPad(1, 0);
    st->xDown[0] = ReadXExtra(0, 0);
    st->xDown[1] = ReadXExtra(1, 0);
    st->needsControllsFix = false;
    st->blockedKey = false;
}

bool Capture(CaptureState* st, Binding* out)
{
    if (st == nullptr || out == nullptr) { return false; }
    st->blockedKey = false;
    st->needsControllsFix = false;
    int dik = 0;
    bool blocked = false;
    if (netplay::options::keybinds::TryCaptureDik(&st->keys, &dik, &blocked))
    {
        if (blocked) { st->blockedKey = true; return false; }
        out->device = 0;
        out->code = static_cast<uint8_t>(dik);
        return true;
    }
    for (int id = 0; id < 2; ++id)
    {
        const uint32_t now = ReadPad(id, st->padDown[id]);
        const uint32_t fresh = now & ~st->padDown[id];
        st->padDown[id] = now;
        if (fresh == 0) { continue; }
        for (int i = 0; i < 16; ++i)
        {
            if (fresh & (1u << i)) { out->device = static_cast<uint8_t>(id + 1); out->code = static_cast<uint8_t>(i + 1); return true; }
        }
        for (int i = 0; i < 4; ++i)
        {
            if (fresh & (1u << (16 + i))) { out->device = static_cast<uint8_t>(id + 1); out->code = static_cast<uint8_t>(17 + i); return true; }
        }
    }
    for (int user = 0; user < 2; ++user)
    {
        const uint32_t now = ReadXExtra(user, st->xDown[user]);
        const uint32_t fresh = now & ~st->xDown[user];
        st->xDown[user] = now;
        if (fresh == 0) { continue; }
        // トリガー・右スティックは、パッドの層（mod が直接 XInput を読む）が扱うので、ControllsFix が無くても、割り当てられる
        // ControllsFix の、標準の割り当て: 左トリガー=11、右トリガー=12、右スティックの 上・下・左・右 = 13〜16
        for (int i = 0; i < 6; ++i)
        {
            if (fresh & (1u << i)) { out->device = static_cast<uint8_t>(user + 1); out->code = static_cast<uint8_t>(11 + i); return true; }
        }
    }
    return false;
}
}
