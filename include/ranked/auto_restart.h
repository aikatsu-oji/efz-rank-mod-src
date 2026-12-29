#pragma once
// Restart the game by itself after the mod updated itself (the new DLL is only used from the next start).
// Pure helpers (no Windows calls) so they can be tested.
#include <cstdint>
#include <string>

namespace ranked
{
namespace autorestart
{
// The restart waits until the game has been idle (title screen, no match, nothing open) for this long.
constexpr uint32_t kGraceMs = 8000;
// While a match is being looked for: how long the notice is shown before the restart.
constexpr uint32_t kSearchNoticeMs = 3000;

// The search to go on with after a restart for an update ("" = none): only when the new version is really the one running.
inline std::string ResumeMode(const std::string& mode, const std::string& restartedFor, const std::string& running)
{
    if (restartedFor.empty() || restartedFor != running) { return std::string(); }
    return (mode == "ranked" || mode == "free" || mode == "both") ? mode : std::string();
}

// Counts how long the "safe to restart" condition has held without a break.
struct Gate
{
    uint32_t since = 0;   // tick when the condition began to hold (0 = not holding)
    // true once `ok` has held for graceMs in a row. A break resets the count.
    bool Tick(bool ok, uint32_t now, uint32_t graceMs)
    {
        if (!ok) { since = 0; return false; }
        if (since == 0) { since = now == 0 ? 1u : now; return false; }
        return static_cast<int32_t>(now - since) >= static_cast<int32_t>(graceMs);
    }
};

// The command line without its first token (the program path): what follows the exe in GetCommandLineW().
inline std::wstring StripProgramToken(const std::wstring& cmdLine)
{
    size_t i = 0;
    while (i < cmdLine.size() && (cmdLine[i] == L' ' || cmdLine[i] == L'\t')) { ++i; }
    if (i < cmdLine.size() && cmdLine[i] == L'"')
    {
        const size_t close = cmdLine.find(L'"', i + 1);
        i = close == std::wstring::npos ? cmdLine.size() : close + 1;
    }
    else
    {
        while (i < cmdLine.size() && cmdLine[i] != L' ' && cmdLine[i] != L'\t') { ++i; }
    }
    while (i < cmdLine.size() && (cmdLine[i] == L' ' || cmdLine[i] == L'\t')) { ++i; }
    return cmdLine.substr(i);
}

inline std::wstring DirectoryOf(const std::wstring& path)
{
    const size_t sep = path.find_last_of(L"\\/");
    return sep == std::wstring::npos ? std::wstring() : path.substr(0, sep);
}

// cmd.exe command line: wait a moment (so this process is gone first), then start the game again in its own folder
// with the same arguments. Run with CreateProcess(nullptr, <this>, ...) and CREATE_NO_WINDOW.
inline std::wstring BuildRelaunchCommand(const std::wstring& exePath, const std::wstring& fullCmdLine)
{
    std::wstring args = StripProgramToken(fullCmdLine);
    std::wstring c = L"cmd.exe /d /s /c \"ping -n 4 127.0.0.1 >nul & start \"\" /d \"" + DirectoryOf(exePath) + L"\" \"" + exePath + L"\"";
    if (!args.empty()) { c += L" " + args; }
    c += L"\"";
    return c;
}
}  // namespace autorestart
}  // namespace ranked
