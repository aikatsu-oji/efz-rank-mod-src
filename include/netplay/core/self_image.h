#pragma once
// Finds the file of the DLL version that is RUNNING in this process. No game dependency (tests: process_injection_tests).
//
// The auto-update moves the running DLL to "<name>.old" and puts the new version under the original name, while
// GetModuleFileName keeps answering with the original name. Whoever reads "our own file" from there gets another version:
// the helper process (EfzRevival.exe) was patched with the offsets of this version, loaded the other one and crashed.
#include <windows.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace netplay::self_image
{
// The PE headers (build stamp, sizes, section table) of the mapped module and of the file are the same for the same build.
// Only ImageBase is rewritten by the loader.
inline bool SameBuild(HMODULE module, HANDLE file)
{
    const auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return false; }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return false; }
    const size_t size = nt->OptionalHeader.SizeOfHeaders;
    const size_t imageBaseAt = static_cast<size_t>(dos->e_lfanew) + offsetof(IMAGE_NT_HEADERS, OptionalHeader) + offsetof(IMAGE_OPTIONAL_HEADER, ImageBase);
    if (size < imageBaseAt + sizeof(nt->OptionalHeader.ImageBase) || size > 64u * 1024u) { return false; }
    std::vector<unsigned char> onDisk(size), mapped(base, base + size);
    DWORD read = 0;
    if (SetFilePointer(file, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER
        || !ReadFile(file, onDisk.data(), static_cast<DWORD>(size), &read, nullptr) || read != size) { return false; }
    (void)SetFilePointer(file, 0, nullptr, FILE_BEGIN);
    std::memset(onDisk.data() + imageBaseAt, 0, sizeof(nt->OptionalHeader.ImageBase));
    std::memset(mapped.data() + imageBaseAt, 0, sizeof(nt->OptionalHeader.ImageBase));
    return std::memcmp(onDisk.data(), mapped.data(), size) == 0;
}

// Opens the file of the running version. While the handle is open the file can be read and loaded but not renamed or deleted,
// so an update cannot swap it in between. INVALID_HANDLE_VALUE when no file of this version is left.
inline HANDLE OpenRunningFile(HMODULE module, std::wstring* outPath)
{
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { return INVALID_HANDLE_VALUE; }
    // Three rounds: the swap itself may be running right now (moved away but not yet seen under the other name).
    for (int round = 0; round < 3; ++round)
    {
        if (round > 0) { Sleep(50); }
        for (const std::wstring& candidate : {std::wstring(path), std::wstring(path) + L".old"})
        {
            HANDLE file = CreateFileW(candidate.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) { continue; }
            if (SameBuild(module, file))
            {
                if (outPath != nullptr) { *outPath = candidate; }
                return file;
            }
            CloseHandle(file);
        }
    }
    return INVALID_HANDLE_VALUE;
}
}
