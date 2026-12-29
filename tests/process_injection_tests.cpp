#include "netplay/bridge/takeover_internal.h"

#include <tlhelp32.h>

#include <cstdio>
#include <cwchar>

namespace
{
HMODULE g_fixtureModule = nullptr;
int g_failures = 0;
bool g_delayLoader = false;
HANDLE g_delayedThread = nullptr;
LPVOID g_remotePath = nullptr;
std::wstring g_swapDuringInjection;   // not empty: an update tries to move this DLL aside exactly when the helper is about to load it
bool g_swappedDuringInjection = false;

HANDLE WINAPI ControlledCreateRemoteThread(HANDLE process, LPSECURITY_ATTRIBUTES attributes,
    SIZE_T stackSize, LPTHREAD_START_ROUTINE start, LPVOID parameter, DWORD flags, LPDWORD threadId)
{
    if (!g_swapDuringInjection.empty())
        g_swappedDuringInjection = MoveFileExW(g_swapDuringInjection.c_str(), (g_swapDuringInjection + L".old").c_str(), 0) != FALSE;
    HANDLE thread = CreateRemoteThread(process, attributes, stackSize, start, parameter,
        flags | (g_delayLoader ? CREATE_SUSPENDED : 0), threadId);
    if (thread != nullptr && g_delayLoader)
    {
        g_remotePath = parameter;
        DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &g_delayedThread,
            0, FALSE, DUPLICATE_SAME_ACCESS);
    }
    return thread;
}
}

#define CreateRemoteThread ControlledCreateRemoteThread
#include "../src/netplay/bridge/dll_injection.cpp"
#undef CreateRemoteThread

namespace
{
void Expect(bool ok, const char* message)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++g_failures; }
}

struct Child
{
    PROCESS_INFORMATION process = {};
    ~Child()
    {
        if (process.hProcess != nullptr)
        {
            TerminateProcess(process.hProcess, 0);
            WaitForSingleObject(process.hProcess, 5000);
            CloseHandle(process.hProcess);
        }
        if (process.hThread != nullptr) CloseHandle(process.hThread);
    }
};

bool HasModule(DWORD pid, uintptr_t base)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W module = {};
    module.dwSize = sizeof(module);
    bool found = false;
    for (BOOL ok = Module32FirstW(snapshot, &module); ok; ok = Module32NextW(snapshot, &module))
        if (reinterpret_cast<uintptr_t>(module.modBaseAddr) == base
            && _wcsicmp(module.szModule, L"fixture.dll") == 0) found = true;
    CloseHandle(snapshot);
    return found;
}
}

namespace mod
{
void Log(const char*, ...) {}
}

namespace netplay::bridge::takeover
{
HMODULE SelfModule() { return g_fixtureModule; }
bool IsRunningUnderWine() { return false; }
std::string ErrorString(DWORD code) { return std::to_string(code); }
}

namespace
{
void TestInjection(const wchar_t* suffix, bool delayLoader = false)
{
    g_delayLoader = delayLoader;
    g_delayedThread = nullptr;
    g_remotePath = nullptr;
    wchar_t temp[MAX_PATH] = {};
    wchar_t system[MAX_PATH] = {};
    wchar_t executable[MAX_PATH] = {};
    const DWORD tempLength = GetTempPathW(MAX_PATH, temp);
    const UINT systemLength = GetSystemDirectoryW(system, MAX_PATH);
    const DWORD exeLength = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    Expect(tempLength > 0 && tempLength < MAX_PATH && systemLength > 0
        && systemLength < MAX_PATH && exeLength > 0 && exeLength < MAX_PATH,
        "fixture paths are available");
    if (tempLength == 0 || tempLength >= MAX_PATH || systemLength == 0
        || systemLength >= MAX_PATH || exeLength == 0 || exeLength >= MAX_PATH) return;

    const std::wstring directory = std::wstring(temp) + L"efz_injection_"
        + std::to_wstring(GetCurrentProcessId()) + suffix;
    const std::wstring fixture = directory + L"\\fixture.dll";
    const bool directoryCreated = CreateDirectoryW(directory.c_str(), nullptr) != FALSE;
    Expect(directoryCreated, "fixture directory is created");
    if (!directoryCreated) return;
    const bool copied = CopyFileW((std::wstring(system) + L"\\version.dll").c_str(), fixture.c_str(), TRUE) != FALSE;
    Expect(copied, "system DLL fixture is copied");
    if (!copied) { RemoveDirectoryW(directory.c_str()); return; }

    g_fixtureModule = LoadLibraryExW(fixture.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    Expect(g_fixtureModule != nullptr, "fixture module loads without running its entry point");
    if (g_fixtureModule != nullptr)
    {
        {
            Child child;
            STARTUPINFOW startup = {};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESHOWWINDOW;
            startup.wShowWindow = SW_HIDE;
            const bool created = CreateProcessW(executable, nullptr, nullptr, nullptr, FALSE,
                CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child.process) != FALSE;
            Expect(created, "isolated suspended child is created");
            if (created)
            {
                uintptr_t remoteBase = 0;
                Expect(!netplay::bridge::takeover::InjectSelf(child.process.hProcess, nullptr),
                    "missing output pointer is rejected");
                const bool injected = netplay::bridge::takeover::InjectSelf(child.process.hProcess, &remoteBase);
                Expect(injected == !delayLoader, "injection reports completion or timeout");
                if (delayLoader)
                {
                    Expect(g_delayedThread != nullptr, "delayed loader thread is retained for the test");
                    MEMORY_BASIC_INFORMATION memory = {};
                    const bool pathRetained = g_remotePath != nullptr
                        && VirtualQueryEx(child.process.hProcess, g_remotePath, &memory, sizeof(memory)) != 0
                        && memory.State == MEM_COMMIT;
                    Expect(pathRetained, "timed-out loader retains its path allocation");
                    if (pathRetained && g_delayedThread != nullptr)
                    {
                        Expect(ResumeThread(g_delayedThread) != static_cast<DWORD>(-1),
                            "delayed loader resumes");
                        Expect(WaitForSingleObject(g_delayedThread, 5000) == WAIT_OBJECT_0,
                            "delayed loader completes");
                        DWORD loaded = 0;
                        Expect(GetExitCodeThread(g_delayedThread, &loaded) != FALSE
                            && loaded != 0 && loaded != STILL_ACTIVE
                            && HasModule(child.process.dwProcessId, loaded),
                            "loader still loads the DLL after injection timed out");
                    }
                    if (g_delayedThread != nullptr) CloseHandle(g_delayedThread);
                    g_delayedThread = nullptr;
                }
                else
                {
                    Expect(remoteBase != 0 && HasModule(child.process.dwProcessId, remoteBase),
                        "child contains the DLL at the returned module base");
                }
            }
        }
        FreeLibrary(g_fixtureModule);
        g_fixtureModule = nullptr;
    }
    Expect(DeleteFileW(fixture.c_str()) != FALSE, "fixture DLL is removed");
    Expect(RemoveDirectoryW(directory.c_str()) != FALSE, "fixture directory is removed");
}

// ---- The auto-update replaced the DLL on disk while this process still runs the previous one ----
std::string ReadAll(const std::wstring& path)
{
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    char buf[65536]; DWORD n = 0;
    while (ReadFile(f, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
    CloseHandle(f);
    return out;
}
void WriteAll(const std::wstring& path, const std::string& data)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD n = 0;
    Expect(f != INVALID_HANDLE_VALUE && WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &n, nullptr) && n == data.size(), "file is written");
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}
DWORD StampOf(HANDLE process, uintptr_t base)
{
    IMAGE_DOS_HEADER dos = {}; IMAGE_NT_HEADERS nt = {};
    if (!ReadProcessMemory(process, reinterpret_cast<void*>(base), &dos, sizeof(dos), nullptr)) return 0;
    if (!ReadProcessMemory(process, reinterpret_cast<void*>(base + dos.e_lfanew), &nt, sizeof(nt), nullptr)) return 0;
    return nt.FileHeader.TimeDateStamp;
}
std::string OtherVersion(std::string dll, char salt)   // the same DLL with another build stamp
{
    const LONG at = reinterpret_cast<const IMAGE_DOS_HEADER*>(dll.data())->e_lfanew;
    dll[static_cast<size_t>(at) + 8] = static_cast<char>(dll[static_cast<size_t>(at) + 8] ^ salt);
    return dll;
}
enum class Disk { Untouched, Swapped, HalfSwapped, SwappedTwice, OldLost, SwapWhileLoading };
void TestAfterUpdate(Disk disk, const char* name)
{
    std::fprintf(stderr, "after update: %s\n", name);
    g_delayLoader = false;
    wchar_t temp[MAX_PATH] = {}, system[MAX_PATH] = {}, executable[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp); GetSystemDirectoryW(system, MAX_PATH); GetModuleFileNameW(nullptr, executable, MAX_PATH);
    const std::wstring directory = std::wstring(temp) + L"efz_injection_" + std::to_wstring(GetCurrentProcessId()) + L"_update" + std::to_wstring(static_cast<int>(disk));
    const std::wstring path = directory + L"\\fixture.dll", old = path + L".old", moved = path + L".moved";
    CreateDirectoryW(directory.c_str(), nullptr);
    const std::string running = ReadAll(std::wstring(system) + L"\\version.dll");
    Expect(!running.empty(), "fixture is read");
    WriteAll(path, running);
    g_fixtureModule = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    Expect(g_fixtureModule != nullptr, "fixture module loads");
    const DWORD stamp = StampOf(GetCurrentProcess(), reinterpret_cast<uintptr_t>(g_fixtureModule));
    if (disk != Disk::Untouched && disk != Disk::SwapWhileLoading)
    {
        Expect(MoveFileExW(path.c_str(), (disk == Disk::OldLost ? moved : old).c_str(), 0) != FALSE, "the running DLL can be moved aside");
        if (disk != Disk::HalfSwapped) WriteAll(path, OtherVersion(running, 1));
        if (disk == Disk::SwappedTwice) WriteAll(path, OtherVersion(running, 2));
        if (disk == Disk::OldLost) WriteAll(old, OtherVersion(running, 4));      // an .old of yet another version
        else Expect(DeleteFileW(old.c_str()) == FALSE, "the .old in use cannot be deleted by the cleanup of the next update");
    }
    {
        Child child;
        STARTUPINFOW startup = {}; startup.cb = sizeof(startup);
        Expect(CreateProcessW(executable, nullptr, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child.process) != FALSE, "child is created");
        uintptr_t remoteBase = 0;
        if (disk == Disk::SwapWhileLoading) { g_swapDuringInjection = path; g_swappedDuringInjection = false; }
        const bool injected = netplay::bridge::takeover::InjectSelf(child.process.hProcess, &remoteBase);
        g_swapDuringInjection.clear();
        // The helper is patched with offsets of OUR image: it must never run another version. Refusing is better than a crash.
        Expect(injected ? StampOf(child.process.hProcess, remoteBase) == stamp : disk == Disk::OldLost, "the helper loads the version that is running here");
        if (disk == Disk::SwapWhileLoading) Expect(!g_swappedDuringInjection, "an update cannot replace the DLL while the helper is loading it");
    }
    FreeLibrary(g_fixtureModule);
    g_fixtureModule = nullptr;
    for (const std::wstring& f : {path, old, moved}) DeleteFileW(f.c_str());
    Expect(RemoveDirectoryW(directory.c_str()) != FALSE, "fixture directory is removed");
}
}

int main()
{
    TestAfterUpdate(Disk::Untouched, "not replaced");
    TestAfterUpdate(Disk::Swapped, "replaced");
    TestAfterUpdate(Disk::HalfSwapped, "in the middle of the swap");
    TestAfterUpdate(Disk::SwappedTwice, "replaced twice");
    TestAfterUpdate(Disk::OldLost, "the running file is nowhere");
    TestAfterUpdate(Disk::SwapWhileLoading, "the swap comes while the helper is loading");
    TestInjection(L"_timeout", true);
    TestInjection(L"_ascii");
    TestInjection(L"_\u6C38\u9060_\u03A9");
    return g_failures == 0 ? 0 : 1;
}
