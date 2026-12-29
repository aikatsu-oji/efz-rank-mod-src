#pragma once
// Puts our window procedure on top of a window. No game dependency (tests: overlay_chain_tests).
#include <windows.h>

namespace netplay::wndproc_chain
{
// Returns the procedure to call after ours. previous / chained: the one remembered last time and its window (nullptr when we were detached).
inline WNDPROC Attach(HWND hwnd, WNDPROC self, WNDPROC previous, HWND* chained)
{
    // Still inside the chain (another mod was on top, so we could not detach): subclassing again would remember that mod as "next" and loop.
    if (previous != nullptr && *chained == hwnd) { return previous; }
    *chained = hwnd;
    return reinterpret_cast<WNDPROC>(SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(self)));
}
}
