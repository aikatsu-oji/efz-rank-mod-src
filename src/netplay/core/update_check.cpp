#include "netplay/core/update_check.h"

#include <windows.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "logger.h"
#include "mod_version.h"
#include "netplay/core/lobby_client.h"
#include "netplay/core/mod_settings.h"
#include "netplay/core/tls_http_client.h"
#include "netplay/core/version_compare.h"
#include "ranked/mod_updater.h"
#include "ranked/update_schedule.h"

namespace ranked
{
bool UseDevConfig();      // rank_config.cpp (declared here: that header has CP932-unsafe comments for this translation unit)
}

namespace netplay::update_check
{
namespace
{

// Not EfzRevival.ini: the options menu rewrites it from a cached snapshot.
constexpr const char kStateFileName[] = "update_check.ini";
constexpr const char kStateSection[] = "UpdateCheck";
constexpr const char kStateKeyAcknowledged[] = "AcknowledgedVersion";

constexpr DWORD kConnectTimeoutMs = 6000;
constexpr DWORD kReceiveTimeoutMs = 10000;
constexpr size_t kMaxTagLength = 32;

struct Lock
{
    CRITICAL_SECTION cs;
    Lock() { InitializeCriticalSection(&cs); }
    ~Lock() { DeleteCriticalSection(&cs); }
};
Lock g_lock;

struct ScopedLock
{
    explicit ScopedLock(Lock& l) : m_l(l) { EnterCriticalSection(&m_l.cs); }
    ~ScopedLock() { LeaveCriticalSection(&m_l.cs); }
    Lock& m_l;
};

using ranked::updateschedule::Result;
ranked::updateschedule::Schedule g_schedule;      // guarded by g_lock
std::atomic<bool> g_busy{false};      // a match is being connected or played: a download under way is given up
bool IsBusy() { return g_busy.load(); }
enum class ReleaseAvailability { NoNewerRelease, NewerAcknowledged, NewerAvailable };
std::atomic<ReleaseAvailability> g_availability{ReleaseAvailability::NoNewerRelease};
std::string g_latest;                 // guarded by g_lock
std::string g_installed;              // guarded by g_lock: version already placed on disk (takes effect next launch)
std::string g_acknowledged;           // guarded by g_lock

std::string ModuleDirectory()
{
    char modulePath[MAX_PATH] = {};
    HMODULE selfModule = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(&ModuleDirectory),
        &selfModule);
    if (selfModule == nullptr || GetModuleFileNameA(selfModule, modulePath, MAX_PATH) == 0)
    {
        return {};
    }
    std::string dir(modulePath);
    const size_t slash = dir.find_last_of("\\/");
    if (slash == std::string::npos)
    {
        return {};
    }
    dir.resize(slash);
    return dir;
}

std::string StateFilePath()
{
    const std::string dir = ModuleDirectory();
    if (dir.empty())
    {
        return {};
    }
    return dir + "\\" + kStateFileName;
}

std::string ReadAcknowledgedFromDisk()
{
    const std::string path = StateFilePath();
    if (path.empty())
    {
        return {};
    }
    char buffer[64] = {};
    GetPrivateProfileStringA(
        kStateSection, kStateKeyAcknowledged, "", buffer,
        static_cast<DWORD>(sizeof(buffer)), path.c_str());
    return buffer;
}

bool WriteAcknowledgedToDisk(const std::string& version)
{
    const std::string path = StateFilePath();
    if (path.empty())
    {
        return false;
    }
    return WritePrivateProfileStringA(
               kStateSection, kStateKeyAcknowledged, version.c_str(), path.c_str())
        != FALSE;
}

bool IsSafeTag(const std::string& tag)
{
    if (tag.empty() || tag.size() > kMaxTagLength)
    {
        return false;
    }
    for (char c : tag)
    {
        const auto uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '.' || c == '_' || c == '-'))
        {
            return false;
        }
    }
    return true;
}

std::string NormalizeTag(std::string tag)
{
    if (tag.size() >= 2 && (tag[0] == 'v' || tag[0] == 'V')
        && std::isdigit(static_cast<unsigned char>(tag[1])))
    {
        tag.erase(0, 1);
    }
    return tag;
}

void RecomputeAvailabilityLocked()
{
    const bool newer = !g_latest.empty()
        && netplay::version::IsNewer(g_latest, netplay::build_info::kVersion);
    g_availability.store(!newer ? ReleaseAvailability::NoNewerRelease
        : g_latest == g_acknowledged ? ReleaseAvailability::NewerAcknowledged
        : ReleaseAvailability::NewerAvailable);
}

std::wstring ModulePathW()
{
    wchar_t path[MAX_PATH] = {};
    HMODULE selfModule = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ModulePathW),
        &selfModule);
    if (selfModule == nullptr || GetModuleFileNameW(selfModule, path, MAX_PATH) == 0)
    {
        return {};
    }
    return path;
}

// Source of the update: GitHub Releases of the public repo (tag "mod-vX.Y.Z", assets efz_rank_mod.dll + .sha256).
// WinINet follows the redirect GitHub uses for downloads; the embedded TLS client is the fallback for the small JSON.
bool FetchUrl(const std::string& url, std::string* body)
{
    body->clear();
    if (IsBusy()) { return false; }
    *body = netplay::lobby::HttpGetViaWinInet(url, kConnectTimeoutMs, 30000, &IsBusy);
    if (!body->empty())
    {
        return true;
    }
    if (IsBusy()) { return false; }
    std::string error;
    return netplay::tls::HttpGet(url, true, kConnectTimeoutMs, kReceiveTimeoutMs, body, &error) && !body->empty();
}

// The clock of the schedule. Dev setup only: EFZ_RANK_UPDATE_SPEED=360 makes an hour pass in 10 seconds.
uint32_t ScheduleNow()
{
    static const uint32_t s_speed = [] {
        const char* env = ranked::UseDevConfig() ? std::getenv("EFZ_RANK_UPDATE_SPEED") : nullptr;
        const int n = env != nullptr ? std::atoi(env) : 1;
        return n > 1 ? static_cast<uint32_t>(n) : 1u;
    }();
    return static_cast<uint32_t>(GetTickCount()) * s_speed;
}

Result CheckOnce()
{
    // Only for the dev setup: point the check at a local folder/server so the update can be tried without a real release.
    std::string overrideBase;
    if (ranked::UseDevConfig())
    {
        const char* env = std::getenv("EFZ_RANK_UPDATE_BASE");
        if (env != nullptr) { overrideBase = env; while (!overrideBase.empty() && overrideBase.back() == '/') { overrideBase.pop_back(); } }
    }
    mod::Log("UpdateCheck: looking at %s (running %s)", ranked::modupdate::ReleasesUrl(overrideBase).c_str(), netplay::build_info::kVersion);
    bool isNewer = false;
    ranked::modupdate::Release release;
    std::string error;
    if (!ranked::modupdate::Check(FetchUrl, netplay::build_info::kVersion, overrideBase, &isNewer, &release, &error))
    {
        if (IsBusy()) { mod::Log("UpdateCheck: a match began - put off"); return Result::Postponed; }
        mod::Log("UpdateCheck: fetch failed (%s)", error.c_str());
        return Result::CheckFailed;
    }
    if (!isNewer)
    {
        mod::Log("UpdateCheck: up to date (running %s)", netplay::build_info::kVersion);
        return Result::UpToDate;
    }
    const std::string tag = NormalizeTag(release.version);
    if (!IsSafeTag(tag))
    {
        mod::Log("UpdateCheck: ignoring unexpected version format");
        return Result::UpToDate;
    }
    bool newer = false;
    bool available = false;
    {
        ScopedLock guard(g_lock);
        g_latest = tag;
        RecomputeAvailabilityLocked();
        newer = g_availability.load() != ReleaseAvailability::NoNewerRelease;
        available = g_availability.load() == ReleaseAvailability::NewerAvailable;
    }
    mod::Log("UpdateCheck: release %s, running %s -> %s%s",
             tag.c_str(),
             netplay::build_info::kVersion,
             newer ? "update available" : "up to date",
             (newer && !available) ? " (already acknowledged)" : "");
    if (!newer || !netplay::mod_settings::IsAutoUpdateEnabled())
    {
        if (newer) { mod::Log("UpdateCheck: AutoUpdate=0; not downloading"); }
        return Result::UpToDate;
    }
    const std::wstring dllPath = ModulePathW();
    if (dllPath.empty())
    {
        mod::Log("UpdateCheck: cannot find the DLL path; not downloading");
        return Result::InstallFailed;
    }
    if (!ranked::modupdate::Install(FetchUrl, release, dllPath, &error))
    {
        if (IsBusy()) { mod::Log("UpdateCheck: a match began - the download of %s is put off", tag.c_str()); return Result::Postponed; }
        mod::Log("UpdateCheck: install failed (%s)", error.c_str());
        return Result::InstallFailed;
    }
    {
        ScopedLock guard(g_lock);
        g_installed = tag;
    }
    mod::Log("UpdateCheck: installed %s; it takes effect the next time the game starts", tag.c_str());
    return Result::Installed;
}

void FinishCheck(Result result)
{
    ScopedLock guard(g_lock);
    g_schedule.Finish(result, ScheduleNow());
}

DWORD WINAPI WorkerThreadProc(LPVOID)
{
    FinishCheck(CheckOnce());
    return 0;
}

// Once per run, before the first check.
void PrepareFirstCheck()
{
    {
        ScopedLock guard(g_lock);
        g_acknowledged = ReadAcknowledgedFromDisk();
    }
    const std::wstring dllPath = ModulePathW();
    if (!dllPath.empty())
    {
        ranked::modupdate::CleanupLeftovers(dllPath);      // the ".old" left by the previous update
    }
}
}

void Tick(bool busy)
{
    g_busy = busy;
    {
        ScopedLock guard(g_lock);
        if (!g_schedule.TryStart(ScheduleNow(), busy)) { return; }
    }
    if (netplay::build_info::IsTestBuild())
    {
        // A test build must not be replaced by a public release (the two were mixed up more than once). The version comparison is untouched.
        mod::Log("UpdateCheck: TEST BUILD (%s, running %s) - not checking and never replaced by a release", netplay::build_info::BuildLabel(), netplay::build_info::kVersion);
        ScopedLock guard(g_lock);
        g_schedule.done = true;
        g_schedule.running = false;
        return;
    }
    if (!netplay::mod_settings::IsUpdateCheckEnabled())
    {
        mod::Log("UpdateCheck: disabled (CheckForUpdates=0)");
        FinishCheck(Result::UpToDate);
        return;
    }
    static bool s_prepared = false;      // only one check runs at a time, so this needs no lock
    if (!s_prepared) { s_prepared = true; PrepareFirstCheck(); }
    HANDLE thread = CreateThread(nullptr, 0, WorkerThreadProc, nullptr, 0, nullptr);
    if (thread == nullptr)
    {
        mod::Log("UpdateCheck: worker thread creation failed (%lu)",
                 static_cast<unsigned long>(GetLastError()));
        FinishCheck(Result::CheckFailed);
        return;
    }
    CloseHandle(thread);
}

std::string LatestVersion()
{
    ScopedLock guard(g_lock);
    return g_latest;
}

bool HasNewerRelease()
{
    return g_availability.load() != ReleaseAvailability::NoNewerRelease;
}

bool IsUpdateAvailable()
{
    return g_availability.load() == ReleaseAvailability::NewerAvailable;
}

const char* BadgeText()
{
    return IsUpdateAvailable() ? "[!]" : "";
}

void AcknowledgeLatest()
{
    if (!IsUpdateAvailable())
    {
        return;
    }
    std::string latest;
    {
        ScopedLock guard(g_lock);
        latest = g_latest;
        g_acknowledged = latest;
        RecomputeAvailabilityLocked();
    }
    if (!WriteAcknowledgedToDisk(latest))
    {
        mod::Log("UpdateCheck: could not persist acknowledgement of %s", latest.c_str());
    }
    else
    {
        mod::Log("UpdateCheck: acknowledged %s (badge hidden until a newer release)",
                 latest.c_str());
    }
}

const char* ReleasesPageUrl()
{
    return "";      // the rank mod has no public releases page; updates come from the rank server
}

bool OpenReleasesPage()
{
    return false;
}

bool IsUpdateInstalled()
{
    ScopedLock guard(g_lock);
    return !g_installed.empty();
}

std::string InstalledVersion()
{
    ScopedLock guard(g_lock);
    return g_installed;
}

// The sentence has a "%s" for the version, so it can be translated (Tr) as a fixed string.
const char* StatusFormat()
{
    return IsUpdateInstalled()
        ? "Version %s was installed. Restart the game to use it."
        : "Version %s is available.";
}

std::string StatusVersion()
{
    ScopedLock guard(g_lock);
    return !g_installed.empty() ? g_installed : g_latest;
}
}
