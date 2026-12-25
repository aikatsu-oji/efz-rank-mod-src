#include <windows.h>

#include <cstdint>

#include "crash_handler.h"
#include "logger.h"
#include "netplay/core/i18n.h"
#include "netplay/core/mod_settings.h"
#include "netplay/bridge/external_launcher_guard.h"
#include "netplay/bridge/session_bridge.h"
#include "netplay/bridge/revival_takeover.h"
#include "netplay/bridge/netplay_state_export.h"
#include "netplay/hooks/menu_hooks.h"
#include "netplay/interop/palette_charselect.h"
#include "netplay/core/options_menu.h"
#include "netplay/interop/overlay_helper_hooks.h"

namespace
{
volatile LONG g_passiveInitialization = 0;
volatile LONG g_upstreamConflict = 0;   // 本家の efz_netplay_mod.dll も、同じプロセスに読み込まれている

// 本家の DLL と、同時に動かすと、同じ関数を二重にフックして、おかしくなる。本家が入っていたら、この mod は、何もしない。
bool UpstreamModLoaded()
{
    return GetModuleHandleW(L"efz_netplay_mod.dll") != nullptr;
}

DWORD WINAPI UpstreamConflictWarningThread(LPVOID)
{
    MessageBoxW(
        nullptr,
        L"\u672c\u5bb6\u306e efz_netplay_mod.dll \u3068\u3001efz_rank_mod.dll \u304c\u3001\u540c\u6642\u306b\u8aad\u307f\u8fbc\u307e\u308c\u3066\u3044\u307e\u3059\u3002\n"
        L"\u3053\u306e mod\uff08efz_rank_mod\uff09\u306f\u3001\u4f55\u3082\u305b\u305a\u306b\u6b62\u307e\u308a\u307e\u3057\u305f\u3002\n\n"
        L"EfzModManager.ini \u306e\u300cefz_netplay_mod=1\u300d\u3092\u300c0\u300d\u306b\u3059\u308b\u304b\u3001\u300cefz_rank_mod=1\u300d\u306b\u66f8\u304d\u63db\u3048\u3066\u304f\u3060\u3055\u3044\u3002",
        L"efz_rank_mod",
        MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}

void StartUpstreamConflictWarning()
{
    HANDLE t = CreateThread(nullptr, 0, UpstreamConflictWarningThread, nullptr, 0, nullptr);
    if (t != nullptr) { CloseHandle(t); }
}

DWORD WINAPI InitializeModThread(LPVOID moduleHandleRaw)
{
    const auto moduleHandle = static_cast<HMODULE>(moduleHandleRaw);
    if (UpstreamModLoaded())   // こちらが先に読み込まれて、本家が後から入った場合
    {
        InterlockedExchange(&g_passiveInitialization, 1);
        InterlockedExchange(&g_upstreamConflict, 1);
        StartUpstreamConflictWarning();
        return 0;
    }
    bool startupCompleted = false;
    __try
    {
        netplay::mod_settings::Reload();
        mod::InitializeLogger(
            moduleHandle,
            netplay::mod_settings::IsConsoleEnabled(),
            netplay::mod_settings::IsFileLoggingEnabled());
        mod::InstallCrashHandlers(moduleHandle, false);
        mod::Log("Module attached at %p", moduleHandle);
        netplay::i18n::Reload();
        netplay::options::TidyIniFile();

        if (!netplay::bridge::Initialize())
        {
            mod::Log(
                "Bridge initialization stayed passive; skipping all game/UI hooks");
            InterlockedExchange(&g_passiveInitialization, 1);
            mod::UninstallCrashHandlers();
            mod::ShutdownLogger();
            return 0;
        }

        const bool hooksInstalled = netplay::InstallHooks();
        if (!hooksInstalled)
        {
            mod::Log("InstallHooks failed");
        }
        else
        {
            mod::Log("InstallHooks succeeded");
        }
        if (!netplay::bridge::CompleteLauncherUiAttachment(hooksInstalled))
        {
            mod::Log(
                "Launcher UI attachment boundary completion failed");
        }
        (void)netplay::interop::charselect::Install();
        startupCompleted = true;
    }
    __finally
    {
        if (!startupCompleted)
        {
            netplay::bridge::EmergencyQuarantineLauncherUiAttachment();
        }
    }

    return 0;
}
DWORD WINAPI InitializeInjectedThread(LPVOID moduleHandleRaw)
{
    const auto moduleHandle = static_cast<HMODULE>(moduleHandleRaw);
    netplay::mod_settings::Reload();
    mod::InitializeLogger(
        moduleHandle,
        false,
        netplay::mod_settings::IsFileLoggingEnabled());
    mod::InstallCrashHandlers(moduleHandle, true);
    mod::Log("Module attached in EfzRevival.exe (injected takeover mode)");
    netplay::bridge::InitializeInjectedProcess();
    (void)netplay::interop::helper_hooks::Install();
    return 0;
}

DWORD WINAPI GuardHelperInstallThread(LPVOID)
{
    netplay::mod_settings::Reload();
    (void)netplay::interop::helper_hooks::Install();
    return 0;
}

netplay::bridge::NetbridgeRole ToBridgeRole(int role)
{
    switch (role)
    {
    case 0:
        return netplay::bridge::NetbridgeRole::Host;
    case 2:
        return netplay::bridge::NetbridgeRole::Spectate;
    default:
        return netplay::bridge::NetbridgeRole::Join;
    }
}
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID lpReserved)
{
    switch (ulReasonForCall)
    {
    case DLL_PROCESS_ATTACH:
    {
        DisableThreadLibraryCalls(hModule);

        if (UpstreamModLoaded())   // 本家が先に入っている: 何も初期化しない（フックの二重化を防ぐ）
        {
            InterlockedExchange(&g_upstreamConflict, 1);
            StartUpstreamConflictWarning();
            break;
        }

        if (netplay::bridge::takeover::TryStartExternalLauncherGuardProcess())
        {
            HANDLE guardInstall = CreateThread(
                nullptr, 0, GuardHelperInstallThread, hModule, 0, nullptr);
            if (guardInstall != nullptr)
            {
                CloseHandle(guardInstall);
            }
            break;
        }

        if (netplay::bridge::IsCurrentProcessRevival())
        {
            if (netplay::bridge::IsRunningUnderWine())
            {
                netplay::bridge::SelfPatchIat();
            }

            HANDLE injectedThread = CreateThread(nullptr, 0, InitializeInjectedThread, hModule, 0, nullptr);
            if (injectedThread != nullptr)
            {
                CloseHandle(injectedThread);
            }
            break;
        }

        netplay::bridge::takeover::
            CaptureTournamentExePreimageAtProcessAttach();

        HANDLE thread = CreateThread(nullptr, 0, InitializeModThread, hModule, 0, nullptr);
        if (thread != nullptr)
        {
            CloseHandle(thread);
        }
        break;
    }
    case DLL_PROCESS_DETACH:
        if (InterlockedCompareExchange(&g_upstreamConflict, 0, 0) != 0)
        {
            break;
        }
        if (netplay::bridge::takeover::IsExternalLauncherGuardProcess())
        {
            netplay::bridge::takeover::ShutdownExternalLauncherGuardProcess();
            break;
        }

        if (netplay::bridge::IsCurrentProcessRevival())
        {
            netplay::bridge::ShutdownInjectedProcess();
            mod::UninstallCrashHandlers();
            mod::ShutdownLogger();
            break;
        }

        if (InterlockedCompareExchange(
                &g_passiveInitialization, 0, 0) != 0)
        {
            break;
        }

        if (lpReserved == nullptr)
        {
            netplay::RemoveHooks();
            netplay::bridge::Shutdown();
        }
        else
        {
            netplay::bridge::EmergencyShutdown();
        }
        mod::UninstallCrashHandlers();
        mod::ShutdownLogger();
        break;
    default:
        break;
    }

    return TRUE;
}

extern "C" __declspec(dllexport) void EFZNetplayShowStubMessageBox(HWND owner)
{
    netplay::ShowInProgressMessage(owner);
}

extern "C" __declspec(dllexport) void __cdecl
netbridge_StartNetplaySession(int role, std::uint16_t port, const char* address, const char* nickname)
{
    mod::Log(
        "netbridge_StartNetplaySession: role=%d port=%u address='%s' nickname='%s'",
        role,
        static_cast<unsigned>(port),
        (address != nullptr) ? address : "",
        (nickname != nullptr) ? nickname : "");
    (void)netplay::bridge::StartSession(ToBridgeRole(role), port, address, nickname);
}

extern "C" __declspec(dllexport) netplay::bridge::NetbridgeStatus __cdecl
netbridge_GetStatus(void)
{
    return netplay::bridge::GetStatus();
}

extern "C" __declspec(dllexport) void __cdecl
netbridge_CancelSession(void)
{
    mod::Log("netbridge_CancelSession called");
    netplay::bridge::CancelSession("external_cancel");
}

extern "C" __declspec(dllexport) const EFZNetplayState* __cdecl
EFZNetplay_GetState(void)
{
    return netplay::bridge::state_export::GetExportedState();
}

extern "C" __declspec(dllexport) int __cdecl
EFZNetplay_CopyState(EFZNetplayState* output, uint32_t outputSize, uint32_t minimumVersion)
{
    return netplay::bridge::state_export::CopyExportedState(output, outputSize, minimumVersion) ? 1 : 0;
}

