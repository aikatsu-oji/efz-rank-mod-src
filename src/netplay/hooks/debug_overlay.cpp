#include "mod_version.h"
#include <cmath>
#include "netplay/core/wndproc_chain.h"
#include "netplay/hooks/debug_overlay.h"
#include "compat/overlay_reset_api.h"
#include "compat/overlay_context_scope.h"

#include "netplay/bridge/async_hosting.h"
#include "netplay/core/battle_log_menu.h"
#include "netplay/core/i18n.h"
#include "netplay/core/mod_settings.h"
#include "trial/trial_runtime.h"
#include "ranked/origin_return.h"
#include "netplay/hooks/origin_return.h"
#include "trial/command_list.h"
#include "trial/combo_trial.h"
#include "netplay/core/ranked_menu.h"
#include "netplay/core/video_player.h"
#include "netplay/core/chara_art.h"
#include "netplay/core/title_plate.h"
#include "netplay/hooks/menu_query.h"
#include "netplay/hooks/netplay_views.h"
#include "netplay/core/main_menu_cards.h"
#include "netplay_resource_ids.h"
#include "logger.h"

#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"
#include "ranked/profile_layout.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace netplay::debug_overlay
{
namespace
{
enum class ImGuiPhase { Dormant, Ready, AwaitingDevice };
ImGuiPhase g_imguiPhase = ImGuiPhase::Dormant;
bool HasImGuiContext() { return g_imguiPhase != ImGuiPhase::Dormant; }
ImGuiContext* g_context = nullptr;
DWORD g_contextThread = 0;
EfzOverlayResetGate g_resetGate;
IDirect3DDevice9* g_device = nullptr;
HWND g_hwnd = nullptr;
WNDPROC g_prevWndProc = nullptr;
HWND g_chainedHwnd = nullptr;   // g_prevWndProc を覚えた窓
bool g_panelOpen = false;

HRESULT ResetGateResult(EfzOverlayResetGate::Result result) {
    switch (result) {
    case EfzOverlayResetGate::Result::Ok: return S_OK;
    case EfzOverlayResetGate::Result::InvalidArgument: return E_INVALIDARG;
    case EfzOverlayResetGate::Result::WrongThread: return RPC_E_WRONG_THREAD;
    default: return HRESULT_FROM_WIN32(ERROR_BUSY);
    }
}

HRESULT BeforeOverlayResetImpl(void* device, uint32_t epoch) {
    EfzOverlayResetGate::Access access(g_resetGate);
    if (!access.Acquired()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    bool invalidate = false;
    const auto result = g_resetGate.BeforeReset(device, epoch, GetCurrentThreadId(), invalidate);
    if (result != EfzOverlayResetGate::Result::Ok) return ResetGateResult(result);
    if (invalidate) {
        if (!g_context || !HasImGuiContext()) return E_UNEXPECTED;
        EfzScopedImGuiContext context(g_context);
        ImGui_ImplDX9_InvalidateDeviceObjects();
        g_resetGate.DidInvalidateBackend();
    }
    return S_OK;
}

HRESULT AfterOverlayResetImpl(void* device, uint32_t epoch, uint32_t ready) {
    EfzOverlayResetGate::Access access(g_resetGate);
    if (!access.Acquired()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    if (ready > 1) return E_INVALIDARG;
    const auto result = g_resetGate.AfterReset(device, epoch, GetCurrentThreadId(), 0);
    if (result != EfzOverlayResetGate::Result::Ok) return ResetGateResult(result);
    if (!ready) return S_OK;
    if (g_resetGate.BoundDevice() == device) {
        if (!g_resetGate.BackendInvalidatedFor(device)) return HRESULT_FROM_WIN32(ERROR_BUSY);
        if (!g_context || !HasImGuiContext()) return E_UNEXPECTED;
        const HRESULT cooperative = static_cast<IDirect3DDevice9*>(device)->TestCooperativeLevel();
        if (cooperative != D3D_OK) return cooperative;
        EfzScopedImGuiContext context(g_context);
        if (!ImGui_ImplDX9_CreateDeviceObjects()) {
            ImGui_ImplDX9_InvalidateDeviceObjects();
            return E_FAIL;
        }
    }
    return ResetGateResult(g_resetGate.AfterReset(device, epoch, GetCurrentThreadId(), 1));
}

// 窓と最大化の切り替え（Alt+Enter）で画面が白くなる件の調べ用: デバイスのリセットの前後と、結果を、ログに残す
HRESULT __cdecl BeforeOverlayReset(void* device, uint32_t epoch) {
    const HRESULT hr = BeforeOverlayResetImpl(device, epoch);
    mod::Log("overlay reset: before device=%p epoch=%u hr=0x%08X thread=%lu", device, epoch, static_cast<unsigned>(hr), GetCurrentThreadId());
    return hr;
}

HRESULT __cdecl AfterOverlayReset(void* device, uint32_t epoch, uint32_t ready) {
    const HRESULT hr = AfterOverlayResetImpl(device, epoch, ready);
    mod::Log("overlay reset: after device=%p epoch=%u ready=%u hr=0x%08X", device, epoch, ready, static_cast<unsigned>(hr));
    return hr;
}

ImFont* g_badgeFont = nullptr;
constexpr float kBadgeFontPx = 22.0f;

struct RtProfileStyle
{
    const char* name;
    float fontPx;
    float cellRtPx;
    float yBiasRtPx;
};

using RtProfileDefaults = RtProfileStyle[static_cast<size_t>(RtTextProfile::Count)];
// Base set (original face: Segoe UI).
constexpr RtProfileDefaults kRtProfileDefaultsBase = {
    {"MenuHeader",      22.0f, 14.0f, 0.0f},
    {"MenuRow",         15.0f, 14.0f, 0.0f},
    {"Footer",          22.0f, 17.0f, 0.0f},
    {"BattleLogHeader", 26.0f, 14.0f, 0.0f},
    {"BattleLogRow",    21.0f,  8.0f, 0.0f},
    {"MenuSection",     13.0f, 14.0f, 0.0f},
    {"OverlayTitle",    26.0f, 20.0f, 0.0f},
    {"OverlayBody",     21.0f, 14.0f, 0.0f},
    {"OverlayHint",      23.0f, 18.0f, 0.0f},
};
// Tuned for Yu Gothic; the bundled Noto Sans JP shares it as the closest
// approximation.
constexpr RtProfileDefaults kRtProfileDefaultsJpGothic = {
    {"MenuHeader",      22.0f, 14.0f, 0.0f},
    {"MenuRow",         17.0f, 17.0f, 0.0f},
    {"Footer",          20.0f, 17.0f, 0.0f},
    {"BattleLogHeader", 24.0f, 19.0f, 0.0f},
    {"BattleLogRow",    18.0f, 13.0f, 0.0f},
    {"MenuSection",     13.0f, 14.0f, 0.0f},
    {"OverlayTitle",    24.0f, 17.0f, 0.0f},
    {"OverlayBody",     18.0f, 14.0f, 0.0f},
    {"OverlayHint",      19.0f, 21.0f, -0.2f},
};
// Tuned for MS Gothic.
constexpr RtProfileDefaults kRtProfileDefaultsMsGothic = {
    {"MenuHeader",      22.0f, 14.0f, 0.0f},
    {"MenuRow",         15.0f, 14.0f, 0.0f},
    {"Footer",          19.0f, 16.0f, 0.0f},
    {"BattleLogHeader", 25.0f, 16.0f, 0.0f},
    {"BattleLogRow",    18.0f, 12.0f, 0.0f},
    {"MenuSection",     13.0f, 14.0f, 0.0f},
    {"OverlayTitle",    26.0f, 16.0f, 0.0f},
    {"OverlayBody",     18.0f, 14.0f, 0.0f},
    {"OverlayHint",      18.0f, 18.0f, 0.0f},
};
// Tuned for Meiryo.
constexpr RtProfileDefaults kRtProfileDefaultsMeiryo = {
    {"MenuHeader",      22.0f, 14.0f, 0.0f},
    {"MenuRow",         20.0f, 13.0f, 0.0f},
    {"Footer",          22.0f, 17.0f, 0.0f},
    {"BattleLogHeader", 26.0f, 14.0f, 0.0f},
    {"BattleLogRow",    20.0f, 12.0f, 0.0f},
    {"MenuSection",     13.0f, 14.0f, 0.0f},
    {"OverlayTitle",    30.0f, 20.0f, 0.0f},
    {"OverlayBody",     24.0f, 14.0f, 0.0f},
    {"OverlayHint",      24.0f, 21.0f, 0.0f},
};
// Tuned for Arial.
constexpr RtProfileDefaults kRtProfileDefaultsArial = {
    {"MenuHeader",      22.0f, 14.0f, 0.0f},
    {"MenuRow",         15.0f, 14.0f, 0.0f},
    {"Footer",          22.0f, 17.0f, 0.0f},
    {"BattleLogHeader", 26.0f, 14.0f, 0.0f},
    {"BattleLogRow",    21.0f,  8.0f, 0.0f},
    {"MenuSection",     13.0f, 14.0f, 0.0f},
    {"OverlayTitle",    23.0f, 18.0f, 0.0f},
    {"OverlayBody",     16.0f, 14.0f, 0.0f},
    {"OverlayHint",      18.0f, 14.0f, 0.0f},
};

RtProfileStyle g_rtProfiles[static_cast<size_t>(RtTextProfile::Count)] = {
    {"MenuHeader",      22.0f, 14.0f, 0.0f},
    {"MenuRow",         15.0f, 14.0f, 0.0f},
    {"Footer",          22.0f, 17.0f, 0.0f},
    {"BattleLogHeader", 26.0f, 14.0f, 0.0f},
    {"BattleLogRow",    21.0f,  8.0f, 0.0f},
    {"MenuSection",     13.0f, 14.0f, 0.0f},
    {"OverlayTitle",    26.0f, 20.0f, 0.0f},
    {"OverlayBody",     21.0f, 14.0f, 0.0f},
    {"OverlayHint",      23.0f, 18.0f, 0.0f},
};
char g_rtAppliedFaceLabel[64] = {};
ImFont* g_rtProfileFonts[static_cast<size_t>(RtTextProfile::Count)] = {};
char g_rtJpFontPath[MAX_PATH] = {};
volatile LONG g_rtFontRebuildRequested = 0;
bool g_rtExtendedGlyphs = false;

const RtProfileStyle& RtStyleFor(RtTextProfile profile)
{
    size_t index = static_cast<size_t>(profile);
    if (index >= static_cast<size_t>(RtTextProfile::Count))
    {
        index = static_cast<size_t>(RtTextProfile::MenuRow);
    }
    return g_rtProfiles[index];
}

CRITICAL_SECTION g_rtTextLock;
bool g_rtTextLockInited = false;
std::vector<RtTextItem> g_rtTextStaging;
std::vector<RtTextItem> g_rtTextActive;
volatile LONG g_rtTextPublished = 0;
// Game thread only. 0 = no fade, 1 = fade-out, 2 = fade-in.
enum class RtFadeMode { None, Out, In };
RtFadeMode g_rtFadeMode = RtFadeMode::None;
int g_rtFadeFrame = 0;
float g_rtTextActiveBrightness = 1.0f;   // under g_rtTextLock

void EnsureRtTextLock()
{
    if (!g_rtTextLockInited)
    {
        InitializeCriticalSection(&g_rtTextLock);
        g_rtTextLockInited = true;
    }
}

// Also guards the font pointers: text is measured outside the overlay's render call.
struct RtFontLock
{
    RtFontLock()
    {
        EnsureRtTextLock();
        EnterCriticalSection(&g_rtTextLock);
    }
    ~RtFontLock()
    {
        LeaveCriticalSection(&g_rtTextLock);
    }
    RtFontLock(const RtFontLock&) = delete;
    RtFontLock& operator=(const RtFontLock&) = delete;
};

ImFont* RtFontFor(RtTextProfile profile)
{
    size_t index = static_cast<size_t>(profile);
    if (index >= static_cast<size_t>(RtTextProfile::Count))
    {
        index = static_cast<size_t>(RtTextProfile::MenuRow);
    }
    ImFont* font = g_rtProfileFonts[index];
    return (font != nullptr) ? font : g_badgeFont;
}

float RtFontPxFor(RtTextProfile profile)
{
    return RtStyleFor(profile).fontPx;
}

constexpr int kGameRtW = 640;
constexpr int kGameRtH = 480;

float g_asyncPosX = 0.5f;
float g_asyncPosY = 0.0f;
float g_asyncFontScale = 0.65f;
float g_asyncBgAlpha = 0.48f;

float g_transientTextOffsetX = 0.0f;
float g_transientTextOffsetY = 0.0f;

bool IsStbLoadableFontFile(const char* path)
{
    HANDLE file = CreateFileA(
        path, GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    uint8_t magic[4] = {};
    DWORD read = 0;
    const BOOL ok = ReadFile(file, magic, sizeof(magic), &read, nullptr);
    CloseHandle(file);
    if (!ok || read != sizeof(magic))
    {
        return false;
    }
    const bool ttf = magic[0] == 0x00 && magic[1] == 0x01 && magic[2] == 0x00 && magic[3] == 0x00;
    const bool ttcf = std::memcmp(magic, "ttcf", 4) == 0;
    const bool appleTrue = std::memcmp(magic, "true", 4) == 0;
    if (std::memcmp(magic, "OTTO", 4) == 0)
    {
        mod::Log(
            "DebugOverlay: font '%s' uses CFF outlines (OTTO) - unsupported by the "
            "built-in rasterizer, convert it to TTF outlines to use it",
            path);
        return false;
    }
    return ttf || ttcf || appleTrue;
}

std::string OverlayModuleDirectory()
{
    char modulePath[MAX_PATH] = {};
    HMODULE selfModule = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(&OverlayModuleDirectory),
        &selfModule);
    if (selfModule == nullptr || GetModuleFileNameA(selfModule, modulePath, MAX_PATH) == 0)
    {
        return {};
    }
    std::string dir(modulePath);
    const size_t slash = dir.find_last_of("\\/");
    if (slash == std::string::npos)
    {
        return {};
    }
    dir.resize(slash);
    return dir;
}

struct RtFontFace
{
    const char* label;
    const char* systemFile;
    const char* assetFile;
    bool embeddedCopy;
    bool jpCapable;
    bool fallbackEligible;
    const RtProfileStyle* profileDefaults;
};
constexpr RtFontFace kRtFontFaces[] = {
    {"Yu Gothic",      "YuGothM.ttc",  "yugothib.ttf",                  false, true,  true,  kRtProfileDefaultsJpGothic},
    {"Meiryo",         "meiryo.ttc",   "Meiryo.ttf",                    false, true,  true,  kRtProfileDefaultsMeiryo},
    {"MS Gothic",      "msgothic.ttc", nullptr,                         false, true,  true,  kRtProfileDefaultsMsGothic},
    {"Noto Sans JP",   nullptr,        "NotoSansCJKjp-Regular.ttf",     true,  true,  true,  kRtProfileDefaultsJpGothic},
    {"Segoe UI",       "segoeui.ttf",  nullptr,                         false, false, true,  kRtProfileDefaultsBase},
    {"Arial",          "arial.ttf",    nullptr,                         false, false, true,  kRtProfileDefaultsArial},
};

bool ResolveFacePath(const RtFontFace& face, char* outPath, size_t outSize)
{
    if (face.systemFile != nullptr)
    {
        char winDir[MAX_PATH] = {};
        const UINT n = GetWindowsDirectoryA(winDir, MAX_PATH);
        if (n != 0 && n < MAX_PATH)
        {
            std::snprintf(outPath, outSize, "%s\\Fonts\\%s", winDir, face.systemFile);
            if (GetFileAttributesA(outPath) != INVALID_FILE_ATTRIBUTES
                && IsStbLoadableFontFile(outPath))
            {
                return true;
            }
        }
    }
    if (face.assetFile != nullptr)
    {
        const std::string dir = OverlayModuleDirectory();
        if (!dir.empty())
        {
            std::snprintf(outPath, outSize, "%s\\assets\\fonts\\%s", dir.c_str(), face.assetFile);
            if (GetFileAttributesA(outPath) != INVALID_FILE_ATTRIBUTES
                && IsStbLoadableFontFile(outPath))
            {
                return true;
            }
        }
    }
    return false;
}

// Resource memory stays mapped, so ImGui can reference it without copying.
bool GetEmbeddedFallbackFont(void** outData, int* outSize)
{
    *outData = nullptr;
    *outSize = 0;
    HMODULE selfModule = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(&GetEmbeddedFallbackFont),
        &selfModule);
    if (selfModule == nullptr)
    {
        return false;
    }
    HRSRC resource = FindResourceA(
        selfModule, MAKEINTRESOURCEA(IDR_FONT_FALLBACK), MAKEINTRESOURCEA(10));
    if (resource == nullptr)
    {
        return false;
    }
    HGLOBAL handle = LoadResource(selfModule, resource);
    const DWORD size = SizeofResource(selfModule, resource);
    if (handle == nullptr || size == 0)
    {
        return false;
    }
    void* data = LockResource(handle);
    if (data == nullptr)
    {
        return false;
    }
    *outData = data;
    *outSize = static_cast<int>(size);
    return true;
}

// Empty outPath with a non-null return = the embedded DLL resource.
const RtFontFace* ResolveFontByLabel(
    const char* configured, char* outPath, size_t outSize, bool hasEmbedded)
{
    for (const RtFontFace& face : kRtFontFaces)
    {
        if (_stricmp(face.label, configured) == 0)
        {
            if (ResolveFacePath(face, outPath, outSize))
            {
                return &face;
            }
            if (face.embeddedCopy && hasEmbedded)
            {
                outPath[0] = '\0';
                return &face;
            }
            mod::Log(
                "DebugOverlay: configured font '%s' unavailable, falling back",
                configured);
            break;
        }
    }
    for (const RtFontFace& face : kRtFontFaces)
    {
        if (!face.fallbackEligible)
        {
            continue;
        }
        if (ResolveFacePath(face, outPath, outSize))
        {
            return &face;
        }
        if (face.embeddedCopy && hasEmbedded)
        {
            outPath[0] = '\0';
            return &face;
        }
    }
    return nullptr;
}

const RtFontFace* ResolvePrimaryFont(char* outPath, size_t outSize, bool hasEmbedded)
{
    return ResolveFontByLabel(
        netplay::mod_settings::MenuTtfFontFace().c_str(), outPath, outSize, hasEmbedded);
}

const char* ResolveJapaneseFontPath()
{
    if (g_rtJpFontPath[0] != '\0')
    {
        return g_rtJpFontPath;
    }
    char winDir[MAX_PATH] = {};
    const UINT n = GetWindowsDirectoryA(winDir, MAX_PATH);
    if (n != 0 && n < MAX_PATH)
    {
        static const char* kFaces[] = { "meiryo.ttc", "YuGothM.ttc", "yugothic.ttf", "msgothic.ttc" };
        for (const char* face : kFaces)
        {
            char path[MAX_PATH] = {};
            std::snprintf(path, sizeof(path), "%s\\Fonts\\%s", winDir, face);
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES
                && IsStbLoadableFontFile(path))
            {
                std::snprintf(g_rtJpFontPath, sizeof(g_rtJpFontPath), "%s", path);
                return g_rtJpFontPath;
            }
        }
    }

    const std::string modDir = OverlayModuleDirectory();
    if (!modDir.empty())
    {
        static const char* kBundled[] = {
            "NotoSansCJKjp-Regular.ttf",
        };
        for (const char* file : kBundled)
        {
            char path[MAX_PATH] = {};
            std::snprintf(path, sizeof(path), "%s\\assets\\fonts\\%s", modDir.c_str(), file);
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES
                && IsStbLoadableFontFile(path))
            {
                std::snprintf(g_rtJpFontPath, sizeof(g_rtJpFontPath), "%s", path);
                return g_rtJpFontPath;
            }
        }
    }
    return nullptr;
}

bool ProfileWantsJapanese(size_t profileIndex)
{
    return profileIndex == static_cast<size_t>(RtTextProfile::MenuRow)
        || profileIndex == static_cast<size_t>(RtTextProfile::Footer)
        || profileIndex == static_cast<size_t>(RtTextProfile::BattleLogRow)
        || profileIndex == static_cast<size_t>(RtTextProfile::OverlayBody);
}

void LoadRtFonts()
{
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    g_badgeFont = nullptr;
    g_rtExtendedGlyphs = false;
    for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
    {
        g_rtProfileFonts[i] = nullptr;
    }

    void* embeddedData = nullptr;
    int embeddedSize = 0;
    (void)GetEmbeddedFallbackFont(&embeddedData, &embeddedSize);

    char primaryPath[MAX_PATH] = {};
    const RtFontFace* face =
        ResolvePrimaryFont(primaryPath, sizeof(primaryPath), embeddedData != nullptr);
    if (face == nullptr)
    {
        io.Fonts->AddFontDefault();
        mod::Log("DebugOverlay: no loadable TTF found (files or embedded), using default font");
        return;
    }
    const bool primaryFromMemory = (primaryPath[0] == '\0');
    const char* path = primaryFromMemory ? nullptr : primaryPath;
    const char* faceLabel = face->label;
    const bool jpCapablePrimary = face->jpCapable;
    const RtProfileStyle* faceDefaults = face->profileDefaults;

    if (_stricmp(g_rtAppliedFaceLabel, faceLabel) != 0)
    {
        std::snprintf(g_rtAppliedFaceLabel, sizeof(g_rtAppliedFaceLabel), "%s", faceLabel);
        for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
        {
            g_rtProfiles[i] = faceDefaults[i];
        }
        mod::Log("DebugOverlay: profile defaults applied for face '%s'", faceLabel);
    }

    const char* jpPath = jpCapablePrimary ? nullptr : ResolveJapaneseFontPath();
    const bool jpFromMemory =
        !jpCapablePrimary && jpPath == nullptr && embeddedData != nullptr;
    const ImWchar* baseRanges = io.Fonts->GetGlyphRangesCyrillic();
    bool jpMergedAnywhere = false;

    // Must outlive the atlas build.
    static ImVector<ImWchar> s_translationRanges;
    s_translationRanges.clear();
    {
        ImFontGlyphRangesBuilder builder;
        for (const char* text : netplay::i18n::ActiveValues())
        {
            builder.AddText(text);
        }
        builder.AddText("\xE7\xB4\x9A\xE6\xAE\xB5\xE5\x88\x9D\xE4\xBA\x8C\xE4\xB8\x89\xE5\x9B\x9B\xE4\xBA\x94\xE5\x85\xAD\xE4\xB8\x83\xE5\x85\xAB\xE4\xB9\x9D\xE5\x8D\x81");   // 段位の表示（級・段・初・二〜十）
        {
            // お題と、コマンドリストのファイルに出てくる文字（技の名前の、珍しい漢字や記号）
            const std::string extra = trial::runtime::GlyphText();
            if (!extra.empty()) { builder.AddText(extra.c_str(), extra.c_str() + extra.size()); }
        }
        builder.BuildRanges(&s_translationRanges);
    }
    const bool haveTranslationRanges = s_translationRanges.Size > 1;

    auto mergeRanges = [&](float px, const ImWchar* ranges, const char* filePath, bool fromMemory) -> bool {
        ImFontConfig mergeConfig;
        mergeConfig.MergeMode = true;
        mergeConfig.OversampleH = 1;
        mergeConfig.OversampleV = 1;
        if (fromMemory)
        {
            mergeConfig.FontDataOwnedByAtlas = false;
            return io.Fonts->AddFontFromMemoryTTF(
                       embeddedData, embeddedSize, px, &mergeConfig, ranges)
                != nullptr;
        }
        if (filePath == nullptr)
        {
            return false;
        }
        return io.Fonts->AddFontFromFileTTF(filePath, px, &mergeConfig, ranges) != nullptr;
    };

    // 画面（バトル設定・プレイヤー一覧など）の文字は、太くて読みやすい書体にする。
    // Windows に入っている、BIZ UDPゴシック（太字）→ 游ゴシック太字 → メイリオ太字 の順。どれも無ければ、いつもの書体のまま。
    static char s_uiBoldPath[MAX_PATH] = {};
    static int s_uiBoldNo = 0;
    static bool s_uiBoldTried = false;
    if (!s_uiBoldTried)
    {
        s_uiBoldTried = true;
        char winDir[MAX_PATH] = {};
        const UINT n = GetWindowsDirectoryA(winDir, MAX_PATH);
        if (n != 0 && n < MAX_PATH)
        {
            struct Cand { const char* file; int no; };
            static const Cand kCands[] = { {"BIZ-UDGothicB.ttc", 1}, {"YuGothB.ttc", 0}, {"meiryob.ttc", 0} };
            for (const Cand& cd : kCands)
            {
                char fp[MAX_PATH] = {};
                std::snprintf(fp, sizeof(fp), "%s\\Fonts\\%s", winDir, cd.file);
                if (GetFileAttributesA(fp) != INVALID_FILE_ATTRIBUTES && IsStbLoadableFontFile(fp))
                {
                    std::snprintf(s_uiBoldPath, sizeof(s_uiBoldPath), "%s", fp);
                    s_uiBoldNo = cd.no;
                    mod::Log("DebugOverlay: UI bold face = %s (#%d)", cd.file, cd.no);
                    break;
                }
            }
        }
    }

    auto addSizedFont = [&](float px, bool wantJapanese) -> ImFont* {
        ImFont* font = nullptr;
        if (px == kBadgeFontPx && s_uiBoldPath[0] != '\0')
        {
            ImFontConfig bc;
            bc.FontNo = s_uiBoldNo;
            bc.OversampleH = 2;
            bc.OversampleV = 2;
            font = io.Fonts->AddFontFromFileTTF(s_uiBoldPath, px, &bc, baseRanges);
            if (font != nullptr)
            {
                ImFontConfig mc;
                mc.FontNo = s_uiBoldNo;
                mc.MergeMode = true;
                mc.OversampleH = 2;
                mc.OversampleV = 2;
                if (haveTranslationRanges) { (void)io.Fonts->AddFontFromFileTTF(s_uiBoldPath, px, &mc, s_translationRanges.Data); }
                (void)io.Fonts->AddFontFromFileTTF(s_uiBoldPath, px, &mc, io.Fonts->GetGlyphRangesJapanese());
                jpMergedAnywhere = true;
                return font;
            }
        }
        if (primaryFromMemory)
        {
            ImFontConfig memoryConfig;
            memoryConfig.FontDataOwnedByAtlas = false;
            font = io.Fonts->AddFontFromMemoryTTF(
                embeddedData, embeddedSize, px, &memoryConfig, baseRanges);
        }
        else
        {
            font = io.Fonts->AddFontFromFileTTF(path, px, nullptr, baseRanges);
        }
        if (font == nullptr)
        {
            return nullptr;
        }
        if (!jpCapablePrimary && (jpPath != nullptr || jpFromMemory))
        {
            (void)mergeRanges(px, baseRanges, jpPath, jpFromMemory);
        }
        if (haveTranslationRanges)
        {
            jpMergedAnywhere |= jpCapablePrimary
                ? mergeRanges(px, s_translationRanges.Data, path, primaryFromMemory)
                : mergeRanges(px, s_translationRanges.Data, jpPath, jpFromMemory);
        }
        if (wantJapanese)
        {
            const ImWchar* jpRanges = io.Fonts->GetGlyphRangesJapanese();
            bool merged = false;
            if (jpCapablePrimary)
            {
                merged = mergeRanges(px, jpRanges, path, primaryFromMemory);
            }
            else
            {
                merged = mergeRanges(px, jpRanges, jpPath, jpFromMemory);
            }
            jpMergedAnywhere |= merged;
        }
        return font;
    };

    struct SizedFont
    {
        float px;
        bool wantJapanese;
        ImFont* font;
    };
    SizedFont sizes[static_cast<size_t>(RtTextProfile::Count) + 1] = {};
    size_t sizeCount = 0;
    auto noteSize = [&](float px, bool wantJapanese) {
        for (size_t i = 0; i < sizeCount; ++i)
        {
            if (sizes[i].px == px)
            {
                sizes[i].wantJapanese |= wantJapanese;
                return;
            }
        }
        sizes[sizeCount].px = px;
        sizes[sizeCount].wantJapanese = wantJapanese;
        ++sizeCount;
    };
    noteSize(kBadgeFontPx, true);       // the settings screen shows names from the server (titles, players): give it the full Japanese range
    for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
    {
        noteSize(g_rtProfiles[i].fontPx, ProfileWantsJapanese(i));
    }

    for (size_t i = 0; i < sizeCount; ++i)
    {
        sizes[i].font = addSizedFont(sizes[i].px, sizes[i].wantJapanese);
    }

    auto fontForPx = [&](float px) -> ImFont* {
        for (size_t i = 0; i < sizeCount; ++i)
        {
            if (sizes[i].px == px)
            {
                return sizes[i].font;
            }
        }
        return nullptr;
    };
    g_badgeFont = fontForPx(kBadgeFontPx);
    for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
    {
        g_rtProfileFonts[i] = fontForPx(g_rtProfiles[i].fontPx);
    }

    {
        const std::string& badgeConfigured = netplay::mod_settings::HostingTipFontFace();
        if (!badgeConfigured.empty() && _stricmp(badgeConfigured.c_str(), faceLabel) != 0)
        {
            char badgePath[MAX_PATH] = {};
            const RtFontFace* badgeFace = ResolveFontByLabel(
                badgeConfigured.c_str(), badgePath, sizeof(badgePath), embeddedData != nullptr);
            if (badgeFace != nullptr)
            {
                ImFont* badgeFont = nullptr;
                if (badgePath[0] != '\0')
                {
                    badgeFont = io.Fonts->AddFontFromFileTTF(badgePath, kBadgeFontPx, nullptr, baseRanges);
                }
                else if (embeddedData != nullptr)
                {
                    ImFontConfig memoryConfig;
                    memoryConfig.FontDataOwnedByAtlas = false;
                    badgeFont = io.Fonts->AddFontFromMemoryTTF(
                        embeddedData, embeddedSize, kBadgeFontPx, &memoryConfig, baseRanges);
                }
                if (badgeFont != nullptr)
                {
                    g_badgeFont = badgeFont;
                    mod::Log(
                        "DebugOverlay: hosting-tip badge baked from separate face '%s' (menu face '%s')",
                        badgeFace->label, faceLabel);
                }
            }
        }
    }

    if (io.Fonts->Fonts.empty())
    {
        io.Fonts->AddFontDefault();
    }
    g_rtExtendedGlyphs = jpMergedAnywhere;
    mod::Log(
        "DebugOverlay: fonts baked from %s (face='%s' jpCapable=%d jpMerge=%s, "
        "%u sizes, menu %.0f/%.0f/%.0f/%.0f/%.0f/%.0f px, "
        "overlay %.0f/%.0f/%.0f px)",
        path != nullptr ? path : "<embedded resource>",
        faceLabel,
        jpCapablePrimary ? 1 : 0,
        jpPath != nullptr ? jpPath : (jpFromMemory ? "<embedded resource>" : "none"),
        static_cast<unsigned>(sizeCount),
        g_rtProfiles[0].fontPx,
        g_rtProfiles[1].fontPx,
        g_rtProfiles[2].fontPx,
        g_rtProfiles[3].fontPx,
        g_rtProfiles[4].fontPx,
        g_rtProfiles[5].fontPx,
        g_rtProfiles[6].fontPx,
        g_rtProfiles[7].fontPx,
        g_rtProfiles[8].fontPx);
}

void RebuildRtFontAtlas()
{
    RtFontLock lock;
    LoadRtFonts();
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Build();
    // Every source keeps its own copy of the font file (up to 20 MB each); the baked atlas does not need them.
    io.Fonts->ClearInputData();
}

LRESULT CALLBACK DebugWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // 対戦設定の画面で Esc を押しても、ゲームを終了させない（画面を閉じるだけにする）
    if (wParam == VK_ESCAPE
        && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP || msg == WM_CHAR))
    {
        if (netplay::ranked_menu::CaptureEscKey(msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN, msg == WM_KEYUP || msg == WM_SYSKEYUP)) { return 0; }
    }
    DeviceRenderScope input;
    if (input.Admitted() && HasImGuiContext())
    {
        if (msg == WM_KEYDOWN && wParam == VK_OEM_5
            && netplay::mod_settings::IsDebugMenuEnabled())
        {
            g_panelOpen = !g_panelOpen;
            mod::Log("DebugOverlay: panel %s (backslash)", g_panelOpen ? "opened" : "closed");
        }

        const LRESULT handled = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
        if (handled != 0 && g_panelOpen)
        {
            const ImGuiIO& io = ImGui::GetIO();
            if (io.WantCaptureMouse || io.WantCaptureKeyboard)
            {
                return handled;
            }
        }
    }

    input.Release();
    if (g_prevWndProc != nullptr)
    {
        return CallWindowProcA(g_prevWndProc, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

bool ShutdownImGui()
{
    if (!HasImGuiContext())
    {
        return true;
    }
    // Being unchained is success: returning false makes callers retry every frame.
    bool detachedFromChain = false;
    if (g_hwnd != nullptr && IsWindow(g_hwnd))
    {
        SetLastError(NO_ERROR);
        const LONG_PTR currentValue = GetWindowLongPtrA(g_hwnd, GWLP_WNDPROC);
        const DWORD readError = GetLastError();
        const bool readOk =
            !(currentValue == 0 && readError != NO_ERROR);
        const bool weOwnTop = readOk
            && reinterpret_cast<WNDPROC>(currentValue) == &DebugWndProc;

        if (weOwnTop && g_prevWndProc != nullptr)
        {
            SetLastError(NO_ERROR);
            const LONG_PTR result = SetWindowLongPtrA(
                g_hwnd,
                GWLP_WNDPROC,
                reinterpret_cast<LONG_PTR>(g_prevWndProc));
            const DWORD restoreError = GetLastError();
            if (result != 0 || restoreError == NO_ERROR)
            {
                detachedFromChain = true;
            }
            else
            {
                mod::Log(
                    "DebugOverlay: WndProc restore failed hwnd=%p err=%lu "
                    "(deinitialising anyway; detour degrades to pass-through)",
                    g_hwnd,
                    static_cast<unsigned long>(restoreError));
            }
        }
        else
        {
            mod::Log(
                "DebugOverlay: WndProc restore skipped, detour not top-level "
                "hwnd=%p current=%p hook=%p previous=%p readErr=%lu "
                "(deinitialising; detour is inert once the context is shut down)",
                g_hwnd,
                reinterpret_cast<void*>(currentValue),
                reinterpret_cast<void*>(&DebugWndProc),
                reinterpret_cast<void*>(g_prevWndProc),
                static_cast<unsigned long>(readError));
        }
    }

    {
        RtFontLock lock;
        g_badgeFont = nullptr;
        for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
        {
            g_rtProfileFonts[i] = nullptr;
        }
    }
    if (g_device) ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(g_context);
    g_context = nullptr;
    g_contextThread = 0;
    g_resetGate.UnbindBackend();
    g_imguiPhase = ImGuiPhase::Dormant;
    g_device = nullptr;
    g_hwnd = nullptr;
    InterlockedExchange(&g_rtFontRebuildRequested, 0);

    if (detachedFromChain)
    {
        g_prevWndProc = nullptr;
    }
    return true;
}

void GetRenderTargetSize(IDirect3DDevice9* device, int* outW, int* outH)
{
    *outW = 0;
    *outH = 0;
    IDirect3DSurface9* rt = nullptr;
    if (SUCCEEDED(device->GetRenderTarget(0, &rt)) && rt != nullptr)
    {
        D3DSURFACE_DESC desc = {};
        if (SUCCEEDED(rt->GetDesc(&desc)))
        {
            *outW = static_cast<int>(desc.Width);
            *outH = static_cast<int>(desc.Height);
        }
        rt->Release();
    }
}

bool EnsureInited(IDirect3DDevice9* device)
{
    if (!g_resetGate.CanRender(device, GetCurrentThreadId())) return false;
    if (HasImGuiContext() && g_device == device)
    {
        return true;
    }
    if (HasImGuiContext() && g_device != device)
    {
        HWND replacementHwnd = nullptr;
        D3DDEVICE_CREATION_PARAMETERS replacementCp = {};
        if (SUCCEEDED(device->GetCreationParameters(&replacementCp)))
        {
            replacementHwnd = replacementCp.hFocusWindow;
        }
        if (replacementHwnd == nullptr)
        {
            replacementHwnd = GetActiveWindow();
        }
        if (replacementHwnd == g_hwnd)
        {
            if (g_device) ImGui_ImplDX9_Shutdown();
            g_resetGate.UnbindBackend();
            g_device = nullptr;
            g_imguiPhase = ImGuiPhase::AwaitingDevice;
            if (!ImGui_ImplDX9_Init(device))
            {
                mod::Log(
                    "DebugOverlay: DX9 backend rebind failed device=%p",
                    device);
                return false;
            }
            g_device = device;
            g_imguiPhase = ImGuiPhase::Ready;
            g_resetGate.BindBackend(device, GetCurrentThreadId());
            mod::Log(
                "DebugOverlay: DX9 backend rebound device=%p hwnd=%p",
                device,
                replacementHwnd);
            return true;
        }

        if (!ShutdownImGui())
        {
            return false;
        }
    }

    HWND hwnd = nullptr;
    D3DDEVICE_CREATION_PARAMETERS cp = {};
    if (SUCCEEDED(device->GetCreationParameters(&cp)))
    {
        hwnd = cp.hFocusWindow;
    }
    if (hwnd == nullptr)
    {
        hwnd = GetActiveWindow();
    }
    if (hwnd == nullptr)
    {
        return false;
    }

    IMGUI_CHECKVERSION();
    g_context = ImGui::CreateContext();
    g_contextThread = GetCurrentThreadId();
    ImGui::SetCurrentContext(g_context);
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();

    // Build the atlas now: text waits on IsLoaded(), and the backend builds it only after text is submitted.
    RebuildRtFontAtlas();

    if (!ImGui_ImplWin32_Init(hwnd))
    {
        ImGui::DestroyContext(g_context);
        g_context = nullptr;
        g_contextThread = 0;
        return false;
    }
    if (!ImGui_ImplDX9_Init(device))
    {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(g_context);
        g_context = nullptr;
        g_contextThread = 0;
        return false;
    }

    // Install before the netplay menu's wndproc hook so that hook chains correctly.
    g_prevWndProc = netplay::wndproc_chain::Attach(hwnd, &DebugWndProc, g_prevWndProc, &g_chainedHwnd);

    g_hwnd = hwnd;
    g_device = device;
    g_imguiPhase = ImGuiPhase::Ready;
    g_resetGate.BindBackend(device, GetCurrentThreadId());
    mod::Log("DebugOverlay: ImGui initialised hwnd=0x%p device=0x%p", hwnd, device);
    return true;
}

void DrawAsyncIndicator()
{
    namespace ah = netplay::bridge::async_host;
    const bool hostMinimized = ah::IsActive() && ah::IsMinimized();
    if (!hostMinimized && !netplay::hooks::IsLobbyBackgrounded())
    {
        return;
    }

    char msg[256] = {};
    ImU32 textColor = IM_COL32(255, 255, 255, 255);
    if (!hostMinimized)
    {
        const char* challenger = netplay::hooks::LobbyPresenceChallenger();
        if (netplay::hooks::IsLobbyPresenceLost())
        {
            std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Room connection lost - %s to return"), ah::ReturnKeyDisplay());
            textColor = IM_COL32(255, 210, 210, 255);
        }
        else if (challenger[0] != '\0')
        {
            std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Challenge from %s!  Press %s to return"), challenger, ah::ReturnKeyDisplay());
            textColor = IM_COL32(120, 255, 140, 255);
        }
        else
        {
            std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("In room...  Press %s to return"), ah::ReturnKeyDisplay());
        }
    }
    else if (ah::IsTimedOut())
    {
        std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Opponent timed out - %s to return"), ah::ReturnKeyDisplay());
        textColor = IM_COL32(255, 210, 210, 255);
    }
    else if (ah::IsPeerFoundHeld())
    {
        std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("OPPONENT FOUND!  Press %s to start"), ah::ReturnKeyDisplay());
        textColor = IM_COL32(120, 255, 140, 255);
    }
    else if (ah::Origin() == ah::HostOrigin::LobbyChallenge)
    {
        std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Challenging...  Press %s to return to the room"), ah::ReturnKeyDisplay());
    }
    else
    {
        std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Hosting...  Press %s to return to HOST menu"), ah::ReturnKeyDisplay());
    }

    const ImGuiIO& io = ImGui::GetIO();
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    const float baseSize = (g_badgeFont != nullptr) ? kBadgeFontPx : ImGui::GetFontSize();
    const float fontSize = baseSize * g_asyncFontScale;
    const ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, msg);
    const float cx = io.DisplaySize.x * g_asyncPosX;
    const float ty = io.DisplaySize.y * g_asyncPosY;
    const ImVec2 pos(cx - textSize.x * 0.5f, ty);
    const float pad = 5.0f;

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(
        ImVec2(pos.x - pad, pos.y - pad),
        ImVec2(pos.x + textSize.x + pad, pos.y + textSize.y + pad),
        IM_COL32(10, 16, 28, static_cast<int>(g_asyncBgAlpha * 255.0f)),
        4.0f);
    dl->AddText(font, fontSize, pos, textColor, msg);
}

// ランクマッチの、探している・成立した・承諾待ち・接続中のダイアログ（どの画面でも、画面の真ん中に出す）。
// 設定画面（全画面）。対戦ゲームの「バトルセッティング」のような、タイトル・タブ・スイッチの行・説明の構成。
}   // namespace

bool SettingsFontHasText(const std::string& utf8)
{
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : (ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().Fonts != nullptr && !ImGui::GetIO().Fonts->Fonts.empty() ? ImGui::GetIO().Fonts->Fonts[0] : nullptr);
    if (font == nullptr) { return false; }
    const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8.c_str());
    const unsigned char* end = p + utf8.size();
    while (p < end)
    {
        unsigned int c = *p;
        int n = 1;
        if (c >= 0xF0) { return false; }                      // outside the BMP: not in the atlas
        if (c >= 0xE0)
        {
            if (p + 3 > end) { return false; }
            c = ((c & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
            n = 3;
        }
        else if (c >= 0xC0)
        {
            if (p + 2 > end) { return false; }
            c = ((c & 0x1Fu) << 6) | (p[1] & 0x3Fu);
            n = 2;
        }
        else if (c >= 0x80) { return false; }
        p += n;
        if (c == ' ') { continue; }
        if (font->FindGlyphNoFallback(static_cast<ImWchar>(c)) == nullptr) { return false; }
    }
    return true;
}

namespace
{
IDirect3DDevice9* g_videoDevice = nullptr;   // Render が、描く直前に入れる（動画・キャラ画像のテクスチャ用）

// ---- 画像を取っている間の印。画像と同じ場所を取っておき、そこに回るアイコンを描く（取れたとき、周りがずれない）。本物のテクスチャではないので、AddImage に渡さないこと
char g_loadingMark = 0;
void* LoadingTex() { return &g_loadingMark; }
// a〜b の中央に、回るアイコン（薄い輪と、その上を回る弧）
void DrawLoading(ImDrawList* dl, const ImVec2& a, const ImVec2& b, float alpha = 1.0f)
{
    const float side = (std::min)(b.x - a.x, b.y - a.y), r = side * 0.30f, th = (std::max)(1.5f, side * 0.075f);
    if (r < 2.0f) { return; }
    const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
    const float t = static_cast<float>(GetTickCount64() % 900) / 900.0f * 6.2831853f;
    auto col = [&](int cr, int cg, int cb, float o) { return IM_COL32(cr, cg, cb, static_cast<int>(255.0f * o * alpha)); };
    dl->AddCircle(c, r, col(0, 8, 30, 0.45f), 28, th + 2.0f);      // 明るい地の上でも見えるように
    dl->AddCircle(c, r, col(150, 185, 235, 0.45f), 28, th);
    dl->PathArcTo(c, r, t, t + 1.7f, 14);
    dl->PathStroke(col(255, 255, 255, 1.0f), 0, th);
}

// ---- 称号のプレート画像（480x96）。称号の文字から画像を引き、描ける状態なら、文字の代わりに描く。取っている間は LoadingTex()。無ければ nullptr（呼ぶ側は文字で出す）
void* PlateTex(const std::string& titleText)
{
    if (titleText.empty() || g_videoDevice == nullptr) { return nullptr; }
    const std::string id = netplay::title_plate::IdForText(titleText);
    if (id.empty()) { return nullptr; }
    int w = 0, h = 0;
    void* const tex = netplay::title_plate::Get(g_videoDevice, id, &w, &h);
    return tex == nullptr && netplay::title_plate::Loading(id) ? LoadingTex() : tex;
}
constexpr float kPlateAspect = 5.0f;   // 幅 / 高さ
// 高さ h で、(x, y) を左上にして描く。maxW を超えるときは、縦横比を保って縮め、上下の中央に寄せる。描いた幅を返す（描けないときは 0）
float DrawPlate(ImDrawList* dl, const std::string& titleText, float x, float y, float h, float maxW = 0.0f)
{
    void* tex = PlateTex(titleText);
    if (tex == nullptr || h <= 1.0f) { return 0.0f; }
    float w = h * kPlateAspect, hh = h;
    if (maxW > 0.0f && w > maxW) { w = maxW; hh = w / kPlateAspect; }
    const float yy = y + (h - hh) * 0.5f;
    if (tex == LoadingTex()) { DrawLoading(dl, ImVec2(x, yy), ImVec2(x + w, yy + hh)); return w; }
    dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(tex)), ImVec2(x, yy), ImVec2(x + w, yy + hh));
    return w;
}
// 「(前置き)[称号] 名前」の形の文字を分ける。称号のプレートが描けるときだけ true
bool SplitTitled(const std::string& s, std::string* pre, std::string* title, std::string* rest)
{
    const size_t a = s.find('[');
    if (a == std::string::npos || a > 8) { return false; }
    const size_t e = s.find("] ", a);
    if (e == std::string::npos || e <= a + 1) { return false; }
    const std::string t = s.substr(a + 1, e - a - 1);
    if (PlateTex(t) == nullptr) { return false; }
    *pre = s.substr(0, a); *title = t; *rest = s.substr(e + 2);
    return true;
}
constexpr float kPlateLineK = 1.45f;   // 文字の大きさに対する、行の中のプレートの高さ
float TitledWidth(ImFont* font, float size, const std::string& s)
{
    std::string pre, title, rest;
    if (!SplitTitled(s, &pre, &title, &rest)) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; }
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, pre.c_str()).x + size * kPlateLineK * kPlateAspect + size * 0.35f + font->CalcTextSizeA(size, FLT_MAX, 0.0f, rest.c_str()).x;
}
// 幅が maxW に収まる文字の大きさ（プレート込み）
float TitledFit(ImFont* font, float size, const std::string& s, float maxW)
{
    const float w = TitledWidth(font, size, s);
    return (w > maxW && w > 0.0f) ? size * (maxW / w) : size;
}
void TitledText(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 col, const std::string& s)
{
    std::string pre, title, rest;
    if (!SplitTitled(s, &pre, &title, &rest)) { dl->AddText(font, size, pos, col, s.c_str()); return; }
    float x = pos.x;
    if (!pre.empty()) { dl->AddText(font, size, ImVec2(x, pos.y), col, pre.c_str()); x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, pre.c_str()).x; }
    const float ph = size * kPlateLineK;
    x += DrawPlate(dl, title, x, pos.y - (ph - size) * 0.5f, ph) + size * 0.35f;
    dl->AddText(font, size, ImVec2(x, pos.y), col, rest.c_str());
}

// ---- 段位の文字（「皆伝 75pt」「皆伝」など）。上位の段位は、段位の名前だけを画像（2:1）に替えて、ポイントは文字で続ける。
// 画像が無い段位・取れていない間は、いままでどおり文字。幅と大きさは、どちらでも同じ関数で測る
constexpr float kRankAspect = 2.0f;
constexpr float kRankLineK = 1.5f;   // 文字の大きさに対する、画像の高さ
void* RankTex(const std::string& s, std::string* rest, float drawH = 0.0f)
{
    if (s.empty() || g_videoDevice == nullptr) { return nullptr; }
    size_t end = s.size();
    for (;;)
    {
        // 名前は、行の先頭から、どこかの空白（または行の終わり）まで。長いほうから当てる
        const std::string id = netplay::title_plate::IdForRank(s.substr(0, end));
        if (!id.empty())
        {
            int w = 0, h = 0;
            void* tex = netplay::title_plate::Get(g_videoDevice, id, &w, &h, drawH);
            if (tex == nullptr && netplay::title_plate::Loading(id)) { tex = LoadingTex(); }
            if (tex != nullptr && rest != nullptr) { *rest = end < s.size() ? s.substr(end + 1) : std::string(); }
            return tex;
        }
        if (end == 0) { return nullptr; }
        end = s.rfind(' ', end - 1);
        if (end == std::string::npos) { return nullptr; }
    }
}
float RankWidth(ImFont* font, float size, const std::string& s)
{
    std::string rest;
    if (RankTex(s, &rest) == nullptr) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; }
    const float w = size * kRankLineK * kRankAspect;
    return rest.empty() ? w : w + size * 0.25f + font->CalcTextSizeA(size, FLT_MAX, 0.0f, rest.c_str()).x;
}
float RankFit(ImFont* font, float size, const std::string& s, float maxW)
{
    const float w = RankWidth(font, size, s);
    return (w > maxW && w > 0.0f) ? size * (maxW / w) : size;
}
// 段位の行の高さ（画像なら、文字より高い）
float RankHeight(float size, const std::string& s) { return RankTex(s, nullptr) != nullptr ? size * kRankLineK : size; }
// pos は、文字だったときの左上。画像は、文字の上下の中央に合わせる。shadow が 0 でなければ、文字に影を付ける
void RankText(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 col, const std::string& s, ImU32 shadow = 0)
{
    auto put = [&](float x, const std::string& t) {
        if (t.empty()) { return; }
        if (shadow != 0) { dl->AddText(font, size, ImVec2(x + 1.5f, pos.y + 1.5f), shadow, t.c_str()); }
        dl->AddText(font, size, ImVec2(x, pos.y), col, t.c_str());
    };
    std::string rest;
    void* tex = RankTex(s, &rest, size * kRankLineK);
    if (tex == nullptr) { put(pos.x, s); return; }
    const float h = size * kRankLineK, w = h * kRankAspect, y = pos.y + (size - h) * 0.5f;
    if (tex == LoadingTex()) { DrawLoading(dl, ImVec2(pos.x, y), ImVec2(pos.x + w, y + h), static_cast<float>((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f); }
    else dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(tex)), ImVec2(pos.x, y), ImVec2(pos.x + w, y + h), ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, (col >> IM_COL32_A_SHIFT) & 0xFF));
    put(pos.x + w + size * 0.25f, rest);
}
// 成立の知らせの「VS [称号] 名前  段位」
float VersusWidth(ImFont* font, float size, const std::string& detail, const std::string& rank)
{
    return TitledWidth(font, size, detail) + (rank.empty() ? 0.0f : size * 0.6f + RankWidth(font, size, rank));
}
float VersusFit(ImFont* font, float size, const std::string& detail, const std::string& rank, float maxW)
{
    const float w = VersusWidth(font, size, detail, rank);
    return (w > maxW && w > 0.0f) ? size * (maxW / w) : size;
}
void VersusText(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 col, const std::string& detail, const std::string& rank)
{
    TitledText(dl, font, size, pos, col, detail);
    if (!rank.empty()) { RankText(dl, font, size, ImVec2(pos.x + TitledWidth(font, size, detail) + size * 0.6f, pos.y), col, rank); }
}

// 読み込み中・未選択のキャラの場所に出す、頭と肩の影（「?」や空白の代わり）
void DrawSilhouette(ImDrawList* dl, const ImVec2& a, const ImVec2& b, ImU32 col)
{
    const float w = b.x - a.x, h = b.y - a.y;
    const float cx = (a.x + b.x) * 0.5f;
    const float r = std::min(w, h) * 0.20f;
    dl->AddCircleFilled(ImVec2(cx, a.y + h * 0.36f), r, col, 28);
    dl->AddRectFilled(ImVec2(cx - w * 0.30f, a.y + h * 0.60f), ImVec2(cx + w * 0.30f, b.y), col, r * 0.9f);
}

// 確認・知らせの箱（フレンド申請・ブロック・カスタムマッチの招待）。ボタンは 0〜2 個（空の文は出さない）
void DrawConfirmBox(const netplay::ranked_menu::DialogInfo& info, ImDrawList* dl, ImFont* font, float base, float W, float H, int dim)
{
    auto textW = [&](float size, const std::string& t) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, t.c_str()).x; };
    auto fit = [&](float size, const std::string& t, float maxW) { const float w = textW(size, t); return (w > maxW && w > 0.0f) ? size * maxW / w : size; };
    const ImU32 white = IM_COL32(255, 255, 255, 255);
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(W, H), IM_COL32(0, 0, 0, dim));
    const float x0 = W * 0.14f, x1 = W * 0.86f, y0 = H * 0.32f, y3 = H * 0.68f;
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y3), IM_COL32(16, 28, 66, 252), 6.0f);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y3), IM_COL32(255, 210, 90, 255), 6.0f, 0, 2.0f);
    float top = y0;
    if (!info.confirmTag.empty())
    {
        const float ts = base * 0.72f, tw = textW(ts, info.confirmTag), px = ts * 1.1f, py = ts * 0.32f;
        const ImVec2 a(W * 0.5f - tw * 0.5f - px, y0 - ts * 0.5f - py), b(W * 0.5f + tw * 0.5f + px, y0 + ts * 0.5f + py);
        dl->AddRectFilled(a, b, IM_COL32(150, 70, 200, 255), 4.0f);
        dl->AddRect(a, b, IM_COL32(255, 210, 90, 255), 4.0f, 0, 1.4f);
        dl->AddText(font, ts, ImVec2(W * 0.5f - tw * 0.5f, y0 - ts * 0.5f), white, info.confirmTag.c_str());
        top += H * 0.012f;
    }
    auto centred = [&](const std::string& t, float size, float y, ImU32 col) {
        if (t.empty()) { return; }
        const float sz = fit(size, t, x1 - x0 - 24.0f);
        dl->AddText(font, sz, ImVec2((W - textW(sz, t)) * 0.5f, y), col, t.c_str());
    };
    centred(info.confirmTitle, base * 1.15f, top + H * 0.035f, white);
    centred(info.confirmLine1, base * 0.76f, top + H * 0.125f, IM_COL32(190, 205, 235, 255));
    centred(info.confirmLine2, base * 0.76f, top + H * 0.170f, IM_COL32(190, 205, 235, 255));
    const float bw = W * 0.24f, bh = H * 0.066f, by0 = y3 - bh - H * 0.035f;
    const bool two = !info.confirmYes.empty() && !info.confirmNo.empty();
    for (int k = 0; k < 2; ++k)
    {
        const std::string& t = k == 0 ? info.confirmYes : info.confirmNo;
        if (t.empty()) { continue; }
        const float bx = !two ? (W - bw) * 0.5f : k == 0 ? W * 0.5f - bw - 8.0f : W * 0.5f + 8.0f;
        const bool focus = info.confirmSel == k;
        dl->AddRectFilled(ImVec2(bx, by0), ImVec2(bx + bw, by0 + bh), focus ? (k == 0 && info.confirmDanger ? IM_COL32(160, 40, 62, 255) : IM_COL32(40, 100, 220, 255)) : IM_COL32(24, 40, 86, 250), 3.0f);
        dl->AddRect(ImVec2(bx, by0), ImVec2(bx + bw, by0 + bh), focus ? IM_COL32(255, 210, 90, 255) : IM_COL32(90, 120, 180, 220), 3.0f, 0, focus ? 2.6f : 1.2f);
        const float bs = fit(base * 0.9f, t, bw - 12.0f);
        dl->AddText(font, bs, ImVec2(bx + (bw - textW(bs, t)) * 0.5f, by0 + (bh - bs) * 0.5f), white, t.c_str());
    }
}

void DrawSettingsScreen(const netplay::ranked_menu::DialogInfo& info)
{
    const ImGuiIO& io = ImGui::GetIO();
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    const float base = (g_badgeFont != nullptr) ? kBadgeFontPx : ImGui::GetFontSize();
    const float W = io.DisplaySize.x;
    const float H = io.DisplaySize.y;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    auto textW = [&](float size, const std::string& t) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, t.c_str()).x; };
    auto fit = [&](float size, const std::string& t, float maxW) {
        const float w = textW(size, t);
        return (w > maxW && w > 0.0f) ? size * (maxW / w) : size;
    };
    const ImU32 white = IM_COL32(255, 255, 255, 255);
    const ImU32 line = IM_COL32(205, 220, 245, 170);

    // 背景: 濃い紺のグラデーション（下のメニューは、透けない）
    if (info.chatOnly)
    {
        // チャットの画面: 半透明の箱を、いまの画面（ロビーなど）に重ねる。後ろが透けて見える
        dl->AddRectFilled(ImVec2(W * 0.02f, H * 0.02f), ImVec2(W * 0.98f, H * 0.98f), IM_COL32(6, 14, 40, 170), 6.0f);
        dl->AddRect(ImVec2(W * 0.02f, H * 0.02f), ImVec2(W * 0.98f, H * 0.98f), IM_COL32(150, 180, 230, 170), 6.0f, 0, 1.6f);
    }
    else
    {
        dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H),
            IM_COL32(4, 10, 32, 255), IM_COL32(4, 10, 32, 255), IM_COL32(18, 44, 112, 255), IM_COL32(18, 44, 112, 255));
        dl->AddQuadFilled(ImVec2(W * 0.55f, 0), ImVec2(W * 0.80f, 0), ImVec2(W * 0.50f, H), ImVec2(W * 0.25f, H), IM_COL32(40, 100, 220, 22));   // うっすら、斜めの光
    }

    const float mx = W * 0.05f;
    auto drawTiles = [&](float x0, float ty0Base, float tileW, float tileH, float tgap, int selIdx, bool blue, bool dim, bool netIcons = false, int gridCols = 0) {
        const float cut = tileH * 0.10f;
        const int nTiles = info.multiTile[3].empty() ? (info.multiTile[2].empty() ? 2 : 3) : (info.multiTile[4].empty() ? 4 : (info.multiTile[5].empty() ? 5 : (info.multiTile[6].empty() ? 6 : 7)));
        // 名前の文字は、いちばん長い名前に合わせて、どのタイルも同じ大きさにする
        float labelSize = base * 1.15f;
        for (int i = 0; i < nTiles; ++i) { labelSize = (std::min)(labelSize, fit(base * 1.15f, info.multiTile[i], tileW * 0.88f)); }
        for (int i = 0; i < nTiles; ++i)
        {
            const bool sel = (i == selIdx);
            const float x = gridCols > 0 ? x0 + static_cast<float>(i % gridCols) * (tileW + tgap) : x0 + i * (tileW + tgap);
            const float ty0 = gridCols > 0 ? ty0Base + static_cast<float>(i / gridCols) * (tileH + tgap) : ty0Base;
            const ImU32 baseFill = dim ? IM_COL32(26, 30, 48, 215) : IM_COL32(40, 44, 62, 225);
            const ImVec2 a(x, ty0), b(x + tileW, ty0), c(x + tileW, ty0 + tileH - cut), d(x + tileW - cut, ty0 + tileH), e(x, ty0 + tileH);
            const ImVec2 poly[5] = {a, b, c, d, e};
            dl->AddConvexPolyFilled(poly, 5, sel ? (blue ? IM_COL32(34, 72, 160, 245) : IM_COL32(226, 233, 246, 245)) : baseFill);
            dl->AddPolyline(poly, 5, sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(104, 110, 140, 220), ImDrawFlags_Closed, sel ? 2.4f : 1.2f);
            if (sel) { dl->AddRectFilled(ImVec2(x, ty0), ImVec2(x + 5.0f, ty0 + tileH), IM_COL32(40, 110, 235, 255)); }
            const ImU32 ink = sel ? (blue ? IM_COL32(235, 243, 255, 255) : IM_COL32(30, 40, 80, 255)) : (dim ? IM_COL32(170, 178, 200, 255) : IM_COL32(236, 240, 250, 255));
            float r = (std::min)(tileH * 0.17f, tileW * 0.27f);   // タイルが細いとき（6枚）は、絵を、幅に合わせて小さく
            const float icx = x + tileW * 0.5f, icy = ty0 + tileH * 0.36f;
            {
                // アイコンの下地: 丸いバッジ（選んでいるときは明るく、そうでなければ、濃く）。細い線だけだった絵を、バッジの中に太く描いて、まとまりを出す
                const float br = (std::min)(tileW * 0.40f, r * 2.25f);
                const ImU32 badge = sel ? (blue ? IM_COL32(60, 110, 215, 255) : IM_COL32(40, 100, 220, 255)) : (dim ? IM_COL32(40, 46, 70, 255) : IM_COL32(58, 66, 98, 255));
                dl->AddCircleFilled(ImVec2(icx, icy), br, badge, 40);
                dl->AddCircle(ImVec2(icx, icy), br, sel ? IM_COL32(255, 255, 255, 235) : IM_COL32(120, 132, 170, 200), 40, sel ? 2.4f : 1.4f);
            }
            const ImU32 inkG = sel ? IM_COL32(255, 255, 255, 255) : ink;   // バッジの中の絵は、選んでいるとき、白く
            if (netIcons) { r *= 0.62f; }   // EFZ Network の大きなカード: 絵は、バッジの中に収める
            if (netIcons && i == 0)
            {
                const float bw = r * 0.55f;   // ランキング: 3本の棒
                dl->AddRectFilled(ImVec2(icx - bw * 1.7f, icy), ImVec2(icx - bw * 0.7f, icy + r), inkG);
                dl->AddRectFilled(ImVec2(icx - bw * 0.5f, icy - r * 0.8f), ImVec2(icx + bw * 0.5f, icy + r), inkG);
                dl->AddRectFilled(ImVec2(icx + bw * 0.7f, icy - r * 0.3f), ImVec2(icx + bw * 1.7f, icy + r), inkG);
            }
            else if (netIcons && i == 2)
            {
                // プレイヤー: 人の形を2人（塗りつぶし）
                dl->AddCircleFilled(ImVec2(icx + r * 0.75f, icy - r * 0.55f), r * 0.40f, inkG, 24);
                dl->PathClear(); dl->PathArcTo(ImVec2(icx + r * 0.75f, icy + r * 0.95f), r * 0.80f, 3.14159f, 6.28318f, 20); dl->PathFillConvex(inkG);
                dl->AddCircleFilled(ImVec2(icx - r * 0.45f, icy - r * 0.30f), r * 0.52f, inkG, 24);
                dl->PathClear(); dl->PathArcTo(ImVec2(icx - r * 0.45f, icy + r * 1.35f), r * 1.05f, 3.14159f, 6.28318f, 24); dl->PathFillConvex(inkG);
            }
            else if (netIcons && i == 3)
            {
                // フレンド: 同じ大きさの人の形を2人
                for (int k = -1; k <= 1; k += 2)
                {
                    const float ux = icx + k * r * 0.68f;
                    dl->AddCircleFilled(ImVec2(ux, icy - r * 0.42f), r * 0.45f, inkG, 24);
                    dl->PathClear(); dl->PathArcTo(ImVec2(ux, icy + r * 1.1f), r * 0.72f, 3.14159f, 6.28318f, 20); dl->PathFillConvex(inkG);
                }
            }
            else if (netIcons)
            {
                // リプレイ: 再生の三角（塗りつぶし）
                dl->AddTriangleFilled(ImVec2(icx - r * 0.7f, icy - r * 0.95f), ImVec2(icx - r * 0.7f, icy + r * 0.95f), ImVec2(icx + r * 0.95f, icy), inkG);
            }
            else if (i == info.multiNewsIdx)
            {
                // お知らせ: 紙（塗りつぶし）に、見出しの太い線と、本文の線3本（バッジの色で抜く）
                const ImU32 hole = sel ? (blue ? IM_COL32(60, 110, 215, 255) : IM_COL32(40, 100, 220, 255)) : (dim ? IM_COL32(40, 46, 70, 255) : IM_COL32(58, 66, 98, 255));
                dl->AddRectFilled(ImVec2(icx - r * 1.0f, icy - r * 1.22f), ImVec2(icx + r * 1.0f, icy + r * 1.22f), inkG, r * 0.2f);
                dl->AddRectFilled(ImVec2(icx - r * 0.68f, icy - r * 0.88f), ImVec2(icx + r * 0.68f, icy - r * 0.46f), hole, r * 0.06f);
                for (int k = 0; k < 3; ++k)
                {
                    const float yy = icy - r * 0.14f + static_cast<float>(k) * r * 0.40f;
                    dl->AddRectFilled(ImVec2(icx - r * 0.68f, yy), ImVec2(icx + (k == 2 ? 0.18f : 0.68f) * r, yy + r * 0.17f), hole, r * 0.05f);
                }
            }
            else if (i == 4)
            {
                // コマンドリスト: 十字キーと、ボタン2つ
                const float a = r * 0.25f, cx = icx - r * 0.42f;
                dl->AddRectFilled(ImVec2(cx - a, icy - a * 2.9f), ImVec2(cx + a, icy + a * 2.9f), inkG, a * 0.5f);
                dl->AddRectFilled(ImVec2(cx - a * 2.9f, icy - a), ImVec2(cx + a * 2.9f, icy + a), inkG, a * 0.5f);
                dl->AddCircleFilled(ImVec2(icx + r * 0.62f, icy + r * 0.42f), r * 0.27f, inkG, 20);
                dl->AddCircleFilled(ImVec2(icx + r * 0.96f, icy - r * 0.36f), r * 0.27f, inkG, 20);
            }
            else if (i == 5)
            {
                // コンボトライアル: 的（二重の丸）と、当たりの印
                dl->AddCircle(ImVec2(icx, icy), r * 0.95f, inkG, 32, 3.0f);
                dl->AddCircle(ImVec2(icx, icy), r * 0.52f, inkG, 24, 3.0f);
                dl->AddCircleFilled(ImVec2(icx, icy), r * 0.18f, inkG, 16);
            }
            else if (i == 0)
            {
                // プロフィール: 人の形（頭と肩を、塗りつぶして）
                dl->AddCircleFilled(ImVec2(icx, icy - r * 0.55f), r * 0.62f, inkG, 28);
                dl->PathClear();
                dl->PathArcTo(ImVec2(icx, icy + r * 1.35f), r * 1.15f, 3.14159f, 6.28318f, 24);
                dl->PathFillConvex(inkG);
            }
            else if (i == 3)
            {
                // バトル設定: 3本のスライダー（太い線と、大きなつまみ）
                for (int k = -1; k <= 1; ++k)
                {
                    const float yy = icy + k * r * 0.78f;
                    dl->AddLine(ImVec2(icx - r * 1.2f, yy), ImVec2(icx + r * 1.2f, yy), inkG, 3.6f);
                    const float kx = icx + (k == 0 ? -0.45f : (k < 0 ? 0.50f : 0.15f)) * r;
                    dl->AddCircleFilled(ImVec2(kx, yy), r * 0.30f, inkG, 20);
                }
            }
            else if (i == 2)
            {
                // チャット: ふきだし（塗りつぶし。中の3つの点は、バッジの色で抜く）
                const ImVec2 q0(icx - r * 1.3f, icy - r * 0.85f), q1(icx + r * 1.3f, icy + r * 0.65f);
                dl->AddRectFilled(q0, q1, inkG, r * 0.45f);
                dl->AddTriangleFilled(ImVec2(icx - r * 0.75f, icy + r * 0.5f), ImVec2(icx - r * 0.15f, icy + r * 0.5f), ImVec2(icx - r * 0.85f, icy + r * 1.3f), inkG);
                const ImU32 hole = sel ? (blue ? IM_COL32(60, 110, 215, 255) : IM_COL32(40, 100, 220, 255)) : (dim ? IM_COL32(40, 46, 70, 255) : IM_COL32(58, 66, 98, 255));
                for (int k = -1; k <= 1; ++k) { dl->AddCircleFilled(ImVec2(icx + k * r * 0.62f, icy - r * 0.1f), r * 0.17f, hole, 12); }
            }
            else
            {
                // EFZ Network: 地球儀（太い円と、経線・緯線）
                const ImVec2 cc(icx, icy);
                dl->AddCircle(cc, r * 1.25f, inkG, 36, 3.4f);
                dl->AddLine(ImVec2(icx - r * 1.25f, icy), ImVec2(icx + r * 1.25f, icy), inkG, 2.8f);
                dl->AddLine(ImVec2(icx, icy - r * 1.25f), ImVec2(icx, icy + r * 1.25f), inkG, 2.8f);
                // 経線（楕円）: 折れ線で
                ImVec2 el[32];
                for (int k = 0; k < 32; ++k) { const float t = 6.28318f * static_cast<float>(k) / 32.0f; el[k] = ImVec2(icx + std::cos(t) * r * 0.62f, icy + std::sin(t) * r * 1.25f); }
                dl->AddPolyline(el, 32, inkG, ImDrawFlags_Closed, 2.6f);
            }
            const float ls = labelSize;
            const float lw = textW(ls, info.multiTile[i]);
            dl->AddText(font, ls, ImVec2(icx - lw * 0.5f, ty0 + tileH * 0.72f), ink, info.multiTile[i].c_str());
            if (!netIcons && !dim && i == info.multiNewsIdx && info.multiNewsUnread)
            {
                // まだ開いていないお知らせがある: タイルの右上に、小さな NEW の印（開くと消える）
                const float ns = (std::max)(10.0f, tileH * 0.085f);
                const float nw = textW(ns, "NEW") + ns * 0.9f, nh = ns * 1.45f;
                const ImVec2 n0(x + tileW - nw - 6.0f, ty0 + 6.0f), n1(x + tileW - 6.0f, ty0 + 6.0f + nh);
                dl->AddRectFilled(n0, n1, IM_COL32(226, 54, 68, 255), nh * 0.5f);
                dl->AddRect(n0, n1, IM_COL32(255, 255, 255, 235), nh * 0.5f, 0, 1.4f);
                dl->AddText(font, ns, ImVec2(n0.x + ns * 0.45f, n0.y + (nh - ns) * 0.5f), IM_COL32(255, 255, 255, 255), "NEW");
            }
        }
    };
    // 見出しとタブ
    const float hSize = base * 1.4f;
    const float y1 = H * 0.03f + hSize + 8.0f;
    const float panelL = W * 0.48f;
    if (info.tabless && info.prof.valid)
    {
        // SF6 ふうのプロフィール: 左に、マルチメニューのタイル（2×2）を残し、右に、斜めの縁のパネルを重ねる
        dl->AddText(font, hSize, ImVec2(mx, H * 0.03f), white, netplay::i18n::Tr(info.profView ? "EFZ Network" : "Multi Menu"));
        dl->AddLine(ImVec2(mx * 0.5f, y1), ImVec2(panelL, y1), line, 1.6f);
        if (info.profView)
        {
            // 相手のプロフィール: 左に、よく使うキャラの立ち絵を、大きく（パネルの手前まで）
            namespace ca4 = netplay::chara_art;
            int aw = 0, ah = 0;
            void* art = info.prof.charIdx >= 0 ? ca4::Art(g_videoDevice, info.prof.charIdx, &aw, &ah) : nullptr;
            if (art != nullptr && aw > 0 && ah > 0)
            {
                const float rx0 = 0.0f, rx1 = panelL + W * 0.035f, ry0 = y1 + 2.0f, ry1 = H * 0.90f;
                const float dh = ry1 - ry0, dw = static_cast<float>(aw) * dh / static_cast<float>(ah);
                const float visW = std::min(dw, rx1 - rx0);
                const float u0 = 0.5f - (visW / dw) * 0.5f, u1 = 0.5f + (visW / dw) * 0.5f;
                dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(art)), ImVec2(rx0 + ((rx1 - rx0) - visW) * 0.5f, ry0), ImVec2(rx0 + ((rx1 - rx0) - visW) * 0.5f + visW, ry1), ImVec2(u0, 0.0f), ImVec2(u1, 1.0f));
            }
        }
        else
        {
            // 後ろには、本物のマルチメニュー（4枚を横に並べる）。右の2枚は、パネルの下から、透けて見える
            const float tW = W * 0.19f, tH = H * 0.40f, tG = W * 0.025f;
            drawTiles((W - (tW * 4 + tG * 3)) * 0.5f, y1 + H * 0.12f, tW, tH, tG, info.multiSel, false, false);
        }
        const float sk = W * 0.035f;
        const ImVec2 pa(panelL + sk, 0.0f), pb(W, 0.0f), pc2(W, H), pd(panelL, H);
        dl->AddQuadFilled(pa, pb, pc2, pd, IM_COL32(8, 20, 56, 234));
        dl->AddLine(pa, pd, IM_COL32(110, 150, 225, 230), 2.0f);
        dl->AddText(font, hSize, ImVec2(panelL + sk + W * 0.02f, H * 0.03f), IM_COL32(150, 195, 255, 255), info.header.c_str());
        dl->AddLine(ImVec2(panelL + sk * 0.9f, y1), ImVec2(W - mx * 0.4f, y1), line, 1.6f);
    }
    else if (info.tabless)
    {
        // マルチメニューから開いた画面: 左に、マルチメニューのタイルを残し、右半分に、重ねて出す（SF6 の FIGHTERS PROFILE と同じ重ね方）
        dl->AddText(font, hSize, ImVec2(mx, H * 0.03f), white, netplay::i18n::Tr("Multi Menu"));
        drawTiles(mx * 0.6f, H * 0.20f, W * 0.128f, H * 0.34f, W * 0.008f, info.multiSel, true, true);
        dl->AddRectFilled(ImVec2(panelL, 0.0f), ImVec2(W, H), IM_COL32(8, 20, 56, 248));
        dl->AddLine(ImVec2(panelL, 0.0f), ImVec2(panelL, H), IM_COL32(110, 150, 225, 220), 2.0f);
        dl->AddText(font, hSize, ImVec2(panelL + mx * 0.6f, H * 0.03f), IM_COL32(150, 195, 255, 255), info.header.c_str());
        dl->AddLine(ImVec2(panelL + mx * 0.4f, y1), ImVec2(W - mx * 0.4f, y1), line, 1.6f);
    }
    else
    {
        dl->AddText(font, hSize, ImVec2(mx, H * 0.03f), white, info.header.c_str());
        dl->AddLine(ImVec2(mx * 0.5f, y1), ImVec2(W - mx * 0.5f, y1), line, 1.6f);
    }
    if (info.restartNeeded)
    {
        // 新しい mod が入った: 次にゲームを起動したときから使われる。右上に、金色の札で知らせる
        const std::string rn = netplay::i18n::Tr("Updated: restart the game");
        const float rs = fit(base * 0.78f, rn, W * 0.30f);
        const float rw = textW(rs, rn) + 20.0f, rh = rs + 10.0f;
        const float rx1 = W - mx * 0.6f, ry0 = H * 0.032f;
        dl->AddRectFilled(ImVec2(rx1 - rw, ry0), ImVec2(rx1, ry0 + rh), IM_COL32(70, 52, 10, 235), 3.0f);
        dl->AddRect(ImVec2(rx1 - rw, ry0), ImVec2(rx1, ry0 + rh), IM_COL32(255, 210, 90, 255), 3.0f, 0, 1.4f);
        dl->AddText(font, rs, ImVec2(rx1 - rw + 10.0f, ry0 + 5.0f), IM_COL32(255, 226, 140, 255), rn.c_str());
    }
    float tSize = base * 1.05f;
    {
        // タブが5つ: 幅に収まらないときは、文字を小さくする
        float total = 0.0f;
        int nTabs = 0;
        for (int t = 0; t < 8; ++t) { if (!info.tabs[t].empty()) { total += textW(tSize, info.tabs[t]) + 50.0f; ++nTabs; } }
        const float avail = W - mx * 2.0f;
        if (total > avail && total > 0.0f) { tSize *= std::max(0.55f, (avail - 50.0f * nTabs) / (total - 50.0f * nTabs)); }
    }
    const float ty = y1 + 10.0f;
    float tx = info.tabless ? panelL + mx * 0.6f + 10.0f : mx + W * 0.03f;
    // 並び: マッチング(0) → キャラクター(7) → コントローラー(1) → …（番号の順ではない）
    static const int kTabDrawOrder[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    const bool flatTabs = info.settings && !info.tabless && !info.chatOnly && !info.multiGrid && !info.netCards && !info.subFull && !info.newsView;
    if (flatTabs)
    {
        // SF6 ふう: 左に Q、右に E のキー。タブは、横いっぱいに等間隔。選んだタブは、白く太く、下に青い線
        const float capS = tSize * 1.25f;
        const float capY = ty - 2.0f;
        const float capL = mx, capR = W - mx - capS;
        const ImU32 capCol = IM_COL32(190, 205, 235, 255);
        dl->AddRectFilled(ImVec2(capL, capY), ImVec2(capL + capS, capY + capS), IM_COL32(18, 30, 70, 220), 3.0f);
        dl->AddRect(ImVec2(capL, capY), ImVec2(capL + capS, capY + capS), capCol, 3.0f, 0, 1.6f);
        dl->AddRectFilled(ImVec2(capR, capY), ImVec2(capR + capS, capY + capS), IM_COL32(18, 30, 70, 220), 3.0f);
        dl->AddRect(ImVec2(capR, capY), ImVec2(capR + capS, capY + capS), capCol, 3.0f, 0, 1.6f);
        const float qs = tSize * 0.95f;
        dl->AddText(font, qs, ImVec2(capL + (capS - textW(qs, "Q")) * 0.5f, capY + (capS - qs) * 0.5f), capCol, "Q");
        dl->AddText(font, qs, ImVec2(capR + (capS - textW(qs, "E")) * 0.5f, capY + (capS - qs) * 0.5f), capCol, "E");
        int n = 0;
        for (int ti = 0; ti < 8; ++ti) { if (!info.tabs[kTabDrawOrder[ti]].empty()) { ++n; } }
        const float x0 = capL + capS + 14.0f, x1 = capR - 14.0f;
        const float slot = (n > 0) ? (x1 - x0) / static_cast<float>(n) : 0.0f;
        int k = 0;
        for (int ti = 0; ti < 8; ++ti)
        {
            const int t = kTabDrawOrder[ti];
            if (info.tabs[t].empty()) { continue; }
            const float tw = textW(tSize, info.tabs[t]);
            const bool act = (t == info.tabIndex);
            const float cx = x0 + slot * (static_cast<float>(k) + 0.5f);
            const float tx2 = cx - tw * 0.5f;
            if (act)
            {
                dl->AddRectFilled(ImVec2(cx - slot * 0.46f, ty - 3.0f), ImVec2(cx + slot * 0.46f, ty + tSize + 9.0f), IM_COL32(40, 70, 140, 120), 2.0f);
                dl->AddRectFilled(ImVec2(cx - slot * 0.46f, ty + tSize + 6.0f), ImVec2(cx + slot * 0.46f, ty + tSize + 9.0f), IM_COL32(120, 190, 255, 255));
                if (info.tabFocus) { dl->AddRect(ImVec2(cx - slot * 0.46f - 2.0f, ty - 5.0f), ImVec2(cx + slot * 0.46f + 2.0f, ty + tSize + 11.0f), IM_COL32(255, 210, 90, 255), 2.0f, 0, 2.4f); }
                dl->AddText(font, tSize, ImVec2(tx2 + 0.9f, ty + 2.0f), white, info.tabs[t].c_str());   // 太字ふう（少しずらして2度描く）
            }
            dl->AddText(font, tSize, ImVec2(tx2, ty + 2.0f), act ? white : IM_COL32(150, 165, 200, 255), info.tabs[t].c_str());
            ++k;
        }
    }
    for (int ti = 0; ti < 8 && !flatTabs; ++ti)
    {
        const int t = kTabDrawOrder[ti];
        if (info.tabs[t].empty()) { continue; }
        const float tw = textW(tSize, info.tabs[t]);
        const bool act = (t == info.tabIndex);
        dl->AddRectFilled(ImVec2(tx - 10.0f, ty - 3.0f), ImVec2(tx + tw + 10.0f, ty + tSize + 9.0f),
            act ? IM_COL32(255, 255, 255, 235) : IM_COL32(18, 34, 78, 200), 2.0f);
        if (act && info.tabFocus)
        {
            // カーソルが、タブの行にある: 選ばれたタブを、金色の枠で囲む
            dl->AddRect(ImVec2(tx - 12.0f, ty - 5.0f), ImVec2(tx + tw + 12.0f, ty + tSize + 11.0f), IM_COL32(255, 210, 90, 255), 2.0f, 0, 2.4f);
        }
        dl->AddText(font, tSize, ImVec2(tx, ty + 2.0f), act ? IM_COL32(10, 24, 60, 255) : IM_COL32(190, 205, 235, 255), info.tabs[t].c_str());
        tx += tw + 30.0f;
    }
    bool anyTab = false;
    for (int t = 0; t < 8; ++t) { if (!info.tabs[t].empty()) { anyTab = true; } }
    const bool noTabRow = info.chatOnly || info.multiGrid || info.netCards || info.subFull || info.newsView || (info.tabless && !anyTab);   // プロフィールは、タブの行なし。EFZ Network は、ランキング / リプレイのタブ
    const float y2 = noTabRow ? y1 : (ty + tSize + 16.0f);     // チャットの画面は、タブの行が無いので、見出しの線で終わり
    if (!noTabRow) { dl->AddLine(ImVec2(info.tabless ? panelL + mx * 0.4f : mx * 0.5f, y2), ImVec2(W - mx * 0.5f, y2), line, 1.6f); }

    if (info.multiGrid)
    {
        // マルチメニュー: タイルを横に並べる（SF6 の MULTI MENU と同じ並び）。選ばれたタイルは明るく、左に青い帯
        const int nT = info.multiTile[3].empty() ? 3 : (info.multiTile[4].empty() ? 4 : (info.multiTile[5].empty() ? 5 : (info.multiTile[6].empty() ? 6 : 7)));
        const float tileW = W * (nT == 7 ? 0.125f : nT == 6 ? 0.145f : nT == 5 ? 0.165f : nT == 4 ? 0.19f : 0.21f), tileH = H * 0.40f;
        const float tgap = W * (nT == 7 ? 0.009f : nT == 6 ? 0.011f : nT == 5 ? 0.018f : nT == 4 ? 0.025f : 0.035f);
        const float totalW = tileW * nT + tgap * (nT - 1);
        const float x0 = (W - totalW) * 0.5f, ty0 = y2 + H * 0.12f;
        drawTiles(x0, ty0, tileW, tileH, tgap, info.multiSel, false, false);
        if (!info.onlineText.empty())
        {
            const float os = H * 0.027f;   // 見出しの右上に、小さく（ランチャー版と同じ位置。見出しと重ならない大きさ）
            const float ow = textW(os, info.onlineText);
            dl->AddText(font, os, ImVec2(W - mx * 0.5f - ow + 1.0f, H * 0.052f + 1.0f), IM_COL32(0, 0, 0, 200), info.onlineText.c_str());
            dl->AddText(font, os, ImVec2(W - mx * 0.5f - ow, H * 0.052f), IM_COL32(204, 230, 255, 255), info.onlineText.c_str());
        }
        {
            // 見出しの線のすぐ下、右端に、mod の版（試験版は、その印も）。問い合わせのときに、どの版かを伝えやすくする
            std::string ver = std::string("MOD v") + netplay::build_info::kVersion;
            if (netplay::build_info::IsTestBuild()) { ver += std::string(" [") + netplay::build_info::BuildLabel() + "]"; }
            const float vs = H * 0.025f;
            const float vw = textW(vs, ver);
            dl->AddText(font, vs, ImVec2(W - mx * 0.5f - vw + 1.0f, y1 + H * 0.014f + 1.0f), IM_COL32(0, 0, 0, 180), ver.c_str());
            dl->AddText(font, vs, ImVec2(W - mx * 0.5f - vw, y1 + H * 0.014f), IM_COL32(150, 172, 210, 255), ver.c_str());
        }
    }
    else if (info.netCards)
    {
        // EFZ Network: 背の高いカードを3枚（ランキング / リプレイ / プレイヤー）。サーバーにフレンドがあれば、4枚目
        const float nc = info.multiTile[3].empty() ? 3.0f : 4.0f;
        const float tileW = W * (nc > 3.0f ? 0.19f : 0.20f), tileH = H * 0.60f, tgap = W * (nc > 3.0f ? 0.025f : 0.035f);
        const float totalW = tileW * nc + tgap * (nc - 1.0f);
        const float cx0 = (W - totalW) * 0.5f, cy0 = y2 + H * 0.10f;
        drawTiles(cx0, cy0, tileW, tileH, tgap, info.multiSel, false, false, true);
        if (nc > 3.0f && info.friendBadge > 0)
        {
            // 届いた申請の数
            const std::string n = std::to_string(info.friendBadge);
            const float ns = base * 0.9f, br = ns * 0.75f;
            const ImVec2 bc(cx0 + totalW - br * 0.4f, cy0 + br * 0.4f);
            dl->AddCircleFilled(bc, br, IM_COL32(226, 54, 68, 255), 24);
            dl->AddText(font, ns, ImVec2(bc.x - textW(ns, n) * 0.5f, bc.y - ns * 0.5f), white, n.c_str());
        }
    }
    else if (info.newsView)
    {
        // お知らせ: 枠の中に、文書の行を、幅に合わせて折り返して出す。「■」の行は、見出し（金色・左に青い帯）。上下で送る
        const float bx0 = mx, bx1 = W - mx, by0 = y2 + H * 0.045f, by1 = H * 0.875f;
        dl->AddRectFilled(ImVec2(bx0 - 16.0f, by0 - 14.0f), ImVec2(bx1 + 16.0f, by1 + 10.0f), IM_COL32(10, 18, 44, 226), 6.0f);
        dl->AddRect(ImVec2(bx0 - 16.0f, by0 - 14.0f), ImVec2(bx1 + 16.0f, by1 + 10.0f), IM_COL32(104, 110, 140, 220), 6.0f, 0, 1.2f);
        const float bodyS = base * 0.92f, headS = base * 1.04f, lineH = bodyS * 1.6f;
        const float headIndent = 14.0f, textMaxW = bx1 - bx0 - 14.0f;   // 右端は、送りの位置の印のために空ける
        struct VLine { bool heading; std::string text; };
        std::vector<VLine> vl;
        auto cpLen = [](unsigned char c) { return c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1; };
        auto wordCh = [](char c) { return c > 0x20 && c < 0x7F; };   // 英数字と記号の並び（DisplayManager、Alt+Enter、0.1.20）は、途中で切らない
        auto noHead = [](const char* p, int n) {
            // 行の頭に置かない字（句読点・閉じ括弧など）
            static const char* const kNo[] = {"、", "。", "，", "．", "）", "」", "』", "！", "？", "ー", "…", ")", ",", ".", "!", "?"};
            for (const char* k : kNo) { if (static_cast<int>(std::strlen(k)) == n && std::memcmp(p, k, static_cast<size_t>(n)) == 0) { return true; } }
            return false;
        };
        for (const netplay::ranked_menu::DialogInfo::NewsRow& row : info.newsRows)
        {
            if (row.text.empty()) { vl.push_back(VLine{false, std::string()}); continue; }
            if (row.heading && !vl.empty() && !vl.back().text.empty()) { vl.push_back(VLine{false, std::string()}); }   // 見出しの前は、1行空ける
            const float sz = row.heading ? headS : bodyS;
            const float maxLineW = textMaxW - (row.heading ? headIndent : 0.0f);
            const char* const end = row.text.c_str() + row.text.size();
            const char* lineStart = row.text.c_str();
            const char* brk = nullptr;   // この行の中で、最後に切ってよかった所
            float w = 0.0f, wAtBrk = 0.0f;
            bool prevOpens = false;      // 直前の字が、開き括弧（行の末尾に残さない）
            for (const char* q = lineStart; q < end;)
            {
                int n = cpLen(static_cast<unsigned char>(*q));
                if (q + n > end) { n = static_cast<int>(end - q); }
                const float cw = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, q, q + n).x;
                const bool canBreakHere = q > lineStart && !prevOpens && !noHead(q, n) && !(wordCh(q[-1]) && wordCh(*q));
                if (canBreakHere) { brk = q; wAtBrk = w; }
                if (w + cw > maxLineW && q > lineStart && brk != nullptr)
                {
                    vl.push_back(VLine{row.heading, std::string(lineStart, brk)});
                    lineStart = brk;
                    w -= wAtBrk;
                    while (lineStart < q && *lineStart == ' ') { w -= font->CalcTextSizeA(sz, FLT_MAX, 0.0f, lineStart, lineStart + 1).x; ++lineStart; }   // 行の頭の空白は、出さない
                    if (lineStart == q && *q == ' ') { lineStart = q + 1; q += 1; w = 0.0f; brk = nullptr; wAtBrk = 0.0f; continue; }
                    brk = nullptr; wAtBrk = 0.0f;
                }
                else if (w + cw > maxLineW && q > lineStart)
                {
                    vl.push_back(VLine{row.heading, std::string(lineStart, q)});   // 切れる所が無い（行より長い英数字の並び）: ここで切る
                    lineStart = q; w = 0.0f; brk = nullptr; wAtBrk = 0.0f;
                }
                prevOpens = (n == 1 && (*q == '(' || *q == '[')) || (n == 3 && (std::memcmp(q, "（", 3) == 0 || std::memcmp(q, "「", 3) == 0 || std::memcmp(q, "『", 3) == 0 || std::memcmp(q, "【", 3) == 0));
                w += cw;
                q += n;
            }
            if (lineStart < end) { vl.push_back(VLine{row.heading, std::string(lineStart, end)}); }
        }
        const int total = static_cast<int>(vl.size());
        const int visible = (std::max)(1, static_cast<int>((by1 - by0) / lineH));
        const int maxScroll = (std::max)(0, total - visible);
        netplay::ranked_menu::ReportNewsScrollMax(maxScroll);
        const int scroll = (std::min)((std::max)(0, info.newsScroll), maxScroll);
        if (total == 0 && !info.newsNote.empty())
        {
            const float ns = base * 1.0f;
            dl->AddText(font, ns, ImVec2((W - textW(ns, info.newsNote)) * 0.5f, (by0 + by1) * 0.5f - ns * 0.5f), IM_COL32(190, 205, 235, 255), info.newsNote.c_str());
        }
        for (int i = scroll; i < total && i < scroll + visible; ++i)
        {
            const VLine& L = vl[static_cast<size_t>(i)];
            if (L.text.empty()) { continue; }
            const float y = by0 + static_cast<float>(i - scroll) * lineH;
            if (L.heading)
            {
                dl->AddRectFilled(ImVec2(bx0, y + 1.0f), ImVec2(bx0 + 5.0f, y + headS + 3.0f), IM_COL32(40, 110, 235, 255));
                dl->AddText(font, headS, ImVec2(bx0 + headIndent, y), IM_COL32(255, 226, 140, 255), L.text.c_str());
            }
            else { dl->AddText(font, bodyS, ImVec2(bx0, y + (headS - bodyS) * 0.5f), IM_COL32(226, 232, 246, 255), L.text.c_str()); }
        }
        if (maxScroll > 0)
        {
            // 右端に、送りの位置（細い棒）
            const float sx = bx1 + 2.0f, trackH = by1 - by0;
            dl->AddRectFilled(ImVec2(sx, by0), ImVec2(sx + 5.0f, by1), IM_COL32(40, 46, 70, 255), 2.5f);
            const float th = (std::max)(18.0f, trackH * static_cast<float>(visible) / static_cast<float>(total));
            const float t0 = by0 + (trackH - th) * static_cast<float>(scroll) / static_cast<float>(maxScroll);
            dl->AddRectFilled(ImVec2(sx, t0), ImVec2(sx + 5.0f, t0 + th), IM_COL32(150, 195, 255, 255), 2.5f);
        }
    }
    else if (info.subFull)
    {
        // ランキング: 左に自分のカード、右に順位の行。リプレイ: 左に一覧、右に選んだ1件の詳細（SF6 の並び）。選んだ行は、白く強調
        const float stripH = (info.subReplay || info.friendsView) ? H * 0.075f : 0.0f;
        const float top = y1 + H * 0.04f + stripH, bottom = H * 0.865f;
        if (info.subReplay)
        {
            // 絞り込みのチップ（モード / 自分 / 動画）と、ページの位置
            float cx = mx;
            const float cy0 = y1 + H * 0.025f, ch = H * 0.05f;
            for (int k = 0; k < 3; ++k)
            {
                const bool csel = (info.subFilterSel == k);
                const float cs = base * 0.8f;
                const float cw = textW(cs, info.subFilter[k]) + 34.0f;
                const bool con = info.subFilterOn[k];
                const float csk = ch * 0.22f;
                const ImVec2 qa(cx + csk, cy0), qb(cx + cw, cy0), qc(cx + cw - csk, cy0 + ch), qd(cx, cy0 + ch);
                dl->AddQuadFilled(qa, qb, qc, qd, csel ? IM_COL32(238, 244, 253, 255) : (con ? IM_COL32(30, 76, 170, 240) : IM_COL32(12, 22, 52, 235)));
                dl->AddQuad(qa, qb, qc, qd, csel ? IM_COL32(255, 210, 90, 255) : (con ? IM_COL32(120, 180, 255, 255) : IM_COL32(80, 110, 175, 210)), csel ? 2.4f : 1.2f);
                dl->AddText(font, cs, ImVec2(cx + csk + 10.0f, cy0 + (ch - cs) * 0.5f), csel ? IM_COL32(10, 24, 62, 255) : white, info.subFilter[k].c_str());
                cx += cw + 6.0f;
            }
            if (!info.subPage.empty())
            {
                // ◀ 2 / 13 ▶（端のページでは、その側の印を薄く）
                const float ps = base * 0.8f, ah = ps * 0.36f, pcy = cy0 + ch * 0.5f;
                const float px1 = W - mx - ah * 1.4f, px0 = px1 - 8.0f - textW(ps, info.subPage);
                const ImU32 on = IM_COL32(255, 220, 120, 255), off = IM_COL32(80, 100, 145, 255);
                dl->AddText(font, ps, ImVec2(px0, cy0 + (ch - ps) * 0.5f), white, info.subPage.c_str());
                dl->AddTriangleFilled(ImVec2(px0 - 8.0f - ah * 1.4f, pcy), ImVec2(px0 - 8.0f, pcy - ah), ImVec2(px0 - 8.0f, pcy + ah), info.subPrev ? on : off);
                dl->AddTriangleFilled(ImVec2(px1 + ah * 1.4f, pcy), ImVec2(px1, pcy - ah), ImVec2(px1, pcy + ah), info.subNext ? on : off);
            }
        }
        if (info.friendsView)
        {
            const float flistL = mx, flistR = W * 0.60f;
            // 4 つの見出し
            float cx = mx;
            const float cy0 = y1 + H * 0.025f, ch = H * 0.052f, cs = base * 0.8f;
            for (int k = 0; k < 4; ++k)
            {
                const bool on = info.friendSection == k;
                const bool cur = on && info.friendOnHeads;
                const bool badge = k == 1 && info.friendBadge > 0;
                const float cw = textW(cs, info.friendHeads[k]) + 24.0f + (badge ? ch : 0.0f);
                dl->AddRectFilled(ImVec2(cx, cy0), ImVec2(cx + cw, cy0 + ch), on ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 235), 3.0f);
                dl->AddRect(ImVec2(cx, cy0), ImVec2(cx + cw, cy0 + ch), cur ? IM_COL32(255, 210, 90, 255) : IM_COL32(80, 110, 175, 210), 3.0f, 0, cur ? 2.6f : 1.2f);
                dl->AddText(font, cs, ImVec2(cx + 12.0f, cy0 + (ch - cs) * 0.5f), on ? IM_COL32(10, 24, 62, 255) : white, info.friendHeads[k].c_str());
                if (badge)
                {
                    const std::string n = std::to_string(info.friendBadge);
                    const ImVec2 bc(cx + cw - ch * 0.55f, cy0 + ch * 0.5f);
                    dl->AddCircleFilled(bc, ch * 0.36f, IM_COL32(226, 54, 68, 255), 20);
                    dl->AddText(font, cs * 0.9f, ImVec2(bc.x - textW(cs * 0.9f, n) * 0.5f, bc.y - cs * 0.45f), white, n.c_str());
                }
                cx += cw + 6.0f;
            }
            const int total = static_cast<int>(info.friendRows.size());
            const int vis = netplay::ranked_menu::kRankPageRows;
            const float gap = H * 0.010f, rowH = (bottom - top + gap) / static_cast<float>(vis) - gap, skew = H * 0.018f;
            const int first = (std::max)(0, info.friendSel) / vis * vis;
            for (int k = 0; k < vis && first + k < total; ++k)
            {
                const int i = first + k;
                const auto& r = info.friendRows[static_cast<size_t>(i)];
                const bool sel = i == info.friendSel;
                const float y = top + k * (rowH + gap);
                const ImVec2 a(flistL + skew, y), b(flistR, y), c2(flistR - skew, y + rowH), d(flistL, y + rowH);
                dl->AddQuadFilled(a, b, c2, d, sel ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 235));
                dl->AddQuad(a, b, c2, d, sel ? IM_COL32(255, 210, 90, 255) : IM_COL32(80, 110, 175, 210), sel ? 2.6f : 1.4f);
                const ImU32 nameC = sel ? IM_COL32(10, 24, 62, 255) : white;
                const ImU32 subC = sel ? IM_COL32(60, 80, 130, 255) : IM_COL32(170, 190, 225, 255);
                const ImU32 dot = r.stateKind == 1 ? IM_COL32(90, 220, 130, 255) : r.stateKind == 2 ? IM_COL32(255, 180, 70, 255) : r.stateKind == 3 ? IM_COL32(235, 90, 90, 255) : IM_COL32(110, 118, 145, 255);
                dl->AddCircleFilled(ImVec2(flistL + skew + 12.0f, y + rowH * 0.5f), rowH * 0.11f, dot, 16);
                // ボタンは右端から
                float bx1 = flistR - skew - 8.0f;
                for (int j = 1; j >= 0; --j)
                {
                    if (r.btn[j].empty()) { continue; }
                    const float bs = base * 0.74f, bw = textW(bs, r.btn[j]) + 16.0f, bx0 = bx1 - bw;
                    const bool focus = sel && info.friendCol == j + 1;
                    dl->AddRectFilled(ImVec2(bx0, y + rowH * 0.18f), ImVec2(bx1, y + rowH * 0.82f), focus ? IM_COL32(40, 100, 220, 255) : (sel ? IM_COL32(190, 205, 235, 255) : IM_COL32(24, 40, 86, 235)), 3.0f);
                    dl->AddRect(ImVec2(bx0, y + rowH * 0.18f), ImVec2(bx1, y + rowH * 0.82f), focus ? IM_COL32(255, 210, 90, 255) : IM_COL32(90, 120, 180, 220), 3.0f, 0, focus ? 2.6f : 1.2f);
                    dl->AddText(font, bs, ImVec2(bx0 + 8.0f, y + (rowH - bs) * 0.5f), focus ? white : (sel ? IM_COL32(10, 24, 62, 255) : white), r.btn[j].c_str());
                    bx1 = bx0 - 6.0f;
                }
                const float tx = flistL + skew + 24.0f;
                if (!r.state.empty())
                {
                    const float ss = base * 0.64f, sw = textW(ss, r.state);
                    dl->AddText(font, ss, ImVec2(bx1 - 4.0f - sw, y + (rowH - ss) * 0.5f), subC, r.state.c_str());
                    bx1 -= sw + 12.0f;
                }
                const float room = (std::max)(30.0f, bx1 - tx);
                const float n1 = fit(base * 0.90f, r.name, room);
                dl->AddText(font, n1, ImVec2(tx, y + 2.0f), nameC, r.name.c_str());
                const std::string sub = r.tag.empty() ? r.tier : r.tag + "  " + r.tier;
                const float n2 = fit(base * 0.66f, sub, room);
                dl->AddText(font, n2, ImVec2(tx, y + rowH - n2 - 3.0f), subC, sub.c_str());
            }
            if (first > 0) { dl->AddTriangleFilled(ImVec2(flistR - 20.0f, top - 10.0f), ImVec2(flistR - 28.0f, top - 2.0f), ImVec2(flistR - 12.0f, top - 2.0f), IM_COL32(170, 190, 225, 255)); }
            if (first + vis < total) { dl->AddTriangleFilled(ImVec2(flistR - 20.0f, bottom + 12.0f), ImVec2(flistR - 28.0f, bottom + 4.0f), ImVec2(flistR - 12.0f, bottom + 4.0f), IM_COL32(170, 190, 225, 255)); }
            if (!info.friendEmpty.empty())
            {
                const float es = fit(base * 0.85f, info.friendEmpty, flistR - flistL);
                dl->AddText(font, es, ImVec2(flistL + 4.0f, top + H * 0.02f), IM_COL32(190, 205, 235, 255), info.friendEmpty.c_str());
            }
            if (!info.friendNote.empty())
            {
                // 右上（画面の見出しの右）。下は、区切りの線と操作の案内がある
                const float ns = fit(base * 0.8f, info.friendNote, W * 0.6f);
                const float nw = font->CalcTextSizeA(ns, FLT_MAX, 0.0f, info.friendNote.c_str()).x;
                dl->AddText(font, ns, ImVec2(W * 0.975f - nw, H * 0.05f), IM_COL32(255, 220, 120, 255), info.friendNote.c_str());
            }
        }
        // ランキング・プレイヤー一覧・リプレイの一覧は、称号のプレートが読めるように、行を高くして、1 ページずつ見せる
        const bool paged = info.subRank || info.subReplayList;
        const int pageRows = info.subReplayList ? netplay::ranked_menu::kReplayPageRows : netplay::ranked_menu::kRankPageRows;
        const float gap = H * 0.010f, rowH = paged ? (bottom - top + gap) / static_cast<float>(pageRows) - gap : H * 0.078f, skew = H * 0.078f * 0.22f;
        const bool wideList = info.subReplay || info.subPlayers;   // リプレイ・プレイヤー一覧: 左に一覧、右にカード
        const float listL = wideList ? mx : W * 0.40f, listR = wideList ? (info.subPlayers ? W * 0.60f : W * 0.655f) : W - mx;
        const float cardL = wideList ? (info.subPlayers ? W * 0.625f : W * 0.685f) : mx, cardR = wideList ? W - mx * 0.6f : W * 0.36f;
        const int total = static_cast<int>(info.subRows.size());
        const int vis = paged ? pageRows : std::max(1, static_cast<int>((bottom - top + gap) / (rowH + gap)));
        int first = 0;
        if (paged) { first = std::max(0, info.subSel) / pageRows * pageRows; }
        else if (total > vis) { first = std::max(0, std::min(info.subSel - vis / 2, total - vis)); }
        const ImU32 gold = IM_COL32(255, 220, 120, 255);
        for (int k = 0; k < vis && first + k < total; ++k)
        {
            const int i = first + k;
            const netplay::ranked_menu::DialogInfo::ProfLine& L = info.subRows[static_cast<size_t>(i)];
            const bool sel = (i == info.subSel);
            const float y = top + k * (rowH + gap);
            const ImVec2 a(listL + skew, y), b(listR, y), c(listR - skew, y + rowH), d(listL, y + rowH);
            dl->AddQuadFilled(a, b, c, d, sel ? IM_COL32(238, 244, 253, 255) : (L.kind == 3 ? IM_COL32(52, 44, 20, 235) : IM_COL32(12, 22, 52, 235)));
            dl->AddQuad(a, b, c, d, sel ? IM_COL32(255, 210, 90, 255) : (L.kind == 3 ? IM_COL32(200, 160, 60, 230) : IM_COL32(80, 110, 175, 210)), sel ? 2.6f : 1.4f);
            const ImU32 nameC = sel ? IM_COL32(10, 24, 62, 255) : (L.kind == 3 ? gold : white);
            const ImU32 subC = sel ? IM_COL32(60, 80, 130, 255) : IM_COL32(170, 190, 225, 255);
            ImU32 resC = sel ? IM_COL32(0, 90, 220, 255) : IM_COL32(110, 205, 255, 255);
            if (L.kind == 5) { resC = sel ? IM_COL32(200, 40, 40, 255) : IM_COL32(255, 140, 140, 255); }
            else if (L.kind == 0 || L.kind == 3) { resC = sel ? IM_COL32(10, 24, 62, 255) : (L.kind == 3 ? gold : white); }
            const float cy0 = y + (rowH - base) * 0.5f;
            float nx = listL + skew + 14.0f;
            if (info.subReplay && L.b1.empty() && !L.mid.empty())
            {
                // 試合の一覧: 左に勝敗の色の帯、上の段に対戦者、下の段に日時とモード、右に大きなスコア（と、勝ち／負け）
                const ImU32 barC = L.kind == 4 ? IM_COL32(70, 150, 255, 255) : L.kind == 5 ? IM_COL32(235, 90, 90, 255) : IM_COL32(120, 135, 170, 255);
                dl->AddQuadFilled(ImVec2(listL + skew, y), ImVec2(listL + skew + 6.0f, y), ImVec2(listL + 6.0f, y + rowH), ImVec2(listL, y + rowH), barC);
                if (info.subReplayList)
                {
                    // 左にホスト、右にゲスト（それぞれ名前と称号のプレート）、真ん中に勝ち／負けとスコア、左上に日時とモード
                    const float midX = (listL + listR) * 0.5f, half = (listR - listL) * 0.095f;
                    const float dateS = base * 0.56f, nameS = base * 0.80f;
                    const float sz = fit(base * 1.35f, L.right, half * 2.0f - 8.0f);
                    const float sy = L.tag.empty() ? y + (rowH - sz) * 0.5f : y + rowH - sz - 5.0f;
                    dl->AddText(font, sz, ImVec2(midX - textW(sz, L.right) * 0.5f, sy), resC, L.right.c_str());
                    if (!L.tag.empty()) { const float ts = base * 0.68f; dl->AddText(font, ts, ImVec2(midX - textW(ts, L.tag) * 0.5f, y + 4.0f), resC, L.tag.c_str()); }
                    dl->AddText(font, dateS, ImVec2(nx, y + 1.0f), subC, L.mid.c_str());
                    const float ny = y + dateS + 1.0f, py = ny + nameS + 2.0f;
                    auto side = [&](const std::string& name, const std::string& title, float x0, float x1) {
                        const float room = std::max(30.0f, x1 - x0);
                        const float n1 = fit(nameS, name, room);
                        dl->AddText(font, n1, ImVec2(x0, title.empty() ? ny + (y + rowH - ny - n1) * 0.4f : ny), nameC, name.c_str());
                        if (title.empty()) { return; }
                        if (DrawPlate(dl, title, x0, py, y + rowH - 3.0f - py, room) <= 0.0f)
                        {
                            const float n2 = fit(base * 0.68f, title, room);
                            dl->AddText(font, n2, ImVec2(x0, py + 1.0f), subC, title.c_str());
                        }
                    };
                    side(L.p1, L.t1, nx, midX - half);
                    side(L.p2, L.t2, midX + half, listR - skew - 6.0f);
                    continue;
                }
                const float sz = fit(base * 1.55f, L.right, (listR - listL) * 0.3f);
                const float sw = textW(sz, L.right);
                const float sx = listR - skew - 14.0f - sw;
                dl->AddText(font, sz, ImVec2(sx, y + (rowH - sz) * 0.5f), resC, L.right.c_str());
                float tagW = 0.0f;
                if (!L.tag.empty())
                {
                    const float ts = base * 0.78f;
                    tagW = textW(ts, L.tag) + 12.0f;
                    dl->AddText(font, ts, ImVec2(sx - tagW, y + (rowH - ts) * 0.5f), resC, L.tag.c_str());
                }
                const float room = sx - tagW - nx - 6.0f;
                const float n1 = fit(base * 0.80f, L.left, std::max(30.0f, room));
                dl->AddText(font, n1, ImVec2(nx, y + rowH * 0.05f), nameC, L.left.c_str());
                const float n2 = fit(base * 0.56f, L.mid, std::max(30.0f, room));
                dl->AddText(font, n2, ImVec2(nx, y + rowH * 0.64f), subC, L.mid.c_str());
                continue;
            }
            if (info.subRank)
            {
                // ランキングの行: 左に順位のバッジ（1〜3位は金・銀・銅）、上の段に名前、下の段に称号、右に段位とポイント
                const float bs = H * 0.078f * 0.66f;
                const ImVec2 bc(nx + bs * 0.5f, y + rowH * 0.5f);
                ImU32 stateC = 0;   // プレイヤー一覧: 状態の色（オンライン 緑 / 探索中 橙 / 対戦中 赤）
                if (info.subPlayers) { stateC = L.b2 == "online" ? IM_COL32(90, 220, 130, 255) : L.b2 == "searching" ? IM_COL32(255, 180, 70, 255) : L.b2 == "in_match" ? IM_COL32(255, 100, 100, 255) : 0; }
                const int pos = info.subPlayers ? 0 : std::atoi(L.mid.c_str());
                const ImU32 medal = info.subPlayers ? stateC : (pos == 1 ? IM_COL32(240, 200, 80, 255) : pos == 2 ? IM_COL32(205, 212, 225, 255) : pos == 3 ? IM_COL32(205, 130, 70, 255) : 0);
                dl->AddCircleFilled(bc, bs * 0.5f, medal != 0 ? medal : (sel ? IM_COL32(200, 212, 238, 255) : IM_COL32(22, 40, 90, 255)), 24);
                dl->AddCircle(bc, bs * 0.5f, medal != 0 ? IM_COL32(255, 255, 255, 230) : IM_COL32(90, 125, 190, 230), 24, 1.4f);
                if (!info.subPlayers)
                {
                    const float ps = fit(base * 0.95f, L.mid, bs * 0.8f);
                    dl->AddText(font, ps, ImVec2(bc.x - textW(ps, L.mid) * 0.5f, bc.y - ps * 0.5f), (medal != 0 || sel) ? IM_COL32(10, 24, 62, 255) : white, L.mid.c_str());
                }
                const float tx0 = nx + bs + 10.0f;
                const float rsz = RankFit(font, base * (info.subPlayers && !L.mid.empty() ? 0.88f : 1.0f), L.right, (listR - listL) * 0.36f);
                const float rwid = RankWidth(font, rsz, L.right);
                float rwTot = rwid;
                if (info.subPlayers && !L.mid.empty())
                {
                    RankText(dl, font, rsz, ImVec2(listR - skew - 14.0f - rwid, y + rowH * 0.18f), resC, L.right);
                    const float ls2 = fit(base * 0.56f, L.mid, (listR - listL) * 0.36f);
                    const float lw2 = textW(ls2, L.mid);
                    dl->AddText(font, ls2, ImVec2(listR - skew - 14.0f - lw2, y + rowH * 0.58f), sel ? IM_COL32(40, 70, 130, 255) : (stateC != 0 ? stateC : subC), L.mid.c_str());
                    rwTot = std::max(rwid, lw2);
                }
                else { RankText(dl, font, rsz, ImVec2(listR - skew - 14.0f - rwid, y + (rowH - rsz) * 0.5f), resC, L.right); }
                const float room = listR - skew - 14.0f - rwTot - tx0 - 8.0f;
                if (L.tag.empty())
                {
                    const float n1 = fit(base * 0.98f, L.left, std::max(30.0f, room));
                    dl->AddText(font, n1, ImVec2(tx0, y + (rowH - n1) * 0.5f), nameC, L.left.c_str());
                }
                else
                {
                    const float n1 = fit(base * 0.82f, L.left, std::max(30.0f, room));
                    dl->AddText(font, n1, ImVec2(tx0, y + 1.0f), nameC, L.left.c_str());
                    const float py = y + base * 0.82f + 3.0f;
                    if (DrawPlate(dl, L.tag, tx0, py, y + rowH - 3.0f - py, std::max(30.0f, room)) <= 0.0f)
                    {
                        const float n2 = fit(base * 0.72f, L.tag, std::max(30.0f, room));
                        dl->AddText(font, n2, ImVec2(tx0, y + rowH * 0.64f), subC, L.tag.c_str());
                    }
                }
                continue;
            }
            if (!info.subReplay)
            {
                // 順位の数字（細い箱の中）
                const float pw = rowH * 1.0f;
                const float ps = fit(base * 1.1f, L.mid, pw - 8.0f);
                dl->AddText(font, ps, ImVec2(nx + (pw - textW(ps, L.mid)) * 0.5f, y + (rowH - ps) * 0.5f), nameC, L.mid.c_str());
                nx += pw + 10.0f;
            }
            const bool hasBtn = !L.b1.empty();
            const float btnW = (listR - listL) * 0.2f;
            const float roomR = hasBtn ? btnW * 2.0f + 20.0f : (L.right.empty() ? 0.0f : std::min(textW(base, L.right) + 24.0f, (listR - nx) * 0.42f));
            if (hasBtn)
            {
                // 本の一覧: 上の段に、番号とキャラ同士、下の段に、勝った人（横に並べると、長い名前が読めないほど小さくなる）
                const float room = std::max(30.0f, listR - skew - 14.0f - nx - roomR);
                const float n1 = fit(base * 0.86f, L.left, room);
                dl->AddText(font, n1, ImVec2(nx, y + rowH * 0.06f + (base * 0.86f - n1) * 0.5f), nameC, L.left.c_str());
                const float n2 = fit(base * 0.60f, L.mid, room);
                dl->AddText(font, n2, ImVec2(nx, y + rowH * 0.62f), resC, L.mid.c_str());
            }
            float nameMax = (listR - skew - 14.0f) - nx - roomR - (info.subReplay ? textW(base * 0.85f, L.mid) + 24.0f : 0.0f);
            if (nameMax < 20.0f) { nameMax = 20.0f; }
            const float ns = fit(base * 1.05f, L.left, nameMax);
            if (!hasBtn) { dl->AddText(font, ns, ImVec2(nx, y + (rowH - ns) * 0.5f), nameC, L.left.c_str()); }
            if (!hasBtn && info.subReplay && !L.mid.empty())
            {
                const float ms = base * 0.85f;
                dl->AddText(font, ms, ImVec2(nx + nameMax + 12.0f, y + (rowH - ms) * 0.5f), subC, L.mid.c_str());
            }
            if (hasBtn)
            {
                // ボタンが2つ: 保存 / 動画（動画は、ダウンロードのあと「動画再生」に変わる）。カーソルのあるボタンは、金の枠
                for (int k = 0; k < 2; ++k)
                {
                    const std::string& bt = k == 0 ? L.b1 : L.b2;
                    const bool bon = k == 0 ? L.b1On : L.b2On;
                    const float bx1 = listR - skew - 10.0f - (1 - k) * (btnW + 8.0f), bx0 = bx1 - btnW;
                    const float by0 = y + rowH * 0.14f, by1 = y + rowH * 0.86f;
                    const bool focus = sel && info.subCol == k && bon;
                    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), focus ? IM_COL32(40, 100, 220, 255) : (sel ? IM_COL32(190, 205, 235, 255) : IM_COL32(24, 40, 86, 235)), 3.0f);
                    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), focus ? IM_COL32(255, 210, 90, 255) : IM_COL32(90, 120, 180, 220), 3.0f, 0, focus ? 2.6f : 1.2f);
                    const float bs = fit(base * 0.9f, bt, btnW - 10.0f);
                    const ImU32 bc = !bon ? IM_COL32(120, 135, 170, 255) : (focus ? IM_COL32(255, 255, 255, 255) : (sel ? IM_COL32(10, 24, 62, 255) : white));
                    dl->AddText(font, bs, ImVec2(bx0 + (btnW - textW(bs, bt)) * 0.5f, by0 + (by1 - by0 - bs) * 0.5f), bc, bt.c_str());
                }
            }
            else if (!L.right.empty())
            {
                const float rs = fit(base * 1.0f, L.right, std::max(20.0f, roomR - 8.0f));
                dl->AddText(font, rs, ImVec2(listR - skew - 14.0f - textW(rs, L.right), y + (rowH - rs) * 0.5f), resC, L.right.c_str());
            }
            (void)cy0;
        }
        if (info.subRank && !info.subPage.empty())
        {
            // ◀ 2 / 13 ▶（端のページでは、その側の印を薄く）
            const float ps = base * 0.72f, pw = textW(ps, info.subPage), py = top - ps - 4.0f, pcy = py + ps * 0.5f, ah = ps * 0.36f;
            const float px1 = listR - 8.0f - ah * 2.0f, px0 = px1 - 8.0f - pw;
            const ImU32 on = IM_COL32(255, 220, 120, 255), off = IM_COL32(80, 100, 145, 255);
            dl->AddText(font, ps, ImVec2(px0, py), white, info.subPage.c_str());
            dl->AddTriangleFilled(ImVec2(px0 - 8.0f - ah * 1.4f, pcy), ImVec2(px0 - 8.0f, pcy - ah), ImVec2(px0 - 8.0f, pcy + ah), first > 0 ? on : off);
            dl->AddTriangleFilled(ImVec2(px1 + ah * 1.4f, pcy), ImVec2(px1, pcy - ah), ImVec2(px1, pcy + ah), first + vis < total ? on : off);
        }
        if (!paged && first > 0) { dl->AddTriangleFilled(ImVec2((listL + listR) * 0.5f, top - 10.0f), ImVec2((listL + listR) * 0.5f - 8.0f, top - 2.0f), ImVec2((listL + listR) * 0.5f + 8.0f, top - 2.0f), IM_COL32(170, 190, 225, 255)); }
        if (!paged && first + vis < total) { dl->AddTriangleFilled(ImVec2((listL + listR) * 0.5f, bottom + 12.0f), ImVec2((listL + listR) * 0.5f - 8.0f, bottom + 4.0f), ImVec2((listL + listR) * 0.5f + 8.0f, bottom + 4.0f), IM_COL32(170, 190, 225, 255)); }
        // カード
        const float cardH = (info.subReplay ? H * 0.088f * 6.0f : (bottom - top)) * ((info.subReplay && info.subCard.empty()) ? 0.0f : 1.0f);
        if (cardH > 0.0f) {
        if (!info.subNote.empty()) { const float nsz = fit(base * 0.85f, info.subNote, W - mx - cardL); dl->AddText(font, nsz, ImVec2(cardL, top + cardH + 8.0f), IM_COL32(255, 220, 120, 255), info.subNote.c_str()); }
        const bool bigArt = !info.subReplay && info.subRank && info.rkcard.valid;   // ランキング・プレイヤー一覧: 立ち絵をどんと出して、その上に情報
        if (!bigArt)
        {
            dl->AddRectFilled(ImVec2(cardL, top), ImVec2(cardR, top + cardH), IM_COL32(12, 22, 52, 225), 3.0f);
            dl->AddRect(ImVec2(cardL, top), ImVec2(cardR, top + cardH), IM_COL32(80, 110, 175, 210), 3.0f, 0, 1.4f);
        }
        float yy = top + 14.0f;
        const float inL = cardL + 16.0f, inR = cardR - 16.0f;
        if (!bigArt) { dl->AddText(font, base * 0.8f, ImVec2(inL, yy), IM_COL32(150, 180, 225, 255), info.subReplay ? "REPLAY" : "PLAYER"); }
        if (info.subReplay && info.rcard.valid)
        {
            const auto& rc = info.rcard;
            const std::string meta = rc.mode + "  " + rc.date;
            const float ms = fit(base * 0.78f, meta, inR - inL - textW(base * 0.8f, "REPLAY") - 10.0f);
            dl->AddText(font, ms, ImVec2(inR - textW(ms, meta), yy), IM_COL32(170, 190, 225, 255), meta.c_str());
        }
        yy += base * 0.8f + 10.0f;
        if (info.subReplay && info.rcard.valid)
        {
            namespace ca2 = netplay::chara_art;
            const auto& rc = info.rcard;
            auto face = [&](int idx, float fx, float fy, float fs) {
                dl->AddRectFilled(ImVec2(fx, fy), ImVec2(fx + fs, fy + fs), IM_COL32(8, 16, 44, 255));
                if (idx >= 0)
                {
                    int aw = 0, ah = 0;
                    void* art = ca2::Art(g_videoDevice, idx, &aw, &ah);
                    if (art != nullptr && aw > 0 && ah > 0) { dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(art)), ImVec2(fx, fy), ImVec2(fx + fs, fy + fs), ImVec2(0.27f, 0.02f), ImVec2(0.73f, 0.02f + 0.46f * static_cast<float>(aw) / static_cast<float>(ah))); }
                    else
                    {
                        int iw = 0, ih = 0;
                        void* ic = ca2::Icon(g_videoDevice, idx, &iw, &ih);
                        if (ic != nullptr) { dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(ic)), ImVec2(fx, fy), ImVec2(fx + fs, fy + fs)); }
                    }
                }
                else
                {
                    DrawSilhouette(dl, ImVec2(fx, fy), ImVec2(fx + fs, fy + fs), IM_COL32(40, 62, 120, 255));
                }
                dl->AddRect(ImVec2(fx, fy), ImVec2(fx + fs, fy + fs), IM_COL32(150, 180, 235, 255), 0.0f, 0, 1.4f);
            };
            const float fs = std::min((inR - inL) * 0.30f, H * 0.12f);
            const float colW = (inR - inL - 6.0f) * 0.5f;
            // 左: ホスト、右: ゲスト。真ん中に、スコア
            const float fyy = yy;
            face(rc.hostIdx, inL, fyy, fs);
            face(rc.guestIdx, inR - fs, fyy, fs);
            // スコアと勝ち／負けは、2 段まとめて顔の高さの中央に（下の名前の行に、かからないように）
            const float ts = rc.tag.empty() ? 0.0f : base * 0.72f;
            const float sz = std::min(fit(base * 1.7f, rc.score, (inR - inL) - fs * 2.0f - 8.0f), fs - ts - 2.0f);
            const float scY = fyy + (fs - sz - ts) * 0.5f;
            const ImU32 scC = rc.kind == 4 ? IM_COL32(110, 205, 255, 255) : rc.kind == 5 ? IM_COL32(255, 140, 140, 255) : white;
            dl->AddText(font, sz, ImVec2((inL + inR) * 0.5f - textW(sz, rc.score) * 0.5f, scY), scC, rc.score.c_str());
            if (!rc.tag.empty()) { dl->AddText(font, ts, ImVec2((inL + inR) * 0.5f - textW(ts, rc.tag) * 0.5f, scY + sz), scC, rc.tag.c_str()); }
            yy += fs + 4.0f;
            const float nsz = base * 0.78f;
            const float hn = fit(nsz, rc.host, colW), gn = fit(nsz, rc.guest, colW);
            dl->AddText(font, hn, ImVec2(inL, yy), white, rc.host.c_str());
            dl->AddText(font, gn, ImVec2(inR - textW(gn, rc.guest), yy), white, rc.guest.c_str());
            yy += nsz + 2.0f;
            const float cs2 = base * 0.68f;
            if (!rc.hostChar.empty()) { dl->AddText(font, fit(cs2, rc.hostChar, colW), ImVec2(inL, yy), IM_COL32(170, 190, 225, 255), rc.hostChar.c_str()); }
            if (!rc.guestChar.empty()) { const float gw = fit(cs2, rc.guestChar, colW); dl->AddText(font, gw, ImVec2(inR - textW(gw, rc.guestChar), yy), IM_COL32(170, 190, 225, 255), rc.guestChar.c_str()); }
            yy += cs2 + 8.0f;
            dl->AddLine(ImVec2(inL, yy - 4.0f), ImVec2(inR, yy - 4.0f), IM_COL32(80, 110, 175, 200), 1.2f);
            // ゲームごとの行: 番号、キャラ同士、勝ったほうに印
            const float gs = base * 0.78f;
            // 番号 / ホストのキャラ / 印 / ゲストのキャラ。真ん中は、印のぶんを必ず空ける
            const float mk = gs * 0.28f, nameL = inL + 16.0f, midX = (nameL + inR) * 0.5f, cw2 = midX - mk - 4.0f - nameL;
            auto charName = [&](const std::string& name, bool right, float y, ImU32 c) {
                auto put = [&](const std::string& t, float size, float ty) { const float s1 = fit(size, t, cw2); dl->AddText(font, s1, ImVec2(right ? inR - textW(s1, t) : nameL, ty + (size - s1) * 0.5f), c, t.c_str()); };
                const size_t par = name.find('(');
                if (par == std::string::npos || par == 0 || textW(gs, name) <= cw2) { put(name, gs, y); return; }
                // 「名雪(寝ぼけ)」のように長い名前は、かっこの前後で 2 段にする
                std::string head = name.substr(0, par);
                while (!head.empty() && head.back() == ' ') { head.pop_back(); }
                put(head, gs * 0.80f, y - gs * 0.20f);
                put(name.substr(par), gs * 0.62f, y + gs * 0.60f);
            };
            yy += 2.0f;
            for (const auto& g : rc.games)
            {
                if (yy + gs > top + cardH - 18.0f) { break; }
                char nb[16] = {};
                std::snprintf(nb, sizeof(nb), "%d", g.no);
                dl->AddText(font, gs, ImVec2(inL, yy), IM_COL32(150, 180, 225, 255), nb);
                const std::string hh = g.h.empty() ? std::string("-") : g.h, gg = g.g.empty() ? std::string("-") : g.g;
                charName(hh, false, yy, g.win == 0 ? gold : white);
                charName(gg, true, yy, g.win == 1 ? gold : white);
                const float my = yy + gs * 0.5f;
                if (g.win == 0) { dl->AddTriangleFilled(ImVec2(midX - mk * 0.5f, my), ImVec2(midX + mk * 0.5f, my - mk), ImVec2(midX + mk * 0.5f, my + mk), gold); }
                else if (g.win == 1) { dl->AddTriangleFilled(ImVec2(midX + mk * 0.5f, my), ImVec2(midX - mk * 0.5f, my - mk), ImVec2(midX - mk * 0.5f, my + mk), gold); }
                yy += gs * 1.5f;
            }
            const std::string vt = std::string(netplay::i18n::Tr("Video")) + " " + std::to_string(rc.videos);
            const float vs2 = base * 0.75f;
            dl->AddText(font, vs2, ImVec2(inL, top + cardH - vs2 - 8.0f), IM_COL32(170, 190, 225, 255), vt.c_str());
        }
        else if (!info.subReplay && info.subRank && info.rkcard.valid)
        {
            // 立ち絵を、カードの枠いっぱいに大きく（左右は、中央を残して切る）。その上に、下から、順位・段位とレート・名前・称号を重ねる
            namespace ca3 = netplay::chara_art;
            const auto& rk = info.rkcard;
            const float ax0 = cardL - mx * 0.4f, ax1 = cardR, ay0 = top, ay1 = top + cardH;
            const float cwid = ax1 - ax0;
            dl->AddRectFilled(ImVec2(ax0, ay0), ImVec2(ax1, ay1), IM_COL32(10, 20, 50, 235), 3.0f);
            if (rk.charIdx >= 0)
            {
                int aw = 0, ah = 0;
                void* art = ca3::Art(g_videoDevice, rk.charIdx, &aw, &ah);
                if (art != nullptr && aw > 0 && ah > 0)
                {
                    const float ra = cwid / (ay1 - ay0), ia = static_cast<float>(aw) / static_cast<float>(ah);
                    const float vf = std::min(1.0f, ra / ia);   // 見える幅の割合
                    dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(art)), ImVec2(ax0, ay0), ImVec2(ax1, ay1), ImVec2(0.5f - vf * 0.5f, 0.0f), ImVec2(0.5f + vf * 0.5f, 1.0f));
                }
            }
            else { DrawSilhouette(dl, ImVec2(ax0, ay0), ImVec2(ax1, ay1 - (ay1 - ay0) * 0.30f), IM_COL32(28, 48, 104, 255)); }   // 読み込み中: 影を出す
            // 下から暗くして、文字を読みやすく
            dl->AddRectFilledMultiColor(ImVec2(ax0, ay1 - (ay1 - ay0) * 0.52f), ImVec2(ax1, ay1), IM_COL32(6, 12, 34, 0), IM_COL32(6, 12, 34, 0), IM_COL32(6, 12, 34, 235), IM_COL32(6, 12, 34, 235));
            dl->AddRect(ImVec2(ax0, ay0), ImVec2(ax1, ay1), IM_COL32(80, 110, 175, 210), 3.0f, 0, 1.4f);
            const float tx = ax0 + 12.0f, tmax = cwid - 24.0f;
            float by = ay1 - 12.0f;
            auto shadowText = [&](float sz, float yTop, const std::string& t, ImU32 col) {
                dl->AddText(font, sz, ImVec2(tx + 1.5f, yTop + 1.5f), IM_COL32(0, 6, 24, 235), t.c_str());
                dl->AddText(font, sz, ImVec2(tx, yTop), col, t.c_str());
            };
            if (!rk.pos.empty()) { const float ps = fit(base * 1.5f, rk.pos, tmax); by -= ps; shadowText(ps, by, rk.pos, gold); by -= 4.0f; }
            for (int li = static_cast<int>(rk.lines.size()) - 1; li >= 0; --li)
            {
                if (rk.lines[static_cast<size_t>(li)].empty()) { continue; }
                const float ls2 = fit(base * 0.72f, rk.lines[static_cast<size_t>(li)], tmax);
                by -= ls2; shadowText(ls2, by, rk.lines[static_cast<size_t>(li)], IM_COL32(180, 200, 235, 255)); by -= 3.0f;
            }
            if (!rk.rating.empty()) { const float rs = fit(base * 0.85f, rk.rating, tmax); by -= rs; shadowText(rs, by, rk.rating, IM_COL32(215, 226, 245, 255)); by -= 3.0f; }
            if (!rk.tier.empty())
            {
                const float ts = RankFit(font, base * 1.25f, rk.tier, tmax), th = RankHeight(ts, rk.tier);
                by -= th;
                RankText(dl, font, ts, ImVec2(tx, by + (th - ts) * 0.5f), gold, rk.tier, IM_COL32(0, 6, 24, 235));
                by -= 4.0f;
            }
            { const float ns = fit(base * 1.3f, rk.name, tmax); by -= ns; shadowText(ns, by, rk.name, white); by -= 4.0f; }
            if (PlateTex(rk.title) != nullptr)
            {
                const float ph = base * 1.5f;
                by -= ph + 2.0f;
                DrawPlate(dl, rk.title, tx, by, ph, tmax);
            }
            else if (!rk.title.empty())
            {
                const float ts = fit(base * 0.72f, rk.title, tmax - 14.0f);
                const float tw = textW(ts, rk.title) + 14.0f;
                by -= ts + 6.0f;
                dl->AddRectFilled(ImVec2(tx, by), ImVec2(tx + tw, by + ts + 6.0f), IM_COL32(10, 24, 70, 225), 2.0f);
                dl->AddText(font, ts, ImVec2(tx + 7.0f, by + 3.0f), IM_COL32(205, 225, 255, 255), rk.title.c_str());
            }
        }
        else
        for (const netplay::ranked_menu::DialogInfo::ProfLine& L : info.subCard)
        {
            if (L.kind == 2)
            {
                const float rs = L.right.empty() ? 0.0f : fit(base * 1.0f, L.right, (inR - inL) * 0.45f);
                const float ns = TitledFit(font, base * 1.5f, L.left, inR - inL);
                TitledText(dl, font, ns, ImVec2(inL, yy), white, L.left);
                yy += ns + 8.0f;
                if (!L.right.empty()) { dl->AddText(font, rs, ImVec2(inL, yy), gold, L.right.c_str()); yy += rs + 14.0f; }
            }
            else if (L.kind == 3)
            {
                const float ps = fit(base * 2.4f, L.left, inR - inL);
                dl->AddText(font, ps, ImVec2(inL, yy), gold, L.left.c_str());
                yy += ps + 8.0f;
            }
            else
            {
                const float ls = base * 0.95f;
                const float rw0 = L.right.empty() ? 0.0f : textW(ls, L.right);
                const float lsz = fit(ls, L.left, std::max(30.0f, (inR - inL) - rw0 - 10.0f));
                dl->AddText(font, lsz, ImVec2(inL, yy), IM_COL32(205, 218, 240, 255), L.left.c_str());
                if (!L.right.empty()) { dl->AddText(font, ls, ImVec2(inR - rw0, yy), white, L.right.c_str()); }
                yy += ls * 1.5f;
            }
        }
        }
    }
    else if (info.tabIndex == 1)
    {
        // コントローラー: 左にメニュー（プレイヤー・設定変更・元に戻す）、右に、8つの割り当て
        const float rowH = H * 0.075f;
        const float gap = H * 0.012f;
        const float skew = rowH * 0.22f;
        const float lx = mx, lw = W * 0.30f;
        float y = y2 + H * 0.05f;
        for (int i = 0; i < 3; ++i)
        {
            const bool sel = (i == info.ctrlMenuSel);
            const ImVec2 a(lx + skew, y), b(lx + lw, y), c(lx + lw - skew, y + rowH), d(lx, y + rowH);
            dl->AddQuadFilled(a, b, c, d, sel ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 235));
            dl->AddQuad(a, b, c, d, sel ? IM_COL32(120, 190, 255, 255) : IM_COL32(80, 110, 175, 210), sel ? 2.6f : 1.4f);
            const ImU32 fg = sel ? IM_COL32(10, 24, 62, 255) : white;
            const float ls = fit(base * 1.0f, info.ctrlMenu[i], lw * 0.55f);
            dl->AddText(font, ls, ImVec2(lx + skew + 10.0f, y + (rowH - ls) * 0.5f), fg, info.ctrlMenu[i].c_str());
            if (!info.ctrlMenuValue[i].empty())
            {
                const float vs = base * 1.0f;
                const float vw = textW(vs, info.ctrlMenuValue[i]);
                dl->AddText(font, vs, ImVec2(lx + lw - skew - 14.0f - vw, y + (rowH - vs) * 0.5f), fg, info.ctrlMenuValue[i].c_str());
            }
            y += rowH + gap;
        }
        const float rx = W * 0.40f, rw = W - mx - rx;
        float ry = y2 + H * 0.03f;
        // 「1P コントローラー」の見出しは、左のメニューの「プレイヤー 1P」と重なるので、出さない（その行に、列の見出しを置く）
        ry += base * 1.0f + H * 0.02f;
        // 列: 名前 | キーボード（キーの形の札）| パッド（青い札）。方向の4つと、ボタンの4つは、少し間をあけて、色の帯で分ける
        const float lh = H * 0.052f, rgap = H * 0.006f, grpGap = H * 0.022f;
        const float c0 = rx + 16.0f, nameW = rw * 0.17f;
        const float k0 = rx + nameW + 8.0f, kW = (rw - nameW - 24.0f) * 0.38f;
        const float p0x = k0 + kW + 8.0f, pW = rx + rw - 8.0f - p0x;
        {
            const float hs = base * 0.72f;
            const std::string hk = netplay::i18n::Tr("Keyboard"), hp2 = netplay::i18n::Tr("Pad");
            dl->AddText(font, hs, ImVec2(k0 + (kW - textW(hs, hk)) * 0.5f, ry - hs - 3.0f), IM_COL32(150, 185, 235, 255), hk.c_str());
            dl->AddText(font, hs, ImVec2(p0x + (pW - textW(hs, hp2)) * 0.5f, ry - hs - 3.0f), IM_COL32(150, 185, 235, 255), hp2.c_str());
        }
        for (int i = 0; i < 8; ++i)
        {
            if (i == 4) { ry += grpGap; }
            const bool sel = (i == info.ctrlListSel);
            const bool cap = sel && info.ctrlCapture;
            const ImVec2 r0(rx, ry), r1(rx + rw, ry + lh);
            dl->AddRectFilled(r0, r1, sel ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 220));
            dl->AddRect(r0, r1, sel ? IM_COL32(255, 210, 90, 255) : IM_COL32(60, 90, 150, 200), 0.0f, 0, sel ? 2.4f : 1.0f);
            dl->AddRectFilled(ImVec2(rx, ry), ImVec2(rx + 4.0f, ry + lh), i < 4 ? IM_COL32(90, 170, 255, 255) : IM_COL32(255, 190, 80, 255));
            const ImU32 fg = sel ? IM_COL32(10, 24, 62, 255) : white;
            dl->AddText(font, base * 1.0f, ImVec2(c0, ry + (lh - base) * 0.5f), fg, info.ctrlSlot[i].c_str());
            // 「キー  /  パッド」を、2つに分ける（古い形式で、片方だけのときは、あるほうだけ）
            std::string kt, pt;
            const std::string& val = info.ctrlBind[i];
            const size_t sp = val.find("  /  ");
            if (sp != std::string::npos) { kt = val.substr(0, sp); pt = val.substr(sp + 5); }
            else if (val.rfind("PAD", 0) == 0 || val.rfind("Pad", 0) == 0) { pt = val; }
            else { kt = val; }
            if (kt == "-" ) { kt.clear(); }
            auto chip = [&](float x0, float w0, const std::string& t, bool padStyle) {
                const float cy0 = ry + lh * 0.14f, cy1 = ry + lh * 0.86f;
                ImU32 fill = padStyle ? IM_COL32(20, 50, 120, 235) : IM_COL32(28, 40, 76, 235);
                ImU32 edge = padStyle ? IM_COL32(100, 160, 240, 255) : IM_COL32(150, 170, 210, 255);
                ImU32 txt = padStyle ? IM_COL32(170, 215, 255, 255) : white;
                if (sel) { fill = padStyle ? IM_COL32(205, 224, 252, 255) : IM_COL32(222, 230, 245, 255); txt = IM_COL32(10, 24, 62, 255); }
                if (cap && !padStyle) { fill = IM_COL32(255, 226, 190, 255); edge = IM_COL32(220, 90, 20, 255); txt = IM_COL32(180, 60, 0, 255); }
                dl->AddRectFilled(ImVec2(x0, cy0), ImVec2(x0 + w0, cy1), fill, 4.0f);
                dl->AddRect(ImVec2(x0, cy0), ImVec2(x0 + w0, cy1), edge, 4.0f, 0, 1.2f);
                if (t.empty()) { return; }
                const float ts = fit(base * 0.92f, t, w0 - 12.0f);
                dl->AddText(font, ts, ImVec2(x0 + (w0 - textW(ts, t)) * 0.5f, (cy0 + cy1) * 0.5f - ts * 0.5f), txt, t.c_str());
            };
            chip(k0, kW, kt, false);
            chip(p0x, pW, pt, true);
            ry += lh + rgap;
        }
        if (!info.ctrlNote.empty())
        {
            const float ns = fit(base * 0.9f, info.ctrlNote, W - mx * 2.0f);
            dl->AddText(font, ns, ImVec2(mx, H * 0.845f), IM_COL32(255, 220, 120, 255), info.ctrlNote.c_str());
        }
    }
    else if (info.tabIndex == 5)
    {
        // チャット: ふだんは、メッセージ一覧だけ（半透明の1つの箱）。決定で、定型文の箱が、左に開く（メッセージ一覧は、右に残る）
        const float top = y2 + H * 0.025f, bottom = H * 0.82f;
        const float lx0 = W * 0.04f, lx1 = W * 0.50f;
        const float rx0 = info.chatPicker ? W * 0.52f : W * 0.04f, rx1 = W * 0.96f;
        const ImU32 boxFill = IM_COL32(8, 18, 48, 150), boxLine = IM_COL32(110, 150, 215, 200);
        const float hs = base * 0.9f;
        // メッセージ一覧の箱
        dl->AddRectFilled(ImVec2(rx0, top), ImVec2(rx1, bottom), boxFill, 4.0f);
        dl->AddRect(ImVec2(rx0, top), ImVec2(rx1, bottom), boxLine, 4.0f, 0, 1.4f);
        dl->AddText(font, hs, ImVec2(rx0 + 10.0f, top + 6.0f), IM_COL32(150, 185, 235, 255), info.chatHeadMessages.c_str());
        {
            const float ms = base * 0.9f;
            const float wrapW = (rx1 - rx0) - 22.0f;
            const float areaTop = top + 6.0f + hs + 8.0f;
            const float barH = info.chatPicker ? 0.0f : (base * 1.0f + 18.0f);      // 下の「定型文を開く」の帯
            const float areaBottom = bottom - 8.0f - (barH > 0.0f ? barH + 6.0f : 0.0f);
            float y = areaBottom;
            // 吹き出し: 相手のは左・青、自分のは右・明るい青。名前と称号は、上の小さい行
            const float ns = base * 0.68f, ts = base * 0.95f;
            for (size_t k = info.chatMsgs.size(); k-- > 0;)
            {
                const auto& m = info.chatMsgs[k];
                const float maxBW = wrapW * 0.80f;
                const ImVec2 sz = font->CalcTextSizeA(ts, FLT_MAX, maxBW - 22.0f, m.text.c_str());
                const float bw = std::min(maxBW, sz.x + 22.0f), bh = sz.y + 12.0f;
                y -= bh + ns + 9.0f;
                if (y < areaTop) { break; }
                const float bx0 = m.mine ? (rx1 - 11.0f - bw) : (rx0 + 11.0f);
                const ImU32 nameC = m.mine ? IM_COL32(255, 226, 140, 255) : IM_COL32(150, 195, 255, 255);
                // 名前と称号の行
                std::string nl = m.name;
                float nx = m.mine ? (rx1 - 11.0f) : (rx0 + 11.0f);
                const float nw = textW(ns, nl);
                const float tsz = ns * 0.92f;
                const bool chatPlate = PlateTex(m.title) != nullptr;
                const float chatPlateH = ns + 5.0f;
                const float tw = m.title.empty() ? 0.0f : (chatPlate ? chatPlateH * kPlateAspect : textW(tsz, m.title) + 12.0f);
                const float rowW = nw + (m.title.empty() ? 0.0f : tw + 6.0f);
                float cx = m.mine ? (nx - rowW) : nx;
                dl->AddText(font, ns, ImVec2(cx, y), nameC, nl.c_str());
                if (chatPlate) { DrawPlate(dl, m.title, cx + nw + 6.0f, y - 2.0f, chatPlateH); }
                else if (!m.title.empty())
                {
                    const float chx = cx + nw + 6.0f;
                    dl->AddRectFilled(ImVec2(chx, y - 1.0f), ImVec2(chx + tw, y + ns + 2.0f), IM_COL32(10, 24, 70, 230), 2.0f);
                    dl->AddText(font, tsz, ImVec2(chx + 6.0f, y + (ns - tsz) * 0.5f), IM_COL32(205, 225, 255, 255), m.title.c_str());
                }
                const float by0 = y + ns + 5.0f;
                dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx0 + bw, by0 + bh), m.mine ? IM_COL32(36, 90, 200, 240) : IM_COL32(20, 36, 86, 240), 7.0f);
                dl->AddRect(ImVec2(bx0, by0), ImVec2(bx0 + bw, by0 + bh), m.mine ? IM_COL32(140, 190, 255, 255) : IM_COL32(80, 115, 185, 230), 7.0f, 0, 1.2f);
                dl->AddText(font, ts, ImVec2(bx0 + 11.0f, by0 + 6.0f), white, m.text.c_str(), nullptr, maxBW - 22.0f);
                y -= 5.0f;
            }
            if (info.chatMsgs.empty())
            {
                const std::string em = netplay::i18n::Tr("No messages yet.");
                const float es = base * 0.9f;
                dl->AddText(font, es, ImVec2(rx0 + ((rx1 - rx0) - textW(es, em)) * 0.5f, areaTop + (areaBottom - areaTop) * 0.45f), IM_COL32(150, 175, 215, 255), em.c_str());
            }
            if (!info.chatPicker)
            {
                const bool sel = !info.tabFocus && !info.backFocus;      // カーソルは、ここ
                const ImVec2 b0(rx0 + 8.0f, bottom - 8.0f - barH), b1(rx1 - 8.0f, bottom - 8.0f);
                const float skb = barH * 0.22f;
                const ImVec2 qa(b0.x + skb, b0.y), qb(b1.x, b0.y), qc(b1.x - skb, b1.y), qd(b0.x, b1.y);
                dl->AddQuadFilled(qa, qb, qc, qd, sel ? IM_COL32(238, 244, 253, 245) : IM_COL32(12, 22, 52, 200));
                dl->AddQuad(qa, qb, qc, qd, sel ? IM_COL32(255, 210, 90, 255) : IM_COL32(80, 110, 175, 210), sel ? 2.4f : 1.2f);
                const float ls = fit(base * 1.0f, info.chatOpenLabel, (b1.x - b0.x) - 24.0f);
                dl->AddText(font, ls, ImVec2(b0.x + 12.0f, b0.y + (barH - ls) * 0.5f), sel ? IM_COL32(10, 24, 62, 255) : white, info.chatOpenLabel.c_str());
            }
        }
        // 定型文の箱（開いているときだけ）
        if (info.chatPicker)
        {
            dl->AddRectFilled(ImVec2(lx0, top), ImVec2(lx1, bottom), boxFill, 4.0f);
            dl->AddRect(ImVec2(lx0, top), ImVec2(lx1, bottom), boxLine, 4.0f, 0, 1.4f);
            dl->AddText(font, hs, ImVec2(lx0 + 10.0f, top + 6.0f), IM_COL32(150, 185, 235, 255), info.chatHeadPhrases.c_str());
            // 分類（横並び）: 幅は、文字の長さに応じて割り振り、箱からはみ出さない
            float cy = top + 6.0f + hs + 8.0f;
            {
                const float chipH = base * 1.0f + 12.0f;
                const float cs0 = base * 0.95f;
                const size_t n = info.chatCats.size();
                const float avail = (lx1 - lx0 - 20.0f) - 6.0f * static_cast<float>(n > 0 ? n - 1 : 0);
                float sum = 0.0f;
                for (const std::string& c : info.chatCats) { sum += textW(cs0, c) + 22.0f; }
                float cx = lx0 + 10.0f;
                for (size_t i = 0; i < n; ++i)
                {
                    const float want = textW(cs0, info.chatCats[i]) + 22.0f;
                    const float w = (sum > 0.0f) ? avail * (want / sum) : want;
                    const bool cur = (static_cast<int>(i) == info.chatCatSel);
                    const float csk = chipH * 0.22f;
                    const ImVec2 qa(cx + csk, cy), qb(cx + w, cy), qc(cx + w - csk, cy + chipH), qd(cx, cy + chipH);
                    dl->AddQuadFilled(qa, qb, qc, qd, cur ? IM_COL32(238, 244, 253, 245) : IM_COL32(12, 22, 52, 200));
                    dl->AddQuad(qa, qb, qc, qd, cur ? IM_COL32(255, 210, 90, 255) : IM_COL32(80, 110, 175, 210), cur ? 2.0f : 1.0f);
                    const float ts = std::min(cs0, fit(cs0, info.chatCats[i], w - 12.0f));
                    const float tw = textW(ts, info.chatCats[i]);
                    dl->AddText(font, ts, ImVec2(cx + (w - tw) * 0.5f, cy + (chipH - ts) * 0.5f), cur ? IM_COL32(10, 24, 62, 255) : white, info.chatCats[i].c_str());
                    cx += w + 6.0f;
                }
                cy += chipH + 8.0f;
            }
            const float lh = H * 0.058f;
            for (size_t i = 0; i < info.chatItems.size() && i < 7; ++i)
            {
                const bool sel = (static_cast<int>(i) == info.chatItemSel);
                const ImVec2 p0(lx0 + 8.0f, cy), p1(lx1 - 8.0f, cy + lh);
                const float psk = lh * 0.22f;
                const ImVec2 qa(p0.x + psk, cy), qb(p1.x, cy), qc(p1.x - psk, cy + lh), qd(p0.x, cy + lh);
                dl->AddQuadFilled(qa, qb, qc, qd, sel ? IM_COL32(238, 244, 253, 245) : IM_COL32(12, 22, 52, 200));
                dl->AddQuad(qa, qb, qc, qd, sel ? IM_COL32(255, 210, 90, 255) : IM_COL32(80, 110, 175, 210), sel ? 2.4f : 1.2f);
                const float ts = fit(base * 1.0f, info.chatItems[i], (p1.x - p0.x) - 24.0f - psk);
                dl->AddText(font, ts, ImVec2(p0.x + psk + 10.0f, cy + (lh - ts) * 0.5f), sel ? IM_COL32(10, 24, 62, 255) : white, info.chatItems[i].c_str());
                cy += lh + H * 0.006f;
            }
        }
        if (!info.chatNote.empty())
        {
            const float ns = fit(base * 0.9f, info.chatNote, W - mx * 2.0f);
            dl->AddText(font, ns, ImVec2(mx, H * 0.845f), IM_COL32(255, 220, 120, 255), info.chatNote.c_str());
        }
    }
    else if (info.tabless && info.prof.valid && info.tabIndex == 2)
    {
        namespace ca = netplay::chara_art;
        const ImVec2 none(0, 0);
        (void)none;
        const float sk = W * 0.035f;
        const float px = panelL + sk + W * 0.02f, pr = W - W * 0.03f, pw = pr - px;
        // 自分のプロフィールは、称号の行を高くした分（プレートを、称号の一覧と同じ大きさで出す）、ほかの余白を詰める。下の「最近の対戦」を、いままでの位置に保つ
        const bool tight = info.titleEdit;
        float yy = y1 + H * (tight ? 0.018f : 0.025f);
        const ImU32 sub1 = IM_COL32(150, 185, 235, 255), gold = IM_COL32(255, 220, 120, 255), lineC = IM_COL32(80, 110, 175, 200);
        // ---- バナー: 左に選んだキャラの顔、右に名前・称号・段位。文字の大きさは固定なので、箱の高さは中身から決める（ranked/profile_layout.h）
        ranked::ProfileSpacing below;
        {
            const std::string sub2 = info.prof.gamesText + (info.prof.ratingText.empty() ? std::string() : std::string("   ") + info.prof.ratingText) + (info.prof.presence.empty() ? std::string() : std::string("   ") + info.prof.presence);
            const std::string idText = info.prof.userId.empty() ? std::string() : std::string(netplay::i18n::Tr("USER ID")) + "  " + info.prof.userId;
            ranked::BannerSizes bs2;
            bs2.H = H; bs2.base = base; bs2.titleRows = info.titleEdit;
            bs2.title = info.titleEdit || info.prof.titleText.empty() ? ranked::BannerTitle::None : PlateTex(info.prof.titleText) != nullptr ? ranked::BannerTitle::Plate : ranked::BannerTitle::Text;
            // 高さは、縮める前の大きさで決める（左の顔の大きさ = 文字の幅が、高さで変わるため）
            bs2.name = base * 1.35f; bs2.titleText = base * 0.8f; bs2.stats = base * 0.85f; bs2.userId = idText.empty() ? 0.0f : base * 0.74f;
            const ranked::BannerLayout bl = ranked::LayoutBanner(bs2);
            below = ranked::SpacingBelow(bs2, bl);
            const float bh = bl.height;
            dl->AddRectFilledMultiColor(ImVec2(px, yy), ImVec2(pr, yy + bh), IM_COL32(22, 50, 120, 255), IM_COL32(52, 96, 190, 255), IM_COL32(40, 80, 170, 255), IM_COL32(16, 38, 100, 255));
            dl->AddRect(ImVec2(px, yy), ImVec2(pr, yy + bh), IM_COL32(120, 170, 240, 220), 0.0f, 0, 1.4f);
            const float pS = bh - 8.0f;
            const ImVec2 q0(px + 4.0f, yy + 4.0f), q1(px + 4.0f + pS, yy + 4.0f + pS);
            dl->AddRectFilled(q0, q1, IM_COL32(8, 16, 44, 255));
            if (info.prof.charIdx >= 0)
            {
                int aw = 0, ah = 0;
                void* art = ca::Art(g_videoDevice, info.prof.charIdx, &aw, &ah);
                if (art != nullptr && aw > 0)
                {
                    // 立ち絵の、顔のあたり（上の中央）を、正方形に切って出す
                    dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(art)), q0, q1, ImVec2(0.27f, 0.02f), ImVec2(0.73f, 0.02f + 0.46f * static_cast<float>(aw) / static_cast<float>(ah)));
                }
                else
                {
                    int iw = 0, ih = 0;
                    void* ic = ca::Icon(g_videoDevice, info.prof.charIdx, &iw, &ih);
                    if (ic != nullptr) { dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(ic)), q0, q1); }
                }
            }
            else
            {
                const float cx0 = (q0.x + q1.x) * 0.5f, cy0 = (q0.y + q1.y) * 0.5f, rr = pS * 0.22f;
                dl->AddCircleFilled(ImVec2(cx0, cy0 - rr * 0.5f), rr * 0.8f, IM_COL32(120, 150, 210, 255), 24);
                dl->PathClear(); dl->PathArcTo(ImVec2(cx0, cy0 + rr * 2.1f), rr * 1.6f, 3.14159f, 6.28318f, 20); dl->PathFillConvex(IM_COL32(120, 150, 210, 255));
            }
            dl->AddRect(q0, q1, IM_COL32(180, 205, 245, 255), 0.0f, 0, 1.6f);
            const float tx = q1.x + 10.0f, tr = pr - 8.0f;
            const float rs = info.prof.rankText.empty() ? 0.0f : RankFit(font, base * 1.2f, info.prof.rankText, (tr - tx) * 0.5f);
            const float ns = fit(base * 1.35f, info.prof.name, (tr - tx) - (rs > 0.0f ? RankWidth(font, rs, info.prof.rankText) + 12.0f : 0.0f));
            dl->AddText(font, ns, ImVec2(tx + 1.5f, yy + 6.0f + 1.5f), IM_COL32(0, 8, 30, 230), info.prof.name.c_str());
            dl->AddText(font, ns, ImVec2(tx, yy + 6.0f), white, info.prof.name.c_str());
            if (rs > 0.0f) { RankText(dl, font, rs, ImVec2(tr - RankWidth(font, rs, info.prof.rankText), yy + 6.0f + (ns - rs) * 0.5f), gold, info.prof.rankText); }
            const float by2 = yy + bl.titleY - (bs2.name - ns);   // 名前が縮んだら、称号も詰める
            if (bs2.title == ranked::BannerTitle::Plate)
            {
                DrawPlate(dl, info.prof.titleText, tx, by2, bl.titleH, tr - tx);
            }
            else if (bs2.title == ranked::BannerTitle::Text)
            {
                const float ts = fit(base * 0.8f, info.prof.titleText, (tr - tx) - 14.0f);
                dl->AddRectFilled(ImVec2(tx, by2), ImVec2(tx + textW(ts, info.prof.titleText) + 12.0f, by2 + ts + 6.0f), IM_COL32(10, 24, 70, 200), 2.0f);
                dl->AddText(font, ts, ImVec2(tx + 6.0f, by2 + 3.0f), IM_COL32(205, 225, 255, 255), info.prof.titleText.c_str());
            }
            const float ss = fit(base * 0.85f, sub2, tr - tx);
            dl->AddText(font, ss, ImVec2(tx, yy + bh - ss - 6.0f), IM_COL32(215, 228, 250, 255), sub2.c_str());
            if (!info.prof.userId.empty())   // 自分のプロフィールだけ: 戦績の行の、すぐ上に、小さく「USER ID …」（先頭と末尾だけに縮めた ID。トークンではない）
            {
                const float idS = fit(base * 0.74f, idText, tr - tx);
                dl->AddText(font, idS, ImVec2(tx, yy + bh - ss - 6.0f - idS - 3.0f), IM_COL32(150, 175, 220, 255), idText.c_str());
            }
            yy += bh + below.afterBanner;
        }
        // ---- 基本情報（見出しは出さない: 場所を、戦績と対戦に回す）
        const float colW = pw * 0.52f;
        if (info.titleEdit)
        {
            const float trH = H * 0.078f, tskew = H * 0.056f * 0.22f;
            for (int k = 0; k < (info.titleHasParam ? 2 : 1); ++k)
            {
                const bool tsel = (info.titleFocus == k);
                const std::string& lab = k == 0 ? info.titleLabel : info.titleParamLabel;
                const std::string& val = k == 0 ? info.titleValue : info.titleParamValue;
                const float x1 = px, x3 = pr;
                const ImVec2 a(x1 + tskew, yy), b(x3, yy), c3(x3 - tskew, yy + trH), d(x1, yy + trH);
                dl->AddQuadFilled(a, b, c3, d, (tsel && info.titleEditing) ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 235));
                dl->AddQuad(a, b, c3, d, tsel ? IM_COL32(120, 190, 255, 255) : IM_COL32(80, 110, 175, 210), tsel ? 2.4f : 1.4f);
                const bool ed = tsel && info.titleEditing;
                const ImU32 fg = ed ? IM_COL32(10, 24, 62, 255) : white;
                const float ls = base * 0.75f;
                dl->AddText(font, ls, ImVec2(x1 + tskew + 6.0f, yy + (trH - ls) * 0.5f), ed ? IM_COL32(60, 80, 130, 255) : sub1, lab.c_str());
                const float vmax = (x3 - x1) * 0.62f;
                const float vs = fit(base * 0.85f, val, vmax);
                const float vcx = x3 - (x3 - x1) * 0.38f;
                const float pkH = std::min(H * 0.082f * 0.80f, vmax / kPlateAspect);   // 称号の一覧のプレートと同じ高さ
                if (k != 0 || DrawPlate(dl, val, vcx - pkH * kPlateAspect * 0.5f, yy + (trH - pkH) * 0.5f, pkH) <= 0.0f)
                dl->AddText(font, vs, ImVec2(vcx - textW(vs, val) * 0.5f, yy + (trH - vs) * 0.5f), ed ? IM_COL32(0, 90, 220, 255) : (tsel ? white : IM_COL32(110, 205, 255, 255)), val.c_str());
                if (ed)
                {
                    const float acy = yy + trH * 0.5f, ah = H * 0.056f * 0.2f;
                const float lx = vcx - vmax * 0.5f - 4.0f, rx = vcx + vmax * 0.5f + 4.0f;
                dl->AddTriangleFilled(ImVec2(lx - ah * 0.7f, acy), ImVec2(lx + ah * 0.3f, acy - ah), ImVec2(lx + ah * 0.3f, acy + ah), fg);
                dl->AddTriangleFilled(ImVec2(rx + ah * 0.7f, acy), ImVec2(rx - ah * 0.3f, acy - ah), ImVec2(rx - ah * 0.3f, acy + ah), fg);
                }
                yy += trH + H * 0.006f;
            }
            if (!info.titleNote.empty()) { dl->AddText(font, base * 0.7f, ImVec2(px, yy), gold, info.titleNote.c_str()); yy += base * 0.7f + 2.0f; }
        }
        if (info.titleEdit) { yy += H * 0.004f; }
        const float blockTop = yy;
        {
            // 左: 選択キャラ、称号の行（◀ 値 ▶）
            dl->AddText(font, base * 0.82f, ImVec2(px, yy), sub1, info.prof.charLabel.empty() ? netplay::i18n::Tr("Selected Character") : info.prof.charLabel.c_str());
            yy += base * 0.82f + 2.0f;
            const std::string cn = info.prof.charName.empty() ? std::string("-") : info.prof.charName;
            const float cs = fit(base * 1.1f, cn, colW);
            dl->AddText(font, cs, ImVec2(px, yy), white, cn.c_str());
            yy += cs + 6.0f;
        }
        {
            // 右: 使用キャラのドーナツ（試合数の割合）と、上位3人（顔のアイコンつき）
            const float dx0 = px + colW + pw * 0.04f, dw = pr - dx0;
            float total = 0.0f;
            for (const auto& sl : info.prof.slices) { total += static_cast<float>(sl.games); }
            const float R = (std::min)(below.donutR, dw * 0.30f);
            const ImVec2 cc(dx0 + R + 2.0f, blockTop + R + 6.0f);
            static const ImU32 pal[6] = {IM_COL32(50, 120, 235, 255), IM_COL32(235, 90, 170, 255), IM_COL32(230, 235, 245, 255), IM_COL32(255, 200, 80, 255), IM_COL32(100, 220, 160, 255), IM_COL32(140, 150, 175, 255)};
            if (total > 0.0f)
            {
                float a0 = -1.5708f;
                for (size_t k = 0; k < info.prof.slices.size() && k < 6; ++k)
                {
                    const float a1 = a0 + 6.28318f * static_cast<float>(info.prof.slices[k].games) / total;
                    dl->PathClear(); dl->PathArcTo(cc, R * 0.80f, a0, a1 - 0.02f, 24); dl->PathStroke(pal[k], 0, R * 0.34f);
                    a0 = a1;
                }
            }
            else
            {
                dl->AddCircle(cc, R * 0.80f, IM_COL32(60, 80, 130, 255), 32, R * 0.34f);
            }
            // 凡例: 顔のアイコン・名前・試合数（上位3人）
            float ly = cc.y - R - 2.0f;
            const float lx = cc.x + R + 8.0f;
            const float icS = base * 1.0f;
            for (size_t k = 0; k < info.prof.slices.size() && k < 3; ++k)
            {
                const auto& sl = info.prof.slices[k];
                dl->AddRectFilled(ImVec2(lx, ly + icS * 0.5f - 3.0f), ImVec2(lx + 6.0f, ly + icS * 0.5f + 3.0f), pal[k]);
                int ci = -1;
                for (int q = 0; q < ca::Count(); ++q) { if (netplay::i18n::Tr(ca::Get(q).name) == sl.name) { ci = q; break; } }
                float tx2 = lx + 10.0f;
                if (ci >= 0)
                {
                    int iw = 0, ih = 0;
                    void* ic = ca::Icon(g_videoDevice, ci, &iw, &ih);
                    if (ic != nullptr) { dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(ic)), ImVec2(tx2, ly), ImVec2(tx2 + icS, ly + icS)); }
                    tx2 += icS + 4.0f;
                }
                const std::string g = std::to_string(sl.games);
                const float gs = fit(base * 0.8f, g, (std::max)(12.0f, pr - tx2));   // 3 桁以上は、顔に重ならないように縮める
                if (ci < 0)
                {
                    const float ns2 = fit(gs, sl.name, (std::max)(20.0f, pr - textW(gs, g) - 6.0f - tx2));
                    dl->AddText(font, ns2, ImVec2(tx2, ly + (icS - ns2) * 0.5f), white, sl.name.c_str());
                }
                dl->AddText(font, gs, ImVec2(pr - textW(gs, g), ly + (icS - gs) * 0.5f), IM_COL32(205, 218, 240, 255), g.c_str());
                ly += icS + 3.0f;
            }
            yy = (std::max)(yy, cc.y + R + 4.0f);
        }
        yy += below.section;
        // ---- 戦績
        {
            dl->AddText(font, base * 0.85f, ImVec2(px, yy), sub1, netplay::i18n::Tr("Record"));
            dl->AddLine(ImVec2(px, yy + base * 0.85f + 3.0f), ImVec2(pr, yy + base * 0.85f + 3.0f), lineC, 1.2f);
            yy += base * 0.85f + 7.0f;
            const float ls = base * 0.92f, wx = px + pw * 0.34f;
            // 勝・敗・分の桁が多いと、右の勝率に重なる。3 行のうち、いちばん狭い行に合わせて、3 行とも同じ大きさに縮める
            float ws = ls;
            for (const auto& r : info.prof.rec) { ws = (std::min)(ws, fit(ls, r.wl, pr - textW(ls, r.rate) - 8.0f - wx)); }
            for (int k = 0; k < 3; ++k)
            {
                const auto& r = info.prof.rec[k];
                dl->AddText(font, ls, ImVec2(px, yy), white, r.label.c_str());
                dl->AddText(font, ws, ImVec2(wx, yy + (ls - ws) * 0.5f), IM_COL32(205, 218, 240, 255), r.wl.c_str());
                dl->AddText(font, ls, ImVec2(pr - textW(ls, r.rate), yy), gold, r.rate.c_str());
                yy += ls * below.linePitch;
            }
        }
        yy += below.section;
        // ---- 最近の対戦
        if (yy < H * 0.76f && info.profInvite.empty())   // 招待のボタンが出ているときは、そこがボタンの 1 段目
        {
            dl->AddText(font, base * 0.85f, ImVec2(px, yy), sub1, netplay::i18n::Tr("Recent matches"));
            dl->AddLine(ImVec2(px, yy + base * 0.85f + 3.0f), ImVec2(pr, yy + base * 0.85f + 3.0f), lineC, 1.2f);
            yy += base * 0.85f + 7.0f;
            const float ls = base * 0.88f;
            if (info.prof.recent.empty()) { dl->AddText(font, ls, ImVec2(px, yy), IM_COL32(205, 218, 240, 255), info.prof.noRecent.c_str()); }
            for (const auto& rc : info.prof.recent)
            {
                if (yy > H * 0.80f) { break; }
                const ImU32 rcol = rc.kind == 4 ? IM_COL32(110, 205, 255, 255) : rc.kind == 5 ? IM_COL32(255, 140, 140, 255) : white;
                const std::string left = rc.mode + "  " + rc.opp;
                // 右から順に置く: 結果（右端）→ スコア（その左）→ 残りが、モードと相手の名前（長ければ小さく）
                const float rsz = fit(ls, rc.result, pw * 0.30f);
                const float resW = textW(rsz, rc.result);
                const float scW = textW(ls, rc.score);
                const float gap = ls * 0.7f;
                const float scX = pr - resW - gap - scW;
                dl->AddText(font, rsz, ImVec2(pr - resW, yy + (ls - rsz) * 0.5f), rcol, rc.result.c_str());
                dl->AddText(font, ls, ImVec2(scX, yy), IM_COL32(205, 218, 240, 255), rc.score.c_str());
                const float lfs = fit(ls, left, (std::max)(40.0f, scX - gap - px));
                dl->AddText(font, lfs, ImVec2(px, yy + (ls - lfs) * 0.5f), white, left.c_str());
                yy += ls * 1.25f;
            }
        }
        // 名前を変える操作（小さく、パネルの下）
        if (!info.prof.rename.empty())
        {
            const float hs2 = fit(base * 0.72f, info.prof.rename, pw);
            dl->AddText(font, hs2, ImVec2(px, (std::max)(yy + 2.0f, H * 0.83f)), IM_COL32(110, 205, 255, 255), info.prof.rename.c_str());
        }
    }
    else if (info.tabIndex >= 2)
    {
        // プロフィール・ランキング・リプレイ: 名前と段位、戦績、直近の対戦
        float yy = y2 + H * 0.04f;
        const float cL = info.tabless ? panelL + mx * 0.6f : mx, cR = info.tabless ? W - mx * 0.6f : W - mx;
        const float x1 = cL, x2 = cL + (cR - cL) * (info.tabless ? 0.46f : 0.50f), x3 = cR;
        bool titleDrawn = false;
        for (const auto& L : info.profLines)
        {
            if (yy > H * 0.86f) { break; }   // 下の「戻る」の行に、かぶらない
            if (info.tabless && info.titleEdit && !titleDrawn && L.kind != 2 && L.kind != 6)
            {
                // 称号の行（名前の下）: ◀ 値 ▶。カーソルのある行は、白く
                titleDrawn = true;
                const float trH = H * 0.062f, tskew = trH * 0.22f;
                for (int k = 0; k < (info.titleHasParam ? 2 : 1); ++k)
                {
                    const bool tsel = (info.titleFocus == k) && info.titleEditing;
                    const std::string& lab = k == 0 ? info.titleLabel : info.titleParamLabel;
                    const std::string& val = k == 0 ? info.titleValue : info.titleParamValue;
                    const ImVec2 a(x1 + tskew, yy), b(x3, yy), c(x3 - tskew, yy + trH), d(x1, yy + trH);
                    dl->AddQuadFilled(a, b, c, d, tsel ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 235));
                    dl->AddQuad(a, b, c, d, tsel ? IM_COL32(120, 190, 255, 255) : IM_COL32(80, 110, 175, 210), tsel ? 2.4f : 1.4f);
                    const ImU32 fg = tsel ? IM_COL32(10, 24, 62, 255) : white;
                    const float ls = base * 0.85f;
                    dl->AddText(font, ls, ImVec2(x1 + tskew + 10.0f, yy + (trH - ls) * 0.5f), tsel ? IM_COL32(60, 80, 130, 255) : IM_COL32(150, 185, 235, 255), lab.c_str());
                    const float vmax = (x3 - x1) * 0.58f;
                    const float vs = fit(base * 0.95f, val, vmax);
                    const float vcx = x3 - (x3 - x1) * 0.36f;
                    const float pkH = std::min(trH * 0.86f, vmax / kPlateAspect);
                    if (k != 0 || DrawPlate(dl, val, vcx - pkH * kPlateAspect * 0.5f, yy + (trH - pkH) * 0.5f, pkH) <= 0.0f)
                    dl->AddText(font, vs, ImVec2(vcx - textW(vs, val) * 0.5f, yy + (trH - vs) * 0.5f), tsel ? IM_COL32(0, 90, 220, 255) : IM_COL32(110, 205, 255, 255), val.c_str());
                    const float acy = yy + trH * 0.5f, ah = trH * 0.2f;
                    const float lx = vcx - vmax * 0.5f - 6.0f, rx = vcx + vmax * 0.5f + 6.0f;
                    dl->AddTriangleFilled(ImVec2(lx - ah * 0.7f, acy), ImVec2(lx + ah * 0.3f, acy - ah), ImVec2(lx + ah * 0.3f, acy + ah), fg);
                    dl->AddTriangleFilled(ImVec2(rx + ah * 0.7f, acy), ImVec2(rx - ah * 0.3f, acy - ah), ImVec2(rx - ah * 0.3f, acy + ah), fg);
                    yy += trH + H * 0.008f;
                }
                if (!info.titleNote.empty()) { dl->AddText(font, base * 0.8f, ImVec2(x1, yy), IM_COL32(255, 220, 120, 255), info.titleNote.c_str()); yy += base * 0.8f + 4.0f; }
                yy += H * 0.01f;
            }
            switch (L.kind)
            {
            case 6: yy += base * 0.45f; break;
            case 1:
            {
                dl->AddText(font, base * 0.85f, ImVec2(x1, yy), IM_COL32(150, 185, 235, 255), L.left.c_str());
                const float hy = yy + base * 0.85f + 3.0f;
                dl->AddLine(ImVec2(x1, hy), ImVec2(x3, hy), IM_COL32(80, 110, 175, 200), 1.2f);
                yy += base * 1.2f + 3.0f;
                break;
            }
            case 2:
            {
                const float rs = L.right.empty() ? 0.0f : fit(base * 1.15f, L.right, (x3 - x1) * 0.4f);
                const float ns = TitledFit(font, base * 1.4f, L.left, (x3 - x1) * 0.55f);
                TitledText(dl, font, ns, ImVec2(x1, yy), white, L.left);
                if (!L.right.empty())
                {
                    dl->AddText(font, rs, ImVec2(x3 - textW(rs, L.right), yy + (ns - rs) * 0.5f), IM_COL32(255, 220, 120, 255), L.right.c_str());
                }
                yy += ns + 8.0f;
                break;
            }
            case 7:   // 操作の案内: 幅いっぱい（半分に縮めない）。水色
            {
                const float ls = fit(base * 0.95f, L.left, x3 - x1);
                dl->AddText(font, ls, ImVec2(x1, yy), IM_COL32(110, 205, 255, 255), L.left.c_str());
                yy += ls * 1.45f;
                break;
            }
            default:
            {
                const float ls = base * 0.95f;
                const ImU32 rc = L.kind == 4 ? IM_COL32(110, 205, 255, 255) : L.kind == 5 ? IM_COL32(255, 140, 140, 255) : L.kind == 3 ? IM_COL32(255, 220, 120, 255) : white;
                const float lw = fit(ls, L.left, (x2 - x1) - 12.0f);
                dl->AddText(font, lw, ImVec2(x1, yy), L.kind == 3 ? IM_COL32(255, 220, 120, 255) : white, L.left.c_str());   // 3 = 自分の行（金色）
                if (!L.mid.empty()) { dl->AddText(font, ls, ImVec2(x2, yy), IM_COL32(205, 218, 240, 255), L.mid.c_str()); }
                if (!L.right.empty())
                {
                    // 中の列と、かぶらないように、右の列だけ、必要なら、小さくする
                    const float room = x3 - x2 - (L.mid.empty() ? 0.0f : textW(ls, L.mid) + 10.0f);
                    const float rsz = fit(ls, L.right, room > 0.0f ? room : 1.0f);
                    dl->AddText(font, rsz, ImVec2(x3 - textW(rsz, L.right), yy + (ls - rsz) * 0.5f), rc, L.right.c_str());
                }
                yy += ls * 1.35f;
                break;
            }
            }
        }
    }
    else
    {
    // スイッチの行（斜めの帯）。選択中は、明るく
    const float rowH = H * ranked::kPanelRowH;
    const float rowW = W * 0.52f;
    const float gap = H * ranked::kPanelRowGap;
    const float skew = rowH * 0.22f;
    float y = y2 + H * 0.05f;
    const float firstY = y;
    if (info.charChosen >= 0)
    {
        // 選んだキャラの立ち絵: 画面の右側に、とても大きく（SF6 ふう）。設定の行の後ろに回す。下は、画面の下端で切る
        namespace ca = netplay::chara_art;
        int aw = 0, ah = 0;
        void* art = ca::Art(g_videoDevice, info.charChosen, &aw, &ah);
        const bool real = art != nullptr;
        if (art == nullptr) { art = ca::Icon(g_videoDevice, info.charChosen, &aw, &ah); }
        if (art != nullptr && aw > 0 && ah > 0)
        {
            const float aL = 0.0f, aR = W, aT = y2 + 2.0f, aB = H;   // 左端で切らない（切れ目が見えないように）
            // 立ち絵: 画面の右下に、画面の幅の6割ほど。下端は画面の下に合わせ（はみ出す分は切る）、設定の行とは、ほぼ重ならない大きさ
            const float s = real ? (W * 0.78f) / static_cast<float>(aw) : (std::min)(W * 0.30f / static_cast<float>(aw), (aB - aT) * 0.6f / static_cast<float>(ah));
            const float dw = static_cast<float>(aw) * s, dh = static_cast<float>(ah) * s;
            const ImVec2 p0(W * 0.76f - dw * 0.5f, real ? aB - dh * 0.97f : aB * 0.85f - dh);   // 右の端で切れるくらい大きく。下は画面の下で切る
            dl->PushClipRect(ImVec2(aL, aT), ImVec2(aR, aB), true);
            dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(art)), p0, ImVec2(p0.x + dw, p0.y + dh));
            dl->PopClipRect();
        }
    }
    for (int i = 0; i < ranked::kPanelRows; ++i)
    {
        const bool sel = (i == info.selected);
        const ImVec2 a(mx + skew, y), b(mx + rowW, y), c(mx + rowW - skew, y + rowH), d(mx, y + rowH);
        dl->AddQuadFilled(a, b, c, d, sel ? IM_COL32(238, 244, 253, 255) : IM_COL32(12, 22, 52, 235));
        dl->AddQuad(a, b, c, d, sel ? IM_COL32(120, 190, 255, 255) : IM_COL32(80, 110, 175, 210), sel ? 2.6f : 1.4f);
        const ImU32 fg = sel ? IM_COL32(10, 24, 62, 255) : white;
        const float ls = fit(base * 1.05f, info.rowLabel[i], rowW * 0.40f);
        dl->AddText(font, ls, ImVec2(mx + skew + 12.0f, y + (rowH - ls) * 0.5f), fg, info.rowLabel[i].c_str());
        // ◀ 値 ▶
        const float vx = mx + rowW * 0.80f;
        const float vs = base * 1.05f;
        const float vw = textW(vs, info.rowValue[i]);
        const ImU32 vc = info.rowOn[i] ? (sel ? IM_COL32(0, 100, 235, 255) : IM_COL32(110, 205, 255, 255))
                                       : (sel ? IM_COL32(95, 105, 135, 255) : IM_COL32(165, 178, 208, 255));
        dl->AddText(font, vs, ImVec2(vx - vw * 0.5f, y + (rowH - vs) * 0.5f), vc, info.rowValue[i].c_str());
        const float cy = y + rowH * 0.5f;
        const float ah = rowH * 0.22f;
        const float lx = vx - (std::max)(vw * 0.5f, 22.0f) - 16.0f;
        const float rx = vx + (std::max)(vw * 0.5f, 22.0f) + 16.0f;
        dl->AddTriangleFilled(ImVec2(lx - ah * 0.7f, cy), ImVec2(lx + ah * 0.3f, cy - ah), ImVec2(lx + ah * 0.3f, cy + ah), fg);
        dl->AddTriangleFilled(ImVec2(rx + ah * 0.7f, cy), ImVec2(rx - ah * 0.3f, cy - ah), ImVec2(rx - ah * 0.3f, cy + ah), fg);
        y += rowH + gap;
        if (i == 1)
        {
            // ランク・フリー（探す）と、確認・リプレイ（そのほか）の間に、細い点線
            const float sy = y + gap * 0.9f;
            for (float x = mx; x < mx + rowW - 4.0f; x += 8.0f) { dl->AddLine(ImVec2(x, sy), ImVec2(x + 3.0f, sy), IM_COL32(110, 140, 205, 190), 1.4f); }
            y += gap * ranked::kPanelRowSplit;
        }
    }

    // 探索が休止中: 項目の下の空いているところに、残り時間と問い合わせ先
    {
        float ny = y + 2.0f;
        const auto noteLine = [&](const std::string& text, ImU32 color) {
            const float ns = fit(base * 0.74f, text, W * 0.55f - mx);
            dl->AddText(font, ns, ImVec2(mx + 1.5f, ny + 1.5f), IM_COL32(0, 8, 30, 235), text.c_str());
            dl->AddText(font, ns, ImVec2(mx, ny), color, text.c_str());
            ny += ns + 2.0f;
        };
        for (size_t i = 0; i < info.note.size(); ++i)
        {
            const size_t colon = i == 2 ? info.note[i].find(": ") : std::string::npos;
            if (colon == std::string::npos) { noteLine(info.note[i], i < 2 ? IM_COL32(255, 220, 120, 255) : white); continue; }
            noteLine(info.note[i].substr(0, colon + 1), white);   // 問い合わせ先は、次の行に分ける（1 行だと、小さくて読めない）
            noteLine(info.note[i].substr(colon + 2), white);
        }
    }

    // 右: 自分のプロフィール
    {
        const float px = W * 0.66f, pw = W * 0.29f;
        const float ph = H * ranked::PanelRowsHeight();
        if (info.charChosen >= 0)
        {
            // キャラを選んでいるとき: PLAYER の枠は無し。立ち絵を大きく出して、右下に、名前と段位を重ねる
            namespace ca = netplay::chara_art;
            int aw = 0, ah = 0;
            void* art = ca::Art(g_videoDevice, info.charChosen, &aw, &ah);
            if (art == nullptr) { art = ca::Icon(g_videoDevice, info.charChosen, &aw, &ah); }
            const float aR = W * 0.975f, aB = H * 0.865f;
            (void)art; (void)aw; (void)ah;
            const ImU32 shadow = IM_COL32(0, 8, 30, 230);
            const float aL = W * 0.45f;
            float ty = aB - 8.0f;
            if (!info.profileRank.empty())
            {
                const float s2 = RankFit(font, base * 1.15f, info.profileRank, W * 0.4f), h2 = RankHeight(s2, info.profileRank);
                const float x = aR - 10.0f - RankWidth(font, s2, info.profileRank);
                ty -= h2;
                RankText(dl, font, s2, ImVec2(x, ty + (h2 - s2) * 0.5f), IM_COL32(255, 220, 120, 255), info.profileRank, shadow);
                ty -= 4.0f;
            }
            if (!info.profileName.empty())
            {
                const float s1 = fit(base * 1.5f, info.profileName, W * 0.4f);
                const float x = aR - 10.0f - textW(s1, info.profileName);
                ty -= s1;
                dl->AddText(font, s1, ImVec2(x + 1.5f, ty + 1.5f), shadow, info.profileName.c_str());
                dl->AddText(font, s1, ImVec2(x, ty), white, info.profileName.c_str());
            }
        }
        else
        {
        dl->AddRectFilled(ImVec2(px, firstY), ImVec2(px + pw, firstY + ph), IM_COL32(12, 22, 52, 225), 3.0f);
        dl->AddRect(ImVec2(px, firstY), ImVec2(px + pw, firstY + ph), IM_COL32(80, 110, 175, 210), 3.0f, 0, 1.4f);
        const float inW = pw - 24.0f;
        const float s0 = base * 0.8f;
        dl->AddText(font, s0, ImVec2(px + 12.0f, firstY + 10.0f), IM_COL32(150, 180, 225, 255), "PLAYER");
        if (!info.profileName.empty())
        {
            const float s1 = fit(base * 1.15f, info.profileName, inW);
            dl->AddText(font, s1, ImVec2(px + 12.0f, firstY + 10.0f + s0 + 6.0f), white, info.profileName.c_str());
        }
        if (!info.profileRank.empty())
        {
            const float s2 = RankFit(font, base * 1.0f, info.profileRank, inW), h2 = RankHeight(s2, info.profileRank);
            RankText(dl, font, s2, ImVec2(px + 12.0f, firstY + ph - h2 - 12.0f + (h2 - s2) * 0.5f), IM_COL32(255, 220, 120, 255), info.profileRank);
        }
        }
    }
    }

    // 下: 説明・状態・戻る
    const float yb = (info.tabIndex >= 1) ? H * 0.895f : H * 0.80f;
    if (info.tabIndex != 0 && info.tabIndex != 7) { dl->AddLine(ImVec2(mx * 0.5f, yb), ImVec2(W - mx * 0.5f, yb), line, 1.6f); }   // マッチング・キャラクターは、立ち絵を大きく見せるため、区切りの線は無し
    const float maxW = W - mx * 2.0f;
    const float hs = fit(base * 1.0f, info.help, maxW);
    if (info.tabIndex == 0 && !info.help.empty())
    {
        const float hs2 = fit(base * 1.0f, info.help, W * 0.58f - mx);
        dl->AddText(font, hs2, ImVec2(mx + 1.5f, yb + 11.5f), IM_COL32(0, 8, 30, 235), info.help.c_str());
        dl->AddText(font, hs2, ImVec2(mx, yb + 10.0f), white, info.help.c_str());
    }
    if (info.tabIndex == 0 && !info.status.empty())
    {
        const float ss = fit(base * 0.95f, info.status, maxW);
        dl->AddText(font, ss, ImVec2(mx, yb + 10.0f + (info.help.empty() ? 0.0f : hs + 6.0f)), IM_COL32(255, 220, 120, 255), info.status.c_str());
    }
    {
        const float bs = base * 1.0f;
        const float by = H * 0.925f;
        const ImU32 backFg = info.backFocus ? IM_COL32(10, 24, 60, 255) : white;
        if (info.backFocus)
        {
            // 「戻る」にカーソルがある: 白い帯に金色の枠（決定か、キャンセルで閉じる）
            const float bw = bs * 0.55f + 10.0f + textW(bs, info.hint) + 26.0f;
            dl->AddRectFilled(ImVec2(mx - 6.0f, by - 5.0f), ImVec2(mx - 6.0f + bw, by + bs + 7.0f), IM_COL32(255, 255, 255, 240), 3.0f);
            dl->AddRect(ImVec2(mx - 6.0f, by - 5.0f), ImVec2(mx - 6.0f + bw, by + bs + 7.0f), IM_COL32(255, 210, 90, 255), 3.0f, 0, 2.4f);
        }
        dl->AddTriangleFilled(ImVec2(mx + 4.0f, by + bs * 0.5f), ImVec2(mx + 4.0f + bs * 0.55f, by + 1.0f), ImVec2(mx + 4.0f + bs * 0.55f, by + bs - 1.0f), backFg);
        dl->AddText(font, bs, ImVec2(mx + 4.0f + bs * 0.55f + 10.0f, by), backFg, info.hint.c_str());
        float btnEndX = 0.0f;
        {
            // 「戻る」の隣: 「タイトルへ戻る」「キャラ選択へ戻る」のボタン（タイトル画面では出ない。キャラ選択は、対戦画面だけ）
            float tx0 = mx - 6.0f + (bs * 0.55f + 10.0f + textW(bs, info.hint) + 26.0f) + 18.0f;
            const std::string* labels[2] = {&info.titleBtn, &info.charBtn};
            const bool focus[2] = {info.titleBtnFocus, info.charBtnFocus};
            for (int k = 0; k < 2; ++k)
            {
                if (labels[k]->empty()) { continue; }
                const float tw = textW(bs, *labels[k]) + 28.0f;
                const bool tf = focus[k];
                dl->AddRectFilled(ImVec2(tx0, by - 5.0f), ImVec2(tx0 + tw, by + bs + 7.0f), tf ? IM_COL32(255, 255, 255, 240) : IM_COL32(24, 40, 86, 235), 3.0f);
                dl->AddRect(ImVec2(tx0, by - 5.0f), ImVec2(tx0 + tw, by + bs + 7.0f), tf ? IM_COL32(255, 210, 90, 255) : IM_COL32(90, 120, 180, 220), 3.0f, 0, tf ? 2.4f : 1.2f);
                dl->AddText(font, bs, ImVec2(tx0 + 14.0f, by), tf ? IM_COL32(10, 24, 60, 255) : white, labels[k]->c_str());
                tx0 += tw + 12.0f;
                btnEndX = tx0;
            }
        }
        std::string right = info.backHint + "      " + std::string(netplay::i18n::Tr(info.tabIndex == 0 ? "Up/Down: select   Left/Right: change   Down(end): Back" : "Left/Right: tabs   Up: tab row   Down: Back"));
        if (info.multiGrid || info.netCards) { right = info.backHint + std::string("      ") + netplay::i18n::Tr("Left/Right: select   Enter: open   Esc: close"); }
        else if (info.friendsView) { right = info.backHint + "      " + std::string(netplay::i18n::Tr(info.friendOnHeads ? "Left/Right: section   Down: list   Esc: back" : "Up/Down: select   Left/Right: button   Enter: open   Esc: back")); }
        else if (info.subFull) { right = info.backHint + "      " + std::string(netplay::i18n::Tr(info.subReplayList ? "Up/Down: select   Left/Right: page   Enter: open   Esc: back" : info.subReplay ? "Left/Right: page / button   Enter: open / press" : info.subRank ? "Up/Down: select   Left/Right: page   Enter: profile   Esc: back" : "Up/Down: select   Esc: back")); }
        else if (info.tabless && info.titleEdit) { right = info.backHint + "      " + std::string(netplay::i18n::Tr(info.titleEditing ? "Up/Down: select   Left/Right: page   Enter: choose   Esc: back" : "Enter: change title   Down: Back   Esc: back")); }
        else if (info.tabless) { right = info.backHint + "      " + std::string(netplay::i18n::Tr(info.profBtns.empty() ? "Down: Back   Esc: back" : "Up: buttons   Down: Back   Esc: back")); }
        if (info.newsView) { right = info.backHint + "      " + std::string(netplay::i18n::Tr("Up/Down: scroll   Enter: back")); }
        if (info.chatOnly) { right = info.backHint + "      " + std::string(netplay::i18n::Tr(info.chatPicker ? "Left/Right: category   Up/Down: select   Enter: send   Esc: back" : "Enter: phrases   Down: Back   Esc: close")); }
        const float rs = fit(base * 0.8f, right, btnEndX > 0.0f ? std::max(60.0f, std::min(maxW * 0.7f, W - mx - btnEndX - 8.0f)) : maxW * 0.7f);
        const float rw = textW(rs, right);
        if (info.tabIndex == 0)
        {
            // 立ち絵が右に大きく出るので、操作の説明は、「戻る」の隣に、左寄せ（キャラにかぶらない）
            const float backEnd = mx + 4.0f + bs * 0.55f + 10.0f + textW(bs, info.hint) + 26.0f;
            const float lx = (btnEndX > 0.0f ? btnEndX : backEnd) + 14.0f;
            // 短い説明にする（長いと、文字が小さくなる）
            const std::string shortHint = netplay::i18n::Tr("Up/Down: select   Left/Right: change");
            right = shortHint;
            // 操作の説明: マッチングは「戻る」の上の左端に（SF6 の説明文の位置）。キャラクターは、格子を下まで使うので、「戻る」の横に。立ち絵に少し重なっても読めるよう、影をつける
            const float ls = fit(base * 0.85f, right, W * 0.40f - mx);
            const ImVec2 hp = ImVec2(mx, by - ls - 12.0f);
            dl->AddText(font, ls, ImVec2(hp.x + 1.5f, hp.y + 1.5f), IM_COL32(0, 8, 30, 235), right.c_str());
            dl->AddText(font, ls, hp, IM_COL32(205, 220, 245, 255), right.c_str());
        }
        else
        {
        dl->AddText(font, rs, ImVec2(W - mx - rw, by + 3.0f), IM_COL32(170, 190, 225, 255), right.c_str());
        }
    }

    if (info.profView && !info.profBtns.empty())
    {
        // 相手のプロフィールの下: フレンド申請・ブロックなど。右半分（パネル）の下端に並べる
        const float px = panelL + W * 0.055f, pr = W - W * 0.03f;
        const float by0 = H * 0.815f, bh = H * 0.062f, bgap = 8.0f;
        if (!info.profInvite.empty())
        {
            const float iy = by0 - bh - H * 0.010f;   // 1 段目: 横いっぱい
            const bool focus = info.profInviteSel, off = info.profInviteOff;
            dl->AddRectFilled(ImVec2(px, iy), ImVec2(pr, iy + bh), off ? (focus ? IM_COL32(60, 66, 84, 255) : IM_COL32(30, 34, 48, 250)) : focus ? IM_COL32(40, 100, 220, 255) : IM_COL32(24, 40, 86, 250), 3.0f);
            dl->AddRect(ImVec2(px, iy), ImVec2(pr, iy + bh), focus ? IM_COL32(255, 210, 90, 255) : off ? IM_COL32(70, 80, 100, 220) : IM_COL32(90, 120, 180, 220), 3.0f, 0, focus ? 2.6f : 1.2f);
            const float is = fit(base * 0.86f, info.profInvite, pr - px - 14.0f);
            dl->AddText(font, is, ImVec2(px + (pr - px - textW(is, info.profInvite)) * 0.5f, iy + (bh - is) * 0.5f), off ? IM_COL32(140, 146, 160, 255) : white, info.profInvite.c_str());
        }
        const float bw = (pr - px - bgap * (info.profBtns.size() - 1)) / static_cast<float>(info.profBtns.size());
        for (size_t i = 0; i < info.profBtns.size(); ++i)
        {
            const float x0 = px + i * (bw + bgap);
            const bool focus = info.profBtnSel == static_cast<int>(i);
            const bool danger = info.profDangerIdx == static_cast<int>(i);
            dl->AddRectFilled(ImVec2(x0, by0), ImVec2(x0 + bw, by0 + bh), focus ? (danger ? IM_COL32(160, 40, 62, 255) : IM_COL32(40, 100, 220, 255)) : (danger ? IM_COL32(74, 30, 52, 250) : IM_COL32(24, 40, 86, 250)), 3.0f);
            dl->AddRect(ImVec2(x0, by0), ImVec2(x0 + bw, by0 + bh), focus ? IM_COL32(255, 210, 90, 255) : IM_COL32(90, 120, 180, 220), 3.0f, 0, focus ? 2.6f : 1.2f);
            const float bs = fit(base * 0.86f, info.profBtns[i], bw - 10.0f);
            dl->AddText(font, bs, ImVec2(x0 + (bw - textW(bs, info.profBtns[i])) * 0.5f, by0 + (bh - bs) * 0.5f), white, info.profBtns[i].c_str());
        }
        const std::string line = !info.profNote.empty() ? info.profNote : info.profState;
        const float headR = panelL + W * 0.035f + W * 0.02f + textW(hSize, info.header);
        if (!line.empty())
        {
            const float ls = fit(base * 0.76f, line, pr - headR - 8.0f);   // 見出しに重ねない
            const float lw = textW(ls, line);
            // 右上（「プロフィール」の見出しの右）。下は、最近の対戦で埋まる
            dl->AddText(font, ls, ImVec2(pr - lw, H * 0.05f), IM_COL32(255, 220, 120, 255), line.c_str());
        }
    }
    if (info.confirmOn) { DrawConfirmBox(info, dl, font, base, W, H, 160); }

    // 称号の一覧（プロフィールで、称号の行を決定すると開く）。画面の中央に重ねる。画像のある称号はプレート、無いものは文字
    if (info.titleListOpen && !info.titleList.empty())
    {
        const int count = static_cast<int>(info.titleList.size());
        const int sel = std::max(0, std::min(count - 1, info.titleListSel));
        const int kRows = 7;
        const float rh = H * 0.082f, headH = H * 0.075f, padX = W * 0.03f;
        const float pw = W * 0.50f, ph = headH + rh * kRows + H * 0.035f;
        const float px0 = (W - pw) * 0.5f, py0 = (H - ph) * 0.5f - H * 0.02f;
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 4, 18, 150));
        dl->AddRectFilled(ImVec2(px0, py0), ImVec2(px0 + pw, py0 + ph), IM_COL32(8, 18, 52, 250), 6.0f);
        dl->AddRect(ImVec2(px0, py0), ImVec2(px0 + pw, py0 + ph), IM_COL32(120, 190, 255, 255), 6.0f, 0, 2.0f);
        const float hs = fit(base * 1.05f, info.titleListHead, pw - padX * 2.0f - base * 4.0f);
        dl->AddText(font, hs, ImVec2(px0 + padX, py0 + (headH - hs) * 0.5f), IM_COL32(110, 205, 255, 255), info.titleListHead.c_str());
        char cnt[32] = {};
        std::snprintf(cnt, sizeof(cnt), "%d / %d", sel + 1, count);
        const float cs = base * 0.75f;
        dl->AddText(font, cs, ImVec2(px0 + pw - padX - textW(cs, cnt), py0 + (headH - cs) * 0.5f), IM_COL32(170, 190, 225, 255), cnt);
        dl->AddLine(ImVec2(px0 + padX * 0.5f, py0 + headH), ImVec2(px0 + pw - padX * 0.5f, py0 + headH), line, 1.0f);
        // 見える範囲: カーソルが、なるべく真ん中に来るように
        int first = sel - kRows / 2;
        if (first > count - kRows) { first = count - kRows; }
        if (first < 0) { first = 0; }
        const float listY = py0 + headH + H * 0.012f;
        for (int r = 0; r < kRows && first + r < count; ++r)
        {
            const int i = first + r;
            const std::string& t = info.titleList[static_cast<size_t>(i)];
            const float y = listY + rh * r;
            const bool cur = (i == sel);
            if (cur)
            {
                dl->AddRectFilled(ImVec2(px0 + padX * 0.5f, y + 1.0f), ImVec2(px0 + pw - padX * 0.5f, y + rh - 1.0f), IM_COL32(40, 90, 190, 235), 4.0f);
                dl->AddRect(ImVec2(px0 + padX * 0.5f, y + 1.0f), ImVec2(px0 + pw - padX * 0.5f, y + rh - 1.0f), IM_COL32(255, 226, 140, 255), 4.0f, 0, 2.0f);
            }
            const float plateH = rh * 0.80f, plateW = plateH * kPlateAspect;
            const float cxm = px0 + pw * 0.5f;
            if (DrawPlate(dl, t, cxm - plateW * 0.5f, y + (rh - plateH) * 0.5f, plateH, pw - padX * 2.0f) <= 0.0f)
            {
                const float ts = fit(base * 1.0f, t, pw - padX * 2.0f);
                dl->AddText(font, ts, ImVec2(cxm - textW(ts, t) * 0.5f, y + (rh - ts) * 0.5f), cur ? white : IM_COL32(205, 220, 245, 255), t.c_str());
            }
        }
        // 上下に続きがあるしるし
        const float ax = px0 + pw - padX * 0.9f, ah = rh * 0.16f;
        if (first > 0) { dl->AddTriangleFilled(ImVec2(ax, listY - ah * 0.2f), ImVec2(ax - ah, listY + ah), ImVec2(ax + ah, listY + ah), white); }
        if (first + kRows < count)
        {
            const float yb = listY + rh * kRows;
            dl->AddTriangleFilled(ImVec2(ax, yb + ah * 0.2f), ImVec2(ax - ah, yb - ah), ImVec2(ax + ah, yb - ah), white);
        }
    }
}

// リプレイの動画の再生画面（画面いっぱいに、黒い背景・映像・下に、進み具合と操作の案内）
void DrawVideoPlayer()
{
    namespace vp = netplay::video_player;
    const vp::Status st = vp::GetStatus();
    const ImGuiIO& io = ImGui::GetIO();
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    const float base = (g_badgeFont != nullptr) ? kBadgeFontPx : ImGui::GetFontSize();
    const float W = io.DisplaySize.x;
    const float H = io.DisplaySize.y;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    auto textW = [&](float size, const std::string& t) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, t.c_str()).x; };

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(W, H), IM_COL32(0, 0, 0, 255));
    const float barH = base * 2.5f;
    const float areaH = H - barH;
    int tw = 0, th = 0;
    void* tex = vp::AcquireTexture(g_videoDevice, &tw, &th);
    if (tex != nullptr && tw > 0 && th > 0)
    {
        const float s = (std::min)(W / static_cast<float>(tw), areaH / static_cast<float>(th));
        const float dw = static_cast<float>(tw) * s, dh = static_cast<float>(th) * s;
        const ImVec2 p0((W - dw) * 0.5f, (areaH - dh) * 0.5f);
        dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(tex)), p0, ImVec2(p0.x + dw, p0.y + dh));
    }
    else
    {
        const std::string msg = st.error[0] != 0 ? std::string(netplay::i18n::Tr("Could not play the video")) : std::string(netplay::i18n::Tr("Loading the video..."));
        const float fs = base * 1.0f;
        dl->AddText(font, fs, ImVec2((W - textW(fs, msg)) * 0.5f, areaH * 0.5f - fs * 0.5f), IM_COL32(220, 228, 245, 255), msg.c_str());
    }

    // 下の帯: 進み具合の線・時間・状態・音量・操作の案内
    const float y0 = H - barH;
    dl->AddRectFilled(ImVec2(0.0f, y0), ImVec2(W, H), IM_COL32(12, 16, 26, 240));
    const float tx0 = W * 0.02f, tx1 = W * 0.98f;
    const float frac = (st.durSec > 0.0) ? static_cast<float>((std::min)(1.0, (std::max)(0.0, st.posSec / st.durSec))) : 0.0f;
    dl->AddRectFilled(ImVec2(tx0, y0 + 4.0f), ImVec2(tx1, y0 + 9.0f), IM_COL32(60, 72, 100, 255), 2.0f);
    dl->AddRectFilled(ImVec2(tx0, y0 + 4.0f), ImVec2(tx0 + (tx1 - tx0) * frac, y0 + 9.0f), IM_COL32(255, 200, 80, 255), 2.0f);
    auto mmss = [](double sec) {
        const int t = sec < 0 ? 0 : static_cast<int>(sec);
        char b[16] = {};
        std::snprintf(b, sizeof(b), "%d:%02d", t / 60, t % 60);
        return std::string(b);
    };
    const float fs = base * 0.72f;
    const float ly = y0 + 12.0f;
    dl->AddText(font, fs, ImVec2(tx0, ly), IM_COL32(255, 255, 255, 255), (mmss(st.posSec) + " / " + mmss(st.durSec)).c_str());
    const std::string state = st.ended ? std::string(netplay::i18n::Tr("Finished  (Enter: play again)")) : (st.paused ? std::string(netplay::i18n::Tr("Paused")) : std::string());
    if (!state.empty()) { dl->AddText(font, fs, ImVec2((W - textW(fs, state)) * 0.5f, ly), IM_COL32(255, 200, 80, 255), state.c_str()); }
    char vb[32] = {};
    std::snprintf(vb, sizeof(vb), "%s %d%%", st.hasAudio ? "VOL" : "NO AUDIO", st.volume);
    const std::string vs = st.hasAudio ? std::string(vb) : std::string(netplay::i18n::Tr("No audio"));
    dl->AddText(font, fs, ImVec2(tx1 - textW(fs, vs), ly), IM_COL32(190, 205, 230, 255), vs.c_str());
    const std::string hint = netplay::i18n::Tr("Enter: pause   Left/Right: 5 sec   PageUp/PageDown: 30 sec   Up/Down: volume   X / Esc: close");
    float hs = base * 0.5f;
    const float hw = textW(hs, hint);
    if (hw > tx1 - tx0 && hw > 0.0f) { hs *= (tx1 - tx0) / hw; }
    dl->AddText(font, hs, ImVec2(tx0, ly + fs + 3.0f), IM_COL32(150, 165, 195, 255), hint.c_str());
}

// ---- コンボトライアルの画面 ----
// 図形と文字だけで描く（画像は使わない）。大きさは、画面の高さ 480 を基準にした単位（u）で決める。
// 時刻は、ImGui のものを使わない（対戦のたびに 0 に戻るので、控えた時刻と比べると、動きが止まる）。
static double TrialClockSeconds()
{
    static LARGE_INTEGER s_qpf = {}, s_qp0 = {};
    if (s_qpf.QuadPart == 0) { QueryPerformanceFrequency(&s_qpf); QueryPerformanceCounter(&s_qp0); }
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return s_qpf.QuadPart > 0 ? static_cast<double>(now.QuadPart - s_qp0.QuadPart) / static_cast<double>(s_qpf.QuadPart) : static_cast<double>(GetTickCount64()) / 1000.0;
}

// 幅に合わせて、行に分ける（日本語は空白が無いので、文字の切れ目で折る。'\n' は、そのまま改行）
static std::vector<std::string> TrialWrap(ImFont* font, float size, const std::string& textIn, float maxW)
{
    std::vector<std::string> lines;
    std::string line;
    size_t i = 0;
    while (i < textIn.size())
    {
        const unsigned char ch = static_cast<unsigned char>(textIn[i]);
        if (ch == '\n') { lines.push_back(line); line.clear(); ++i; continue; }
        size_t n = ch < 0x80 ? 1 : (ch >> 5) == 0x6 ? 2 : (ch >> 4) == 0xE ? 3 : (ch >> 3) == 0x1E ? 4 : 1;
        if (i + n > textIn.size()) { n = textIn.size() - i; }
        const std::string next = line + textIn.substr(i, n);
        // 行の頭に来てはいけない文字（。、）など）は、はみ出しても、前の行に付ける
        static const char* const kNoHead[] = {"\xE3\x80\x82", "\xE3\x80\x81", "\xEF\xBC\x89", "\xE3\x80\x8D", "\xEF\xBC\x81", "\xEF\xBC\x9F", ")", ".", ","};
        bool noHead = false;
        for (const char* k : kNoHead) { if (textIn.compare(i, n, k) == 0) { noHead = true; break; } }
        if (!line.empty() && !noHead && font->CalcTextSizeA(size, FLT_MAX, 0.0f, next.c_str()).x > maxW)
        {
            lines.push_back(line);
            line = (n == 1 && ch == ' ') ? std::string() : textIn.substr(i, n);   // 行の頭の空白は、捨てる
        }
        else { line = next; }
        i += n;
    }
    if (!line.empty() || lines.empty()) { lines.push_back(line); }
    return lines;
}

struct TrialChipStyle
{
    ImU32 doneFill, doneText, nowFill, nowText, waitFill, waitEdge, waitText, arrow;
};

// 手順を、札にして横に並べる（幅を超えたら、次の行へ）。draw = false なら、大きさだけ測る。返り値 = 使った高さ。*maxRight = いちばん右の端
static float TrialChips(ImDrawList* dl, ImFont* font, const std::vector<trial::runtime::Hud::Row>& rows, float x0, float y0, float maxW, float u,
                        const TrialChipStyle& st, bool draw, float* maxRight)
{
    const float fs = 12.5f * u, fsHit = 10.0f * u, chipH = 19.0f * u, padX = 7.0f * u, gap = 13.0f * u, lineH = chipH + 5.0f * u;
    float x = x0, y = y0, right = x0;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        const trial::runtime::Hud::Row& r = rows[i];
        char hit[16] = "";
        if (r.hits > 1) { std::snprintf(hit, sizeof(hit), "x%d", r.hits); }
        const float tw = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, r.label.c_str()).x;
        const float hw = hit[0] != 0 ? font->CalcTextSizeA(fsHit, FLT_MAX, 0.0f, hit).x + 4.0f * u : 0.0f;
        const float cw = tw + hw + padX * 2.0f;
        if (i > 0 && x + gap + cw > x0 + maxW) { x = x0; y += lineH; }
        else if (i > 0)
        {
            // 札と札の間の、小さな三角
            if (draw)
            {
                const float ax = x + gap * 0.5f, ay = y + chipH * 0.5f, a = 3.2f * u;
                dl->AddTriangleFilled(ImVec2(ax - a * 0.7f, ay - a), ImVec2(ax - a * 0.7f, ay + a), ImVec2(ax + a * 0.8f, ay), st.arrow);
            }
            x += gap;
        }
        if (draw)
        {
            const ImVec2 p0(x, y), p1(x + cw, y + chipH);
            const float rad = 5.0f * u;
            if (r.state == 2) { dl->AddRectFilled(p0, p1, st.doneFill, rad); }
            else if (r.state == 1) { dl->AddRectFilled(p0, p1, st.nowFill, rad); }
            else { dl->AddRectFilled(p0, p1, st.waitFill, rad); dl->AddRect(p0, p1, st.waitEdge, rad, 0, 1.0f * u); }
            const ImU32 tc = r.state == 2 ? st.doneText : r.state == 1 ? st.nowText : st.waitText;
            dl->AddText(font, fs, ImVec2(x + padX, y + (chipH - fs) * 0.5f - 0.5f * u), tc, r.label.c_str());
            if (hit[0] != 0) { dl->AddText(font, fsHit, ImVec2(x + padX + tw + 4.0f * u, y + chipH - fsHit - 3.0f * u), tc, hit); }
        }
        x += cw;
        right = (std::max)(right, x);
    }
    if (maxRight != nullptr) { *maxRight = right; }
    return rows.empty() ? 0.0f : (y - y0) + chipH;
}

static void TrialCheck(ImDrawList* dl, float cx, float cy, float r, ImU32 fill, ImU32 mark, float u)
{
    dl->AddCircleFilled(ImVec2(cx, cy), r, fill, 20);
    const float w = (std::max)(1.4f * u, r * 0.28f);
    dl->AddLine(ImVec2(cx - r * 0.48f, cy + r * 0.02f), ImVec2(cx - r * 0.12f, cy + r * 0.40f), mark, w);
    dl->AddLine(ImVec2(cx - r * 0.12f, cy + r * 0.40f), ImVec2(cx + r * 0.50f, cy - r * 0.36f), mark, w);
}

static ImU32 TrialLevelColor(int level, int alpha)
{
    return level >= 3 ? IM_COL32(206, 72, 78, alpha) : level == 2 ? IM_COL32(214, 132, 24, alpha) : IM_COL32(24, 138, 98, alpha);
}

// キャラクター選択と、お題の一覧（画面いっぱい。裏のゲームは、暗くする）
static void DrawTrialScreens(const trial::runtime::Hud& hud, ImDrawList* dl, ImFont* font, float W, float H)
{
    const float u = H / 480.0f;
    static double s_first = 0.0, s_last = -10.0;
    const double t = TrialClockSeconds();
    if (t - s_last > 0.5 || t < s_last) { s_first = t; }
    s_last = t;
    float in = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>((t - s_first) / 0.18)));
    in = 1.0f - (1.0f - in) * (1.0f - in);
    auto col = [&](int r, int g, int b, int a) { return IM_COL32(r, g, b, static_cast<int>(static_cast<float>(a) * in)); };
    auto width = [&](float size, const std::string& s) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; };
    auto fit = [&](float size, const std::string& s, float maxW) { const float w = width(size, s); return (w > maxW && w > 0.0f) ? size * maxW / w : size; };
    auto text = [&](float size, float x, float y, ImU32 c, const std::string& s) { dl->AddText(font, size, ImVec2(x, y), c, s.c_str()); };
    const ImU32 ink = col(38, 50, 92, 255), sub = col(98, 110, 150, 255), paper = col(255, 255, 255, 255), edgeC = col(150, 164, 204, 255);
    const ImU32 idle = col(238, 241, 249, 255), idleEdge = col(206, 214, 234, 255), track = col(222, 228, 241, 255);
    const ImU32 sky = col(48, 124, 210, 255), skyPale = col(232, 242, 255, 255), amber = col(255, 170, 48, 255), green = col(24, 138, 98, 255);
    const int a255 = static_cast<int>(255.0f * in);

    const float cw = (std::min)(604.0f * u, W - 12.0f * u), ch = 388.0f * u;
    const float x0 = (W - cw) * 0.5f, y0 = (H - ch) * 0.5f + (1.0f - in) * 10.0f * u, x1 = x0 + cw, y1 = y0 + ch;
    const float pad = 20.0f * u;
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(W, H), col(10, 14, 34, 150));
    dl->AddRectFilled(ImVec2(x0, y0 + 3.0f * u), ImVec2(x1, y1 + 3.0f * u), col(10, 14, 40, 90), 12.0f * u);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), edgeC, 12.0f * u);
    dl->AddRectFilled(ImVec2(x0 + 2.5f * u, y0 + 2.5f * u), ImVec2(x1 - 2.5f * u, y1 - 2.5f * u), paper, 10.0f * u);

    // --- 見出し: 左に題、右に、キャラの名前と、クリアの数 ---
    {
        const float ts = 19.0f * u;
        dl->AddRectFilled(ImVec2(x0 + pad, y0 + 15.0f * u), ImVec2(x0 + pad + 4.0f * u, y0 + 15.0f * u + ts), amber, 2.0f * u);
        text(ts, x0 + pad + 11.0f * u, y0 + 14.0f * u, ink, hud.listTitle);
        float rx = x1 - pad;
        if (!hud.progress.empty())
        {
            const float ps = 12.0f * u, pw = width(ps, hud.progress);
            text(ps, rx - pw, y0 + 19.0f * u, sub, hud.progress);
            rx -= pw + 10.0f * u;
        }
        if (!hud.character.empty())
        {
            // キャラの札: アイコン（ゲームのキャラ選択と同じ絵）と、名前
            int iw = 0, ih = 0;
            void* icon = hud.characterArt >= 0 ? netplay::chara_art::Icon(g_videoDevice, hud.characterArt, &iw, &ih) : nullptr;
            const float ns = 13.0f * u, nw = width(ns, hud.character), ph = 22.0f * u, is = icon != nullptr ? 18.0f * u : 0.0f;
            const float pw = nw + 20.0f * u + (icon != nullptr ? is + 3.0f * u : 0.0f), py = y0 + 13.5f * u;
            dl->AddRectFilled(ImVec2(rx - pw, py), ImVec2(rx, py + ph), ink, ph * 0.5f);
            if (icon != nullptr)
            {
                dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(icon)), ImVec2(rx - pw + 5.0f * u, py + (ph - is) * 0.5f), ImVec2(rx - pw + 5.0f * u + is, py + (ph + is) * 0.5f),
                             ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, a255));
            }
            text(ns, rx - nw - 10.0f * u, py + (ph - ns) * 0.5f - 0.5f * u, paper, hud.character);
        }
    }
    const float guideY = y1 - 25.0f * u;
    dl->AddLine(ImVec2(x0 + pad, guideY - 8.0f * u), ImVec2(x1 - pad, guideY - 8.0f * u), track, 1.0f * u);
    {
        const float gs = fit(11.5f * u, hud.guide, cw - pad * 2.0f);
        text(gs, W * 0.5f - width(gs, hud.guide) * 0.5f, guideY, sub, hud.guide);
    }
    auto emptyNote = [&](float ex0, float ey0, float ex1, float ey1)
    {
        const float es = 13.0f * u;
        const std::vector<std::string> lines = TrialWrap(font, es, hud.emptyText, ex1 - ex0 - 20.0f * u);
        float ey = (ey0 + ey1) * 0.5f - static_cast<float>(lines.size()) * (es + 5.0f * u) * 0.5f;
        for (const std::string& line : lines) { text(es, (ex0 + ex1) * 0.5f - width(es, line) * 0.5f, ey, sub, line); ey += es + 5.0f * u; }
    };

    // --- 難易度のタブ ---
    {
        const int n = static_cast<int>(hud.tabs.size());
        const float tg = 6.0f * u, th = 22.0f * u, ty = y0 + 44.0f * u, capW = 24.0f * u, capGap = 7.0f * u;
        const float tabsX0 = x0 + pad + capW + capGap, tabsW = cw - pad * 2.0f - (capW + capGap) * 2.0f;
        const float tw = n > 0 ? (tabsW - tg * static_cast<float>(n - 1)) / static_cast<float>(n) : 0.0f;
        // 両端に、パッドの L / R の札（このボタンで、タブを替える）
        for (int side = 0; side < 2; ++side)
        {
            const float kx = side == 0 ? x0 + pad : x1 - pad - capW, kh = 17.0f * u, ky = ty + (th - kh) * 0.5f;
            dl->AddRectFilled(ImVec2(kx, ky), ImVec2(kx + capW, ky + kh), ink, 5.0f * u);
            const char* const cap = side == 0 ? "L" : "R";
            const float ks = 11.5f * u, kw = width(ks, cap);
            text(ks, kx + (capW - kw) * 0.5f, ky + (kh - ks) * 0.5f - 0.5f * u, paper, cap);
        }
        for (int i = 0; i < n; ++i)
        {
            const float tx = tabsX0 + static_cast<float>(i) * (tw + tg);
            const bool sel = i == hud.tab;
            dl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + tw, ty + th), sel ? sky : idle, th * 0.5f);
            if (!sel) { dl->AddRect(ImVec2(tx, ty), ImVec2(tx + tw, ty + th), idleEdge, th * 0.5f, 0, 1.0f * u); }
            const float ls = 12.5f * u, lw = width(ls, hud.tabs[static_cast<size_t>(i)]);
            text(ls, tx + (tw - lw) * 0.5f, ty + (th - ls) * 0.5f - 0.5f * u, sel ? paper : sub, hud.tabs[static_cast<size_t>(i)]);
            if (sel && i > 0 && i < 4) { dl->AddCircleFilled(ImVec2(tx + 13.0f * u, ty + th * 0.5f), 3.5f * u, IM_COL32(255, 255, 255, a255), 12); }
        }
    }
    // --- 左: お題の一覧 ---
    const float top = y0 + 76.0f * u, detailW = 204.0f * u, listX0 = x0 + pad, listX1 = x1 - pad - detailW - 16.0f * u;
    const int visible = 6, count = static_cast<int>(hud.items.size());
    const float rowH = 31.0f * u, rowGap = 4.0f * u, pitch = rowH + rowGap;
    const float endY = top + static_cast<float>(visible) * pitch + 4.0f * u, endH = 26.0f * u;
    if (count == 0) { emptyNote(listX0, top, listX1, endY - 4.0f * u); }
    const int selItem = (std::min)(hud.listSel, (std::max)(0, count - 1));
    const int first = (std::max)(0, (std::min)(selItem - visible / 2, count - visible));
    for (int i = first; i < count && i < first + visible; ++i)
    {
        const trial::runtime::Hud::Item& item = hud.items[static_cast<size_t>(i)];
        const float ry = top + static_cast<float>(i - first) * pitch;
        const bool sel = i == hud.listSel;
        const ImVec2 p0(listX0, ry), p1(listX1, ry + rowH);
        if (sel)
        {
            dl->AddRectFilled(p0, p1, sky, 7.0f * u);
            dl->AddRectFilled(ImVec2(listX0 + 2.0f * u, ry + 2.0f * u), ImVec2(listX1 - 2.0f * u, ry + rowH - 2.0f * u), skyPale, 5.5f * u);
        }
        else { dl->AddRectFilled(p0, p1, idle, 7.0f * u); }
        // 難易度の札
        const float ps = 11.0f * u, pw = 52.0f * u, ph = 18.0f * u, px = listX0 + 8.0f * u, py = ry + (rowH - ph) * 0.5f;
        dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + ph), TrialLevelColor(item.level, a255), ph * 0.5f);
        const float tgs = fit(ps, item.tag, pw - 8.0f * u);
        text(tgs, px + (pw - width(tgs, item.tag)) * 0.5f, py + (ph - tgs) * 0.5f - 0.5f * u, paper, item.tag);
        const float nameX = px + pw + 10.0f * u, markW = 26.0f * u;
        const float ns = fit(14.0f * u, item.title, listX1 - nameX - markW - 6.0f * u);
        text(ns, nameX, ry + (rowH - ns) * 0.5f - 0.5f * u, ink, item.title);
        if (item.cleared) { TrialCheck(dl, listX1 - 16.0f * u, ry + rowH * 0.5f, 7.5f * u, green, paper, u); }
        else { dl->AddCircle(ImVec2(listX1 - 16.0f * u, ry + rowH * 0.5f), 7.0f * u, idleEdge, 20, 1.2f * u); }
        if (item.active) { dl->AddRectFilled(ImVec2(listX0 + 2.5f * u, ry + 7.0f * u), ImVec2(listX0 + 5.0f * u, ry + rowH - 7.0f * u), amber, 1.0f * u); }
    }
    if (count > visible)
    {
        const float sx = listX1 + 5.0f * u, sy0 = top, sy1 = top + static_cast<float>(visible) * pitch - rowGap;
        dl->AddRectFilled(ImVec2(sx, sy0), ImVec2(sx + 3.0f * u, sy1), track, 1.5f * u);
        const float th = (sy1 - sy0) * static_cast<float>(visible) / static_cast<float>(count);
        const float ty = sy0 + (sy1 - sy0 - th) * static_cast<float>(first) / static_cast<float>(count - visible);
        dl->AddRectFilled(ImVec2(sx, ty), ImVec2(sx + 3.0f * u, ty + th), edgeC, 1.5f * u);
    }
    // いちばん下: 「キャラクター選択へ」「マルチメニュー」「トライアルを終わる」（窓の幅いっぱいに、横に3つ。カーソルは、お題の下の1行で、左右に移る）
    {
        const std::string* const labels[3] = {&hud.reselectLabel, &hud.multiLabel, &hud.endLabel};
        const float bx0 = x0 + pad, bx1 = x1 - pad, bg = 6.0f * u, bw = (bx1 - bx0 - bg * 2.0f) / 3.0f;
        for (int b = 0; b < 3; ++b)
        {
            const std::string& label = *labels[b];
            const bool sel = hud.listSel == count + b;
            const float bx = bx0 + static_cast<float>(b) * (bw + bg);
            const ImVec2 p0(bx, endY), p1(bx + bw, endY + endH);
            if (sel) { dl->AddRectFilled(p0, p1, sky, endH * 0.5f); }
            else { dl->AddRectFilled(p0, p1, paper, endH * 0.5f); dl->AddRect(p0, p1, idleEdge, endH * 0.5f, 0, 1.2f * u); }
            const float es = fit(12.0f * u, label, bw - 16.0f * u);
            text(es, bx + (bw - width(es, label)) * 0.5f, endY + (endH - es) * 0.5f - 0.5f * u, sel ? paper : sub, label);
        }
    }
    // --- 右: 選んでいるお題の説明 ---
    {
        const float dx0 = x1 - pad - detailW, dx1 = x1 - pad, dy0 = top, dy1 = endY - 8.0f * u, ip = 12.0f * u;
        dl->AddRectFilled(ImVec2(dx0, dy0), ImVec2(dx1, dy1), idle, 9.0f * u);
        dl->AddRect(ImVec2(dx0, dy0), ImVec2(dx1, dy1), idleEdge, 9.0f * u, 0, 1.0f * u);
        if (hud.detailLevel > 0)
        {
            float y = dy0 + ip;
            const float ps = 11.0f * u, ph = 18.0f * u, pw = width(ps, hud.detailTag) + 16.0f * u;
            dl->AddRectFilled(ImVec2(dx0 + ip, y), ImVec2(dx0 + ip + pw, y + ph), TrialLevelColor(hud.detailLevel, a255), ph * 0.5f);
            text(ps, dx0 + ip + 8.0f * u, y + (ph - ps) * 0.5f - 0.5f * u, paper, hud.detailTag);
            if (hud.detailCleared)
            {
                const float cs = 11.0f * u, cwid = width(cs, hud.clearedLabel);
                TrialCheck(dl, dx1 - ip - cwid - 12.0f * u, y + ph * 0.5f, 6.5f * u, green, paper, u);
                text(cs, dx1 - ip - cwid, y + (ph - cs) * 0.5f - 0.5f * u, green, hud.clearedLabel);
            }
            y += ph + 9.0f * u;
            const float ts = 15.0f * u;
            for (const std::string& line : TrialWrap(font, ts, hud.detailTitle, detailW - ip * 2.0f)) { text(ts, dx0 + ip, y, ink, line); y += ts + 4.0f * u; }
            y += 3.0f * u;
            dl->AddLine(ImVec2(dx0 + ip, y), ImVec2(dx1 - ip, y), idleEdge, 1.0f * u);
            y += 8.0f * u;
            // ここから下（説明・手順）は、枠に入りきらないときに、上下にゆっくり送る（お手本の行は、枠の下に固定）
            const float ns = 12.0f * u, ds = 10.5f * u;
            const TrialChipStyle light = {green, paper, sky, paper, paper, edgeC, ink, col(150, 164, 204, 255)};
            const std::vector<std::string> noteLines = hud.detailNote.empty() ? std::vector<std::string>() : TrialWrap(font, ns, hud.detailNote, detailW - ip * 2.0f);
            const float noteH = noteLines.empty() ? 0.0f : static_cast<float>(noteLines.size()) * (ns + 5.0f * u) + 6.0f * u;
            const float chipsH = TrialChips(dl, font, hud.detailSteps, dx0 + ip, 0.0f, detailW - ip * 2.0f, u, light, false, nullptr);
            const float bodyH = noteH + 10.5f * u + 6.0f * u + chipsH;
            const float demoH = hud.demoLabel.empty() ? 0.0f : 7.0f * u + ds;
            const float bodyTop = y, roomH = dy1 - ip * 0.7f - bodyTop;
            const bool scroll = bodyH + demoH > roomH;
            const float viewH = scroll ? roomH - demoH : bodyH;
            float shift = 0.0f;
            if (scroll)
            {
                // 上で止まる → 下へ送る → 下で止まる → 上へ戻す、の繰り返し。お題を替えたら、上から
                static std::string s_key;
                static ULONGLONG s_since = 0;
                const ULONGLONG nowMs = GetTickCount64();
                const std::string key = hud.detailTag + "\n" + hud.detailTitle;
                if (key != s_key) { s_key = key; s_since = nowMs; }
                const float range = bodyH - viewH + 4.0f * u;
                const double holdMs = 1800.0, moveMs = static_cast<double>(range / (20.0f * u)) * 1000.0 + 1.0;
                const double t = std::fmod(static_cast<double>(nowMs - s_since), (holdMs + moveMs) * 2.0);
                const double k = t < holdMs ? 0.0 : t < holdMs + moveMs ? (t - holdMs) / moveMs : t < holdMs * 2.0 + moveMs ? 1.0 : 1.0 - (t - holdMs * 2.0 - moveMs) / moveMs;
                shift = range * static_cast<float>(k);
                dl->PushClipRect(ImVec2(dx0 + 1.0f * u, bodyTop - 2.0f * u), ImVec2(dx1 - 1.0f * u, bodyTop + viewH), true);
                // 右端に、いまの位置（細い帯）
                const float barX = dx1 - 5.0f * u, thumbH = (std::max)(14.0f * u, viewH * viewH / (bodyH + 4.0f * u));
                dl->AddRectFilled(ImVec2(barX, bodyTop), ImVec2(barX + 2.0f * u, bodyTop + viewH), track, 1.0f * u);
                const float thumbY = bodyTop + (viewH - thumbH) * static_cast<float>(k);
                dl->AddRectFilled(ImVec2(barX, thumbY), ImVec2(barX + 2.0f * u, thumbY + thumbH), sky, 1.0f * u);
            }
            y -= shift;
            for (const std::string& line : noteLines) { text(ns, dx0 + ip, y, sub, line); y += ns + 5.0f * u; }
            if (!noteLines.empty()) { y += 6.0f * u; }
            text(10.5f * u, dx0 + ip, y, sub, hud.stepsLabel);
            y += 10.5f * u + 6.0f * u;
            y += TrialChips(dl, font, hud.detailSteps, dx0 + ip, y, detailW - ip * 2.0f, u, light, true, nullptr);
            if (scroll) { dl->PopClipRect(); y = dy1 - ip * 0.7f - demoH; }
            if (!hud.demoLabel.empty())
            {
                // お手本があるか（あるときは、再生のキーも）
                y += 7.0f * u;
                if (hud.detailDemo)
                {
                    const float r = 4.2f * u, cx = dx0 + ip + r + 1.0f * u, cy = y + ds * 0.5f + 0.5f * u;
                    dl->AddTriangleFilled(ImVec2(cx - r * 0.7f, cy - r), ImVec2(cx - r * 0.7f, cy + r), ImVec2(cx + r, cy), sky);
                    text(ds, dx0 + ip + r * 2.0f + 6.0f * u, y, ink, hud.demoLabel);
                }
                else { text(ds, dx0 + ip, y, sub, hud.demoLabel); }
            }
        }
    }
}

// 対戦中の表示: 左側に、札（難易度と番号）・題・手順の帯。下に、結果の1行
static void DrawTrialBand(const trial::runtime::Hud& hud, ImDrawList* dl, ImFont* font, float W, float H)
{
    const float u = H / 480.0f;
    const double t = TrialClockSeconds();
    auto width = [&](float size, const std::string& s) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; };
    auto text = [&](float size, float x, float y, ImU32 c, const std::string& s) { dl->AddText(font, size, ImVec2(x, y), c, s.c_str()); };
    // 左端。ゲームのコンボ数・ダメージの表示（左上）のすぐ下から、縦に並べる。
    // （Revival の入力履歴には、かぶってよい。コンボ数の表示と、キャラクターには、かぶせない: ユーザーの指定 2026-12-24）
    const float x0 = 8.0f * u;
    float y = 207.0f * u;
    const float titleY = y;
    float titleRight = x0;
    const ImU32 plate = IM_COL32(12, 18, 40, 214), white = IM_COL32(255, 255, 255, 255), amber = IM_COL32(255, 176, 56, 255);
    if (hud.notice)
    {
        // 対戦画面の外の知らせ: 画面の下の中央に、1行（キャラクター選択のマス目に、かぶせない）
        const float ph = 22.0f * u, maxW = W - 24.0f * u;
        float ts = 13.0f * u;
        float tw = width(ts, hud.title);
        if (tw + 34.0f * u > maxW && tw > 0.0f) { ts *= (maxW - 34.0f * u) / tw; tw = width(ts, hud.title); }
        const float pw = tw + 34.0f * u, px = (W - pw) * 0.5f, py = H - ph - 5.0f * u;
        dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + ph), IM_COL32(12, 18, 40, 232), ph * 0.5f);
        dl->AddRectFilled(ImVec2(px + 10.0f * u, py + 6.0f * u), ImVec2(px + 13.0f * u, py + ph - 6.0f * u), amber, 1.5f * u);
        text(ts, px + 20.0f * u, py + (ph - ts) * 0.5f - 0.5f * u, white, hud.title);
        return;
    }

    // --- コンボの情報: 画面の上・中央（タイマーの下）。1行ずつ、「見出し + 値」を横に並べる ---
    if (!hud.info.empty())
    {
        const float fs = 11.5f * u, rowH = 15.0f * u, gapCell = 12.0f * u, gapLabel = 5.0f * u, padX = 10.0f * u, padY = 5.0f * u;
        const ImU32 dim = IM_COL32(150, 190, 255, 255), value = hud.infoLive ? amber : white;
        auto rowWidth = [&](const std::vector<trial::runtime::Hud::InfoCell>& row)
        {
            float w = 0.0f;
            for (size_t i = 0; i < row.size(); ++i)
            {
                if (i > 0) { w += gapCell; }
                w += width(fs, row[i].label);
                if (!row[i].value.empty()) { w += gapLabel + width(fs, row[i].value); }
            }
            return w;
        };
        float maxW = 0.0f;
        for (const auto& row : hud.info) { maxW = (std::max)(maxW, rowWidth(row)); }
        const float pw = maxW + padX * 2.0f, ph = rowH * static_cast<float>(hud.info.size()) + padY * 2.0f;
        const float px = (W - pw) * 0.5f, py = 92.0f * u;
        dl->AddRectFilled(ImVec2(px, py), ImVec2(px + pw, py + ph), IM_COL32(12, 18, 40, 190), 7.0f * u);
        float ry = py + padY;
        for (const auto& row : hud.info)
        {
            float rx = px + padX;
            for (size_t i = 0; i < row.size(); ++i)
            {
                if (i > 0) { rx += gapCell; }
                text(fs, rx, ry + (rowH - fs) * 0.5f, dim, row[i].label);
                rx += width(fs, row[i].label);
                if (!row[i].value.empty()) { rx += gapLabel; text(fs, rx, ry + (rowH - fs) * 0.5f, value, row[i].value); rx += width(fs, row[i].value); }
            }
            ry += rowH;
        }
    }

    // --- 1行目: 札と題 ---
    {
        const float ph = 18.0f * u, ts = 13.0f * u, ps = 11.5f * u;
        const float pw = hud.tag.empty() ? 0.0f : width(ps, hud.tag) + 16.0f * u;
        const float tw = width(ts, hud.title), mark = hud.cleared ? 20.0f * u : 0.0f;
        const float rowW = pw + (pw > 0.0f ? 8.0f * u : 8.0f * u) + tw + mark + 10.0f * u;
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + rowW, y + ph), plate, ph * 0.5f);
        if (pw > 0.0f)
        {
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + pw, y + ph), TrialLevelColor(hud.level, 255), ph * 0.5f);
            text(ps, x0 + 8.0f * u, y + (ph - ps) * 0.5f - 0.5f * u, white, hud.tag);
        }
        text(ts, x0 + pw + 8.0f * u, y + (ph - ts) * 0.5f - 0.5f * u, white, hud.title);
        if (hud.cleared) { TrialCheck(dl, x0 + pw + 8.0f * u + tw + 11.0f * u, y + ph * 0.5f, 6.0f * u, IM_COL32(40, 178, 126, 255), white, u); }
        titleRight = x0 + rowW;
        y += ph + 4.0f * u;
    }
    // --- 2行目〜: 手順。1行に1件、上から下へ。入りきらないときは、いまの手順に合わせて送る ---
    const float listTop = y;
    float colRight = x0;
    if (!hud.rows.empty())
    {
        const int n = static_cast<int>(hud.rows.size());
        const float room = 424.0f * u - listTop;   // 下は、ゲージの丸の手前まで
        const float rowH = (std::max)(15.0f * u, (std::min)(19.0f * u, room / static_cast<float>(n)));
        const int vis = (std::max)(1, (std::min)(n, static_cast<int>(room / rowH)));
        const float k = rowH / (19.0f * u);
        const float fs = 12.5f * u * k, fsHit = 10.0f * u * k, chipH = rowH - 3.0f * u, padX = 7.0f * u, lead = 17.0f * u, top = 4.0f * u;
        float chipW = 54.0f * u;
        int cur = -1;
        std::vector<std::string> hitText(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
        {
            const trial::runtime::Hud::Row& r = hud.rows[static_cast<size_t>(i)];
            if (r.hits > 1) { hitText[static_cast<size_t>(i)] = "x" + std::to_string(r.hits); }
            const float hw = hitText[static_cast<size_t>(i)].empty() ? 0.0f : width(fsHit, hitText[static_cast<size_t>(i)]) + 4.0f * u;
            chipW = (std::max)(chipW, width(fs, r.label) + hw + padX * 2.0f);
            if (r.state == 1 && cur < 0) { cur = i; }
        }
        if (cur < 0) { cur = hud.rows.back().state == 2 ? n - 1 : 0; }
        // 送り: いまの手順の2つ前が、いちばん上に来るように（なめらかに動かす）。お題が変わったら、すぐ合わせる
        static std::string s_listKey;
        static float s_first = 0.0f;
        const float want = static_cast<float>((std::max)(0, (std::min)(n - vis, cur - 2)));
        const std::string listKey = hud.tag + "/" + hud.title;
        if (listKey != s_listKey) { s_listKey = listKey; s_first = want; }
        s_first += (want - s_first) * 0.25f;
        if (std::fabs(want - s_first) < 0.01f) { s_first = want; }
        const float colW = lead + chipW + 6.0f * u, listH = static_cast<float>(vis) * rowH + top + 1.0f * u;
        const ImU32 column = IM_COL32(12, 18, 40, 178);
        dl->AddRectFilled(ImVec2(x0, listTop), ImVec2(x0 + colW, listTop + listH), column, 5.0f * u);
        dl->AddRectFilled(ImVec2(x0, listTop + 3.0f * u), ImVec2(x0 + 3.0f * u, listTop + listH - 3.0f * u), amber, 1.5f * u);
        dl->PushClipRect(ImVec2(x0, listTop + 1.0f * u), ImVec2(x0 + colW, listTop + listH - 1.0f * u), true);
        for (int i = 0; i < n; ++i)
        {
            const float ry = listTop + top + (static_cast<float>(i) - s_first) * rowH;
            if (ry + chipH < listTop || ry > listTop + listH) { continue; }
            const trial::runtime::Hud::Row& r = hud.rows[static_cast<size_t>(i)];
            const ImVec2 p0(x0 + lead, ry), p1(x0 + lead + chipW, ry + chipH);
            const float rad = 5.0f * u;
            if (r.state == 2) { dl->AddRectFilled(p0, p1, IM_COL32(34, 160, 112, 255), rad); }
            else if (r.state == 1) { dl->AddRectFilled(p0, p1, amber, rad); }
            else { dl->AddRectFilled(p0, p1, IM_COL32(255, 255, 255, 30), rad); dl->AddRect(p0, p1, IM_COL32(255, 255, 255, 110), rad, 0, 1.0f * u); }
            const ImU32 tc = r.state == 2 ? white : r.state == 1 ? IM_COL32(40, 30, 10, 255) : IM_COL32(228, 233, 246, 255);
            text(fs, p0.x + padX, ry + (chipH - fs) * 0.5f - 0.5f * u, tc, r.label);
            if (!hitText[static_cast<size_t>(i)].empty()) { text(fsHit, p0.x + padX + width(fs, r.label) + 4.0f * u, ry + chipH - fsHit - 3.0f * u, tc, hitText[static_cast<size_t>(i)]); }
            if (i == cur && r.state == 1)
            {
                // いまの手順の左に、二重の矢じり
                for (int m = 0; m < 2; ++m)
                {
                    const float ax = x0 + 5.5f * u + static_cast<float>(m) * 4.0f * u, ay = ry + chipH * 0.5f, a = 3.6f * u;
                    dl->AddLine(ImVec2(ax, ay - a), ImVec2(ax + a * 0.8f, ay), amber, 1.6f * u);
                    dl->AddLine(ImVec2(ax + a * 0.8f, ay), ImVec2(ax, ay + a), amber, 1.6f * u);
                }
            }
        }
        dl->PopClipRect();
        // 上・下に、まだ続きがあるときの、小さな三角
        const float mx = x0 + colW * 0.5f, ma = 3.5f * u;
        if (s_first > 0.5f) { dl->AddTriangleFilled(ImVec2(mx - ma, listTop - 1.5f * u), ImVec2(mx + ma, listTop - 1.5f * u), ImVec2(mx, listTop - 1.5f * u - ma), amber); }
        if (s_first + static_cast<float>(vis) < static_cast<float>(n) - 0.5f)
        {
            const float by = listTop + listH + 1.5f * u;
            dl->AddTriangleFilled(ImVec2(mx - ma, by), ImVec2(mx + ma, by), ImVec2(mx, by + ma), amber);
        }
        colRight = x0 + colW;
    }
    // --- 結果の1行（変わった瞬間に、少し大きく出る）。題の行の右（キャラクターの頭より上）---
    float sideX = titleRight + 6.0f * u;
    float sideY = titleY;
    static unsigned s_seq = 0;
    static double s_seqAt = -10.0;
    if (hud.statusSeq != s_seq || t < s_seqAt) { s_seq = hud.statusSeq; s_seqAt = t; }
    if (!hud.status.empty())
    {
        const float k = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>((t - s_seqAt) / 0.16)));
        const float ss = (hud.statusKind == 1 ? 15.0f : 12.5f) * u * (1.0f + (1.0f - k) * 0.22f);
        const float sw = width(ss, hud.status), sh = ss + 8.0f * u;
        const ImU32 fill = hud.statusKind == 1 ? IM_COL32(30, 158, 110, 240) : hud.statusKind == 2 ? IM_COL32(190, 62, 70, 235) : plate;
        const float sy = sideY + (18.0f * u - sh) * 0.5f;   // 題の行と、中心をそろえる
        dl->AddRectFilled(ImVec2(sideX, sy), ImVec2(sideX + sw + 20.0f * u, sy + sh), fill, sh * 0.5f);
        text(ss, sideX + 10.0f * u, sy + (sh - ss) * 0.5f - 0.5f * u, white, hud.status);
    }
    // --- キーの案内: いつも出す。下のゲージのすぐ上、左右の中央（ユーザーの指定 2026-12-24）---
    (void)colRight;
    if (!hud.hint.empty())
    {
        float hs = 10.5f * u;
        float hw = width(hs, hud.hint);
        const float maxW = W - 140.0f * u - 16.0f * u;   // 左右の、ゲージの丸の間
        if (hw > maxW && hw > 0.0f) { hs *= maxW / hw; hw = width(hs, hud.hint); }
        const float hh = hs + 6.0f * u, hx = (W - hw - 16.0f * u) * 0.5f, hy = 443.0f * u - hh;
        dl->AddRectFilled(ImVec2(hx, hy), ImVec2(hx + hw + 16.0f * u, hy + hh), IM_COL32(12, 18, 40, 170), hh * 0.5f);
        text(hs, hx + 8.0f * u, hy + (hh - hs) * 0.5f - 0.5f * u, IM_COL32(214, 220, 236, 255), hud.hint);
    }
}

// コマンドリスト: 入力の1文字ぶん（方向の矢印・ボタン・文字）を描いて、進んだ幅を返す。dl が nullptr のときは、幅だけ数える
static float CommandGlyphs(ImDrawList* dl, ImFont* font, const std::vector<trial::InputToken>& tokens, const std::string& airLabel, float x, float cy, float g, int alpha)
{
    using K = trial::InputToken::Kind;
    const float x0 = x, gap = g * 0.14f;
    auto C = [&](int r, int gg, int b) { return IM_COL32(r, gg, b, alpha); };
    for (const trial::InputToken& t : tokens)
    {
        if (t.kind == K::Dir || t.kind == K::HoldDir)
        {
            const float r = g * 0.5f;
            const ImVec2 c(x + r, cy);
            const bool hold = t.kind == K::HoldDir;
            if (dl != nullptr)
            {
                dl->AddCircleFilled(c, r, hold ? C(255, 170, 48) : C(38, 50, 92), 20);
                const ImU32 mark = hold ? C(60, 40, 10) : C(255, 255, 255);
                if (t.dir == 5) { dl->AddCircleFilled(c, r * 0.24f, mark, 12); }
                else
                {
                    // テンキーの数字 → 向き（右向きのとき）。画面は、下が +y
                    const int col = (t.dir - 1) % 3 - 1, row = (t.dir - 1) / 3 - 1;   // 行: -1 = 下、+1 = 上
                    float dx = static_cast<float>(col), dy = static_cast<float>(-row);
                    const float len = std::sqrt(dx * dx + dy * dy);
                    if (len > 0.0f) { dx /= len; dy /= len; }
                    const ImVec2 tail(c.x - dx * r * 0.58f, c.y - dy * r * 0.58f), neck(c.x + dx * r * 0.10f, c.y + dy * r * 0.10f), tip(c.x + dx * r * 0.70f, c.y + dy * r * 0.70f);
                    dl->AddLine(tail, neck, mark, (std::max)(1.6f, g * 0.15f));
                    const float hw = r * 0.46f;
                    dl->AddTriangleFilled(tip, ImVec2(neck.x - dy * hw, neck.y + dx * hw), ImVec2(neck.x + dy * hw, neck.y - dx * hw), mark);
                }
            }
            x += g + gap;
        }
        else if (t.kind == K::Button)
        {
            const float r = g * 0.5f;
            if (dl != nullptr)
            {
                const ImU32 fill = t.button == 'A' ? C(48, 124, 210) : t.button == 'B' ? C(24, 138, 98) : t.button == 'C' ? C(214, 72, 86) : C(150, 104, 204);
                dl->AddCircleFilled(ImVec2(x + r, cy), r, fill, 20);
                const char s[2] = {t.button, 0};
                const float fs = g * 0.74f, w = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, s).x;
                dl->AddText(font, fs, ImVec2(x + r - w * 0.5f, cy - fs * 0.5f - g * 0.03f), C(255, 255, 255), s);
            }
            x += g + gap;
        }
        else if (t.kind == K::Air)
        {
            const float fs = g * 0.62f, w = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, airLabel.c_str()).x, pw = w + g * 0.6f, ph = g * 0.9f;
            if (dl != nullptr)
            {
                dl->AddRectFilled(ImVec2(x, cy - ph * 0.5f), ImVec2(x + pw, cy + ph * 0.5f), C(232, 242, 255), ph * 0.5f);
                dl->AddRect(ImVec2(x, cy - ph * 0.5f), ImVec2(x + pw, cy + ph * 0.5f), C(48, 124, 210), ph * 0.5f, 0, 1.0f);
                dl->AddText(font, fs, ImVec2(x + (pw - w) * 0.5f, cy - fs * 0.5f - g * 0.03f), C(48, 124, 210), airLabel.c_str());
            }
            x += pw + gap * 2.0f;
        }
        else
        {
            const std::string s = t.text == "," ? ">" : t.text;
            const bool mark = s == "+" || s == "/" || s == ">";
            const float fs = g * (mark ? 0.80f : 0.72f), w = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, s.c_str()).x;
            if (dl != nullptr) { dl->AddText(font, fs, ImVec2(x + (mark ? gap * 0.3f : 0.0f), cy - fs * 0.5f - g * 0.03f), mark ? C(98, 110, 150) : C(38, 50, 92), s.c_str()); }
            x += w + gap + (mark ? gap * 0.6f : 0.0f);
        }
    }
    return x - x0;
}

// コマンドリストの画面（お題の一覧と、同じ明るいカード）
static void DrawCommandList(const trial::commands::View& view, ImDrawList* dl, ImFont* font, float W, float H)
{
    const float u = H / 480.0f;
    static double s_first = 0.0, s_last = -10.0;
    const double t = TrialClockSeconds();
    if (t - s_last > 0.5 || t < s_last) { s_first = t; }
    s_last = t;
    float in = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>((t - s_first) / 0.18)));
    in = 1.0f - (1.0f - in) * (1.0f - in);
    auto col = [&](int r, int g, int b, int a) { return IM_COL32(r, g, b, static_cast<int>(static_cast<float>(a) * in)); };
    auto width = [&](float size, const std::string& s) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; };
    auto fit = [&](float size, const std::string& s, float maxW) { const float w = width(size, s); return (w > maxW && w > 0.0f) ? size * maxW / w : size; };
    auto text = [&](float size, float x, float y, ImU32 c, const std::string& s) { dl->AddText(font, size, ImVec2(x, y), c, s.c_str()); };
    const ImU32 ink = col(38, 50, 92, 255), sub = col(98, 110, 150, 255), paper = col(255, 255, 255, 255), edgeC = col(150, 164, 204, 255);
    const ImU32 idle = col(238, 241, 249, 255), idleEdge = col(206, 214, 234, 255), track = col(222, 228, 241, 255);
    const ImU32 sky = col(48, 124, 210, 255), amber = col(255, 170, 48, 255);
    const int a255 = static_cast<int>(255.0f * in);

    const float cw = (std::min)(604.0f * u, W - 12.0f * u), ch = 388.0f * u;
    const float x0 = (W - cw) * 0.5f, y0 = (H - ch) * 0.5f + (1.0f - in) * 10.0f * u, x1 = x0 + cw, y1 = y0 + ch;
    const float pad = 20.0f * u;
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(W, H), col(10, 14, 34, 150));
    dl->AddRectFilled(ImVec2(x0, y0 + 3.0f * u), ImVec2(x1, y1 + 3.0f * u), col(10, 14, 40, 90), 12.0f * u);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), edgeC, 12.0f * u);
    dl->AddRectFilled(ImVec2(x0 + 2.5f * u, y0 + 2.5f * u), ImVec2(x1 - 2.5f * u, y1 - 2.5f * u), paper, 10.0f * u);

    // --- 見出し: 左に題、右に、ページの番号と「未確認」の札 ---
    {
        const float ts = 19.0f * u;
        dl->AddRectFilled(ImVec2(x0 + pad, y0 + 15.0f * u), ImVec2(x0 + pad + 4.0f * u, y0 + 15.0f * u + ts), amber, 2.0f * u);
        text(ts, x0 + pad + 11.0f * u, y0 + 14.0f * u, ink, view.title);
        float rx = x1 - pad;
        const float ps = 12.0f * u, pw = width(ps, view.page);
        text(ps, rx - pw, y0 + 19.0f * u, sub, view.page);
        rx -= pw + 10.0f * u;
        if (!view.draftLabel.empty())
        {
            const float ds = 11.0f * u, dw = width(ds, view.draftLabel) + 14.0f * u, dh = 18.0f * u, dy = y0 + 16.0f * u;
            dl->AddRectFilled(ImVec2(rx - dw, dy), ImVec2(rx, dy + dh), col(255, 240, 214, 255), dh * 0.5f);
            dl->AddRect(ImVec2(rx - dw, dy), ImVec2(rx, dy + dh), amber, dh * 0.5f, 0, 1.0f * u);
            text(ds, rx - dw + 7.0f * u, dy + (dh - ds) * 0.5f - 0.5f * u, col(150, 92, 10, 255), view.draftLabel);
        }
    }
    // --- キャラの行: 左右に、L / R の札と、移る先の名前。まん中に、いまのキャラ ---
    {
        const float ty = y0 + 44.0f * u, th = 24.0f * u, capW = 24.0f * u, kh = 17.0f * u, ky = ty + (th - kh) * 0.5f;
        for (int side = 0; side < 2; ++side)
        {
            const float kx = side == 0 ? x0 + pad : x1 - pad - capW;
            dl->AddRectFilled(ImVec2(kx, ky), ImVec2(kx + capW, ky + kh), ink, 5.0f * u);
            const char* const cap = side == 0 ? "L" : "R";
            const float ks = 11.5f * u, kw = width(ks, cap);
            text(ks, kx + (capW - kw) * 0.5f, ky + (kh - ks) * 0.5f - 0.5f * u, paper, cap);
            const std::string& name = side == 0 ? view.prevName : view.nextName;
            const float ns = fit(11.5f * u, name, 130.0f * u), nw = width(ns, name);
            text(ns, side == 0 ? kx + capW + 8.0f * u : kx - 8.0f * u - nw, ty + (th - ns) * 0.5f - 0.5f * u, sub, name);
        }
        int iw = 0, ih = 0;
        void* icon = view.characterArt >= 0 ? netplay::chara_art::Icon(g_videoDevice, view.characterArt, &iw, &ih) : nullptr;
        const float ns = fit(14.0f * u, view.character, 190.0f * u), nw = width(ns, view.character), is = icon != nullptr ? 20.0f * u : 0.0f;
        const float pw = nw + 26.0f * u + (icon != nullptr ? is + 3.0f * u : 0.0f), px = (x0 + x1 - pw) * 0.5f;
        dl->AddRectFilled(ImVec2(px, ty), ImVec2(px + pw, ty + th), sky, th * 0.5f);
        if (icon != nullptr)
        {
            dl->AddImage(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(icon)), ImVec2(px + 6.0f * u, ty + (th - is) * 0.5f), ImVec2(px + 6.0f * u + is, ty + (th + is) * 0.5f),
                         ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, a255));
        }
        text(ns, px + pw - nw - 13.0f * u, ty + (th - ns) * 0.5f - 0.5f * u, paper, view.character);
    }
    const float guideY = y1 - 25.0f * u;
    dl->AddLine(ImVec2(x0 + pad, guideY - 8.0f * u), ImVec2(x1 - pad, guideY - 8.0f * u), track, 1.0f * u);
    {
        const float gs = fit(11.5f * u, view.guide, cw - pad * 2.0f);
        text(gs, W * 0.5f - width(gs, view.guide) * 0.5f, guideY, sub, view.guide);
    }
    // --- 技の表 ---
    const float top = y0 + 78.0f * u, bottom = guideY - 14.0f * u;
    const int visible = trial::commands::kVisibleRows, count = static_cast<int>(view.rows.size());
    const float pitch = (bottom - top) / static_cast<float>(visible), rowH = pitch - 3.0f * u;
    const float lx0 = x0 + pad, lx1 = x1 - pad - 8.0f * u;
    if (count == 0)
    {
        const float es = 13.0f * u;
        text(es, (x0 + x1) * 0.5f - width(es, view.emptyText) * 0.5f, (top + bottom) * 0.5f - es * 0.5f, sub, view.emptyText);
        return;
    }
    const float nameW = 196.0f * u, inputX = lx0 + nameW + 14.0f * u, noteW = 132.0f * u, inputW = lx1 - noteW - 10.0f * u - inputX;
    const int first = (std::max)(0, (std::min)(view.first, count - visible));
    for (int i = first; i < count && i < first + visible; ++i)
    {
        const trial::commands::View::Row& row = view.rows[static_cast<size_t>(i)];
        const float ry = top + static_cast<float>(i - first) * pitch;
        if (row.kind == 0)
        {
            // 区分の見出し: 左に色の印、右へ細い線
            const float hs = 12.5f * u, hy = ry + (rowH - hs) * 0.5f;
            dl->AddRectFilled(ImVec2(lx0, ry + rowH * 0.5f - 4.0f * u), ImVec2(lx0 + 8.0f * u, ry + rowH * 0.5f + 4.0f * u), sky, 2.0f * u);
            text(hs, lx0 + 14.0f * u, hy - 0.5f * u, ink, row.name);
            dl->AddLine(ImVec2(lx0 + 22.0f * u + width(hs, row.name), ry + rowH * 0.5f), ImVec2(lx1, ry + rowH * 0.5f), idleEdge, 1.0f * u);
            continue;
        }
        dl->AddRectFilled(ImVec2(lx0, ry), ImVec2(lx1, ry + rowH), idle, 6.0f * u);
        const float ns = fit(13.0f * u, row.name, nameW - 12.0f * u);
        text(ns, lx0 + 10.0f * u, ry + (rowH - ns) * 0.5f - 0.5f * u, ink, row.name);
        const std::vector<trial::InputToken> tokens = trial::TokenizeInput(row.input);
        float g = 16.0f * u;
        const float need = CommandGlyphs(nullptr, font, tokens, view.airLabel, 0.0f, 0.0f, g, 0);
        if (need > inputW && need > 0.0f) { g *= inputW / need; }
        CommandGlyphs(dl, font, tokens, view.airLabel, inputX, ry + rowH * 0.5f, g, a255);
        if (!row.note.empty())
        {
            const float os = fit(10.5f * u, row.note, noteW);
            text(os, lx1 - 8.0f * u - width(os, row.note), ry + (rowH - os) * 0.5f - 0.5f * u, sub, row.note);
        }
    }
    if (count > visible)
    {
        const float sx = lx1 + 4.0f * u, sy0 = top, sy1 = top + static_cast<float>(visible) * pitch - 3.0f * u;
        dl->AddRectFilled(ImVec2(sx, sy0), ImVec2(sx + 3.0f * u, sy1), track, 1.5f * u);
        const float th = (sy1 - sy0) * static_cast<float>(visible) / static_cast<float>(count);
        const float ty = sy0 + (sy1 - sy0 - th) * static_cast<float>(first) / static_cast<float>(count - visible);
        dl->AddRectFilled(ImVec2(sx, ty), ImVec2(sx + 3.0f * u, ty + th), edgeC, 1.5f * u);
    }
}

// コンボトライアル: 一覧が開いていれば、その画面。そうでなければ、対戦中の帯
void DrawComboTrialHud()
{
    {
        trial::commands::View cv;
        if (trial::commands::GetView(&cv))
        {
            const ImGuiIO& cio = ImGui::GetIO();
            ImFont* cfont = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
            DrawCommandList(cv, ImGui::GetBackgroundDrawList(), cfont, cio.DisplaySize.x, cio.DisplaySize.y);
            return;
        }
    }
    trial::runtime::Hud hud;
    if (!trial::runtime::GetHud(&hud)) { return; }
    const ImGuiIO& io = ImGui::GetIO();
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (hud.listOpen) { DrawTrialScreens(hud, dl, font, io.DisplaySize.x, io.DisplaySize.y); }
    else { DrawTrialBand(hud, dl, font, io.DisplaySize.x, io.DisplaySize.y); }
}

// 1本ごとの「続ける／やめる」。ゲームのリザルト画面の上に、図形と文字だけで描く（画像は使わない）。
//   上: 2人の名前と、取った本数のランプ。下: 1枚のカードに、質問・相手の状態・2つのボタン・残り時間のバー。
//   大きさは、画面の高さ 480 を基準にした単位（u）で決めるので、どの解像度でも同じ見え方になる。
void DrawBetweenGames(const netplay::ranked_menu::DialogInfo& info, ImDrawList* dl, ImFont* font, float W, float H)
{
    const float u = H / 480.0f;
    static double s_first = 0.0, s_last = -10.0;
    static float s_sel = 0.0f;
    // 時刻は、ImGui のものを使わない: ImGui は、対戦のたびに作り直され、そのとき、時刻が 0 に戻る。
    // すると、前の対戦で控えた時刻（s_first・s_last）より小さくなり、出るときの動き（in）が 0 のまま = カードが、見えなくなる
    // （起動して最初の対戦だけ出て、2回目からは、前の対戦と同じだけ時間がたつまで、出なかった）。
    static LARGE_INTEGER s_qpf = {}, s_qp0 = {};
    if (s_qpf.QuadPart == 0) { QueryPerformanceFrequency(&s_qpf); QueryPerformanceCounter(&s_qp0); }
    LARGE_INTEGER qpNow = {};
    QueryPerformanceCounter(&qpNow);
    const double t = s_qpf.QuadPart > 0 ? static_cast<double>(qpNow.QuadPart - s_qp0.QuadPart) / static_cast<double>(s_qpf.QuadPart) : static_cast<double>(GetTickCount64()) / 1000.0;
    const int target = info.rmMineState == 1 ? 0 : info.rmMineState >= 2 ? (std::max)(1, info.selected) : info.selected;
    if (t - s_last > 0.5 || t < s_last) { s_first = t; s_sel = static_cast<float>(target); }
    {
        // 診断: カードを、実際に描いているか（出てから3秒間、1秒ごとに）。「確認画面が出ない」の切り分け用
        static int s_drawn = 0, s_logs = 0;
        static double s_logAt = 0.0;
        if (t - s_last > 0.5 || t < s_last) { s_drawn = 0; s_logs = 0; s_logAt = t; }
        ++s_drawn;
        if (s_logs < 3 && t - s_logAt >= 1.0)
        {
            ++s_logs;
            s_logAt = t;
            mod::Log("OVERLAY: result card drawn %d times (display %.0fx%.0f buttons=%d mine=%d peer=%d)", s_drawn, W, H, info.buttonCount, info.rmMineState, info.rmPeerState);
            s_drawn = 0;
        }
    }
    const float dt = static_cast<float>((std::min)(t - s_last, 0.1));
    s_last = t;
    s_sel += (static_cast<float>(target) - s_sel) * (std::min)(1.0f, (std::max)(0.0f, dt) * 18.0f);   // 選択の枠は、すべるように動く
    float in = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>((t - s_first) / 0.22)));
    in = 1.0f - (1.0f - in) * (1.0f - in);
    auto col = [&](int r, int g, int b, int a) { return IM_COL32(r, g, b, static_cast<int>(static_cast<float>(a) * in)); };
    auto width = [&](float size, const std::string& s) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x; };
    auto fit = [&](float size, const std::string& s, float maxW) { const float w = width(size, s); return (w > maxW && w > 0.0f) ? size * maxW / w : size; };
    auto text = [&](float size, float x, float y, ImU32 c, const std::string& s) { dl->AddText(font, size, ImVec2(x, y), c, s.c_str()); };
    // 明るいカード: リザルト画面の吹き出し（白に、青みの縁）に、色を合わせる
    const ImU32 ink = col(38, 50, 92, 255), sub = col(98, 110, 150, 255), paper = col(255, 255, 255, 255), edgeC = col(150, 164, 204, 255);
    const ImU32 idle = col(238, 241, 249, 255), idleEdge = col(196, 205, 228, 255), track = col(222, 228, 241, 255);
    const ImU32 sky = col(48, 124, 210, 255), coral = col(214, 76, 76, 255), amber = col(255, 170, 48, 255), green = col(24, 138, 98, 255);

    // --- 上: 名前とランプ ---
    {
        const float pw = 380.0f * u, ph = 46.0f * u, x0 = (W - pw) * 0.5f, y0 = 10.0f * u - (1.0f - in) * 14.0f * u, cy = y0 + ph * 0.5f;
        dl->AddRectFilled(ImVec2(x0, y0 + 2.0f * u), ImVec2(x0 + pw, y0 + ph + 2.0f * u), col(20, 20, 50, 70), ph * 0.5f);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), edgeC, ph * 0.5f);
        dl->AddRectFilled(ImVec2(x0 + 3.0f * u, y0 + 3.0f * u), ImVec2(x0 + pw - 3.0f * u, y0 + ph - 3.0f * u), paper, ph * 0.5f - 3.0f * u);
        dl->AddLine(ImVec2(W * 0.5f - 5.0f * u, cy), ImVec2(W * 0.5f + 5.0f * u, cy), edgeC, 2.0f * u);
        const bool endless = info.rmNeed <= 0;   // 本数制限なし: ランプの代わりに、勝ち数を数字で出す
        const int need = endless ? 0 : (std::min)(info.rmNeed, 5);
        const float winsW = endless ? (std::max)(width(22.0f * u, std::to_string(info.rmMine)), width(22.0f * u, std::to_string(info.rmTheirs))) + 10.0f * u : 0.0f;
        const float r = 5.0f * u, step = 15.0f * u, edge = 20.0f * u, lamps = endless ? winsW : static_cast<float>(need) * step;
        for (int side = 0; side < 2; ++side)
        {
            const float dir = side == 0 ? -1.0f : 1.0f;
            const int won = side == 0 ? info.rmMine : info.rmTheirs;
            for (int i = 0; i < need; ++i)
            {
                const ImVec2 c(W * 0.5f + dir * (edge + step * static_cast<float>(i)), cy);
                if (i < won) { dl->AddCircleFilled(c, r, amber, 20); }
                else { dl->AddCircleFilled(c, r, track, 20); dl->AddCircle(c, r - 0.5f * u, idleEdge, 20, 1.0f * u); }
            }
            if (endless)
            {
                const std::string n = std::to_string(won);
                const float nw2 = width(22.0f * u, n);
                text(22.0f * u, side == 0 ? W * 0.5f - 12.0f * u - nw2 : W * 0.5f + 12.0f * u, cy - 11.0f * u, amber, n);
            }
            const std::string& name = side == 0 ? info.rmMe : info.rmOpp;
            const float maxW = pw * 0.5f - edge - lamps - 20.0f * u;
            const float ns = fit(15.0f * u, name, maxW), nw = width(ns, name);
            const float nx = side == 0 ? W * 0.5f - edge - lamps - nw : W * 0.5f + edge + lamps;
            // 名前の下に、段位（ランク・フリーとも）。ランクでは、自分の側に、ポイントと、この対戦での増減
            const std::string& rank = side == 0 ? info.rmMeRank : info.rmOppRank;
            if (rank.empty()) { text(ns, nx, cy - ns * 0.5f, ink, name); continue; }
            text(ns, nx, cy - (RankTex(rank, nullptr) != nullptr ? 19.0f : 16.0f) * u, ink, name);   // 段位が画像のときは、背が高いので、名前を少し上へ
            std::string line2 = rank;
            if (side == 0 && !info.rmPoints.empty()) { line2 += " " + info.rmPoints; }
            const std::string delta = side == 0 ? info.rmDelta : std::string();
            const float gapD = delta.empty() ? 0.0f : 6.0f * u;
            const float full = RankWidth(font, 12.5f * u, line2) + (delta.empty() ? 0.0f : width(12.5f * u, delta));
            const float rs = full > maxW - gapD && full > 0.0f ? 12.5f * u * (maxW - gapD) / full : 12.5f * u;
            const float lw = RankWidth(font, rs, line2), dw = delta.empty() ? 0.0f : width(rs, delta);
            const float rx = side == 0 ? W * 0.5f - edge - lamps - lw - gapD - dw : W * 0.5f + edge + lamps;
            RankText(dl, font, rs, ImVec2(rx, cy + 3.0f * u), sub, line2);
            if (!delta.empty()) { text(rs, rx + lw + gapD, cy + 3.0f * u, info.rmDeltaSign > 0 ? green : info.rmDeltaSign < 0 ? coral : sub, delta); }
        }
    }

    // --- 下: カード ---
    const float cw = 440.0f * u, ch = 124.0f * u, x0 = (W - cw) * 0.5f, x1 = x0 + cw;
    const float y0 = H - ch - 16.0f * u + (1.0f - in) * 20.0f * u, y1 = y0 + ch, round = 18.0f * u, pad = 20.0f * u;
    for (int i = 3; i >= 1; --i)   // やわらかい影
    {
        const float d = static_cast<float>(i) * 2.5f * u;
        dl->AddRectFilled(ImVec2(x0 - d, y0 - d + 3.0f * u), ImVec2(x1 + d, y1 + d + 3.0f * u), col(20, 20, 50, 28), round + d);
    }
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), edgeC, round);
    dl->AddRectFilled(ImVec2(x0 + 4.0f * u, y0 + 4.0f * u), ImVec2(x1 - 4.0f * u, y1 - 4.0f * u), paper, round - 4.0f * u);

    // 相手の状態: 形と色と文字の3つで見分けられるようにする
    const float ss = 12.5f * u;
    const std::string who = info.detail + ": ";
    const bool showPeer = !info.detail.empty();
    // 決着後のランク: 右上に、ポイントの増減を、大きく
    const bool showDelta = !showPeer && !info.rmDelta.empty();
    const std::string ptsLabel = info.rmMeRank + " " + info.rmPoints;
    const float dS = 17.0f * u, pS = 12.5f * u;
    const float stateW = showPeer ? (std::min)(width(ss, who + info.rmPeerNote), 190.0f * u) : showDelta ? RankWidth(font, pS, ptsLabel) + 8.0f * u + width(dS, info.rmDelta) : 0.0f;
    const float rowY = y0 + 12.0f * u;
    if (showPeer)
    {
        const std::string all = who + info.rmPeerNote;
        const float fs = fit(ss, all, 190.0f * u);
        const float tx = x1 - pad - stateW, my = rowY + 9.0f * u;
        const ImU32 sc = info.rmPeerState == 1 ? green : info.rmPeerState == 2 ? coral : sub;
        const ImVec2 m(tx - 11.0f * u, my);
        const float k = 4.0f * u;
        if (info.rmPeerState == 1)
        {
            dl->AddLine(ImVec2(m.x - k, m.y), ImVec2(m.x - k * 0.2f, m.y + k * 0.8f), sc, 2.0f * u);
            dl->AddLine(ImVec2(m.x - k * 0.2f, m.y + k * 0.8f), ImVec2(m.x + k, m.y - k * 0.8f), sc, 2.0f * u);
        }
        else if (info.rmPeerState == 2)
        {
            dl->AddLine(ImVec2(m.x - k * 0.8f, m.y - k * 0.8f), ImVec2(m.x + k * 0.8f, m.y + k * 0.8f), sc, 2.0f * u);
            dl->AddLine(ImVec2(m.x + k * 0.8f, m.y - k * 0.8f), ImVec2(m.x - k * 0.8f, m.y + k * 0.8f), sc, 2.0f * u);
        }
        else
        {
            const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(std::fmod(t, 1.4) / 1.4 * 6.2831853));
            dl->AddCircleFilled(m, 3.5f * u, col(98, 110, 150, static_cast<int>(110.0f + 145.0f * pulse)), 16);
        }
        text(fs, tx, my - fs * 0.5f, sc, all);
    }
    if (showDelta)
    {
        const float dw = width(dS, info.rmDelta);
        RankText(dl, font, pS, ImVec2(x1 - pad - stateW, rowY + 9.0f * u - pS * 0.5f), sub, ptsLabel);
        text(dS, x1 - pad - dw, rowY + 9.0f * u - dS * 0.5f, info.rmDeltaSign > 0 ? green : info.rmDeltaSign < 0 ? coral : ink, info.rmDelta);
    }
    const float qs = fit(16.0f * u, info.title, cw - pad * 2.0f - stateW - 26.0f * u);
    text(qs, x0 + pad, rowY + 9.0f * u - qs * 0.5f, ink, info.title);

    // ボタン（続ける・やめる・探索もやめる。決着後は、続けるが無い。探索が OFF なら、探索もやめるは出ない）
    const float by = y0 + 38.0f * u, bh = 38.0f * u, gap = 12.0f * u, bw = info.buttonCount >= 3 ? (cw - pad * 2.0f - gap * 2.0f) / 3.0f : (cw - pad * 2.0f - gap) * 0.5f, bx0 = info.buttonCount == 1 ? (W - bw) * 0.5f : x0 + pad, br = bh * 0.5f;
    const bool locked = info.rmMineState >= 1 || info.rmPeerState == 2;   // もう選べない
    for (int i = 0; i < info.buttonCount; ++i)
    {
        const float bx = bx0 + static_cast<float>(i) * (bw + gap);
        dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), idle, br);
        dl->AddRect(ImVec2(bx, by), ImVec2(bx + bw, by + bh), idleEdge, br, 0, 1.5f * u);
    }
    if (info.rmPeerState != 2)
    {
        const float bx = bx0 + s_sel * (bw + gap);
        const ImU32 fill = target == 0 ? sky : coral;
        dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), fill, br);
        if (!locked) { dl->AddRect(ImVec2(bx - 2.5f * u, by - 2.5f * u), ImVec2(bx + bw + 2.5f * u, by + bh + 2.5f * u), target == 0 ? col(48, 124, 210, 110) : col(214, 76, 76, 110), br + 2.5f * u, 0, 2.0f * u); }
    }
    for (int i = 0; i < info.buttonCount; ++i)
    {
        const float bx = bx0 + static_cast<float>(i) * (bw + gap);
        const bool sel = i == target && info.rmPeerState != 2;
        const float bs = fit(18.0f * u, info.buttons[i], bw - 20.0f * u);
        text(bs, bx + (bw - width(bs, info.buttons[i])) * 0.5f, by + (bh - bs) * 0.5f, sel ? paper : locked ? col(150, 160, 190, 255) : ink, info.buttons[i]);
    }

    // 残り時間（または、待っている理由）
    const float ty = by + bh + 9.0f * u;
    if (!info.rmMineNote.empty())
    {
        const float ns = fit(13.0f * u, info.rmMineNote, cw - pad * 2.0f);
        text(ns, W * 0.5f - width(ns, info.rmMineNote) * 0.5f, ty + 3.0f * u, ink, info.rmMineNote);
        return;
    }
    if (info.countdown < 0)
    {
        // 時間切れの無いカード（「対戦をやめる」だけ）: 操作の案内だけ
        const float hs0 = fit(12.5f * u, info.hint, cw - pad * 2.0f);
        text(hs0, W * 0.5f - width(hs0, info.hint) * 0.5f, ty + 5.0f * u, sub, info.hint);
        return;
    }
    const bool hurry = info.rmLeftMs <= 5000;
    char cd[16] = {};
    std::snprintf(cd, sizeof(cd), "%d", (std::max)(0, info.countdown));
    const float ds = 15.0f * u, numW = 24.0f * u;
    const float barX1 = x1 - pad - numW, left = (std::max)(0.0f, (std::min)(1.0f, static_cast<float>(info.rmLeftMs) / static_cast<float>((std::max)(1, info.rmLimitMs))));
    const float barY = ty + 3.0f * u, barH = 5.0f * u;
    dl->AddRectFilled(ImVec2(x0 + pad, barY), ImVec2(barX1, barY + barH), track, barH * 0.5f);
    if (left > 0.01f) { dl->AddRectFilled(ImVec2(x0 + pad, barY), ImVec2(x0 + pad + (barX1 - x0 - pad) * left, barY + barH), hurry ? coral : amber, barH * 0.5f); }
    text(ds, x1 - pad - width(ds, cd), barY + barH * 0.5f - ds * 0.5f, hurry ? coral : ink, cd);
    const float hs = fit(11.5f * u, info.hint, cw - pad * 2.0f);
    text(hs, W * 0.5f - width(hs, info.hint) * 0.5f, ty + 13.0f * u, sub, info.hint);
}

// 成立の窓の上の札: ランクマッチ（金）／フリーマッチ（水色）。色だけでなく、文字でも分かるようにする
struct ModeColors { ImU32 back, edge, edge2, tag, tagText; };
ModeColors MatchModeColors(const netplay::ranked_menu::DialogInfo& info)
{
    if (info.modeTag.empty()) { return {IM_COL32(26, 8, 60, 246), IM_COL32(200, 105, 255, 255), IM_COL32(120, 60, 200, 155), 0, 0}; }
    if (info.modeCustom) { return {IM_COL32(26, 8, 60, 246), IM_COL32(200, 105, 255, 255), IM_COL32(120, 60, 200, 155), IM_COL32(150, 70, 200, 255), IM_COL32(255, 255, 255, 255)}; }
    if (info.modeRanked) { return {IM_COL32(44, 18, 34, 248), IM_COL32(255, 196, 64, 255), IM_COL32(190, 120, 40, 160), IM_COL32(255, 196, 64, 255), IM_COL32(52, 24, 8, 255)}; }
    return {IM_COL32(8, 30, 62, 248), IM_COL32(92, 206, 255, 255), IM_COL32(40, 120, 190, 160), IM_COL32(92, 206, 255, 255), IM_COL32(6, 28, 56, 255)};
}
void DrawModeTag(const netplay::ranked_menu::DialogInfo& info, ImDrawList* dl, ImFont* font, float size, float cx, float boxTop)
{
    if (info.modeTag.empty()) { return; }
    const ModeColors c = MatchModeColors(info);
    const float w = font->CalcTextSizeA(size, FLT_MAX, 0.0f, info.modeTag.c_str()).x, padX = size * 0.9f, padY = size * 0.18f;
    const ImVec2 a(cx - w * 0.5f - padX, boxTop - size - padY * 2.0f + 1.0f), b(cx + w * 0.5f + padX, boxTop + 1.0f);
    dl->AddRectFilled(ImVec2(a.x - 2.0f, a.y - 2.0f), ImVec2(b.x + 2.0f, b.y), IM_COL32(10, 12, 24, 220), 6.0f, ImDrawFlags_RoundCornersTop);
    dl->AddRectFilled(a, b, c.tag, 5.0f, ImDrawFlags_RoundCornersTop);
    dl->AddText(font, size, ImVec2(cx - w * 0.5f + 0.6f, a.y + padY), c.tagText, info.modeTag.c_str());   // 0.6 ずらして重ねて、太く
    dl->AddText(font, size, ImVec2(cx - w * 0.5f, a.y + padY), c.tagText, info.modeTag.c_str());
}

// NETPLAY の最初の画面（札の並び）。ゲームの絵の上に、全面で描く。位置は 640x480 の画面の上の値（並びは main_menu_cards.h）。
void DrawMainCards()
{
    MainCardsView v;
    if (!netplay::hooks::GetMainCards(&v)) { return; }
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float bright = (std::max)(0.0f, (std::min)(1.0f, v.brightness));
    auto col = [&](int r, int g, int b, int a = 255) {
        return IM_COL32(static_cast<int>(r * bright), static_cast<int>(g * bright), static_cast<int>(b * bright), a);
    };
    auto textW = [&](float size, const char* t) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, t).x; };
    // 幅に収まらない文字は、小さくする。align: 0 左 / 1 中央 / 2 右。y は文字の中心
    auto text = [&](float x, float y, float size, ImU32 c, const std::string& t, int align = 0, float maxW = 0.0f) {
        if (t.empty()) { return; }
        float w = textW(size, t.c_str());
        if (maxW > 0.0f && w > maxW) { size *= maxW / w; w = maxW; }
        const float left = align == 0 ? x : (align == 1 ? x - w * 0.5f : x - w);
        dl->AddText(font, size, ImVec2(left, y - size * 0.5f), c, t.c_str());
    };
    struct Ink { ImU32 main, sub, gold; };
    auto card = [&](float x, float y, float w, float h, bool sel, float cut) {
        const ImVec2 pts[5] = {{x, y}, {x + w, y}, {x + w, y + h - cut}, {x + w - cut, y + h}, {x, y + h}};
        dl->AddConvexPolyFilled(pts, 5, sel ? col(226, 233, 246) : col(40, 44, 62, 235));
        dl->AddPolyline(pts, 5, sel ? col(255, 255, 255) : col(104, 110, 140), ImDrawFlags_Closed, sel ? 2.0f : 1.0f);
        if (sel) { dl->AddRectFilled(ImVec2(x, y), ImVec2(x + 6.0f, y + h), col(40, 110, 235)); }
        return sel ? Ink{col(28, 36, 76), col(80, 90, 128), col(146, 104, 16)}
                   : Ink{col(255, 255, 255), col(160, 172, 202), col(232, 200, 112)};
    };
    auto tr = [](const char* s) { return netplay::i18n::Tr(s); };

    // 背景（マルチメニューと同じ紺）
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(640, 480), col(4, 10, 32), col(4, 10, 32), col(18, 44, 112), col(18, 44, 112));
    dl->AddQuadFilled(ImVec2(352, 0), ImVec2(512, 0), ImVec2(320, 480), ImVec2(160, 480), col(40, 100, 220, 22));
    if (netplay::main_cards::BackdropOnly(netplay::ranked_menu::ChatScreenOpen())) { return; }

    // 見出しと、自分の名前・段位
    if (v.japanese)
    {
        text(32, 32, 26, col(255, 255, 255), tr("NETPLAY"));
        text(36 + textW(26, tr("NETPLAY")) + 8, 35, 13, col(150, 165, 200), "NETPLAY");
    }
    else { text(32, 32, 26, col(255, 255, 255), "NETPLAY"); }
    const std::string who = v.name.empty() ? v.rank : (v.rank.empty() ? v.name : v.name + "    " + v.rank);
    text(618, 33, 15, col(232, 200, 112), who, 2, 360);
    dl->AddLine(ImVec2(16, 52), ImVec2(624, 52), col(130, 150, 200), 1.0f);

    // 大きな 2 枚
    for (int i = 0; i < 2; ++i)
    {
        const float x = i == 0 ? 24.0f : 324.0f;
        const Ink ink = card(x, 64, 292, 142, v.selection == i, 22);
        text(x + 22, 101, 30, ink.main, i == 0 ? "RANKED MATCH" : "FREE MATCH", 0, 256);
        if (v.japanese) { text(x + 22, 131, 14, ink.sub, tr(i == 0 ? "Ranked match" : "Free match")); }
        dl->AddLine(ImVec2(x + 20, 152), ImVec2(x + 272, 152), col(130, 140, 170, 180), 1.0f);
        const bool searching = i == 0 ? v.rankedSearching : v.freeSearching;
        const std::string& state = i == 0 ? v.rankedState : v.freeState;
        if (searching)
        {
            const char* label = tr("SEARCHING");
            const float lw = textW(10.5f, label) + 14.0f;
            dl->AddRectFilled(ImVec2(x + 22, 170), ImVec2(x + 22 + lw, 187), col(40, 110, 235), 8.5f);
            text(x + 29, 178.5f, 10.5f, col(255, 255, 255), label);
            text(x + 22 + lw + 12, 179, 20, ink.main, state);
        }
        else { text(x + 22, 179, 13, ink.sub, state); }
    }

    // そのほかの対戦
    const char* group = tr("OTHER MODES");
    text(24, 227, 11.5f, col(160, 172, 202), group);
    dl->AddLine(ImVec2(24 + textW(11.5f, group) + 14, 227), ImVec2(616, 227), col(100, 120, 170), 1.0f);
    for (int i = 0; i < 2; ++i)
    {
        const float x = i == 0 ? 24.0f : 324.0f;
        const Ink ink = card(x, 240, 292, 76, v.selection == 2 + i, 14);
        const char* en = i == 0 ? "PLAYER ROOMS" : "LOBBY";
        if (v.japanese)
        {
            text(x + 146, 269, 18, ink.main, en, 1, 270);
            text(x + 146, 295, 11, ink.sub, tr(i == 0 ? "Player rooms" : "Lobby"), 1, 272);
        }
        else { text(x + 146, 278, 20, ink.main, en, 1, 270); }
    }

    // 対戦記録 / オプション / タイトルへ戻る
    const std::string options = v.optionsBadge.empty() ? std::string(tr("OPTIONS")) : std::string(tr("OPTIONS")) + " " + v.optionsBadge;
    const std::string low[3] = {tr("BATTLE LOG"), options, tr("RETURN TO TITLE")};
    for (int i = 0; i < 3; ++i)
    {
        const float x = 24.0f + i * 200.0f;
        const Ink ink = card(x, 350, 192, 44, v.selection == 4 + i, 10);
        if (i == 2)
        {
            const float w = (std::min)(textW(14, low[i].c_str()), 150.0f);
            const float tx = x + 96 + 8;
            dl->AddTriangleFilled(ImVec2(tx - w * 0.5f - 16, 372), ImVec2(tx - w * 0.5f - 7, 367), ImVec2(tx - w * 0.5f - 7, 377), ink.main);
            text(tx, 372, 14, ink.main, low[i], 1, 150);
        }
        else { text(x + 96, 372, 14, ink.main, low[i], 1, 172); }
    }

    // 探している間の一言、下の説明、操作の案内
    text(320, 408, 11.5f, col(232, 200, 112), v.searchNote, 1, 590);
    dl->AddRectFilled(ImVec2(16, 420), ImVec2(624, 462), col(8, 14, 42, 240));
    dl->AddRect(ImVec2(16, 420), ImVec2(624, 462), col(104, 120, 170));
    const size_t br = v.description.find('\n');
    if (br == std::string::npos) { text(28, 441, 13, col(225, 232, 248), v.description, 0, 584); }
    else
    {
        text(28, 433, 13, col(225, 232, 248), v.description.substr(0, br), 0, 584);
        text(28, 450, 13, col(225, 232, 248), v.description.substr(br + 1), 0, 584);
    }
    text(624, 471, 10.5f, col(140, 155, 195), tr("Arrows: choose    Confirm: open    Esc / Cancel: title"), 2, 600);
}

// NETPLAY のロビーと窓の重ね描き。形は DrawMainCards と同じ（紺の地、右下を切った札、選択中は白地 + 左に青い帯）。
struct NetplayCanvas
{
    ImFont* font;
    ImDrawList* dl;
    float bright;

    explicit NetplayCanvas(float brightness)
        : font(g_badgeFont != nullptr ? g_badgeFont : ImGui::GetFont()), dl(ImGui::GetBackgroundDrawList()),
          bright((std::max)(0.0f, (std::min)(1.0f, brightness))) {}

    ImU32 col(int r, int g, int b, int a = 255) const
    {
        return IM_COL32(static_cast<int>(r * bright), static_cast<int>(g * bright), static_cast<int>(b * bright), a);
    }
    float width(float size, const std::string& t) const { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, t.c_str()).x; }
    // align: 0 左 / 1 中央 / 2 右。y は文字の中心。maxW に収まらなければ、小さくする
    void text(float x, float y, float size, ImU32 c, const std::string& t, int align = 0, float maxW = 0.0f) const
    {
        if (t.empty()) { return; }
        float w = width(size, t);
        if (maxW > 0.0f && w > maxW) { size *= maxW / w; w = maxW; }
        const float left = align == 0 ? x : (align == 1 ? x - w * 0.5f : x - w);
        dl->AddText(font, size, ImVec2(left, y - size * 0.5f), c, t.c_str());
    }
    void card(float x, float y, float w, float h, bool sel, float cut) const
    {
        const ImVec2 pts[5] = {{x, y}, {x + w, y}, {x + w, y + h - cut}, {x + w - cut, y + h}, {x, y + h}};
        dl->AddConvexPolyFilled(pts, 5, sel ? col(226, 233, 246) : col(40, 44, 62, 245));
        dl->AddPolyline(pts, 5, sel ? col(255, 255, 255) : col(104, 110, 140), ImDrawFlags_Closed, sel ? 2.0f : 1.0f);
        if (sel) { dl->AddRectFilled(ImVec2(x, y), ImVec2(x + 6.0f, y + h), col(40, 110, 235)); }
    }
    ImU32 ink(bool sel) const { return sel ? col(28, 36, 76) : col(255, 255, 255); }
    ImU32 sub(bool sel) const { return sel ? col(80, 90, 128) : col(160, 172, 202); }
    void chip(float x, float y, const std::string& t, ImU32 fill) const
    {
        dl->AddRectFilled(ImVec2(x, y - 8), ImVec2(x + width(10.5f, t) + 14, y + 9), fill, 8.5f);
        text(x + 7, y + 0.5f, 10.5f, col(255, 255, 255), t);
    }
};

void DrawLobby()
{
    netplay::hooks::LobbyView v;
    if (!netplay::hooks::GetLobbyView(&v)) { return; }
    namespace ll = netplay::lobby_list;
    NetplayCanvas c(v.brightness);
    ImDrawList* dl = c.dl;
    auto tr = [](const char* s) { return std::string(netplay::i18n::Tr(s)); };
    auto format = [](const std::string& f, const std::string& a) {
        char buf[192] = {};
        std::snprintf(buf, sizeof(buf), f.c_str(), a.c_str());
        return std::string(buf);
    };

    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(640, 480), c.col(4, 10, 32), c.col(4, 10, 32), c.col(18, 44, 112), c.col(18, 44, 112));
    dl->AddQuadFilled(ImVec2(352, 0), ImVec2(512, 0), ImVec2(320, 480), ImVec2(160, 480), c.col(40, 100, 220, 22));
    if (netplay::main_cards::BackdropOnly(netplay::ranked_menu::ChatScreenOpen())) { return; }

    const std::string sub = v.playerRoom ? "PLAYER ROOM" : (v.japanese ? "LOBBY" : "");
    c.text(32, 32, 26, c.col(255, 255, 255), v.title, 0, 260);
    c.text(32 + (std::min)(c.width(26, v.title), 260.0f) + 12, 35, 13, c.col(150, 165, 200), sub);
    std::string right = format(tr("%s here"), std::to_string(v.people));
    if (!v.roomCode.empty()) { right += "    " + tr("Room Code: ") + v.roomCode; }
    c.text(618, 33, 13, c.col(232, 200, 112), right, 2, 260);
    dl->AddLine(ImVec2(16, 52), ImVec2(624, 52), c.col(130, 150, 200), 1.0f);

    // 左: 一覧（申し込み / 待っている人 / 対戦中）
    const int count = ll::Count(v.entries);
    const int first = v.selection.offset;
    const int last = (std::min)(count, first + ll::kVisible);
    const int selected = ll::Target(v.selection, v.entries);
    float y = 58.0f;
    if (first > 0) { c.text(208, 61, 9.5f, c.col(160, 172, 202), format(tr("^ %s more"), std::to_string(first)), 1); y = 68.0f; }
    for (int i = first; i < last; ++i)
    {
        const ll::Entry& e = v.entries[i];
        const ll::Section section = ll::SectionOf(e);
        if (ll::HasHeader(v.entries, i, first))
        {
            const std::string title = tr(section == ll::Section::Challenge ? "Challenges" : section == ll::Section::Waiting ? "Waiting players" : "In a match");
            const ImU32 color = section == ll::Section::Challenge ? c.col(255, 110, 120) : c.col(160, 172, 202);
            c.text(24, y + 8, 11, color, title);
            dl->AddLine(ImVec2(24 + c.width(11, title) + 10, y + 8), ImVec2(392, y + 8), c.col(100, 120, 170), 1.0f);
            y += 16.0f;
        }
        const bool sel = i == selected;
        c.card(24, y, 368, 37, sel, 9);
        const auto trim = [&](const std::string& s, float size, float maxW) {
            // 英語の表示では、字形に「…」が無いので、点 3 つにする
            return ll::Trim(s, maxW, [&](const std::string& t) { return c.width(size, t); }, v.japanese ? "\xE2\x80\xA6" : "...");
        };
        if (section == ll::Section::Playing && !v.pairs[i].second.empty())
        {
            c.text(40, y + 19, 13, c.ink(sel), trim(v.pairs[i].first, 13, 146));
            c.text(206, y + 19, 11, c.sub(sel), "vs", 1);
            c.text(226, y + 19, 13, c.ink(sel), trim(v.pairs[i].second, 13, 146));
        }
        else
        {
            const std::string name = section == ll::Section::Playing ? v.pairs[i].first : e.name;
            c.text(40, y + 19, 15, c.ink(sel), trim(name, 15, 270));
            if (e.isChallenge) { c.chip(370.0f - c.width(10.5f, tr("Challenge!")), y + 18, tr("Challenge!"), c.col(226, 54, 68)); }
            else if (e.isSelf) { c.text(380, y + 19, 10.5f, c.sub(sel), tr("You"), 2); }
        }
        y += 40.0f;
    }
    if (count > last) { c.text(208, (std::min)(y + 6.0f, 404.0f), 9.5f, c.col(160, 172, 202), format(tr("v %s more"), std::to_string(count - last)), 1); }
    if (!v.status.empty()) { c.text(208, 190, 14, c.col(160, 172, 202), v.status, 1, 360); }
    else if (count == 0 || (count == 1 && v.entries[0].isSelf))
    {
        c.text(208, 190, 16, c.col(160, 172, 202), tr("Nobody else is here yet"), 1, 360);
        c.text(208, 216, 12, c.col(160, 172, 202), tr("Press D to keep this room open while you play"), 1, 360);
    }

    // 右: 選んでいる相手（長い名前は、折り返して全部出す）
    dl->AddRectFilled(ImVec2(404, 58), ImVec2(624, 398), c.col(14, 24, 62, 235));
    dl->AddRect(ImVec2(404, 58), ImVec2(624, 398), c.col(90, 110, 170));
    if (selected >= 0)
    {
        const ll::Entry& e = v.entries[selected];
        const ll::Action action = ll::ActionFor(e);
        const bool playing = ll::SectionOf(e) == ll::Section::Playing;
        const std::string state = tr(e.isChallenge ? "Wants to play you" : playing ? "In a match" : e.isSelf ? "You" : "Waiting");
        c.chip(416, 76, state, e.isChallenge ? c.col(226, 54, 68) : playing ? c.col(150, 110, 40)
                             : e.isSelf ? c.col(110, 120, 150) : c.col(60, 140, 100));
        std::vector<std::pair<std::string, bool>> names;   // {行, 「vs」の行}
        const auto add = [&](const std::string& s) {
            for (const std::string& l : ll::Wrap(s, 194.0f, [&](const std::string& t) { return c.width(17, t); })) { names.push_back({l, false}); }
        };
        if (playing && !v.pairs[selected].second.empty()) { add(v.pairs[selected].first); names.push_back({"vs", true}); add(v.pairs[selected].second); }
        else { add(playing ? v.pairs[selected].first : e.name); }
        const float step = names.size() > 6 ? 130.0f / names.size() : 24.0f;
        float ny = 108.0f;
        for (const auto& n : names)
        {
            c.text(416, ny, step < 20.0f ? step - 2.0f : 17.0f, n.second ? c.col(160, 172, 202) : c.col(255, 255, 255), n.first, 0, 196);
            ny += step;
        }
        if (action != ll::Action::Self)
        {
            c.card(416, 250, 196, 48, true, 10);
            c.text(517, 274, 13, c.ink(true), tr(action == ll::Action::Accept ? "Confirm: accept the challenge"
                : action == ll::Action::Spectate ? "Confirm: spectate" : "Confirm: send a challenge"), 1, 176);
        }
    }
    c.text(416, 330, 11, c.col(160, 172, 202), tr("D: keep the room open"), 0, 198);
    if (!v.chatKey.empty() && v.chatKey != "None") { c.text(416, 350, 11, c.col(160, 172, 202), format(tr("%s: chat"), v.chatKey), 0, 198); }
    c.text(416, 370, 11, c.col(160, 172, 202), tr("Cancel: back"), 0, 198);

    // 「戻る」も選べる（一覧の下）
    c.card(520, 402, 104, 16, v.selection.back, 5);
    c.text(575, 410, 10.5f, c.ink(v.selection.back), tr("Back"), 1, 90);

    // 下の説明・状態の知らせ
    dl->AddRectFilled(ImVec2(16, 420), ImVec2(624, 462), c.col(8, 14, 42, 240));
    dl->AddRect(ImVec2(16, 420), ImVec2(624, 462), c.col(104, 120, 170));
    std::vector<std::string> lines;
    for (size_t at = 0; at <= v.description.size();)
    {
        const size_t br = v.description.find('\n', at);
        lines.push_back(v.description.substr(at, br == std::string::npos ? std::string::npos : br - at));
        if (br == std::string::npos) { break; }
        at = br + 1;
    }
    const float step = lines.size() > 2 ? 40.0f / lines.size() : 17.0f;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        c.text(28, 441.0f + (static_cast<float>(i) - (lines.size() - 1) * 0.5f) * step, lines.size() > 2 ? 11.0f : 13.0f,
               c.col(225, 232, 248), lines[i], 0, 584);
    }
    c.text(624, 471, 10.5f, c.col(140, 155, 195), tr("Up/Down: choose    Confirm: challenge / accept / spectate    Esc / Cancel: back"), 2, 600);
}

void DrawRooms()
{
    netplay::hooks::RoomsView v;
    if (!netplay::hooks::GetRoomsView(&v)) { return; }
    namespace rl = netplay::rooms_list;
    NetplayCanvas c(v.brightness);
    ImDrawList* dl = c.dl;
    auto tr = [](const char* s) { return std::string(netplay::i18n::Tr(s)); };
    auto format = [](const std::string& f, int n) {
        char buf[96] = {};
        std::snprintf(buf, sizeof(buf), f.c_str(), n);
        return std::string(buf);
    };
    // 「\n」で分けて、下へ並べる
    auto lines = [&](float x, float y, float size, float step, ImU32 color, const std::string& t, float maxW) {
        for (size_t at = 0; at <= t.size();)
        {
            const size_t br = t.find('\n', at);
            c.text(x, y, size, color, t.substr(at, br == std::string::npos ? std::string::npos : br - at), 0, maxW);
            if (br == std::string::npos) { break; }
            at = br + 1;
            y += step;
        }
    };
    auto section = [&](float y, const std::string& t) {
        c.text(28, y, 11, c.col(160, 172, 202), t, 0, 300);
        dl->AddLine(ImVec2(28 + (std::min)(c.width(11, t), 300.0f) + 10, y), ImVec2(392, y), c.col(100, 120, 170), 1.0f);
    };

    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(640, 480), c.col(4, 10, 32), c.col(4, 10, 32), c.col(18, 44, 112), c.col(18, 44, 112));
    dl->AddQuadFilled(ImVec2(352, 0), ImVec2(512, 0), ImVec2(320, 480), ImVec2(160, 480), c.col(40, 100, 220, 22));
    if (netplay::main_cards::BackdropOnly(netplay::ranked_menu::ChatScreenOpen())) { return; }

    const auto& rooms = v.rooms.rooms;
    const rl::Selection& sel = v.rooms.selection;
    const int count = static_cast<int>(rooms.size());
    const std::string title = tr("PLAYER ROOMS");
    c.text(32, 32, 26, c.col(255, 255, 255), title, 0, 300);
    if (v.japanese) { c.text(32 + (std::min)(c.width(26, title), 300.0f) + 12, 35, 13, c.col(150, 165, 200), "PLAYER ROOMS"); }
    c.text(618, 33, 13, c.col(232, 200, 112), format(tr("Public rooms: %d"), count), 2, 200);
    dl->AddLine(ImVec2(16, 52), ImVec2(624, 52), c.col(130, 150, 200), 1.0f);

    // 左の上: 公開部屋
    section(66, tr("Public rooms"));
    const int first = sel.offset;
    const int last = (std::min)(count, first + rl::kVisible);
    if (first > 0) { c.text(392, 66, 9.5f, c.col(160, 172, 202), format(tr("^ %d more"), first), 2); }
    for (int i = first; i < last; ++i)
    {
        const bool on = sel.item == rl::Item::Room && !sel.lost && rooms[static_cast<size_t>(i)].roomCode == sel.code;
        const float y = 76.0f + (i - first) * 36.0f;
        c.card(24, y, 368, 33, on, 9);
        c.text(40, y + 17, 15, c.ink(on), "ID " + rooms[static_cast<size_t>(i)].roomCode, 0, 270);
        const int players = rooms[static_cast<size_t>(i)].playerCount;
        c.text(380, y + 17, 13, on ? c.ink(true) : c.col(232, 200, 112), format(tr(players == 1 ? "%d player" : "%d players"), players), 2);
    }
    if (count > last) { c.text(208, 262, 9.5f, c.col(160, 172, 202), format(tr("v %d more"), count - last), 1); }
    if (count == 0)
    {
        c.text(208, 150, 15, c.col(160, 172, 202), tr(v.rooms.refreshing ? "Loading public room list..." : "No public rooms right now"), 1, 360);
        if (!v.rooms.refreshing) { c.text(208, 176, 11.5f, c.col(160, 172, 202), tr("Create a room, or join one by its code"), 1, 360); }
    }

    // 左の下: 作る・コード・更新
    section(280, tr("Create or join by code"));
    const std::string rows[3] = {tr("Create Room"), tr("Join by room code"), tr("Refresh Rooms")};
    for (int i = 0; i < 3; ++i)
    {
        const bool on = sel.item == static_cast<rl::Item>(i + 1);
        const float y = 290.0f + i * 36.0f;
        c.card(24, y, 368, 33, on, 9);
        c.text(40, y + 17, 14, c.ink(on), rows[i], 0, 330);
    }

    // 右: 選んでいるもの
    dl->AddRectFilled(ImVec2(404, 58), ImVec2(624, 398), c.col(14, 24, 62, 235));
    dl->AddRect(ImVec2(404, 58), ImVec2(624, 398), c.col(90, 110, 170));
    const ImU32 white = c.col(255, 255, 255), dim = c.col(160, 172, 202);
    std::string heading, button;
    if (sel.item == rl::Item::Room)
    {
        const bool found = !sel.lost && !sel.code.empty() && sel.index < count && rooms[static_cast<size_t>(sel.index)].roomCode == sel.code;
        if (found)
        {
            heading = "ID " + sel.code;
            const int players = rooms[static_cast<size_t>(sel.index)].playerCount;
            c.text(416, 108, 14, white, format(tr(players == 1 ? "%d player" : "%d players"), players));
            button = tr("Confirm: join");
        }
    }
    else if (sel.item == rl::Item::Create)
    {
        heading = tr("Create Room");
        c.text(416, 110, 11, dim, tr("Visibility"));
        c.text(416, 136, 17, white, std::string("<  ") + tr(v.rooms.createPublic ? "Public" : "Private") + "  >", 0, 196);
        lines(416, 166, 11, 16, dim, tr(v.rooms.createPublic ? "Public rooms appear in the list."
                                                           : "Private rooms are not listed.\nShare the code to invite."), 196);
        button = tr("Confirm: create");
    }
    else if (sel.item == rl::Item::Code)
    {
        heading = tr("Join by room code");
        button = tr("Confirm: enter code");
    }
    else if (sel.item == rl::Item::Refresh)
    {
        heading = tr("Refresh Rooms");
        button = tr("Confirm: refresh");
    }
    c.text(416, 80, 17, white, heading, 0, 196);
    if (!button.empty())
    {
        c.card(416, 250, 196, 48, true, 10);
        c.text(517, 274, 13, c.ink(true), button, 1, 176);
    }
    const bool back = sel.item == rl::Item::Back;
    c.card(520, 374, 92, 18, back, 5);
    c.text(566, 383, 10.5f, c.ink(back), tr("Back"), 1, 80);

    // 下の説明・状態の知らせ
    dl->AddRectFilled(ImVec2(16, 420), ImVec2(624, 462), c.col(8, 14, 42, 240));
    dl->AddRect(ImVec2(16, 420), ImVec2(624, 462), c.col(104, 120, 170));
    const bool two = v.description.find('\n') != std::string::npos;
    lines(28, two ? 433.0f : 441.0f, 13, 17, c.col(225, 232, 248), v.description, 584);
    c.text(624, 471, 10.5f, c.col(140, 155, 195), tr("Up/Down: choose    Left/Right: visibility    Confirm: join / create    Esc / Cancel: back"), 2, 600);

    // コードの入力の小窓
    if (v.rooms.editingCode)
    {
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(640, 480), c.col(0, 0, 0, 150));
        const ImVec2 pts[5] = {{150, 166}, {490, 166}, {490, 296}, {472, 314}, {150, 314}};
        dl->AddConvexPolyFilled(pts, 5, c.col(12, 22, 58, 252));
        dl->AddPolyline(pts, 5, c.col(140, 160, 215), ImDrawFlags_Closed, 1.5f);
        dl->AddRectFilled(ImVec2(150, 166), ImVec2(156, 314), c.col(40, 110, 235));
        c.text(320, 190, 17, white, tr("Join by room code"), 1, 310);
        dl->AddRectFilled(ImVec2(196, 214), ImVec2(444, 248), c.col(6, 10, 30));
        dl->AddRect(ImVec2(196, 214), ImVec2(444, 248), white);
        const bool empty = v.rooms.codeText.empty() || v.rooms.codeText == "_";
        c.text(320, 231, 17, empty ? dim : white, empty ? tr("<enter code>") : v.rooms.codeText, 1, 236);
        c.text(320, 268, 11.5f, c.col(255, 120, 120), v.rooms.codeError.empty() ? std::string() : tr(v.rooms.codeError.c_str()), 1, 310);
        c.text(320, 292, 10.5f, dim, tr("Enter: join    Esc: close"), 1, 310);
    }
}

void DrawOptions()
{
    netplay::hooks::OptionsView v;
    if (!netplay::hooks::GetOptionsView(&v)) { return; }
    namespace oc = netplay::options_cursor;
    NetplayCanvas c(v.brightness);
    ImDrawList* dl = c.dl;
    auto tr = [](const char* s) { return std::string(netplay::i18n::Tr(s)); };
    const ImU32 white = c.col(255, 255, 255), dim = c.col(160, 172, 202), gold = c.col(232, 200, 112);

    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(640, 480), c.col(4, 10, 32), c.col(4, 10, 32), c.col(18, 44, 112), c.col(18, 44, 112));
    dl->AddQuadFilled(ImVec2(352, 0), ImVec2(512, 0), ImVec2(320, 480), ImVec2(160, 480), c.col(40, 100, 220, 22));
    if (netplay::main_cards::BackdropOnly(netplay::ranked_menu::ChatScreenOpen())) { return; }

    const auto& o = v.options;
    const std::string title = tr("OPTIONS");
    c.text(32, 32, 26, white, title, 0, 300);
    if (v.japanese) { c.text(32 + (std::min)(c.width(26, title), 300.0f) + 12, 35, 13, c.col(150, 165, 200), "OPTIONS"); }
    dl->AddLine(ImVec2(16, 52), ImVec2(624, 52), c.col(130, 150, 200), 1.0f);

    // 上の段: タブと「戻る」。選んでいるページのタブは、下の一覧にいる間も印を残す
    const float tabW = o.tabs.empty() ? 112.0f : 480.0f / static_cast<float>(o.tabs.size());
    for (size_t i = 0; i < o.tabs.size(); ++i)
    {
        const float x = 24.0f + static_cast<float>(i) * tabW;
        const bool current = static_cast<int>(i) == o.cursor.tab;
        const bool on = current && o.cursor.zone == oc::Zone::Tab;
        c.card(x, 60, tabW - 6, 30, on, 8);
        if (current && !on) { dl->AddRectFilled(ImVec2(x, 87), ImVec2(x + tabW - 14, 90), c.col(40, 110, 235)); }
        c.text(x + (tabW - 6) * 0.5f, 75, 13, on ? c.ink(true) : current ? white : dim, o.tabs[i], 1, tabW - 16);
    }
    const bool back = o.cursor.zone == oc::Zone::Back;
    c.card(516, 60, 100, 30, back, 8);
    c.text(566, 75, 12.5f, c.ink(back), tr("Back"), 1, 84);

    // 一覧
    float y = 100.0f;
    for (size_t i = 0; i < o.rows.size(); ++i)
    {
        const auto& row = o.rows[i];
        if (row.header && i + 1 == o.rows.size()) { break; }   // 中身が画面の外の見出しは、出さない
        if (row.header)
        {
            c.text(28, y + 13, 11, dim, row.label, 0, 300);
            dl->AddLine(ImVec2(28 + (std::min)(c.width(11, row.label), 300.0f) + 10, y + 13), ImVec2(612, y + 13), c.col(100, 120, 170), 1.0f);
            y += 23.0f;
            continue;
        }
        const bool on = o.cursor.zone == oc::Zone::Row && static_cast<int>(i) + o.cursor.offset == o.cursor.row;
        c.card(24, y, 592, 29, on, 8);
        c.text(40, y + 15, 14, c.ink(on), row.label, 0, 300);
        c.text(600, y + 15, 14, on ? c.ink(true) : gold, row.value, 2, 250);
        y += 33.0f;
    }
    if (o.cursor.offset > 0) { dl->AddTriangleFilled(ImVec2(602, 99), ImVec2(607, 92), ImVec2(612, 99), dim); }
    if (o.more) { dl->AddTriangleFilled(ImVec2(315, 405), ImVec2(325, 405), ImVec2(320, 412), dim); }

    // 下の説明（長い文は、折り返す）
    dl->AddRectFilled(ImVec2(16, 416), ImVec2(624, 462), c.col(8, 14, 42, 240));
    dl->AddRect(ImVec2(16, 416), ImVec2(624, 462), c.col(104, 120, 170));
    std::vector<std::string> lines;
    for (size_t at = 0; at <= v.description.size();)
    {
        const size_t br = v.description.find('\n', at);
        const std::string part = v.description.substr(at, br == std::string::npos ? std::string::npos : br - at);
        for (const std::string& l : netplay::lobby_list::Wrap(part, 584.0f, [&](const std::string& t) { return c.width(12.5f, t); })) { lines.push_back(l); }
        if (br == std::string::npos) { break; }
        at = br + 1;
    }
    const float step = lines.size() > 3 ? 44.0f / lines.size() : 14.5f;
    const float size = lines.size() > 3 ? 10.0f : 12.5f;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        c.text(28, 439.0f + (static_cast<float>(i) - (lines.size() - 1) * 0.5f) * step, size, c.col(225, 232, 248), lines[i], 0, 584);
    }
    c.text(624, 471, 10.5f, c.col(140, 155, 195), tr("Up/Down: choose    Left/Right: change value / tab    Confirm: edit    Esc / Cancel: back"), 2, 600);

    // 小窓
    if (o.modalTitle.empty()) { return; }
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(640, 480), c.col(0, 0, 0, 160));
    const float w = 448.0f;
    const float h = 62.0f + o.modalLines.size() * 24.0f + o.modalChoices.size() * 34.0f + (o.modalError.empty() ? 10.0f : 30.0f);
    const float x = (640.0f - w) * 0.5f, top = (480.0f - h) * 0.5f;
    const ImVec2 pts[5] = {{x, top}, {x + w, top}, {x + w, top + h - 18}, {x + w - 18, top + h}, {x, top + h}};
    dl->AddConvexPolyFilled(pts, 5, c.col(12, 22, 58, 252));
    dl->AddPolyline(pts, 5, c.col(140, 160, 215), ImDrawFlags_Closed, 1.5f);
    dl->AddRectFilled(ImVec2(x, top), ImVec2(x + 6.0f, top + h), c.col(40, 110, 235));
    c.text(320, top + 26, 18, white, o.modalTitle, 1, w - 40);
    float my = top + 62.0f;
    for (const std::string& line : o.modalLines)
    {
        c.text(320, my, 13, c.col(215, 224, 245), line, 1, w - 32);
        my += 24.0f;
    }
    for (size_t i = 0; i < o.modalChoices.size(); ++i)
    {
        const bool on = static_cast<int>(i) == o.modalSelected;
        c.card(220, my - 6, 200, 28, on, 7);
        c.text(320, my + 8, 14, c.ink(on), o.modalChoices[i], 1, 180);
        my += 34.0f;
    }
    c.text(320, my + 6, 12, c.col(255, 120, 120), o.modalError, 1, w - 32);
}

void DrawBattleLog()
{
    netplay::hooks::LogView v;
    if (!netplay::hooks::GetLogView(&v)) { return; }
    NetplayCanvas c(v.brightness);
    ImDrawList* dl = c.dl;
    auto tr = [](const char* s) { return std::string(netplay::i18n::Tr(s)); };
    const ImU32 white = c.col(255, 255, 255), dim = c.col(160, 172, 202), gold = c.col(232, 200, 112);
    const ImU32 line = c.col(100, 120, 170);

    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(640, 480), c.col(4, 10, 32), c.col(4, 10, 32), c.col(18, 44, 112), c.col(18, 44, 112));
    dl->AddQuadFilled(ImVec2(352, 0), ImVec2(512, 0), ImVec2(320, 480), ImVec2(160, 480), c.col(40, 100, 220, 22));
    if (netplay::main_cards::BackdropOnly(netplay::ranked_menu::ChatScreenOpen())) { return; }

    const auto& o = v.log;
    static const char* const kSub[] = {"BATTLE LOG", "SET BROWSER", "SEARCH", "SET DETAILS"};
    const std::string title = tr("BATTLE LOG");
    c.text(32, 32, 26, white, title, 0, 220);
    if (v.japanese) { c.text(32 + (std::min)(c.width(26, title), 220.0f) + 12, 35, 13, c.col(150, 165, 200), kSub[o.view]); }
    c.text(624, 35, 13, gold, o.headerRight, 2, 300);
    dl->AddLine(ImVec2(16, 52), ImVec2(624, 52), c.col(130, 150, 200), 1.0f);

    auto section = [&](float x, float y, float right, const std::string& label) {
        c.text(x, y, 11, dim, label, 0, right - x - 20);
        const float from = x + (std::min)(c.width(11, label), right - x - 20) + 10;
        if (from < right) { dl->AddLine(ImVec2(from, y), ImVec2(right, y), line, 1.0f); }
    };
    auto badge = [&](float x, float cy, int outcome) {
        if (outcome == 0) { return; }
        dl->AddRectFilled(ImVec2(x, cy - 8), ImVec2(x + 34, cy + 8), outcome == 1 ? c.col(40, 110, 235) : c.col(225, 55, 70), 8.0f);
        c.text(x + 17, cy, 10.5f, white, tr(outcome == 1 ? "Win" : "Loss"), 1, 30);
    };
    // 左右の三角（字形を持たないフォントがあるので、描く）
    auto arrow = [&](float x, float cy, float dir) {
        dl->AddTriangleFilled(ImVec2(x - 4 * dir, cy - 6), ImVec2(x + 5 * dir, cy), ImVec2(x - 4 * dir, cy + 6), gold);
    };
    auto button = [&](float x, float y, float w, float h, bool on, float size, const std::string& label) {
        c.card(x, y, w, h, on, 8);
        c.text(x + w * 0.5f, y + h * 0.5f, size, c.ink(on), label, 1, w - 16);
    };
    auto panel = [&](float x, float y, float right, float bottom) {
        dl->AddRectFilled(ImVec2(x, y), ImVec2(right, bottom), c.col(8, 14, 42, 210));
        dl->AddRect(ImVec2(x, y), ImVec2(right, bottom), c.col(104, 120, 170));
    };

    if (o.view == 0)
    {
        section(28, 70, 404, o.section);
        float y = 84.0f;
        for (const auto& s : o.stats)
        {
            c.text(34, y + 15, 13, dim, s.first, 0, 160);
            c.text(398, y + 15, 15, white, s.second, 2, 205);
            dl->AddLine(ImVec2(28, y + 31), ImVec2(404, y + 31), c.col(100, 120, 170, 110), 1.0f);
            y += 34.0f;
        }
        c.text(34, 376, 12.5f, c.col(215, 224, 245), o.recent, 0, 370);
        panel(420, 70, 624, 406);
        for (size_t i = 0; i < o.buttons.size(); ++i)
        {
            button(432, 84.0f + i * 56.0f, 180, 46, o.selected == static_cast<int>(i), 13.5f, o.buttons[i]);
        }
        button(508, 376, 104, 22, o.selected == 4, 11.5f, tr("Back"));
    }
    else if (o.view == 1)
    {
        // 上: 今の条件（選んで決定すると、条件を変える）
        const std::string condition = tr("Condition") + ": " + o.condition + "      " + tr("Change");
        const bool onFilters = o.selected == netplay::menu::kBattleLogVisibleSessionRows + 2;
        const float chipW = (std::min)(c.width(11.5f, condition) + 36.0f, 388.0f);
        button(24, 59, chipW, 22, onFilters, 11.5f, condition);
        for (size_t i = 0; i < o.sets.size(); ++i)
        {
            const auto& r = o.sets[i];
            const float y = 90.0f + i * 50.0f;
            const bool on = o.selected == static_cast<int>(i);
            c.card(24, y, 388, 45, on, 9);
            c.text(40, y + 13, 10.5f, on ? c.ink(true) : dim, r.when, 0, 200);
            c.text(40, y + 31, 13.5f, c.ink(on), r.name, 0, 232);
            badge(284, y + 23, r.outcome);
            c.text(400, y + 23, 17, c.ink(on), r.score, 2, 72);
        }
        if (o.sets.empty()) { c.text(218, 225, 13, dim, o.empty, 1, 360); }
        if (o.hasPrev) { arrow(12, 232, -1); }
        if (o.hasNext) { arrow(420, 232, 1); }

        panel(428, 70, 624, 406);
        if (o.preview >= 0)
        {
            c.text(440, 90, 15, white, o.previewTitle, 0, 172);
            c.text(440, 110, 10.5f, dim, o.previewMeta, 0, 172);
            c.text(440, 143, 30, gold, o.previewScore, 0, 172);
            const size_t shown = (std::min)(o.previewGames.size(), static_cast<size_t>(7));
            for (size_t i = 0; i < shown; ++i)
            {
                const auto& g = o.previewGames[i];
                const float y = 182.0f + i * 25.0f;
                c.text(440, y, 10.5f, dim, g.label);
                c.text(466, y, 11.5f, white, g.left + " vs " + g.right, 0, 126);
                // ○ / ×
                if (g.outcome == 1) { dl->AddCircle(ImVec2(606, y), 5.0f, c.col(120, 180, 255), 16, 1.5f); }
                else if (g.outcome == 2)
                {
                    dl->AddLine(ImVec2(601, y - 5), ImVec2(611, y + 5), gold, 1.5f);
                    dl->AddLine(ImVec2(611, y - 5), ImVec2(601, y + 5), gold, 1.5f);
                }
            }
            if (shown < o.previewGames.size()) { c.text(440, 182.0f + shown * 25.0f, 11, dim, "\xE2\x80\xA6"); }
        }
        button(508, 376, 104, 22, o.selected == netplay::menu::kBattleLogVisibleSessionRows + 3, 11.5f, tr("Back"));
    }
    else if (o.view == 2)
    {
        float y = 62.0f;
        for (size_t i = 0; i < o.fields.size(); ++i)
        {
            const bool on = o.selected == static_cast<int>(i);
            c.card(24, y, 592, 32, on, 8);
            c.text(40, y + 16, 13.5f, c.ink(on), o.fields[i].first, 0, 250);
            c.text(600, y + 16, 13.5f, on ? c.ink(true) : gold, o.fields[i].second, 2, 300);
            y += 37.0f;
        }
        for (size_t i = 0; i < o.buttons.size(); ++i)
        {
            button(104.0f + i * 222.0f, 334, 210, 34, o.selected == 7 + static_cast<int>(i), 13.5f, o.buttons[i]);
        }
        button(512, 378, 104, 24, o.selected == 9, 11.5f, tr("Back"));
    }
    else
    {
        c.text(128, 76, 15, white, o.leftName, 1, 200);
        c.text(512, 76, 15, white, o.rightName, 1, 200);
        c.text(320, 76, 30, gold, o.score, 1, 130);
        c.text(320, 103, 11, dim, o.meta, 1, 580);
        section(28, 123, 612, tr("Games"));
        for (size_t i = 0; i < o.games.size(); ++i)
        {
            const auto& g = o.games[i];
            const float y = 133.0f + i * 35.0f;
            const bool on = o.selected == static_cast<int>(i);
            c.card(24, y, 592, 31, on, 8);
            c.text(40, y + 16, 11, on ? c.ink(true) : dim, g.label);
            c.text(84, y + 16, 13.5f, c.ink(on), g.left, 0, 180);
            c.text(320, y + 16, 15, c.ink(on), g.rounds, 1, 80);
            c.text(372, y + 16, 13.5f, c.ink(on), g.right, 0, 110);
            c.text(528, y + 16, 11, on ? c.ink(true) : dim, g.duration, 2, 50);
            badge(548, y + 16, g.outcome);
        }
        if (o.games.empty()) { c.text(320, 180, 13, dim, o.empty, 1, 560); }
        if (o.hasPrev) { arrow(12, 250, -1); }
        if (o.hasNext) { arrow(628, 250, 1); }
        button(512, 384, 104, 24, o.selected == netplay::menu::kBattleLogVisibleGameRows + 2, 11.5f, tr("Back"));
    }

    // 下の説明（長い文は、折り返す）
    panel(16, 416, 624, 462);
    const auto lines = netplay::lobby_list::Wrap(o.description, 584.0f, [&](const std::string& t) { return c.width(12.5f, t); });
    for (size_t i = 0; i < lines.size() && i < 3; ++i)
    {
        c.text(28, 439.0f + (static_cast<float>(i) - ((std::min)(lines.size(), static_cast<size_t>(3)) - 1) * 0.5f) * 14.5f,
            12.5f, c.col(225, 232, 248), lines[i], 0, 584);
    }
    c.text(624, 471, 10.5f, c.col(140, 155, 195), o.keys, 2, 600);
}

void DrawNetplayWindow()
{
    netplay::hooks::WindowView v;
    if (!netplay::hooks::GetNetplayWindow(&v)) { return; }
    using netplay::hooks::Tone;
    NetplayCanvas c(v.brightness);
    ImDrawList* dl = c.dl;
    auto color = [&](Tone t) {
        switch (t)
        {
        case Tone::Bright: return c.col(255, 255, 255);
        case Tone::Dim: return c.col(160, 172, 202);
        case Tone::Error: return c.col(255, 120, 120);
        case Tone::Warn: return c.col(255, 214, 110);
        case Tone::Ok: return c.col(120, 240, 150);
        default: return c.col(215, 224, 245);
        }
    };
    if (!v.badge.empty())
    {
        const float w = c.width(12, v.badge) + 20;
        // 右上の端。見出しの右の名前・人数（中心 33）にかぶらない高さ
        dl->AddRectFilled(ImVec2(632 - w, 3), ImVec2(632, 23), c.col(8, 14, 42, 240), 10.0f);
        dl->AddRect(ImVec2(632 - w, 3), ImVec2(632, 23), color(v.badgeTone), 10.0f);
        c.text(622, 13, 11.5f, color(v.badgeTone), v.badge, 2);
    }
    if (!v.open) { return; }

    // 長い文は「\n」で分ける
    std::vector<netplay::hooks::WindowLine> lines;
    for (const auto& l : v.lines)
    {
        size_t at = 0;
        while (at <= l.text.size())
        {
            const size_t br = l.text.find('\n', at);
            auto part = l;
            part.text = l.text.substr(at, br == std::string::npos ? std::string::npos : br - at);
            lines.push_back(part);
            if (br == std::string::npos) { break; }
            at = br + 1;
        }
    }
    const float w = 448.0f;
    const float h = 52.0f + lines.size() * 24.0f + v.options.size() * 36.0f + (v.hint.empty() ? 10.0f : 38.0f);
    const float x = (640.0f - w) * 0.5f;
    const float y = (480.0f - h) * 0.5f;
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(640, 480), c.col(0, 0, 0, 150));
    const float cut = 18.0f;
    const ImVec2 pts[5] = {{x, y}, {x + w, y}, {x + w, y + h - cut}, {x + w - cut, y + h}, {x, y + h}};
    dl->AddConvexPolyFilled(pts, 5, c.col(12, 22, 58, 252));
    dl->AddPolyline(pts, 5, c.col(140, 160, 215), ImDrawFlags_Closed, 1.5f);
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + 6.0f, y + h), c.col(40, 110, 235));
    c.text(320, y + 24, 20, color(v.titleTone), v.title, 1, w - 40);
    dl->AddLine(ImVec2(x + 24, y + 42), ImVec2(x + w - 24, y + 42), c.col(100, 120, 170), 1.0f);
    float ly = y + 62.0f;
    for (const auto& l : lines)
    {
        c.text(320, ly, l.minor ? 12.0f : 14.0f, color(l.tone), l.text, 1, w - 40);
        ly += 24.0f;
    }
    ly -= 8.0f;
    for (size_t i = 0; i < v.options.size(); ++i)
    {
        const bool sel = static_cast<int>(i) == v.selected;
        c.card(x + 104, ly, w - 208, 30, sel, 8);
        c.text(320, ly + 15, 14, c.ink(sel), v.options[i], 1, w - 230);
        ly += 36.0f;
    }
    if (!v.hint.empty()) { c.text(320, y + h - 19, 12, color(v.hintTone), v.hint, 1, w - 40); }
}

// 元のトレーニングへ戻している間、途中の画面（メニュー・タイトル・キャラクター選択）を隠す
void DrawOriginCover()
{
    const ImGuiIO& io = ImGui::GetIO();
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    const float fs = (g_badgeFont != nullptr) ? kBadgeFontPx : ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), io.DisplaySize, IM_COL32(10, 14, 28, 255));
    const std::string t = netplay::i18n::Tr("Returning to training...");
    const float w = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, t.c_str()).x;
    const float cx = io.DisplaySize.x * 0.5f, y = io.DisplaySize.y * 0.5f;
    dl->AddText(font, fs, ImVec2(cx - w * 0.5f, y - fs), IM_COL32(235, 240, 250, 255), t.c_str());
    const int on = static_cast<int>(GetTickCount64() / 300 % 3);
    for (int i = 0; i < 3; ++i) { dl->AddCircleFilled(ImVec2(cx + (i - 1) * 18.0f, y + fs), 4.0f, i == on ? IM_COL32(255, 200, 80, 255) : IM_COL32(80, 92, 120, 255)); }
}

void DrawRankedDialog()
{
    if (netplay::video_player::IsActive()) { DrawVideoPlayer(); return; }
    netplay::ranked_menu::DialogInfo info;
    if (!netplay::ranked_menu::GetDialog(&info)) { return; }
    if (info.settings) { DrawSettingsScreen(info); return; }

    const ImGuiIO& io = ImGui::GetIO();
    ImFont* font = (g_badgeFont != nullptr) ? g_badgeFont : ImGui::GetFont();
    const float base = (g_badgeFont != nullptr) ? kBadgeFontPx : ImGui::GetFontSize();
    const float W = io.DisplaySize.x;
    const float H = io.DisplaySize.y;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();

    auto textW = [&](float size, const std::string& t) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, t.c_str()).x; };

    if (info.rematch) { DrawBetweenGames(info, dl, font, W, H); return; }
    if (info.confirmOnly) { DrawConfirmBox(info, dl, font, base, W, H, 120); return; }

    if (!info.note.empty())
    {
        // 探索が止められた知らせ: 下の真ん中に、数行の箱。1 行目は大きめ（操作は止めない。画面も暗くしない）
        const float maxW = W * 0.80f, padX = 18.0f, padY = 9.0f, gap = 5.0f;
        std::vector<float> size(info.note.size());
        float boxW = 0.0f, boxH = padY * 2.0f - gap;
        for (size_t i = 0; i < info.note.size(); ++i)
        {
            size[i] = base * (i == 0 ? 0.80f : 0.68f);
            const float w = textW(size[i], info.note[i]);
            if (w > maxW && w > 0.0f) { size[i] *= maxW / w; }
            boxW = (std::max)(boxW, textW(size[i], info.note[i]));
            boxH += size[i] + gap;
        }
        const float cx = W * 0.5f;
        const ImVec2 p0(cx - boxW * 0.5f - padX, H * 0.91f - boxH), p1(cx + boxW * 0.5f + padX, H * 0.91f);
        dl->AddRectFilled(p0, p1, IM_COL32(16, 18, 30, 238), 4.0f);
        dl->AddRect(p0, p1, IM_COL32(255, 186, 72, 255), 4.0f, 0, 2.0f);
        float y = p0.y + padY;
        for (size_t i = 0; i < info.note.size(); ++i)
        {
            dl->AddText(font, size[i], ImVec2(cx - textW(size[i], info.note[i]) * 0.5f, y), i == 1 ? IM_COL32(255, 220, 120, 255) : IM_COL32(255, 255, 255, 255), info.note[i].c_str());
            y += size[i] + gap;
        }
        return;
    }

    if (info.buttonCount == 0)
    {
        const bool onCards = netplay::hooks::GetMainCards(nullptr);
        if (onCards && info.searching) { return; }   // 札と一言に出ている
        // ルーム・オプション・対戦履歴は、下まで中身がある: 探している間は、右上の小さな印にする
        if (info.searching && (netplay::hooks::GetRoomsView(nullptr) || netplay::hooks::GetOptionsView(nullptr) || netplay::hooks::GetLogView(nullptr)))
        {
            const std::string text = info.hint.empty() ? info.title : info.title + "   " + info.hint;
            const float maxW = W * 0.62f;
            float size = base * 0.46f;
            const float full = textW(size, text);
            if (full > maxW && full > 0.0f) { size *= maxW / full; }
            const float w = textW(size, text) + 20.0f;
            const ImVec2 a(W - 8.0f - w, H * 0.004f), b(W - 8.0f, H * 0.004f + size + 6.0f);
            dl->AddRectFilled(a, b, IM_COL32(10, 16, 28, 235), (b.y - a.y) * 0.5f);
            dl->AddRect(a, b, info.modeTag.empty() ? IM_COL32(150, 170, 200, 210) : MatchModeColors(info).edge, (b.y - a.y) * 0.5f, 0, 1.2f);
            dl->AddText(font, size, ImVec2(a.x + 10.0f, a.y + 3.0f), IM_COL32(255, 255, 255, 255), text.c_str());
            return;
        }
        const bool onList = onCards || netplay::hooks::GetLobbyView(nullptr);   // ロビーも、下に説明欄がある
        // 探している間・知らせ: 下の真ん中に、細い帯（SF6 の「対戦相手を検索中…」と同じ並び）。
        // 見出しは1行、操作の案内は、あれば、その下に小さく。体力ゲージ・タイマーの上下を、ふさがない
        float fs = base * 0.62f;
        const auto slim = netplay::main_cards::SlimBanner(onList, info.modeTag, info.title);
        const float maxW = W * (onList ? 0.55f : 0.34f);   // 最初の画面では、札の名前も同じ行に入るので、広めに
        const float lw0 = textW(fs, slim.title);
        if (lw0 > maxW && lw0 > 0.0f) { fs *= maxW / lw0; }
        const float tw = textW(fs, slim.title);
        float hs = 0.0f, hw = 0.0f;
        if (!info.hint.empty())
        {
            hs = (std::min)(fs * 0.72f, base * 0.42f);
            hw = textW(hs, info.hint);
            if (hw > maxW && hw > 0.0f) { hs *= maxW / hw; hw = maxW; }
        }
        const float padX = 14.0f, padY = 5.0f;
        const float boxW = (std::max)((std::max)(tw, hw) + padX * 2.0f, W * 0.17f);
        const float boxH = fs + padY * 2.0f + (hs > 0.0f ? hs + 3.0f : 0.0f);
        const float cx = W * 0.5f;
        // 画面の一番下（EFZ のゲージ）には、かぶらない: 帯の下端を、画面の高さの 91% に合わせる
        const bool onNetplay = onList || netplay::hooks::GetRoomsView(nullptr) || netplay::hooks::GetOptionsView(nullptr) || netplay::hooks::GetLogView(nullptr);
        const float bottom = netplay::main_cards::SlimBannerBottom(onNetplay, H, boxH);   // NETPLAY の画面では、下の段のボタンにかぶらない高さ
        const ImVec2 p0(cx - boxW * 0.5f, bottom - boxH);
        const ImVec2 p1(cx + boxW * 0.5f, bottom);
        dl->AddRectFilled(p0, p1, IM_COL32(10, 16, 28, 200), 3.0f);
        dl->AddRect(p0, p1, info.modeTag.empty() ? IM_COL32(150, 170, 200, 210) : MatchModeColors(info).edge, 3.0f, 0, 1.2f);
        if (slim.tagAbove) { DrawModeTag(info, dl, font, base * 0.62f, cx, p0.y); }
        dl->AddText(font, fs, ImVec2(cx - tw * 0.5f, p0.y + padY), IM_COL32(255, 255, 255, 255), slim.title.c_str());
        if (hs > 0.0f)
        {
            dl->AddText(font, hs, ImVec2(cx - hw * 0.5f, p0.y + padY + fs + 3.0f), IM_COL32(190, 205, 230, 255), info.hint.c_str());
        }
        return;
    }

    // 成立・承諾待ち（urgent）: 画面を少し暗くして、真ん中に、大きな残り秒数・メッセージ・ボタン。
    // 承諾したあとの「相手を待っています」（compact）は、左上の小さな箱にして、画面を暗くしない（戦闘や選択を隠さない）。
    const bool compact = info.compact;
    if (info.banner)
    {
        // 確認しない設定（自動承諾）: 答えることは無いので、画面は暗くせず、下に、横長の帯（SF6 の「対戦相手が見つかりました！」と同じ並び）:
        // 左に、残り秒数の大きな数字。右に、見出し・相手・ボタン（横並び）・キーの案内。
        const float bx0 = W * 0.17f, bx1 = W * 0.83f;   // 視認性のため、幅は、画面の 6.5 割（文字を大きく出す）   // 下の真ん中に、画面の4割ほどの幅（SF6 と同じ）
        const float numSz = base * 2.3f;
        const float numW = textW(numSz, "00");
        // 数字が無い知らせ（自動承諾の「見つかりました」）は、文字を、帯の真ん中に置く
        const float areaX0 = info.countdown >= 0 ? bx0 + W * 0.022f + numW + W * 0.02f : bx0 + W * 0.015f, areaX1 = bx1 - W * 0.015f;
        const float areaW = areaX1 - areaX0;
        auto fitW = [&](float size, const std::string& t) {
            const float w = textW(size, t);
            return (w > areaW && w > 0.0f) ? size * (areaW / w) : size;
        };
        float tSz = fitW(base * 1.05f, info.title);
        float dSz = info.detail.empty() ? 0.0f : VersusFit(font, base * 0.95f, info.detail, info.detailRank, areaW);
        const float bSz = base * 0.72f;
        float hSz = info.hint.empty() ? 0.0f : fitW(base * 0.8f, info.hint);
        const float bPad = 3.0f;
        const float bH = bSz + bPad * 2.0f;
        const float gp = 4.0f;
        float contentH = tSz + (dSz > 0.0f ? gp + dSz : 0.0f) + (hSz > 0.0f ? 0.0f : 0.0f) + (hSz > 0.0f ? gp + hSz : 0.0f);
        // NETPLAY の画面では、下の案内の欄に重ね、札は帯の中に入れる。ほかの画面では、下端は 91%（一番下のゲージには、かぶらない）
        const bool onNetplay = netplay::hooks::GetMainCards(nullptr) || netplay::hooks::GetLobbyView(nullptr) || netplay::hooks::GetRoomsView(nullptr)
            || netplay::hooks::GetOptionsView(nullptr) || netplay::hooks::GetLogView(nullptr);
        const float tagSz = base * 0.72f, tagH = info.modeTag.empty() ? 0.0f : tagSz * 1.36f + 5.0f;
        const float padV = onNetplay ? 4.0f : 7.0f;
        // 相手の名前と案内の両方が出るときも、下の段のボタン（画面の 82.5%）にかからないように、文字を小さくする
        const float room = H * (0.9875f - 0.825f) - tagH - padV * 2.0f;
        if (onNetplay && contentH > room)
        {
            const float k = room / contentH;
            tSz *= k; dSz *= k; hSz *= k; contentH = room;
        }
        contentH = netplay::main_cards::FoundBandContent(onNetplay, contentH, numSz, tagH);
        const auto band = netplay::main_cards::PlaceFoundBand(onNetplay, H, contentH + padV * 2.0f, tagH);
        const float by1 = band.bottom, by0 = band.top;
        const ImVec2 p0(bx0, by0), p1(bx1, by1);
        const ModeColors mc = MatchModeColors(info);
        dl->AddRectFilled(p0, p1, mc.back, 4.0f);
        dl->AddRect(p0, p1, mc.edge, 4.0f, 0, 2.6f);
        dl->AddRect(ImVec2(p0.x + 4.0f, p0.y + 4.0f), ImVec2(p1.x - 4.0f, p1.y - 4.0f), mc.edge2, 3.0f, 0, 1.0f);
        if (band.tagInside) { DrawModeTag(info, dl, font, tagSz, (areaX0 + areaX1) * 0.5f, by0 + padV + tagH - 4.0f); }
        else { DrawModeTag(info, dl, font, base * 1.05f, (bx0 + bx1) * 0.5f, by0); }
        const float midY = ((band.tagInside ? by0 + tagH : by0) + by1) * 0.5f;
        if (info.countdown >= 0)
        {
            char num[16] = {};
            std::snprintf(num, sizeof(num), "%02d", info.countdown);
            const float nx = bx0 + W * 0.022f, ny = (by0 + by1) * 0.5f - numSz * 0.5f;
            dl->AddText(font, numSz, ImVec2(nx - 1.5f, ny), IM_COL32(190, 90, 255, 200), num);
            dl->AddText(font, numSz, ImVec2(nx + 1.5f, ny), IM_COL32(190, 90, 255, 200), num);
            dl->AddText(font, numSz, ImVec2(nx, ny), IM_COL32(255, 255, 255, 255), num);
        }
        const float cxA = (areaX0 + areaX1) * 0.5f;
        float y = midY - contentH * 0.5f;
        {
            const float w = textW(tSz, info.title);
            dl->AddText(font, tSz, ImVec2(cxA - w * 0.5f, y), IM_COL32(255, 255, 255, 255), info.title.c_str());
            y += tSz;
        }
        if (dSz > 0.0f)
        {
            y += gp;
            const float w = VersusWidth(font, dSz, info.detail, info.detailRank);
            VersusText(dl, font, dSz, ImVec2(cxA - w * 0.5f, y), IM_COL32(255, 220, 120, 255), info.detail, info.detailRank);
            y += dSz;
        }
        if (false)   // 帯には、ボタンは出さない
        {
            y += gp;
            const float bw = areaW * 0.47f, bgap = areaW * 0.06f;
            const float totalW = bw * info.buttonCount + bgap * (info.buttonCount - 1);
            float bx = cxA - totalW * 0.5f;
            for (int i = 0; i < info.buttonCount; ++i)
            {
                const bool sel = (i == info.selected);
                const ImVec2 b0(bx, y), b1(bx + bw, y + bH);
                dl->AddRectFilled(b0, b1, sel ? IM_COL32(120, 60, 230, 255) : IM_COL32(44, 22, 96, 255), 3.0f);
                dl->AddRect(b0, b1, sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(140, 90, 220, 255), 3.0f, 0, sel ? 2.5f : 1.2f);
                const float bsz = fitW(bSz, info.buttons[i]);
                const float w = textW((std::min)(bsz, bSz), info.buttons[i]);
                dl->AddText(font, (std::min)(bsz, bSz), ImVec2(bx + bw * 0.5f - w * 0.5f, y + bPad), IM_COL32(255, 255, 255, 255), info.buttons[i].c_str());
                bx += bw + bgap;
            }
            y += bH;
        }
        if (hSz > 0.0f)
        {
            y += gp;
            const float w = textW(hSz, info.hint);
            dl->AddText(font, hSz + 0.6f, ImVec2(cxA - w * 0.5f + 0.6f, y), IM_COL32(40, 10, 80, 255), info.hint.c_str());   // 縁取り（暗い背景でも、明るい背景でも、読める）
            dl->AddText(font, hSz, ImVec2(cxA - w * 0.5f, y), IM_COL32(255, 235, 140, 255), info.hint.c_str());
        }
        return;
    }
    const float k = compact ? 0.5f : 1.0f;
    if (!compact) { dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 150)); }

    const float numSize = base * 2.6f * k;
    const float pad = compact ? 6.0f : 22.0f;
    const float maxTextW = W * 0.90f - pad * 2.0f;   // 画面からはみ出さない
    auto fit = [&](float size, const std::string& t) {
        const float w = textW(size, t);
        return (w > maxTextW && w > 0.0f) ? size * (maxTextW / w) : size;
    };
    const float msgSize = fit(base * 1.05f * k, info.title);
    const float detSize = info.detail.empty() ? msgSize : VersusFit(font, base * 1.05f * k, info.detail, info.detailRank, maxTextW);
    const float btnSize = base * 1.1f * k;
    const float hintSz = info.hint.empty() ? base * 0.8f * k : fit(base * 0.8f * k, info.hint);
    const float gap = compact ? 4.0f : 12.0f;

    char num[16] = {};
    if (info.countdown >= 0) { std::snprintf(num, sizeof(num), "%02d", info.countdown); }
    const float numH = info.countdown >= 0 ? numSize : 0.0f;
    const float btnPad = compact ? 3.0f : 8.0f;
    const float btnH = btnSize + btnPad * 2.0f;

    float contentH = numH + (numH > 0 ? gap : 0.0f) + msgSize + gap;
    if (!info.detail.empty()) { contentH += detSize + gap; }
    contentH += info.buttonCount * (btnH + btnPad);
    if (!info.hint.empty()) { contentH += gap + hintSz; }

    float contentW = (std::max)(textW(msgSize, info.title), info.detail.empty() ? 0.0f : VersusWidth(font, detSize, info.detail, info.detailRank));
    contentW = (std::max)(contentW, W * (compact ? 0.0f : 0.55f));
    if (compact) { contentW = (std::max)(contentW, textW(hintSz, info.hint)); }
    const float cx = compact ? (W * 0.012f + pad + contentW * 0.5f) : W * 0.5f;     // 中心の x
    const float top = compact ? H * 0.215f : (H * 0.5f - contentH * 0.5f - pad);   // 箱の上端
    const ImVec2 p0(cx - contentW * 0.5f - pad, top);
    const ImVec2 p1(cx + contentW * 0.5f + pad, top + contentH + pad * 2.0f);
    const ModeColors mc = MatchModeColors(info);
    dl->AddRectFilled(p0, p1, mc.back, 4.0f);
    dl->AddRect(ImVec2(p0.x - 3.0f, p0.y - 3.0f), ImVec2(p1.x + 3.0f, p1.y + 3.0f), mc.edge2, 5.0f, 0, 1.2f);
    dl->AddRect(p0, p1, mc.edge, 4.0f, 0, 2.5f);
    DrawModeTag(info, dl, font, base * 1.25f * k, cx, p0.y);

    float y = p0.y + pad;
    if (info.countdown >= 0)
    {
        const float w = textW(numSize, num);
        dl->AddText(font, numSize, ImVec2(cx - w * 0.5f, y), IM_COL32(255, 255, 255, 255), num);
        y += numH + gap;
    }
    {
        const float w = textW(msgSize, info.title);
        dl->AddText(font, msgSize, ImVec2(cx - w * 0.5f, y), IM_COL32(255, 255, 255, 255), info.title.c_str());
        y += msgSize + gap;
    }
    if (!info.detail.empty())
    {
        const float w = VersusWidth(font, detSize, info.detail, info.detailRank);
        VersusText(dl, font, detSize, ImVec2(cx - w * 0.5f, y), IM_COL32(255, 220, 120, 255), info.detail, info.detailRank);
        y += detSize + gap;
    }
    for (int i = 0; i < info.buttonCount; ++i)
    {
        const bool sel = (i == info.selected);
        const ImVec2 b0(cx - contentW * 0.5f, y);
        const ImVec2 b1(cx + contentW * 0.5f, y + btnH);
        dl->AddRectFilled(b0, b1, sel ? IM_COL32(140, 60, 235, 255) : IM_COL32(52, 24, 112, 255), 3.0f);
        dl->AddRect(b0, b1, sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(150, 100, 225, 255), 3.0f, 0, sel ? 2.5f : 1.5f);
        const float w = textW(btnSize, info.buttons[i]);
        dl->AddText(font, btnSize, ImVec2(cx - w * 0.5f, y + btnPad), IM_COL32(255, 255, 255, 255), info.buttons[i].c_str());
        y += btnH + btnPad;
    }
    if (!info.hint.empty())
    {
        y += gap - btnPad;
        const float w = textW(hintSz, info.hint);
        dl->AddText(font, hintSz, ImVec2(cx - w * 0.5f, y), IM_COL32(200, 215, 235, 255), info.hint.c_str());
    }
}

// Logical 320x240 to the 640x480 RT: exactly x2.
void DrawRtTextItems()
{
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float brightness = g_rtTextActiveBrightness;
    if (brightness <= 0.0f)
    {
        LeaveCriticalSection(&g_rtTextLock);
        return;
    }
    for (size_t index = 0; index < g_rtTextActive.size(); ++index)
    {
        const RtTextItem& item = g_rtTextActive[index];
        if (item.occluder)
        {
            continue;
        }
        ImFont* font = RtFontFor(item.profile);
        if (font == nullptr || !font->IsLoaded())
        {
            continue;
        }
        const RtProfileStyle& style = RtStyleFor(item.profile);
        const float fontPx = style.fontPx;
        const ImVec2 textSize = font->CalcTextSizeA(fontPx, FLT_MAX, 0.0f, item.text);
        const bool transientOverlay =
            item.profile == RtTextProfile::OverlayTitle
            || item.profile == RtTextProfile::OverlayBody
            || item.profile == RtTextProfile::OverlayHint;
        const float offsetX = transientOverlay ? g_transientTextOffsetX * 2.0f : 0.0f;
        const float offsetY = transientOverlay ? g_transientTextOffsetY * 2.0f : 0.0f;
        const float rtX0 = static_cast<float>(item.x0) * 2.0f + offsetX;
        const float rtX1 = static_cast<float>(item.x1) * 2.0f + offsetX;
        float x = rtX0;
        if (item.align == RtTextAlign::Center)
        {
            x = rtX0 + ((rtX1 - rtX0) - textSize.x) * 0.5f;
        }
        else if (item.align == RtTextAlign::Right)
        {
            x = rtX1 - textSize.x;
        }
        if (x < rtX0)
        {
            x = rtX0;
        }
        const float y = static_cast<float>(item.y) * 2.0f
            + (style.cellRtPx - textSize.y) * 0.5f
            + style.yBiasRtPx
            + offsetY;
        // Item clip minus every later occluder; each cut leaves at most 4 pieces.
        ImVec4 pieces[16];
        size_t pieceCount = 1;
        pieces[0] = ImVec4(x - 4.0f, y - 4.0f, x + textSize.x + 4.0f, y + textSize.y + 4.0f);
        if (item.clipX1 > item.clipX0)
        {
            pieces[0].x = (std::max)(pieces[0].x, static_cast<float>(item.clipX0) * 2.0f);
            pieces[0].z = (std::min)(pieces[0].z, static_cast<float>(item.clipX1) * 2.0f);
        }
        for (size_t j = index + 1; j < g_rtTextActive.size() && pieceCount > 0; ++j)
        {
            const RtTextItem& cut = g_rtTextActive[j];
            if (!cut.occluder)
            {
                continue;
            }
            const ImVec4 c(
                static_cast<float>(cut.x0) * 2.0f, static_cast<float>(cut.y) * 2.0f,
                static_cast<float>(cut.x1) * 2.0f, static_cast<float>(cut.y1) * 2.0f);
            ImVec4 next[16];
            size_t nextCount = 0;
            for (size_t p = 0; p < pieceCount; ++p)
            {
                const ImVec4 r = pieces[p];
                if (r.x >= c.z || r.z <= c.x || r.y >= c.w || r.w <= c.y)
                {
                    if (nextCount < 16) next[nextCount++] = r;
                    continue;
                }
                const float midTop = (std::max)(r.y, c.y);
                const float midBottom = (std::min)(r.w, c.w);
                const ImVec4 parts[4] = {
                    ImVec4(r.x, r.y, r.z, c.y),
                    ImVec4(r.x, c.w, r.z, r.w),
                    ImVec4(r.x, midTop, c.x, midBottom),
                    ImVec4(c.z, midTop, r.z, midBottom),
                };
                for (const ImVec4& part : parts)
                {
                    if (part.z > part.x && part.w > part.y && nextCount < 16)
                    {
                        next[nextCount++] = part;
                    }
                }
            }
            std::memcpy(pieces, next, sizeof(ImVec4) * nextCount);
            pieceCount = nextCount;
        }

        ImU32 color = item.rgba;
        if (brightness < 1.0f)
        {
            const auto scale = [brightness](ImU32 channel) {
                return static_cast<ImU32>(static_cast<float>(channel & 0xFFu) * brightness + 0.5f);
            };
            color = (item.rgba & 0xFF000000u)
                | (scale(item.rgba >> 16) << 16)
                | (scale(item.rgba >> 8) << 8)
                | scale(item.rgba);
        }
        for (size_t p = 0; p < pieceCount; ++p)
        {
            const ImVec4& r = pieces[p];
            dl->PushClipRect(ImVec2(r.x, r.y), ImVec2(r.z, r.w), true);
            dl->AddText(font, fontPx, ImVec2(x, y), color, item.text);
            dl->PopClipRect();
        }
    }
    LeaveCriticalSection(&g_rtTextLock);
}

void LogRtProfileValues(const char* reason)
{
    mod::Log(
        "DebugOverlay: RT profiles (%s) face='%s' - paste-ready:",
        reason,
        g_rtAppliedFaceLabel[0] != '\0' ? g_rtAppliedFaceLabel : "unknown");
    for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
    {
        const RtProfileStyle& style = g_rtProfiles[i];
        mod::Log(
            "    {\"%s\", %.1ff, %.1ff, %.1ff},",
            style.name,
            style.fontPx,
            style.cellRtPx,
            style.yBiasRtPx);
    }
    mod::Log(
        "DebugOverlay: transient modal text offset logical=(%.1f, %.1f)",
        g_transientTextOffsetX,
        g_transientTextOffsetY);
}

void DrawDebugPanel()
{
    ImGui::SetNextWindowBgAlpha(1.0f);
    ImGui::SetNextWindowSize(ImVec2(360, 0), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("EFZ Netplay Debug ( \\ to toggle)", &g_panelOpen))
    {
        const ImGuiIO& io = ImGui::GetIO();
        ImGui::Text("DisplaySize: %.0f x %.0f", io.DisplaySize.x, io.DisplaySize.y);
        ImGui::Text("Mouse: %.0f, %.0f", io.MousePos.x, io.MousePos.y);

        ImGui::SeparatorText("Async-host in-battle indicator");
        ImGui::SliderFloat("PosX (frac)", &g_asyncPosX, 0.0f, 1.0f, "%.3f");
        ImGui::SliderFloat("PosY (frac)", &g_asyncPosY, 0.0f, 1.0f, "%.3f");
        ImGui::SliderFloat("Font scale", &g_asyncFontScale, 0.5f, 4.0f, "%.2f");
        ImGui::SliderFloat("BG alpha", &g_asyncBgAlpha, 0.0f, 1.0f, "%.2f");
        ImGui::TextDisabled("Dial these in, then hardcode the defaults\nin debug_overlay.cpp.");

        ImGui::SeparatorText("Battle Log character icons");
        {
            netplay::battle_log::IconAdjust& icon = netplay::battle_log::GetIconAdjust();
            ImGui::SliderInt("icon offX (logical)", &icon.offsetX, -40, 40);
            ImGui::SliderInt("icon offY (logical)", &icon.offsetY, -40, 40);
            ImGui::SliderFloat("icon scale", &icon.scale, 0.5f, 2.0f, "%.2f");
            if (ImGui::Button("Log icon adjust"))
            {
                mod::Log(
                    "DebugOverlay: battle-log icon adjust - offsetX=%d offsetY=%d scale=%.2ff",
                    icon.offsetX, icon.offsetY, icon.scale);
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset icons"))
            {
                icon = netplay::battle_log::IconAdjust{};
            }
        }

        namespace ah = netplay::bridge::async_host;
        ImGui::SeparatorText("Async-host state");
        ImGui::Text("state=%d active=%d minimized=%d held=%d timedOut=%d",
            static_cast<int>(ah::GetState()),
            ah::IsActive() ? 1 : 0,
            ah::IsMinimized() ? 1 : 0,
            ah::IsPeerFoundHeld() ? 1 : 0,
            ah::IsTimedOut() ? 1 : 0);

        ImGui::SeparatorText("RT text profiles");
        ImGui::SliderFloat(
            "Modal text X (logical)",
            &g_transientTextOffsetX,
            -80.0f,
            80.0f,
            "%.1f");
        ImGui::SliderFloat(
            "Modal text Y (logical)",
            &g_transientTextOffsetY,
            -60.0f,
            60.0f,
            "%.1f");
        if (ImGui::Button("Reset modal text position"))
        {
            g_transientTextOffsetX = 0.0f;
            g_transientTextOffsetY = 0.0f;
        }
        ImGui::TextDisabled(
            "OverlayTitle/Body/Hint below control modal text scale.\n"
            "Position applies live in the 320x240 logical space.");
        bool fontPxChanged = false;
        for (size_t i = 0; i < static_cast<size_t>(RtTextProfile::Count); ++i)
        {
            RtProfileStyle& style = g_rtProfiles[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::Text("%s", style.name);
            ImGui::SliderFloat("font px", &style.fontPx, 8.0f, 32.0f, "%.0f");
            fontPxChanged |= ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SliderFloat("cell px", &style.cellRtPx, 8.0f, 32.0f, "%.0f");
            ImGui::SliderFloat("y bias", &style.yBiasRtPx, -8.0f, 8.0f, "%.1f");
            ImGui::PopID();
        }
        if (ImGui::Button("Apply font sizes (rebuild atlas + log values)"))
        {
            LogRtProfileValues("apply_button");
            InterlockedExchange(&g_rtFontRebuildRequested, 1);
        }
        else if (fontPxChanged)
        {
            LogRtProfileValues("slider_release");
            InterlockedExchange(&g_rtFontRebuildRequested, 1);
        }
        ImGui::TextDisabled(
            "cell/y-bias apply live; font px rebuilds the atlas.\n"
            "Apply logs the values for hardcoding per-face defaults.");
    }
    ImGui::End();
}
}

DeviceRenderScope::DeviceRenderScope(IDirect3DDevice9* device)
    : access_(g_resetGate) {
    if (!access_.Acquired()) return;
    if (!device) device = g_device;
    if (!g_resetGate.CanRender(device, GetCurrentThreadId())
        || (g_context && g_contextThread != GetCurrentThreadId())) {
        access_.Release();
        return;
    }
    previousContext_ = ImGui::GetCurrentContext();
    ownedContextAtEntry_ = g_context;
    if (g_context) ImGui::SetCurrentContext(g_context);
    admitted_ = true;
}

DeviceRenderScope::~DeviceRenderScope() { Release(); }

bool ReleaseDeviceObjectsBeforeReset(IDirect3DDevice9* device)
{
    if (!device || !g_context || !HasImGuiContext() || g_device != device) return false;
    if (g_contextThread != GetCurrentThreadId())
    {
        mod::Log("overlay reset: Reset on thread %lu, the overlay belongs to thread %lu; its buffers stay", GetCurrentThreadId(), g_contextThread);
        return false;
    }
    EfzOverlayResetGate::Access access(g_resetGate);
    if (!access.Acquired()) { mod::Log("overlay reset: Reset while the overlay is busy; its buffers stay"); return false; }
    EfzScopedImGuiContext context(g_context);
    ImGui_ImplDX9_InvalidateDeviceObjects();   // 放し済みなら、何もしない
    return true;
}

void DeviceRenderScope::Release() {
    if (admitted_) {
        // EnsureInited can replace a host, destroying the old owned context.
        if (previousContext_ == ownedContextAtEntry_ && g_context != ownedContextAtEntry_)
            previousContext_ = nullptr;
        ImGui::SetCurrentContext(previousContext_);
        admitted_ = false;
    }
    access_.Release();
}

const EfzOverlayResetApiV1* QueryResetApi() {
    static const EfzOverlayResetApiV1 api = {
        sizeof(EfzOverlayResetApiV1), 1, &BeforeOverlayReset, &AfterOverlayReset
    };
    return &api;
}

bool SuspendForOnlineSimulation()
{
    EfzOverlayResetGate::Access access(g_resetGate);
    if (!access.Acquired()
        || (g_context && g_contextThread != GetCurrentThreadId()))
        return false;
    EfzScopedImGuiContext context(g_context);
    ClearRtText();
    g_panelOpen = false;
    context.ForgetDestroyed(g_context);
    return ShutdownImGui();
}

bool ReplaceChainedWindowProc(
    HWND hwnd,
    WNDPROC expectedPrevious,
    WNDPROC replacement)
{
    if (!HasImGuiContext()
        || hwnd == nullptr
        || hwnd != g_hwnd
        || expectedPrevious == nullptr
        || replacement == nullptr
        || g_prevWndProc != expectedPrevious)
    {
        return false;
    }

    g_prevWndProc = replacement;
    mod::Log(
        "DebugOverlay: spliced chained WndProc hwnd=%p removed=%p replacement=%p",
        hwnd,
        reinterpret_cast<void*>(expectedPrevious),
        reinterpret_cast<void*>(replacement));
    return true;
}

bool HasChainedWindowProc(HWND hwnd, WNDPROC expectedPrevious)
{
    if (!HasImGuiContext()
        || hwnd == nullptr
        || hwnd != g_hwnd
        || expectedPrevious == nullptr
        || g_prevWndProc != expectedPrevious
        || !IsWindow(hwnd))
    {
        return false;
    }

    SetLastError(NO_ERROR);
    const LONG_PTR currentValue = GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
    const DWORD readError = GetLastError();
    return !(currentValue == 0 && readError != NO_ERROR)
        && reinterpret_cast<WNDPROC>(currentValue) == &DebugWndProc;
}

void Render(IDirect3DDevice9* device)
{
    if (device == nullptr)
    {
        return;
    }
    netplay::ranked_menu::RenderTick();
    netplay::video_player::RenderTick();
    trial::runtime::RenderTick();   // コンボトライアル: キー（F6 など）
    netplay::origin_return::RenderTick();   // 対戦のあと、元のトレーニングへ戻す（試作）

    DeviceRenderScope render(device);
    if (!render.Admitted()) return;
    g_videoDevice = device;

    namespace ah = netplay::bridge::async_host;
    const bool debugAvailable = netplay::mod_settings::IsDebugMenuEnabled();
    const bool wantCover = netplay::origin_return::Covering();
    const bool wantRankedDialog = netplay::ranked_menu::HasDialog() || wantCover;
    const bool wantIndicator =
        (((ah::IsActive() && ah::IsMinimized()) || netplay::hooks::IsLobbyBackgrounded())
            && !netplay::hooks::IsNetplayMenuActive())
        || wantRankedDialog
        || trial::runtime::HudVisible() || trial::commands::MenuOpen();
    const bool wantPanel = debugAvailable && g_panelOpen;
    const bool wantCards = netplay::hooks::GetMainCards(nullptr);
    const bool wantNetplayViews = netplay::hooks::GetLobbyView(nullptr) || netplay::hooks::GetRoomsView(nullptr)
        || netplay::hooks::GetOptionsView(nullptr) || netplay::hooks::GetLogView(nullptr)
        || netplay::hooks::GetNetplayWindow(nullptr);

    const bool wantRtText =
        InterlockedCompareExchange(&g_rtTextPublished, 0, 0) != 0;

    const bool menuWantsRtText = netplay::mod_settings::IsMenuTtfTextEnabled()
        && netplay::hooks::IsNetplayMenuActive()
        && !netplay::hooks::IsOnlineSimulationUiSuspended();
    const bool needsInitialization = (debugAvailable || menuWantsRtText || wantCards || wantNetplayViews) && !HasImGuiContext();
    if (!needsInitialization && !wantPanel && !wantIndicator && !wantRtText && !wantCards && !wantNetplayViews)
    {
        return;
    }

    // No normal device queries are legal while loss/recovery is pending.
    {
        const HRESULT cooperative = device->TestCooperativeLevel();
        static HRESULT s_lastCooperative = D3D_OK;
        if (cooperative != s_lastCooperative)
        {
            mod::Log("overlay reset: device state 0x%08X -> 0x%08X", static_cast<unsigned>(s_lastCooperative), static_cast<unsigned>(cooperative));
            s_lastCooperative = cooperative;
        }
        if (cooperative != D3D_OK)
        {
            // 失われた: 作り直し（Reset）を邪魔しないよう、持っている資源を放す。次に描くときに作り直される
            if (HasImGuiContext() && g_device == device) { ImGui_ImplDX9_InvalidateDeviceObjects(); }
            return;
        }
    }

    // ふだんは、ゲームの 640x480 の面に描く（そのあと、ゲームが、窓の大きさへ引き伸ばす）。
    // ところが、対戦から戻ったあとなど、640x480 の面での描画が来なくなり、窓の大きさの面だけになることがある。
    // そのままだと、ダイアログが、まったく出ない。0.3 秒、640x480 の面に描けていなければ、いまの面へ、同じ比率で引き伸ばして描く。
    float fallbackScaleX = 1.0f, fallbackScaleY = 1.0f;
    bool fallbackDraw = false;
    static ULONGLONG s_lastGameRtDrawMs = 0;
    static int s_cntGame = 0, s_cntFallback = 0, s_cntSkipped = 0;
    {
        int rtW = 0;
        int rtH = 0;
        GetRenderTargetSize(device, &rtW, &rtH);
        const ULONGLONG nowMs = GetTickCount64();
        if (wantRankedDialog)
        {
            // 診断: 1秒ごとに、どの面に何回描いたか
            static ULONGLONG s_lastLog = 0;
            if (nowMs - s_lastLog > 1000)
            {
                if (s_lastLog != 0 && (s_cntFallback != 0 || s_cntGame == 0)) { mod::Log("OVERLAY: dialog drawn game-rt=%d fallback=%d skipped=%d (render target now %dx%d)", s_cntGame, s_cntFallback, s_cntSkipped, rtW, rtH); }
                s_lastLog = nowMs;
                s_cntGame = s_cntFallback = s_cntSkipped = 0;
            }
        }
        if (rtW != kGameRtW || rtH != kGameRtH)
        {
            if (!wantRankedDialog || rtW < kGameRtW || rtH < kGameRtH || nowMs - s_lastGameRtDrawMs < 300) { if (wantRankedDialog) { ++s_cntSkipped; } return; }
            fallbackDraw = true;
            fallbackScaleX = static_cast<float>(rtW) / static_cast<float>(kGameRtW);
            fallbackScaleY = static_cast<float>(rtH) / static_cast<float>(kGameRtH);
            ++s_cntFallback;
        }
        else if (wantRankedDialog) { s_lastGameRtDrawMs = nowMs; ++s_cntGame; }
    }

#if MOD_LIFECYCLE_TRACE_COMPILED
    // Trace builds only: must not run on every shipping EndScene.
    {
        static LARGE_INTEGER s_lastEndScene = {};
        static LONG s_pairCount = 0;
        static LONG s_pairLogged = 0;
        LARGE_INTEGER now = {}, freq = {};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        if (s_lastEndScene.QuadPart != 0 && freq.QuadPart != 0)
        {
            const double deltaMs =
                static_cast<double>(now.QuadPart - s_lastEndScene.QuadPart)
                * 1000.0 / static_cast<double>(freq.QuadPart);
            if (deltaMs < 4.0)
            {
                const LONG pairs = InterlockedIncrement(&s_pairCount);
                if ((pairs == 1 || pairs % 3600 == 0)
                    && InterlockedExchange(&s_pairLogged, 1) >= 0)
                {
                    mod::Log(
                        "OVERLAY: double-EndScene pair detected (count=%ld, "
                        "delta=%.2fms) - P3.1 measurement",
                        static_cast<long>(pairs), deltaMs);
                }
            }
        }
        s_lastEndScene = now;
    }
#endif

    if (!needsInitialization && !wantIndicator && !wantRtText && !HasImGuiContext())
    {
        return;
    }
    if (!EnsureInited(device))
    {
        return;
    }

    if (!wantPanel && !wantIndicator && !wantRtText && !wantCards && !wantNetplayViews)
    {
        return;
    }

    if (InterlockedExchange(&g_rtFontRebuildRequested, 0) != 0)
    {
        ImGui_ImplDX9_InvalidateDeviceObjects();
        RebuildRtFontAtlas();
    }

    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();

    {
        static bool s_loggedFirstRender = false;
        if (!s_loggedFirstRender)
        {
            s_loggedFirstRender = true;
            const ImGuiIO& io = ImGui::GetIO();
            mod::Log(
                "DebugOverlay: first ImGui render (wantIndicator=%d wantPanel=%d display=%.0fx%.0f atlas=%dx%d extendedGlyphs=%d)",
                wantIndicator ? 1 : 0, wantPanel ? 1 : 0,
                io.DisplaySize.x, io.DisplaySize.y,
                io.Fonts->TexWidth, io.Fonts->TexHeight,
                g_rtExtendedGlyphs ? 1 : 0);
        }
    }

    {
        ImGuiIO& io = ImGui::GetIO();
        const float winW = io.DisplaySize.x;
        const float winH = io.DisplaySize.y;
        if (winW > 0.0f && winH > 0.0f
            && io.MousePos.x > -FLT_MAX * 0.5f && io.MousePos.y > -FLT_MAX * 0.5f)
        {
            io.MousePos.x *= static_cast<float>(kGameRtW) / winW;
            io.MousePos.y *= static_cast<float>(kGameRtH) / winH;
        }
        io.DisplaySize = ImVec2(static_cast<float>(kGameRtW), static_cast<float>(kGameRtH));
    }

    ImGui::NewFrame();

    if (wantRtText)
    {
        DrawRtTextItems();
    }
    if (wantCards)
    {
        DrawMainCards();   // メニューの文字の上、知らせやダイアログの下
    }
    if (wantNetplayViews)
    {
        DrawLobby();
        DrawRooms();
        DrawOptions();
        DrawBattleLog();
        DrawNetplayWindow();   // ロビーの上
    }
    if (wantIndicator)
    {
        DrawAsyncIndicator();
        DrawComboTrialHud();
        if (wantCover) { DrawOriginCover(); }   // 途中の画面を隠す。成立の知らせは、この上に出す
        DrawRankedDialog();
    }
    if (wantPanel)
    {
        DrawDebugPanel();
    }

    ImGui::EndFrame();
    ImGui::Render();
    ImDrawData* const drawData = ImGui::GetDrawData();
    if (fallbackDraw && drawData != nullptr)
    {
        // 640x480 のつもりで作った図形を、いまの面の大きさへ、引き伸ばす
        for (int n = 0; n < drawData->CmdListsCount; ++n)
        {
            ImDrawList* const list = drawData->CmdLists[n];
            for (int i = 0; i < list->VtxBuffer.Size; ++i) { list->VtxBuffer[i].pos.x *= fallbackScaleX; list->VtxBuffer[i].pos.y *= fallbackScaleY; }
        }
        drawData->ScaleClipRects(ImVec2(fallbackScaleX, fallbackScaleY));
        drawData->DisplaySize.x *= fallbackScaleX;
        drawData->DisplaySize.y *= fallbackScaleY;
    }
    ImGui_ImplDX9_RenderDrawData(drawData);
}

void ToggleDebugPanel()
{
    if (netplay::mod_settings::IsDebugMenuEnabled())
    {
        g_panelOpen = !g_panelOpen;
    }
}

bool IsDebugPanelActive()
{
    return g_panelOpen;
}

bool IsRtTextAvailable()
{
    RtFontLock lock;
    return HasImGuiContext() && g_badgeFont != nullptr && g_badgeFont->IsLoaded();
}

bool RtTextHasExtendedGlyphs()
{
    return IsRtTextAvailable() && g_rtExtendedGlyphs;
}

void NotifyFontSettingsChanged()
{
    InterlockedExchange(&g_rtFontRebuildRequested, 1);
}

int MeasureRtTextWidth(RtTextProfile profile, const char* text)
{
    RtFontLock lock;
    if (text == nullptr || !IsRtTextAvailable())
    {
        return -1;
    }
    ImFont* font = RtFontFor(profile);
    if (font == nullptr || !font->IsLoaded())
    {
        return -1;
    }
    const ImVec2 textSize = font->CalcTextSizeA(RtFontPxFor(profile), FLT_MAX, 0.0f, text);
    return static_cast<int>((textSize.x + 1.9f) * 0.5f);
}

float RtTextBrightness()
{
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    const float brightness = g_rtTextActiveBrightness;
    LeaveCriticalSection(&g_rtTextLock);
    return brightness;
}

void BeginRtTextFrame()
{
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    g_rtTextStaging.clear();
    LeaveCriticalSection(&g_rtTextLock);
}

void SetRtText(RtTextItem& item, const char* text, size_t length)
{
    size_t bytes = (std::min)(length, sizeof(item.text) - 1);
    if (bytes < length)
    {
        while (bytes > 0
            && (static_cast<unsigned char>(text[bytes]) & 0xC0u) == 0x80u)
        {
            --bytes;   // text[bytes] continues a character: cut before it
        }
    }
    std::memcpy(item.text, text, bytes);
    item.text[bytes] = '\0';
}

void SubmitRtText(const RtTextItem& item)
{
    if (item.text[0] == '\0')
    {
        return;
    }
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    if (g_rtTextStaging.size() < 256)
    {
        g_rtTextStaging.push_back(item);
    }
    LeaveCriticalSection(&g_rtTextLock);
}

void SubmitRtOccluder(int x, int y, int w, int h)
{
    if (!netplay::mod_settings::IsMenuTtfTextEnabled())
    {
        return;
    }
    RtTextItem occluder;
    occluder.occluder = true;
    occluder.x0 = static_cast<int16_t>(x);
    occluder.x1 = static_cast<int16_t>(x + w);
    occluder.y = static_cast<int16_t>(y);
    occluder.y1 = static_cast<int16_t>(y + h);
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    if (g_rtTextStaging.size() < 256)
    {
        g_rtTextStaging.push_back(occluder);
    }
    LeaveCriticalSection(&g_rtTextLock);
}

void BeginRtTextFade(bool fadeIn)
{
    g_rtFadeMode = fadeIn ? RtFadeMode::In : RtFadeMode::Out;
    g_rtFadeFrame = 0;
}

void EndRtTextFade()
{
    const bool fadedOut = g_rtFadeMode == RtFadeMode::Out;
    g_rtFadeMode = RtFadeMode::None;
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    g_rtTextActiveBrightness = fadedOut ? 0.0f : 1.0f;
    LeaveCriticalSection(&g_rtTextLock);
}

void CommitRtTextFrame()
{
    // Step n is presented under the palette set by step n-1.
    float brightness = 1.0f;
    if (g_rtFadeMode != RtFadeMode::None)
    {
        const int n = g_rtFadeFrame++;
        const float level = n == 0 ? 0.0f : (std::min)(static_cast<float>(n - 1) / 20.0f, 1.0f);
        brightness = g_rtFadeMode == RtFadeMode::Out ? (n == 0 ? 1.0f : 1.0f - level) : level;
    }
    EnsureRtTextLock();
    EnterCriticalSection(&g_rtTextLock);
    g_rtTextActive.swap(g_rtTextStaging);
    g_rtTextStaging.clear();
    g_rtTextActiveBrightness = brightness;
    const LONG published = g_rtTextActive.empty() ? 0 : 1;
    LeaveCriticalSection(&g_rtTextLock);
    InterlockedExchange(&g_rtTextPublished, published);
}

void ClearRtText()
{
    if (!g_rtTextLockInited)
    {
        return;
    }
    EnterCriticalSection(&g_rtTextLock);
    g_rtTextActive.clear();
    g_rtTextStaging.clear();
    LeaveCriticalSection(&g_rtTextLock);
    InterlockedExchange(&g_rtTextPublished, 0);
}
}

extern "C" __declspec(dllexport) const EfzOverlayResetApiV1* __cdecl
EFZ_QueryOverlayResetApiV1(void) {
    return netplay::debug_overlay::QueryResetApi();
}
