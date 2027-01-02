#include "netplay/core/panel_hotkey.h"
#include "netplay/core/self_image.h"
#include "netplay/core/ranked_match.h"

#include "logger.h"
#include "netplay/bridge/session_bridge.h"
#include "netplay/bridge/netplay_state_export.h"
#include "ranked/between_sync.h"
#include "ranked/custom_invite.h"
#include "ranked/sync_check.h"
#include "ranked/session_end.h"
#include "ranked/ranked_guard.h"
#include "netplay/bridge/async_hosting.h"
#include "netplay/bridge/frontend_return.h"
#include "netplay/bridge/gameplay_exit_recovery.h"
#include "ranked/exit_safe_thread.h"
#include "ranked/result_gate.h"
#include "netplay/core/key_ini.h"
#include "ranked/rank_api.h"
#include "ranked/udp_bridge.h"
#include "ranked/mod_updater.h"
#include "ranked/ini_restore.h"
#include "netplay/core/mod_settings.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace netplay::ranked_match
{
namespace
{
using netplay::bridge::NetbridgePhase;
using netplay::bridge::NetbridgeRole;

// 試験用: ゲームに頼む待ち受けのポートだけを変える（橋と判定は 10800 のまま）。「ゲームが 10800 以外で待ち受けた」環境を、1台で作る。
uint16_t HostStartPort();
constexpr uint16_t kRevivalPort = 10800;   // host: the game listens here
constexpr uint16_t kBridgePort = 10801;    // guest: the game connects here (our local bridge)
constexpr int kPunchTimeoutMs = 5000;   // direct (hole-punch) attempt; relay after this. Was 12 s, which looked like a hang to the waiting guest
uint16_t HostStartPort()
{
    const char* e = std::getenv("EFZ_RANK_TEST_HOST_START_PORT");
    const int v = e != nullptr ? std::atoi(e) : 0;
    return (v > 1024 && v < 65536) ? static_cast<uint16_t>(v) : kRevivalPort;
}
constexpr int kHostReadyWaitMs = 30000;
constexpr int kHandshakeTimeoutMs = 90000;
constexpr int kFinishWaitMs = 20000;
constexpr int kReadyBroadcastMs = 40000;

enum class State { Idle, Linking, HostWaitListener, Handshake, Playing, Finishing, Done };

struct Driver
{
    State state = State::Idle;
    Params params;
    ranked::UdpBridge* bridge = nullptr;
    ranked::ExitSafeThread linker;    // 終了時に待っていなくても、落ちない入れ物（exit_safe_thread.h）
    std::atomic<int> linkResult{0};   // 0 running, 1 ok, 2 failed
    std::atomic<bool> autoConfirm{false};
    uint32_t stateTick = 0;           // GetTickCount at state entry
    uint32_t startCallTick = 0;       // when this match asked the game to start its session
    uint32_t lastReadyTick = 0;
    uint32_t lastStatsTick = 0;       // 診断ログ: 1秒に1回
    uint32_t portMismatchTick = 0;    // host: 待ち受けが、ヘルパーのものなのに、10800 以外で開いているのが見え始めた時刻（0: 見えていない）
    uint16_t portMismatchPort = 0;    // host: そのとき見えたポート
    uint32_t readyStartTick = 0;
    bool connectedEvent = false;
    bool abortEvent = false;
    std::string abortReason;
    std::string abortDetail;
    std::string linkDetail;
    int reportedHost = 0;
    int reportedGuest = 0;
    uint32_t peerLeftTick = 0;        // 相手が「やめる」を選んで、接続が切れた時刻
    int liveScreen = -1;              // 対戦がつながっている間に、最後に見た画面（切れたときの記録用）
    int64_t endHeardAgoMs = -1;       // 切れたと分かったときに、相手の MOD から最後に届いてから何 ms か
    ranked::BetweenSync between;      // 1本ごとの「続ける／やめる」
    ranked::SyncCheck sync;           // 対戦画面で、両側の「何本目・役割・キャラ」を突き合わせる（同期ズレの検知）
    uint32_t lastSyncTick = 0;        // 判定は、0.5 秒に 1 回
    uint32_t lastGameSendTick = 0;    // 報告は、1 秒に 1 回
    uint32_t lastPeerGameSeen = 0;
    uint32_t battleSinceTick = 0;     // 対戦画面に入った時刻（相手が報告してこないことを、ログに残すため）
    int loggedConfirmedGame = 0;
    bool loggedSilentPeer = false;
    uint16_t bridgePortBound = 0;
    uint32_t lastHelloTick = 0;
    int askRound = 0;                 // リザルト画面が出しだい聞く本数（0 = 無い）
    uint32_t askTick = 0;
    uint32_t releaseTick = 0;         // 2人とも「続ける」: リザルト画面を閉じ始めた時刻（0 = していない）
    uint32_t pressTick = 0;
    uint32_t finalWaitTick = 0;       // 決着後: リザルト画面が出るのを、待ち始めた時刻
};

Driver g;
std::atomic<int> g_pendingPosts{0};

// リザルト画面を残す仕組み。g_gate は、ゲームの入力の更新（ゲームのスレッド）だけが触る。ほかは、写しを見る
ranked::ResultGate g_gate;
std::atomic<bool> g_gateArmed{false}, g_gateHeld{false}, g_askOpen{false}, g_releasing{false}, g_previewReleased{false};
std::atomic<bool> g_finalOpen{false}, g_finalDone{false}, g_finalLost{false}, g_finalHeldSeen{false};
std::atomic<uint32_t> g_lastNativeFrameTick{0};   // ゲーム自身の更新（入力の更新）が、最後に来た時刻
std::atomic<bool> g_stallFreeze{false};
std::atomic<bool> g_leaveBoxMask{false};      // キャラ選択の「対戦をやめる」の窓が開いている
std::atomic<bool> g_soloHold{false};         // 相手が対応していない（ランチャー・古い版）: 対戦が終わったリザルト画面を、この側だけで残す
std::atomic<int> g_soloFrames{0}, g_lastScreen{-1};
std::atomic<uint32_t> g_peerGoneTick{0};      // 相手のゲームが居なくなったと、フレームのフックが知らせた時刻（0 = まだ）   // 決着後のリザルト画面を残している / もう戻ってよい
std::atomic<int> g_gateFrames{0};
std::atomic<int> g_peerGoneSignals{0};        // そのとき見えた合図（ranked::SessionEndSignal の和）。記録用
constexpr int kAskFromFrame = 45;     // リザルト画面が出てから、確認を出すまで（勝った側の絵が、出そろってから）

void ClearGate()
{
    g_gateArmed = false;
    g_askOpen = false;
    g_releasing = false;
    g_finalOpen = false;
    g_finalDone = false;
    g_finalLost = false;
    g_finalHeldSeen = false;
    g_peerGoneTick = 0;
    g_peerGoneSignals = 0;
    g_soloHold = false;
    g_soloFrames = 0;
    g_stallFreeze = false;
    g_leaveBoxMask = false;
    netplay::key_ini::MaskLocalInput(false);
}

uint32_t Now() { return GetTickCount(); }

// Driver は、スレッドと atomic を持つため、代入できない。項目を、ひとつずつ戻す（スレッドは、End() で、すでに待ち終えている）。
void ResetDriver()
{
    g.state = State::Idle;
    g.params = Params();
    g.bridge = nullptr;
    g.linkResult = 0;
    g.linkDetail.clear();
    g.autoConfirm = false;
    g.stateTick = 0;
    g.startCallTick = 0;
    g.lastReadyTick = 0;
    g.lastStatsTick = 0;
    g.portMismatchTick = 0;
    g.portMismatchPort = 0;
    g.readyStartTick = 0;
    g.connectedEvent = false;
    g.abortEvent = false;
    g.abortReason.clear();
    g.abortDetail.clear();
    g.reportedHost = 0;
    g.reportedGuest = 0;
    g.between.Reset();
    g.sync.Reset();
    g.lastSyncTick = 0;
    g.lastGameSendTick = 0;
    g.lastPeerGameSeen = 0;
    g.battleSinceTick = 0;
    g.loggedConfirmedGame = 0;
    g.loggedSilentPeer = false;
    g.peerLeftTick = 0;
    g.liveScreen = -1;
    g.endHeardAgoMs = -1;
    g.bridgePortBound = 0;
    g.lastHelloTick = 0;
    g.askRound = 0;
    g.askTick = 0;
    g.releaseTick = 0;
    g.pressTick = 0;
    g.finalWaitTick = 0;
    ClearGate();
}

void SetState(State s)
{
    g.state = s;
    g.stateTick = Now();
}

void JoinLinker()
{
    if (g.linker.joinable()) { g.linker.join(); }
}

uint8_t Peek45(uintptr_t ctx)
{
    if (ctx == 0) { return 255; }
    __try { return *reinterpret_cast<const volatile uint8_t*>(ctx + 45); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 254; }
}

bool ProcessAlive(uint32_t pid)
{
    if (pid == 0) { return false; }
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (h == nullptr) { return false; }
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

// One line about the state this PC is in (diagnosis: what is left over after a failed match, and what the next one starts from).
// No names, addresses or tokens.
void LogMatchState(const char* when)
{
    namespace fr = netplay::bridge::frontend_return;
    const auto st = netplay::bridge::GetStatus();
    const fr::FrontendContext ctx = fr::CaptureFrontendContext();
    mod::Log("ranked_match: state[%s] role=%s driver=%d link=%d bridge=%d revival phase=%d role=%d helperAlive=%d sessionActive=%d screen=%u mode=%u exit45 select=%u battle=%u result=%u frontReturn=%s pending=%d",
        when != nullptr ? when : "", g.params.role.empty() ? "-" : g.params.role.c_str(), static_cast<int>(g.state), g.linkResult.load(),
        g.bridge != nullptr ? 1 : 0, st.phase, st.role, ProcessAlive(st.processId) ? 1 : 0, ctx.netplaySessionActive ? 1 : 0,
        static_cast<unsigned>(ctx.rawScreen), static_cast<unsigned>(ctx.gameModeRaw),
        static_cast<unsigned>(Peek45(ctx.charselectContext)), static_cast<unsigned>(Peek45(ctx.battleContext)), static_cast<unsigned>(Peek45(ctx.resultContext)),
        fr::CurrentStateName(), fr::HasPendingReturn() ? 1 : 0);
}

// 診断: ホストの待ち受けが始まらなかったときに、ログへ残す（原因を、あとから絞るため）。個人情報・IP は出さない。
// UDP ポートを持っているプロセスの PID（iphlpapi を、実行時に読む: ビルドの設定を増やさない）。見つからなければ 0、調べられなければ -1。
long UdpPortOwnerPid(uint16_t port)
{
    HMODULE ip = LoadLibraryA("iphlpapi.dll");
    if (ip == nullptr) { return -1; }
    using Fn = DWORD(WINAPI*)(PVOID, PDWORD, BOOL, ULONG, int, ULONG);
    const Fn fn = reinterpret_cast<Fn>(GetProcAddress(ip, "GetExtendedUdpTable"));
    long owner = -1;
    if (fn != nullptr)
    {
        DWORD size = 0;
        fn(nullptr, &size, FALSE, 2 /*AF_INET*/, 1 /*UDP_TABLE_OWNER_PID*/, 0);
        std::string buf(size + 4096, '\0');
        size = static_cast<DWORD>(buf.size());
        if (fn(&buf[0], &size, FALSE, 2, 1, 0) == NO_ERROR)
        {
            struct Row { DWORD localAddr; DWORD localPort; DWORD pid; };
            const DWORD count = *reinterpret_cast<const DWORD*>(buf.data());
            const Row* rows = reinterpret_cast<const Row*>(buf.data() + sizeof(DWORD));
            owner = 0;
            for (DWORD i = 0; i < count; ++i)
            {
                const uint16_t lp = static_cast<uint16_t>(((rows[i].localPort & 0xFF) << 8) | ((rows[i].localPort >> 8) & 0xFF));
                if (lp == port) { owner = static_cast<long>(rows[i].pid); break; }
            }
        }
    }
    FreeLibrary(ip);
    return owner;
}

// efz.exe と EfzRevival.exe が、いくつ動いているか（前の対戦のヘルパーが残っていないかを見る）。
void CountGameProcesses(int* efz, int* revival)
{
    *efz = 0; *revival = 0;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { return; }
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do
        {
            if (_wcsicmp(pe.szExeFile, L"efz.exe") == 0) { ++*efz; }
            else if (_wcsicmp(pe.szExeFile, L"EfzRevival.exe") == 0) { ++*revival; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

// 待ち受けが、30秒たっても始まらなかった: 状態をログに残して、サーバーへ送る理由（小文字・数字・_ だけ、40文字まで）を返す。
std::string DescribeHostListenerTimeout(const netplay::bridge::HostListenerObservation& obs, uint32_t waitedMs)
{
    const auto st = netplay::bridge::GetStatus();
    const bool starting = netplay::bridge::IsSessionStartInProgress();
    const long udpOwner = UdpPortOwnerPid(kRevivalPort);
    int efz = 0, revival = 0;
    CountGameProcesses(&efz, &revival);
    std::string detail = "host_listener_no_line";
    if (ranked::StartFailedAfter(st.phase, st.phaseTick, g.startCallTick)) { detail = "host_start_failed"; }   // a Failed of THIS start (one left over from an earlier attempt does not count)
    else if (starting) { detail = "host_listener_starting"; }
    else if (obs.available && !obs.processMatches) { detail = "host_listener_pid_mismatch"; }
    else if (obs.available && !obs.portMatches) { detail = ranked::HostPortMismatchDetail(obs.port); }   // with the port that was seen
    mod::Log("ranked_match: host listener did not start (%s): waited=%lu ms phase=%s err='%s' consoleErr='%s' startInProgress=%d statusPid=%u "
             "| observed available=%d serial=%u pid=%u expectedPidKnown=%d pidMatches=%d port=%u portMatches=%d "
             "| udp port %u owner pid=%ld (this process %lu) | efz.exe=%d EfzRevival.exe=%d",
             detail.c_str(), static_cast<unsigned long>(waitedMs), netplay::bridge::PhaseToString(static_cast<NetbridgePhase>(st.phase)), st.errorMsg, st.consoleErrorText,
             starting ? 1 : 0, static_cast<unsigned>(st.processId),
             obs.available ? 1 : 0, static_cast<unsigned>(obs.serial), static_cast<unsigned>(obs.processId), obs.expectedProcessKnown ? 1 : 0, obs.processMatches ? 1 : 0,
             static_cast<unsigned>(obs.port), obs.portMatches ? 1 : 0,
             static_cast<unsigned>(kRevivalPort), udpOwner, static_cast<unsigned long>(GetCurrentProcessId()), efz, revival);
    return detail;
}

// 開始できなかった理由の符号（サーバーのログに残る）
std::string StartFailReason(const netplay::bridge::NetbridgeStatus& st, bool failedNow)
{
    const bool console = st.consoleErrorText[0] != 0 && std::strcmp(st.errorMsg, st.consoleErrorText) == 0;
    return ranked::StartFailDetail(failedNow, st.errorMsg, console, netplay::bridge::LastHelperSpawnError());
}

// 対戦中に接続が終わったときの理由（サーバーのログに残る。見分けるための記録で、終わり方は変えない）
std::string SessionEndReason(const netplay::bridge::NetbridgeStatus& st, bool held)
{
    ranked::SessionEndInfo e;
    e.held = held;
    e.screen = g.liveScreen;
    e.signals = g_peerGoneSignals.load();
    const char* origin = netplay::bridge::recovery::CurrentGameplayExitRecoveryOrigin();
    e.origin = origin != nullptr ? origin : "";
    e.text = st.consoleErrorText;
    if (e.text.empty() && e.origin.find("console_error") != std::string::npos) { e.text = st.errorMsg; }   // 後始末で、先に消えていることがある
    e.heardAgoMs = g.endHeardAgoMs;
    e.heardAgoEndMs = g.bridge != nullptr ? g.bridge->PeerModAgoMs() : -1;
    e.round = g.between.Round();
    e.mine = g.between.Mine();
    e.peer = g.between.Peer();
    const std::string detail = ranked::SessionEndDetail(e);
    mod::Log("ranked_match: session ended during the match: %s (phase=%d signals=%d origin=%s heard=%lldms/%lldms)", detail.c_str(), st.phase, e.signals,
        e.origin.empty() ? "-" : e.origin.c_str(), static_cast<long long>(e.heardAgoMs), static_cast<long long>(e.heardAgoEndMs));
    return detail;
}

void RaiseAbort(const char* reason, const char* log)
{
    mod::Log("ranked_match: abort (%s) reason=%s", log, reason);
    LogMatchState("abort");
    g.abortEvent = true;
    g.abortReason = reason;
    g.abortDetail = log;
    SetState(State::Done);
}

// この DLL の版（ファイルの SHA-256 の先頭12桁）。相手へ伝えて、互いのログに残す（「相手の PC が、どの版か」を、あとで確かめられるように）
std::string g_selfBuild;
std::atomic<bool> g_selfBuildReady{false}, g_peerBuildLogged{false};

void ComputeSelfBuild()
{
    if (g_selfBuildReady.load()) { return; }
    std::string tag;
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&ComputeSelfBuild), &self))
    {
        HANDLE f = netplay::self_image::OpenRunningFile(self, nullptr);   // 更新でファイルが入れ替わっていても、動いている版のほう
        if (f != INVALID_HANDLE_VALUE)
        {
            std::string data;
            char buf[65536];
            DWORD n = 0;
            while (ReadFile(f, buf, sizeof(buf), &n, nullptr) && n > 0 && data.size() < 128u * 1024u * 1024u) { data.append(buf, n); }
            CloseHandle(f);
            if (!data.empty()) { tag = ranked::modupdate::Sha256Hex(data).substr(0, 12); }
        }
    }
    g_selfBuild = tag;
    g_selfBuildReady = true;
    mod::Log("ranked_match: this build = %s", tag.empty() ? "(unknown)" : tag.c_str());
}

void LinkWorker()
{
    ComputeSelfBuild();   // ワーカーのスレッドで（ファイルを読むので、ゲームのスレッドでは、しない）
    g_peerBuildLogged = false;
    const bool host = g.params.role == "host";
    std::string err;
    uint16_t bound = 0;
    if (!g.bridge->StartLocal(host, kRevivalPort, kBridgePort, &bound, &err))
    {
        mod::Log("ranked_match: local bridge failed: %s", err.c_str());
        g.linkDetail = "local_bridge_failed";
        g.linkResult = 2;
        return;
    }
    g.bridgePortBound = bound;
    ranked::UdpAddr peer;
    const bool havePeer = !g.params.peerHost.empty() && g.params.peerPort > 0;
    if (havePeer) { peer = {g.params.peerHost, static_cast<uint16_t>(g.params.peerPort)}; }
    const ranked::UdpAddr server{g.params.udpHost, static_cast<uint16_t>(g.params.udpPort)};
    const DWORD linkStartMs = GetTickCount();
    mod::Log("ranked_match: linking as %s (peer endpoint %s, forceRelay=%d)", host ? "host" : "guest", havePeer ? "known" : "unknown", g.params.forceRelay ? 1 : 0);
    const ranked::RouteKind route = g.bridge->ConnectPeer(havePeer ? &peer : nullptr, server, g.params.relayKey,
        kPunchTimeoutMs, g.params.forceRelay);
    mod::Log("ranked_match: route=%s after %lu ms", route == ranked::RouteKind::Direct ? "direct" : route == ranked::RouteKind::Relay ? "relay" : "failed",
        static_cast<unsigned long>(GetTickCount() - linkStartMs));
    if (route == ranked::RouteKind::Failed)
    {
        // 中継の登録に、サーバーから返事（K）が来なかった。受け取ったパケットの数（ctl=）が0なら、サーバーからは何も届いていない。
        mod::Log("ranked_match: link failed - %s", g.bridge->DescribeStats().c_str());
        g.linkDetail = host ? "link_failed_host" : "link_failed_guest";
        g.linkResult = 2;
        return;
    }
    if (!host)
    {
        // The guest connects to the game only after the host's game is listening (connecting earlier times out).
        const bool ready = g.bridge->WaitReady(35000);
        mod::Log("ranked_match: host ready signal=%d", ready ? 1 : 0);
    }
    g.linkResult = 1;
}

// エンジン内のキャラID → サーバーに送るキャラ名（バトルログの表記）。分からなければ空
std::string CharNameForEngineId(uint8_t id)
{
    switch (id)
    {
    case 0:  return "Rumi";
    case 1:  return "Ayu";
    case 2:  return "Mai";
    case 3:  return "Makoto";
    case 4:  return "Akane";
    case 5:  return "Mayu";
    case 6:  return "Nagamori";
    case 7:  return "Misaki";
    case 8:  return "Shiori";
    case 9:  return "Sayuri";
    case 10: return "Nayuki (Sleepy)";
    case 11: return "Mio";
    case 12: return "Doppel";
    case 13: return "Kaori";
    case 14: return "Ikumi";
    case 15: return "Mishio";
    case 16: return "Akiko";
    case 17: return "Nayuki (Awake)";
    case 18: return "Unknown";
    case 19: return "Kanna";
    case 20: return "Kano";
    case 21: return "Minagi";
    case 22: return "Nayuki (Sleepy)";
    case 23: return "Misuzu";
    default: return std::string();
    }
}

void PostGame(std::string serverUrl, std::string token, std::string matchId, int gameNo, std::string winner)
{
    uint8_t p1 = 0xFF, p2 = 0xFF;
    netplay::bridge::state_export::GetLastLockedCharIds(&p1, &p2);   // P1 = ホスト、P2 = ゲスト
    const std::string hostChar = CharNameForEngineId(p1), guestChar = CharNameForEngineId(p2);
    mod::Log("ranked_match: game %d chars host=%u guest=%u", gameNo, static_cast<unsigned>(p1), static_cast<unsigned>(p2));
    ++g_pendingPosts;
    std::thread([=]()
    {
        std::string err;
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            if (ranked::PostGameResult(serverUrl, token, matchId, gameNo, winner, &err, hostChar, guestChar))
            {
                mod::Log("ranked_match: reported game %d winner=%s", gameNo, winner.c_str());
                --g_pendingPosts;
                return;
            }
            Sleep(1500 * (attempt + 1));
        }
        mod::Log("ranked_match: report failed game %d: %s", gameNo, err.c_str());
        --g_pendingPosts;
    }).detach();
}
}

void Begin(ranked::UdpBridge* bridge, const Params& params)
{
    End("begin");
    ResetDriver();
    // A match that begins must not report characters left from an earlier one; log what the select screen holds first.
    netplay::bridge::state_export::LogCharSelectLeftover("match begin");
    netplay::bridge::state_export::ClearLastLockedCharIds("match begin");
    g.params = params;
    g.bridge = bridge;
    netplay::bridge::SetRankedMatchBusy(true);   // from here on, the NETPLAY menu may not start a session of its own
    LogMatchState("begin");
    {
        // A session left from the NETPLAY menu (a HOST opened before this match was found) would block ours ("Session already active"): cancel it first.
        const auto st0 = netplay::bridge::GetStatus();
        if (netplay::bridge::async_host::IsActive())
        {
            mod::Log("ranked_match: a hosting from the NETPLAY menu is still open - cancelling it before this match");
            netplay::bridge::async_host::RequestCancel("ranked_match_begin_leftover");
        }
        else if (st0.phase == static_cast<int>(NetbridgePhase::Connecting) || st0.phase == static_cast<int>(NetbridgePhase::DelaySetup)
            || st0.phase == static_cast<int>(NetbridgePhase::Connected) || st0.phase == static_cast<int>(NetbridgePhase::Failed))
        {
            mod::Log("ranked_match: a session from the NETPLAY menu is still there (phase=%d) - cancelling it before this match", st0.phase);
            netplay::bridge::CancelSession("ranked_match_begin_leftover");
        }
    }
    mod::Log("ranked_match: begin role=%s peer=%s", params.role.c_str(), params.peerHost.empty() ? "none" : "given");
    SetState(State::Linking);
    g.linker = std::thread(LinkWorker);
}

bool Active()
{
    return g.state != State::Idle && g.state != State::Done;
}

bool BetweenGames()
{
    return g.state == State::Playing && g.between.IsOpen();
}

bool OpponentCannotAsk()
{
    // つながってから 5 秒は、相手が対応しているかの知らせを待つ
    return g.state == State::Playing && g.params.custom && !g_gateArmed.load() && Now() - g.stateTick >= 5000u;
}
void MaskForLeaveBox(bool on) { g_leaveBoxMask = on; }

int BetweenRound() { return g.between.Round(); }
int BetweenSecondsLeft() { return BetweenGames() ? g.between.SecondsLeft(Now()) : 0; }
int BetweenMsLeft() { return BetweenGames() ? g.between.MsLeft(Now()) : 0; }
int GamesToWin() { static const int n = netplay::panel_hotkey::LoadGamesToWin(); return n; }
int BetweenMine() { return g.between.Mine(); }
int BetweenPeer() { return g.between.Peer(); }
int BetweenSinceMineMs() { return static_cast<int>(g.between.SinceMineMs(Now())); }
bool ResultsPosted() { return g_pendingPosts.load() == 0; }

bool ResultFrame(int screen, bool preview, bool nativeFrame)
{
    g_lastScreen = screen;
    if (nativeFrame) { const uint32_t t = Now(); g_lastNativeFrameTick = t == 0 ? 1 : t; }
    const bool was = g_gate.Held();
    bool clear = g_gate.OnFrame(screen, preview || g_gateArmed.load());
    bool held = g_gate.Held();
    if (held && !was) { g_previewReleased = false; }
    int frames = held ? g_gate.Frames() : 0;
    if (!preview && !held && screen == ranked::ResultGate::kResultScreen)
    {
        // 相手が対応していない: リザルト画面は、ボタンひとつで、2フレームで閉じることがある。決着を、その場で確かめる（100ms ごとの進行を、待たない）
        if (g.state == State::Playing && !g_soloHold.load()) { Tick(); }
        if (!g_soloHold.load() && !g_gateArmed.load() && g.state == State::Finishing && g_finalOpen.load() && !g_finalDone.load())
        {
            g_soloHold = true;   // 対戦が終わっていて、相手が対応していない: この側だけで、リザルト画面を残す
            g_soloFrames = 0;
            mod::Log("ranked_match: opponent without result-screen support - holding the result screen on this side only");
        }
        if (g_soloHold.load())
        {
            held = true;
            clear = true;   // この側だけ、ボタンを無視する（対戦は終わっている）
            frames = g_soloFrames.fetch_add(1) + 1;
        }
    }
    g_gateHeld = held;
    g_gateFrames = frames;
    // この PC の入力を止める: リザルト画面の始めと、答えを待つ間（決着後のカードも含む）
    const bool asking = g_askOpen.load() || g_finalOpen.load() || g_releasing.load() || (preview && held && !g_previewReleased.load());
    netplay::key_ini::MaskLocalInput(g_gate.InGuard() || asking || g_leaveBoxMask.load());
    return clear;
}

bool ResultHeld() { return g_gateHeld.load() && g_gateFrames.load() >= kAskFromFrame; }
bool HoldResultScreen()
{
    return (g_gateHeld.load() || g_soloHold.load()) && !g_finalDone.load() && (g.state == State::Playing || (g.state == State::Finishing && g_finalOpen.load()));
}
bool ResultScreenOn() { return g_gateHeld.load(); }
bool FinalLost() { return g_finalLost.load(); }
// 対戦が終わって、最後のカード（「対戦をやめる」だけ）が出ているとき: 勝った側の絵が出そろったら、この側のゲームの更新を、自分から止める。
// 相手のゲームが、合図なしに止まる（ランチャーが、決着後に自分のゲームを一時停止する・相手の PC が固まる）と、こちらのゲームの更新は、
// 相手の入力待ちで止まり、カードの描画も操作も、一緒に止まってしまう。対戦は終わっているので、先に自分から止めて、自前の描画と入力に切り替える。
// ただし、ゲームが動いている間は、止めない（先に止めると、こんどは相手側の更新が、こちらの入力待ちで止まる）。
// 最後のカードが出ていて、ゲーム自身の更新が 0.7 秒来ていない（＝相手待ちで止まった）ときだけ、止める。一度止めたら、対戦が終わるまで、そのまま。
bool SoloFreezeNow()
{
    if (g.state != State::Finishing || !g_finalOpen.load() || g_finalDone.load()) { return false; }
    if (g_stallFreeze.load()) { return true; }
    const uint32_t last = g_lastNativeFrameTick.load();
    if (last != 0 && Now() - last >= 700u)
    {
        g_stallFreeze = true;
        mod::Log("ranked_match: the game update has stalled with the final card up (opponent silent) - this side takes over drawing and input");
        return true;
    }
    return false;
}
void NotePeerGone(int signals)
{
    if (g_peerGoneTick.load() == 0) { g_peerGoneSignals = signals; const uint32_t t = Now(); g_peerGoneTick = t == 0 ? 1 : t; mod::Log("ranked_match: the opponent's game is gone - the result screen is held"); }
}
void ServerEnded()
{
    if (g.state != State::Playing) { return; }
    if (!g_gateHeld.load())
    {
        if (g_lastScreen.load() != ranked::ResultGate::kResultScreen) { return; }   // リザルト画面にいない（対戦の途中など）: これまでどおり、すぐ戻る
        g_soloHold = true;   // 相手が対応していないが、いまリザルト画面: この側だけで残す
        g_soloFrames = 0;
        mod::Log("ranked_match: opponent without result-screen support - holding it on this side only");
    }
    mod::Log("ranked_match: the server ended the match (%d-%d) - keeping the result screen with the final card", g.reportedHost, g.reportedGuest);
    g.between.Reset();
    g.askRound = 0;
    g_askOpen = false;
    g_releasing = false;
    g_finalDone = false;
    g_finalOpen = true;
    SetState(State::Finishing);
}
bool FinalOpen() { return g.state == State::Finishing && g_finalOpen.load() && !g_finalDone.load(); }
void FinalLeave() { g_finalDone = true; }
bool PreviewReleased() { return g_previewReleased.load(); }
void ReleasePreview()
{
    g_previewReleased = true;
    netplay::key_ini::PressLocalConfirm(60);
}

void BetweenChoose(bool quit)
{
    g.between.Choose(quit ? ranked::kBetweenQuit : ranked::kBetweenContinue, Now());
}

void BetweenScore(int* mine, int* theirs)
{
    const bool host = g.params.role == "host";
    if (mine != nullptr) { *mine = host ? g.reportedHost : g.reportedGuest; }
    if (theirs != nullptr) { *theirs = host ? g.reportedGuest : g.reportedHost; }
}

bool NeedsNetplayMenu()
{
    return g.state == State::HostWaitListener || g.state == State::Handshake;
}

bool AutoConfirmDelay()
{
    return g.autoConfirm.load();
}

Event Poll(std::string* abortReason, std::string* abortDetail)
{
    if (g.abortEvent)
    {
        g.abortEvent = false;
        if (abortReason != nullptr) { *abortReason = g.abortReason; }
        if (abortDetail != nullptr) { *abortDetail = g.abortDetail; }
        return Event::Abort;
    }
    if (g.connectedEvent)
    {
        g.connectedEvent = false;
        return Event::Connected;
    }
    return Event::None;
}

// EfzRevival.ini の [Network] Port / Address を、対戦の前の値へ戻すための控え。
void IniPaths(std::wstring* ini, std::wstring* side)
{
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    const size_t sl = dir.find_last_of(L"\\/");
    dir = (sl == std::wstring::npos) ? std::wstring() : dir.substr(0, sl + 1);
    *ini = dir + L"EfzRevival.ini";
    *side = dir + L"mods\\efz_rank_mod\\ini_backup.ini";
}

void SaveIniBeforeStart(bool host, unsigned port)
{
    std::wstring ini, side;
    IniPaths(&ini, &side);
    const std::wstring portText = std::to_wstring(port);
    std::wstring addr;
    for (const char* c = ranked::kGuestBridgeHost; *c != 0; ++c) { addr.push_back(static_cast<wchar_t>(*c)); }
    const bool ok = ranked::ini_restore::Save(ini, side, portText.c_str(), host ? nullptr : addr.c_str());
    mod::Log("ranked_match: ini backup saved=%d (role=%s port=%u)", ok ? 1 : 0, host ? "host" : "guest", port);
}

void RestoreIni(const char* when)
{
    std::wstring ini, side;
    IniPaths(&ini, &side);
    if (!ranked::ini_restore::Pending(side)) { return; }
    const netplay::mod_settings::ScopedIniWriteLock lock;
    if (!lock.Acquired()) { mod::Log("ranked_match: ini restore (%s) skipped - ini is busy, will retry", when); return; }
    const int r = ranked::ini_restore::Restore(ini, side);
    mod::Log("ranked_match: ini restore (%s) result=%d port now=%u", when, r,
             static_cast<unsigned>(GetPrivateProfileIntW(L"Network", L"Port", 0, ini.c_str())));
}

// 前回の異常終了などで控えが残っていたら、対戦をしていない間に戻す（戻せるまで、数秒おきに試す）。
// サーバーにつながっていなくても呼ばれる場所（毎フレーム）から呼ぶ。
void RestoreIniWhenIdle()
{
    if (g.state != State::Idle && g.state != State::Done) { return; }
    static uint32_t lastTry = 0;
    const uint32_t t = GetTickCount();
    if (lastTry == 0 || t - lastTry >= 3000) { lastTry = t == 0 ? 1 : t; RestoreIni("idle"); }
}

void Tick()
{
    if (g.state == State::Idle || g.state == State::Done) { return; }
    const uint32_t now = Now();
    const bool host = g.params.role == "host";

    switch (g.state)
    {
    case State::Linking:
    {
        const int r = g.linkResult.load();
        if (r == 0) { return; }
        JoinLinker();
        if (r == 2) { RaiseAbort("self", g.linkDetail.empty() ? "link_failed" : g.linkDetail.c_str()); return; }
        g.startCallTick = now == 0 ? 1 : now;
        bool started = false;
        SaveIniBeforeStart(host, host ? HostStartPort() : kBridgePort);
        {
            netplay::bridge::RankedStartScope ownStart;   // this is the ranked driver's own start (the guard refuses all others while a match is on)
            started = host
                ? netplay::bridge::StartSession(NetbridgeRole::Host, HostStartPort(), "", g.params.nickname.c_str())
                : netplay::bridge::StartSession(NetbridgeRole::Join, kBridgePort, ranked::kGuestBridgeHost, g.params.nickname.c_str());
        }
        if (!started)
        {
            const auto st = netplay::bridge::GetStatus();
            const bool failedNow = ranked::StartFailedAfter(st.phase, st.phaseTick, g.startCallTick);   // 古い失敗の文が残っているだけのことがある
            mod::Log("ranked_match: StartSession failed: %s (set by this start=%d)", st.errorMsg, failedNow ? 1 : 0);
            RaiseAbort("self", StartFailReason(st, failedNow).c_str());
            return;
        }
        if (host) { SetState(State::HostWaitListener); }
        else { SetState(State::Handshake); }
        return;
    }
    case State::HostWaitListener:
    {
        netplay::bridge::HostListenerObservation obs = {};
        const bool seen = netplay::bridge::GetHostListenerObservation(&obs);
        const bool listening = seen && ranked::HostListenerIsOurs(obs.available, obs.processMatches, obs.portMatches, obs.port, kRevivalPort);
        {
            // Our start failed after we asked for it (e.g. "Session already active"): do not wait for a listener that will never come.
            const auto stw = netplay::bridge::GetStatus();
            if (ranked::StartFailedAfter(stw.phase, stw.phaseTick, g.startCallTick))
            {
                mod::Log("ranked_match: the game could not start our session (%s)", stw.errorMsg);
                (void)DescribeHostListenerTimeout(obs, now - g.stateTick);   // the same diagnosis lines (bridge phase, observation, UDP 10800 owner, process counts); the detail below says why the start failed
                RaiseAbort("self", StartFailReason(stw, true).c_str());
                return;
            }
        }
        if (seen && obs.available && !listening && !ranked::HostListenerOnOtherPort(obs.available, obs.processMatches, obs.port, kRevivalPort) && now - g.lastStatsTick >= 3000u)
        {
            g.lastStatsTick = now;
            mod::Log("ranked_match: a listener on port %u is not ours (expected %u) - ignoring it", static_cast<unsigned>(obs.port), static_cast<unsigned>(kRevivalPort));
        }
        // The game's own helper (this start's process) is listening, but not on our port (e.g. 22223 instead of 10800). The listener itself works:
        // once it has stayed on that port for 1 s, point our bridge at it and go on (the peer and the relay never see this port).
        bool adopted = false;
        if (seen && !listening && ranked::HostListenerOnOtherPort(obs.available, obs.processMatches, obs.port, kRevivalPort))
        {
            if (g.portMismatchTick == 0 || g.portMismatchPort != obs.port) { g.portMismatchTick = now == 0 ? 1 : now; g.portMismatchPort = obs.port; }
            else if (now - g.portMismatchTick >= ranked::kOtherPortSettleMs && g.bridge != nullptr)
            {
                wchar_t exe[MAX_PATH] = {};
                GetModuleFileNameW(nullptr, exe, MAX_PATH);
                std::wstring ini(exe);
                const size_t sl = ini.find_last_of(L"\\/");
                ini = (sl == std::wstring::npos ? std::wstring() : ini.substr(0, sl + 1)) + L"EfzRevival.ini";
                const UINT iniPort = GetPrivateProfileIntW(L"Network", L"Port", 0, ini.c_str());
                mod::Log("ranked_match: the game listens on port %u, not on %u (EfzRevival.ini [Network] Port reads %u) - using that port for this match",
                         static_cast<unsigned>(obs.port), static_cast<unsigned>(kRevivalPort), iniPort);
                g.bridge->SetHostGamePort(obs.port);
                adopted = true;
            }
        }
        else { g.portMismatchTick = 0; }
        if (listening || adopted)
        {
            mod::Log("ranked_match: host game is listening");
            g.readyStartTick = now;
            g.lastReadyTick = 0;
            SetState(State::Handshake);
        }
        else if (now - g.stateTick > static_cast<uint32_t>(kHostReadyWaitMs))
        {
            RaiseAbort("self", DescribeHostListenerTimeout(obs, now - g.stateTick).c_str());
        }
        return;
    }
    case State::Handshake:
    {
        if (host && g.readyStartTick != 0 && now - g.readyStartTick < static_cast<uint32_t>(kReadyBroadcastMs)
            && now - g.lastReadyTick >= 500u)
        {
            g.lastReadyTick = now;
            g.bridge->SendReady();   // UDP can drop: repeat until the guest connects
        }
        const auto st = netplay::bridge::GetStatus();
        if (now - g.lastStatsTick >= 1000u && g.bridge != nullptr)
        {
            g.lastStatsTick = now;
            mod::Log("ranked_match: hs t=%ums phase=%d prompt=%d served=%d | udp %s",
                static_cast<unsigned>(now - g.stateTick), static_cast<int>(st.phase),
                static_cast<int>(st.delayPromptSerial), static_cast<int>(st.delayPromptServedSerial),
                g.bridge->DescribeStats().c_str());
        }
        if (st.delayPromptSerial > 0 && st.delayPromptSerial != st.delayPromptServedSerial)
        {
            g.autoConfirm = true;
        }
        const auto phase = static_cast<NetbridgePhase>(st.phase);
        if (phase == NetbridgePhase::Connected)
        {
            mod::Log("ranked_match: connected");
            g.autoConfirm = false;
            g.connectedEvent = true;
            SetState(State::Playing);
        }
        else if (phase == NetbridgePhase::Failed || phase == NetbridgePhase::SessionEnded)
        {
            const bool failedNow = ranked::StartFailedAfter(st.phase, st.phaseTick, g.startCallTick);
            mod::Log("ranked_match: failed while connecting: %s (set by this start=%d)", st.errorMsg, failedNow ? 1 : 0);
            const bool console = st.consoleErrorText[0] != 0 && std::strcmp(st.errorMsg, st.consoleErrorText) == 0;
            RaiseAbort("self", ranked::HandshakeFailDetail(failedNow, st.errorMsg, console, netplay::bridge::LastHelperSpawnError()).c_str());
        }
        else if (now - g.stateTick > static_cast<uint32_t>(kHandshakeTimeoutMs))
        {
            RaiseAbort("self", "handshake_timeout");
        }
        return;
    }
    case State::Playing:
    {
        const auto st = netplay::bridge::GetStatus();
        if (now - g.lastStatsTick >= 3000u)
        {
            g.lastStatsTick = now;
            mod::Log("ranked_match: playing phase=%d scoresValid=%d p1=%d p2=%d reported=%d/%d",
                static_cast<int>(st.phase), static_cast<int>(st.sessionScoresValid),
                static_cast<int>(st.sessionP1Wins), static_cast<int>(st.sessionP2Wins), g.reportedHost, g.reportedGuest);
            // Same line on both PCs: lets the two logs be compared (settings, delay, ping, latched characters).
            uint8_t lc1 = 0xFF, lc2 = 0xFF;
            netplay::bridge::state_export::GetLastLockedCharIds(&lc1, &lc2);
            mod::Log("ranked_match: sync-diag role=%s delay=%d ping=%d active=%d chars=%u/%u mode=%d sessionByte=%d syncReady=%d localInit=%d build=%s",
                g.params.role.c_str(), st.rollbackFrames, st.pingMs, st.activePlayer,
                static_cast<unsigned>(lc1), static_cast<unsigned>(lc2), st.syncGameMode, st.syncSessionByte,
                st.vsHumanSyncReady, st.localInitApplied, g_selfBuild.empty() ? "?" : g_selfBuild.c_str());
        }
        if (st.sessionScoresValid != 0)
        {
            const int p1 = st.sessionP1Wins;   // P1 is the host
            const int p2 = st.sessionP2Wins;
            const int reportedBefore = g.reportedHost + g.reportedGuest;
            const ranked::MatchRules rules = ranked::MatchRules::For(g.params.custom, GamesToWin());   // 既定 2 本先取。テスト用に ini で 1 にできる
            while (g.reportedHost < p1 && rules.CanReport(g.reportedHost + g.reportedGuest))
            {
                ++g.reportedHost;
                PostGame(g.params.serverUrl, g.params.token, g.params.matchId, g.reportedHost + g.reportedGuest, "host");
            }
            while (g.reportedGuest < p2 && rules.CanReport(g.reportedHost + g.reportedGuest))
            {
                ++g.reportedGuest;
                PostGame(g.params.serverUrl, g.params.token, g.params.matchId, g.reportedHost + g.reportedGuest, "guest");
            }
            if (rules.Decided(g.reportedHost, g.reportedGuest))
            {
                g.between.Reset();
                g_askOpen = false;
                g_finalDone = false;
                // 決着後のカードは、必ず出す。勝ち数が、リザルト画面より先に変わる PC もあるので、画面が出るのを待つ（Finishing の中で、6 秒まで）。
                // 相手が対応していないとき（ランチャー・古い版）は、リザルト画面が出たところで、この側だけで残す（ResultFrame）
                g_finalOpen = true;
                g_finalHeldSeen = g_gateHeld.load();
                mod::Log("ranked_match: decided (%d-%d) - final card (result screen held=%d armed=%d)", g.reportedHost, g.reportedGuest, g_gateHeld.load() ? 1 : 0, g_gateArmed.load() ? 1 : 0);
                SetState(State::Finishing);   // match.result arrives from the server; End() is called by the caller then
                return;
            }
            if (g.reportedHost + g.reportedGuest > reportedBefore)
            {
                g.askRound = g.reportedHost + g.reportedGuest;   // 1本が終わって、試合は続く: リザルト画面で、「続ける／やめる」を聞く
                g.askTick = now;
                mod::Log("ranked_match: game finished (%d-%d) - opponent support=%d result screen held=%d", g.reportedHost, g.reportedGuest,
                    g.bridge != nullptr ? g.bridge->PeerHello() : -1, g_gateHeld.load() ? 1 : 0);
            }
        }
        if (g.bridge != nullptr)
        {
            // Sync check: on the battle screen, both sides tell each other which game this is, their role and the characters they see.
            // Only a mismatch that stays the same for several seconds (and only when both values are known and fresh) ends the match.
            {
                namespace fr = netplay::bridge::frontend_return;
                const bool onBattle = fr::CaptureFrontendContext().screen == fr::ScreenId::Battle;
                if (!onBattle) { g.battleSinceTick = 0; }
                else if (g.battleSinceTick == 0) { g.battleSinceTick = now == 0 ? 1 : now; }
                const int gameNo = std::min(g.reportedHost + g.reportedGuest + 1, 99);
                const char myRole = host ? 'h' : 'g';
                uint8_t lc1 = 0xFF, lc2 = 0xFF;
                netplay::bridge::state_export::GetLastLockedCharIds(&lc1, &lc2);
                if (onBattle && now - g.lastGameSendTick >= 1000u)
                {
                    g.lastGameSendTick = now;
                    g.bridge->SendGame(gameNo, myRole, lc1, lc2);
                }
                int pg = 0, pp1 = 255, pp2 = 255;
                char pr = 0;
                uint32_t pseen = 0;
                if (g.bridge->PeerGame(&pg, &pr, &pp1, &pp2, &pseen) && pseen != g.lastPeerGameSeen)
                {
                    g.lastPeerGameSeen = pseen;
                    g.sync.OnPeer(pg, pr, pp1, pp2, pseen);
                }
                if (now - g.lastSyncTick >= 500u)
                {
                    g.lastSyncTick = now;
                    const auto v = g.sync.Step(now, gameNo, myRole, lc1, lc2, onBattle);
                    if (v == ranked::SyncCheck::Verdict::Match && g.sync.ConfirmedGame() != g.loggedConfirmedGame)
                    {
                        g.loggedConfirmedGame = g.sync.ConfirmedGame();
                        mod::Log("ranked_match: sync-check game %d agrees (p1=%u p2=%u)", gameNo, static_cast<unsigned>(lc1), static_cast<unsigned>(lc2));
                    }
                    else if (v == ranked::SyncCheck::Verdict::Mismatch)
                    {
                        mod::Log("ranked_match: sync-check MISMATCH game %d: mine role=%c p1=%u p2=%u, opponent's report game %d role=%c p1=%d p2=%d - ending this match as void",
                            gameNo, myRole, static_cast<unsigned>(lc1), static_cast<unsigned>(lc2), pg, pr == 0 ? '?' : pr, pp1, pp2);
                        RaiseAbort("self", ranked::SyncMismatchDetail(gameNo, myRole, lc1, lc2, pg, pr, pp1, pp2).c_str());
                        return;
                    }
                    if (!g.loggedSilentPeer && onBattle && g.battleSinceTick != 0 && !g.sync.Heard() && now - g.battleSinceTick > 20000u)
                    {
                        g.loggedSilentPeer = true;
                        mod::Log("ranked_match: sync-check: the opponent has not reported (an older version or the launcher) - not checking");
                    }
                }
            }
            if (now - g.lastHelloTick >= 1000u)
            {
                g.lastHelloTick = now;
                g.bridge->SendHello(g.bridge->PeerHello() > 0);
                if (g_selfBuildReady.load()) { g.bridge->SendBuild(g_selfBuild); }
                if (!g_peerBuildLogged.load())
                {
                    const std::string peer = g.bridge->PeerBuild();
                    if (!peer.empty())
                    {
                        g_peerBuildLogged = true;
                        mod::Log("ranked_match: opponent build = %s (this build = %s)%s", peer.c_str(), g_selfBuild.c_str(), peer == g_selfBuild ? "" : " - DIFFERENT");
                    }
                }
            }
            // 2台とも対応していると、互いに分かっているときだけ、リザルト画面を残す（片方だけが残すと、対戦の同期が崩れる）
            if (!g_gateArmed.load() && g.bridge->PeerHello() == 2)
            {
                g_gateArmed = true;
                mod::Log("ranked_match: both sides can hold the result screen");
            }
            if (g.askRound != 0)
            {
                if (ResultHeld())
                {
                    g.between.Open(g.askRound, now);
                    g.askRound = 0;
                    mod::Log("ranked_match: asking continue / quit on the result screen");
                }
                else if (!g_gateArmed.load() && now - g.askTick > 1000u)
                {
                    g.askRound = 0;   // 相手が対応していない（ランチャー・古い版）: リザルト画面を残せない。聞かずに、これまでどおり進む
                    mod::Log("ranked_match: the opponent cannot hold the result screen - not asking");
                }
                else if (now - g.askTick > 15000u)
                {
                    // 対応している相手: 勝ち数は、リザルト画面が出る前（勝ちポーズの間）に変わることがある。PC によって、1秒以上あく。
                    // 画面が出るまで待つ（以前は 1 秒であきらめていて、片方の PC だけ、確認が出なかった）。15 秒たっても出なければ、あきらめる
                    g.askRound = 0;
                    mod::Log("ranked_match: the result screen did not come within 15 s - not asking");
                }
            }
            const bool wasOpen = g.between.IsOpen();
            const int peerBefore = g.between.Peer();
            int peerRound = 0, peerChoice = 0;
            g.bridge->PeerChoice(&peerRound, &peerChoice);
            g.between.Step(now, peerRound, peerChoice);
            if (g.between.TakeSend(now)) { g.bridge->SendChoice(g.between.Round(), g.between.Mine()); }
            if (g.between.Peer() != peerBefore) { mod::Log("ranked_match: between games - opponent state %d", static_cast<int>(g.between.Peer())); }
            if (wasOpen && !g.between.IsOpen())
            {
                mod::Log("ranked_match: between games - go on (opponent state %d)", static_cast<int>(g.between.Peer()));
                g.releaseTick = now == 0 ? 1 : now;
                g.pressTick = 0;
                g_releasing = true;
            }
            g_askOpen = g.between.IsOpen();
            if (g_releasing.load())
            {
                // リザルト画面を閉じる: 攻撃ボタンを1回押したことにする。この入力は通信に乗るので、2台は、同じフレームで次へ進む。
                // 押すのはホストだけ（2人が押すと、遅れて届いたほうが、次の画面で効いてしまう）。閉じないときだけ、ゲストも押す
                const uint32_t since = now - g.releaseTick;
                const uint32_t first = g.params.role == "host" ? 0u : 2000u;
                if (!g_gateHeld.load()) { g_releasing = false; }
                else if (since > 10000u)
                {
                    g_releasing = false;   // 閉じられない: 入力を戻す（手で閉じられる）
                    mod::Log("ranked_match: the result screen did not close - input given back");
                }
                else if (since >= first && (g.pressTick == 0 || now - g.pressTick >= 3000u))
                {
                    g.pressTick = now == 0 ? 1 : now;
                    netplay::key_ini::PressLocalConfirm(60);
                }
            }
        }
        const auto phase = static_cast<NetbridgePhase>(st.phase);
        if (phase == NetbridgePhase::Failed || phase == NetbridgePhase::SessionEnded || phase == NetbridgePhase::Idle || g_peerGoneTick.load() != 0)
        {
            if (g.endHeardAgoMs < 0 && g.bridge != nullptr) { g.endHeardAgoMs = g.bridge->PeerModAgoMs(); }
            // リザルト画面にいる間に、相手が居なくなった: 相手が「やめる」を選んだあとなら、正常な終わり方。サーバーの知らせ（結果）を、少し待つ。
            // 来なければ、接続が切れたものとして、サーバーへ中断を伝え、画面は「対戦をやめる」を押すまで残す
            if (g_gateHeld.load())
            {
                if (g.peerLeftTick == 0) { g.peerLeftTick = now == 0 ? 1 : now; }
                if (now - g.peerLeftTick < 5000u) { return; }
                mod::Log("ranked_match: no result after the opponent was gone - connection lost, keeping the result screen");
                const std::string detail = SessionEndReason(st, true);   // 「続ける／やめる」の答えを消す前に
                g.between.Reset();
                g.askRound = 0;
                g_askOpen = false;
                g_releasing = false;
                g_finalLost = true;
                g_finalDone = false;
                g_finalOpen = true;
                g.abortEvent = true;
                g.abortReason = "self";
                g.abortDetail = detail;
                SetState(State::Finishing);
                return;
            }
            RaiseAbort("self", SessionEndReason(st, false).c_str());
        }
        else
        {
            // ゲーム側の後始末は、接続の状態が変わるより先に始まり、画面をタイトルへ戻す。始まったあとの画面は、記録しない
            const char* origin = netplay::bridge::recovery::CurrentGameplayExitRecoveryOrigin();
            if (origin == nullptr || origin[0] == 0) { g.liveScreen = static_cast<int>(netplay::bridge::frontend_return::CaptureFrontendContext().rawScreen); }
            else if (g.endHeardAgoMs < 0 && g.bridge != nullptr) { g.endHeardAgoMs = g.bridge->PeerModAgoMs(); }
        }
        return;
    }
    case State::Finishing:
        if (FinalOpen())
        {
            // 「対戦をやめる」を押すまで、戻らない。ゲームがリザルト画面を離れたとき（相手が抜けて、接続の後始末で戻されたなど）だけ、こちらも終える
            if (g_gateHeld.load()) { g_finalHeldSeen = true; g.finalWaitTick = now; }
            else if (g_finalHeldSeen.load())
            {
                mod::Log("ranked_match: the result screen is gone - leaving the final card");
                g_finalDone = true;
            }
            else
            {
                // まだリザルト画面が出ていない: 少し待つ。出なければ、あきらめて戻る
                if (g.finalWaitTick == 0) { g.finalWaitTick = now == 0 ? 1 : now; }
                if (now - g.finalWaitTick > 6000u)
                {
                    mod::Log("ranked_match: the result screen did not come - leaving without the final card");
                    g_finalDone = true;
                }
            }
            g.stateTick = now;   // 結果を待つ時間は、カードを閉じてから数える
            return;
        }
        if (now - g.stateTick > static_cast<uint32_t>(kFinishWaitMs)) { RaiseAbort("self", "no_result"); }
        return;
    default:
        return;
    }
}

void End(const char* why, bool cancelSession)
{
    if (g.state == State::Idle) { return; }
    mod::Log("ranked_match: end (%s)", why != nullptr ? why : "");
    LogMatchState(why != nullptr ? why : "end");
    netplay::bridge::state_export::LogCharSelectLeftover(why != nullptr ? why : "end");
    if (g.bridge != nullptr && g.state != State::Linking)
    {
        mod::Log("ranked_match: final udp %s", g.bridge->DescribeStats().c_str());
    }
    g.autoConfirm = false;
    g.between.Reset();
    if (g.linker.joinable() && g.linkResult.load() == 0 && g.bridge != nullptr)
    {
        g.bridge->Cancel();   // ConnectPeer / WaitReady return promptly
    }
    ClearGate();
    JoinLinker();
    const bool hadSession = g.state != State::Linking;
    SetState(State::Idle);
    g.abortEvent = false;
    g.connectedEvent = false;
    if (hadSession && cancelSession)
    {
        netplay::bridge::CancelSession("ranked_match_end");
    }
    RestoreIni(why != nullptr ? why : "end");
}
}
