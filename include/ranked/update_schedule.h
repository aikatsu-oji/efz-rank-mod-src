#pragma once
// When to look for a new version of the mod while the game is running. No Windows calls: the time (GetTickCount) and the state are arguments,
// so it can be tested.
#include <cstdint>

namespace ranked
{
namespace updateschedule
{
enum class Result
{
    UpToDate,        // the releases were read: nothing to install
    Installed,       // a newer DLL is in place: it is used from the next start
    CheckFailed,     // no answer
    InstallFailed,   // a newer version is there, but it could not be downloaded or put in place
    Postponed,       // a match began meanwhile: the download was given up
};

constexpr uint32_t kMinuteMs = 60u * 1000u;
constexpr uint32_t kHourMs = 60u * kMinuteMs;
constexpr uint32_t kPostponedMs = 3u * kMinuteMs;

// How long to wait after the n-th failure in a row (n = 1, 2, ...).
inline uint32_t FailureWaitMs(Result r, uint32_t failures)
{
    if (failures <= 1) { return kMinuteMs; }
    if (failures == 2) { return 5u * kMinuteMs; }
    if (failures == 3) { return 15u * kMinuteMs; }
    // Installing fails again and again (the folder cannot be written, a broken release): every try downloads the whole DLL.
    if (r == Result::InstallFailed && failures > 4) { return 6u * kHourMs; }
    return kHourMs;
}

// Not thread safe: the caller holds a lock.
struct Schedule
{
    // true = start a check now; it counts as running until Finish(). `busy`: a match is being connected or played.
    bool TryStart(uint32_t now, bool busy)
    {
        if (running || done || busy) { return false; }
        if (checked && now - last < waitMs) { return false; }      // unsigned: also right when the tick count went back to 0
        running = true;
        return true;
    }

    void Finish(Result r, uint32_t now)
    {
        running = false;
        checked = true;
        last = now;
        switch (r)
        {
        case Result::Installed: done = true; break;
        case Result::UpToDate: failures = 0; waitMs = kHourMs; break;
        case Result::Postponed: waitMs = kPostponedMs; break;
        default: waitMs = FailureWaitMs(r, ++failures); break;
        }
    }

    bool running = false;
    bool done = false;
    bool checked = false;
    uint32_t last = 0;
    uint32_t waitMs = 0;
    uint32_t failures = 0;
};
}  // namespace updateschedule
}  // namespace ranked
