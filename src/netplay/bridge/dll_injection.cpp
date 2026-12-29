#include "netplay/bridge/takeover_internal.h"
#include "netplay/core/self_image.h"

namespace netplay::bridge::takeover
{
bool InjectSelf(HANDLE process, uintptr_t* outRemoteBase)
{
    if (outRemoteBase == nullptr)
    {
        return false;
    }

    if (IsRunningUnderWine())
    {
        mod::Log("Takeover [Wine]: injecting via CreateRemoteThread(LoadLibraryW)");
    }
    // The remote side is patched with the offsets of the image running here, so it must load the same version, also after
    // the auto-update replaced the file on disk. The handle keeps the update from swapping the file until it is loaded.
    struct FileLock
    {
        HANDLE handle = INVALID_HANDLE_VALUE;
        ~FileLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    } file;
    std::wstring selfPath;
    file.handle = netplay::self_image::OpenRunningFile(SelfModule(), &selfPath);
    if (file.handle == INVALID_HANDLE_VALUE)
    {
        mod::Log("Takeover: no file of the running mod version is left on disk (updated or replaced) - not injecting; the game must be restarted");
        return false;
    }
    if (selfPath.size() > 4 && selfPath.compare(selfPath.size() - 4, 4, L".old") == 0)
    {
        mod::Log("Takeover: the mod was updated on disk - the helper loads the version that is running (.old)");
    }

    const size_t size = (selfPath.size() + 1) * sizeof(wchar_t);
    LPVOID remotePath = VirtualAllocEx(process, nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remotePath == nullptr)
    {
        mod::Log("Takeover: VirtualAllocEx for path failed");
        return false;
    }

    SIZE_T written = 0;
    if (WriteProcessMemory(process, remotePath, selfPath.c_str(), size, &written) == FALSE || written != size)
    {
        mod::Log("Takeover: WriteProcessMemory for path failed");
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        return false;
    }

    auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryW"));
    if (loadLibrary == nullptr)
    {
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remotePath, 0, nullptr);
    if (thread == nullptr)
    {
        mod::Log("Takeover: CreateRemoteThread LoadLibraryW failed: %s", ErrorString(GetLastError()).c_str());
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        return false;
    }

    const DWORD wait = WaitForSingleObject(thread, 10000);
    DWORD remoteBase = 0;
    if (wait != WAIT_OBJECT_0 || GetExitCodeThread(thread, &remoteBase) == FALSE || remoteBase == 0)
    {
        mod::Log("Takeover: remote LoadLibrary failed wait=%lu exit=0x%08lX", static_cast<unsigned long>(wait), static_cast<unsigned long>(remoteBase));
        CloseHandle(thread);
        // An unfinished loader can still read this buffer; its process reclaims it on exit.
        if (wait == WAIT_OBJECT_0) VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        return false;
    }

    CloseHandle(thread);
    VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);

    *outRemoteBase = static_cast<uintptr_t>(remoteBase);
    mod::Log("Takeover: injected self module base=0x%08lX", static_cast<unsigned long>(remoteBase));
    return true;
}
}
