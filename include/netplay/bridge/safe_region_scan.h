#pragma once
// Look for a DWORD value in this process's own memory without ever touching that memory directly.
// Another thread may free or protect a region between VirtualQuery and the read: a plain read then ends the process (0xc0000005).
// ReadProcessMemory only fails in that case, so the part that went away is skipped and the rest is still looked at.
#include <cstddef>
#include <cstdint>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace netplay::bridge::safe_scan
{
constexpr size_t kPage = 4096u;
constexpr size_t kChunk = 64u * 1024u;

inline bool Read(uintptr_t address, void* out, size_t size)
{
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), out, size, &got) != FALSE && got == size;
}

// The copy buffer. It is an allocation of its own, so a scan over the whole process can leave it out
// (it holds copies of what was scanned: they would show up as second hits).
class Buffer
{
public:
    Buffer() : p_(static_cast<uint8_t*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) {}
    ~Buffer() { if (p_ != nullptr) { VirtualFree(p_, 0, MEM_RELEASE); } }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    uint8_t* get() const { return p_; }
    bool Owns(const MEMORY_BASIC_INFORMATION& mbi) const { return p_ != nullptr && mbi.AllocationBase == p_; }

private:
    uint8_t* p_;
};

// Calls onHit(address) for every aligned DWORD equal to `value` in [begin, end). onHit returns false to stop.
// Pages that cannot be read (any more) are skipped and counted in *skippedPages.
template <typename OnHit>
void ForEachDword(const Buffer& buffer, uintptr_t begin, uintptr_t end, DWORD value, size_t* skippedPages, OnHit&& onHit)
{
    if (buffer.get() == nullptr) { return; }
    begin = (begin + 3u) & ~static_cast<uintptr_t>(3u);
    const auto look = [&](uintptr_t from, size_t size) {
        const DWORD* words = reinterpret_cast<const DWORD*>(buffer.get());
        for (size_t i = 0; i < size / sizeof(DWORD); ++i)
        {
            if (words[i] == value && !onHit(from + i * sizeof(DWORD))) { return false; }
        }
        return true;
    };
    while (begin < end && end - begin >= sizeof(DWORD))
    {
        const size_t left = static_cast<size_t>(end - begin);
        const size_t size = (left < kChunk ? left : kChunk) & ~static_cast<size_t>(3u);
        if (Read(begin, buffer.get(), size))
        {
            if (!look(begin, size)) { return; }
        }
        else
        {
            for (size_t off = 0; off < size;)   // part of it is gone: page by page
            {
                size_t part = kPage - static_cast<size_t>((begin + off) & (kPage - 1u));
                if (part > size - off) { part = size - off; }
                if (Read(begin + off, buffer.get(), part))
                {
                    if (!look(begin + off, part)) { return; }
                }
                else if (skippedPages != nullptr) { ++*skippedPages; }
                off += part;
            }
        }
        begin += size;
    }
}
}  // namespace netplay::bridge::safe_scan
