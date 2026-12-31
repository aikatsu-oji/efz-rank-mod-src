// 元のトレーニングへ戻している間だけ、このゲームの音を消す。Windows の音量ミキサーの、アプリごとの消音（公開されている Core Audio API）を使う。
// ゲームの中身には触らない。音の一覧を調べるのは数ミリ秒かかるので、描画とは別のスレッドで行う
#include "netplay/hooks/return_mute.h"

#include "ranked/return_mute.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <atomic>
#include <string>

namespace netplay::return_mute
{
namespace
{
std::atomic<bool> g_want{false};
HANDLE g_wake = nullptr;
ranked::MuteLedger g_ledger;   // 作業のスレッドだけが使う

template <class T> struct Com
{
    T* p = nullptr;
    ~Com() { if (p != nullptr) { p->Release(); } }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
};

std::string Narrow(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) { return std::string(); }
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

// 控えの置き場: MOD の DLL と同じフォルダー
std::wstring MarkerPath()
{
    HMODULE self = nullptr;
    wchar_t buf[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&MarkerPath), &self)) { return std::wstring(); }
    const DWORD n = GetModuleFileNameW(self, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { return std::wstring(); }
    std::wstring s(buf, n);
    const size_t cut = s.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : s.substr(0, cut + 1) + L"sound_muted.txt";
}

bool SaveMarker()
{
    const std::wstring path = MarkerPath();
    if (path.empty()) { return false; }
    const std::string text = g_ledger.Save();
    if (text.empty()) { return DeleteFileW(path.c_str()) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND; }
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD done = 0;
    const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &done, nullptr) != 0 && done == text.size();
    CloseHandle(h);
    return ok;
}

void LoadMarker()
{
    const HANDLE h = CreateFileW(MarkerPath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return; }
    char buf[8192] = {};
    DWORD n = 0;
    if (ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr)) { g_ledger.Load(std::string(buf, n)); }
    CloseHandle(h);
}

// このプロセスの音を、1 つずつ見る。mute = 消す、そうでなければ、こちらが消したものを戻す
void Apply(bool mute)
{
    Com<IMMDeviceEnumerator> devices;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&devices)))) { return; }
    Com<IMMDeviceCollection> list;
    UINT deviceCount = 0;
    if (FAILED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list)) || FAILED(list->GetCount(&deviceCount))) { return; }
    for (UINT d = 0; d < deviceCount; ++d)
    {
        Com<IMMDevice> device;
        Com<IAudioSessionManager2> manager;
        Com<IAudioSessionEnumerator> sessions;
        int count = 0;
        if (FAILED(list->Item(d, &device)) || FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&manager)))
            || FAILED(manager->GetSessionEnumerator(&sessions)) || FAILED(sessions->GetCount(&count))) { continue; }
        for (int i = 0; i < count; ++i)
        {
            Com<IAudioSessionControl> control;
            Com<IAudioSessionControl2> control2;
            Com<ISimpleAudioVolume> volume;
            DWORD pid = 0;
            LPWSTR name = nullptr;
            BOOL muted = FALSE;
            if (FAILED(sessions->GetSession(i, &control)) || FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&control2)))
                || FAILED(control2->GetProcessId(&pid)) || pid != GetCurrentProcessId()
                || FAILED(control->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&volume))) || FAILED(volume->GetMute(&muted))
                || FAILED(control2->GetSessionIdentifier(&name)) || name == nullptr) { continue; }
            const std::string id = Narrow(name);
            CoTaskMemFree(name);
            if (mute)
            {
                if (!g_ledger.Take(id, muted != FALSE)) { continue; }
                // 先に控えを書く: 書けなければ、消さない（落ちたときに戻せない）
                if (!SaveMarker()) { g_ledger.Release(id); mod::Log("return_mute: could not write the note - sound left on"); continue; }
                const HRESULT hr = volume->SetMute(TRUE, nullptr);
                mod::Log("return_mute: sound off (hr=0x%08lX)", static_cast<unsigned long>(hr));
            }
            else if (g_ledger.Owns(id))
            {
                const HRESULT hr = volume->SetMute(FALSE, nullptr);
                mod::Log("return_mute: sound on again (hr=0x%08lX, was muted=%d)", static_cast<unsigned long>(hr), muted ? 1 : 0);
                if (SUCCEEDED(hr)) { g_ledger.Release(id); SaveMarker(); }
            }
        }
    }
}

DWORD WINAPI Worker(LPVOID)
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { return 0; }
    LoadMarker();
    if (!g_ledger.Empty()) { mod::Log("return_mute: the last run ended with the sound off - turning it on again"); }
    for (;;)
    {
        const bool want = g_want.load();
        if (want || !g_ledger.Empty()) { Apply(want); }
        // 消している間は、音の出口が作り直されることがあるので、見直す。戻せていないもの（まだ音が出ていない）も、少しおいて見直す
        WaitForSingleObject(g_wake, want ? 100 : g_ledger.Empty() ? INFINITE : 500);
    }
}
}

void Tick(bool covering)
{
    static ranked::MuteHold s_hold;
    static const bool s_leftover = GetFileAttributesW(MarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES;
    if (g_wake == nullptr)
    {
        if (!covering && !s_leftover) { return; }   // 使わない人には、何もしない
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const HANDLE t = g_wake != nullptr ? CreateThread(nullptr, 0, &Worker, nullptr, 0, nullptr) : nullptr;
        if (t != nullptr) { CloseHandle(t); }
    }
    const bool want = s_hold.Want(GetTickCount64(), covering);
    if (g_want.exchange(want) != want && g_wake != nullptr) { SetEvent(g_wake); }
}
}
