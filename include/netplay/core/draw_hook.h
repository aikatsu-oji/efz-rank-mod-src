#pragma once
// How the drawing hooks (EndScene / Reset) are installed, put to sleep and removed. No game dependency (tests: overlay_chain_tests).
//
// When an online match starts the hook is NOT removed, it is suspended: the detour passes straight through while Idle().
// Removing and re-installing it can form an endless loop with another mod hooked on the same function (e.g. efz_training_mode):
// that mod remembers our detour as "the original" when it hooks on top of us; if we remove and re-install, we remember that mod
// as our original, and entry -> other -> ours -> other -> ... never ends until the stack overflows (reproduced 2026-12-29).
#include <windows.h>
#include <MinHook.h>

namespace netplay::draw_hook
{
struct Slot
{
    void* target = nullptr;
    void* original = nullptr;   // MinHook trampoline
    bool idle = false;          // suspended
    bool Installed() const { return target != nullptr; }
    bool Idle() const { return idle; }
};

// Already installed (even when suspended): only wakes it up, the target function is not patched again.
inline MH_STATUS Install(Slot& slot, void* target, void* detour)
{
    if (slot.Installed())
    {
        slot.idle = false;
        return MH_OK;
    }
    if (target == nullptr) { return MH_ERROR_NOT_EXECUTABLE; }
    MH_STATUS status = MH_CreateHook(target, detour, &slot.original);
    if (status == MH_OK)
    {
        status = MH_EnableHook(target);
        if (status != MH_OK) { (void)MH_RemoveHook(target); }
    }
    if (status != MH_OK) { slot = {}; return status; }
    slot.target = target;
    slot.idle = false;
    return MH_OK;
}

// Really removes the hook. Only for unloading the DLL.
inline MH_STATUS Uninstall(Slot& slot)
{
    if (!slot.Installed()) { return MH_OK; }
    MH_STATUS status = MH_DisableHook(slot.target);
    if (status != MH_OK && status != MH_ERROR_DISABLED) { return status; }
    status = MH_RemoveHook(slot.target);
    if (status != MH_OK && status != MH_ERROR_NOT_CREATED) { (void)MH_EnableHook(slot.target); return status; }
    slot = {};
    return MH_OK;
}

// An online match starts: the patch stays in place.
inline void Suspend(Slot& slot)
{
    slot.idle = slot.Installed();
}

// Counts how deep our own detour is nested, so that a loop made by another mod does not overflow the stack.
class Reentry
{
public:
    static constexpr int kMaxDepth = 8;
    explicit Reentry(int* depth) : m_depth(depth) { ++*m_depth; }
    ~Reentry() { --*m_depth; }
    Reentry(const Reentry&) = delete;
    Reentry& operator=(const Reentry&) = delete;
    bool Nested() const { return *m_depth > 1; }
    bool Looping() const { return *m_depth > kMaxDepth; }

private:
    int* m_depth;
};
}
