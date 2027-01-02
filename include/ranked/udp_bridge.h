#pragma once
// Local UDP bridge for ranked matches (C++ port of the launcher's relay.py / punch.py).
//   remote socket : talks to the opponent (hole-punched address) or to the relay server.
//                   Exists from the moment a search starts so that STUN, punching and relay registration share one NAT mapping.
//   local socket  : talks to the game's Revival on 127.0.0.1.
//     host  role  : Revival listens on 127.0.0.1:revivalPort; opponent packets are forwarded there.
//     guest role  : Revival connects to 127.0.0.1:bridgePort; the first source seen is remembered for replies.
// guest role: the bridge binds 127.0.0.2:bridgePort (not 127.0.0.1) so it never collides with the game's own socket on bridgePort.
// Packets starting with MAGIC are control packets and never reach Revival.
// The blocking helpers (Discover / ConnectPeer / WaitReady) must be called from a worker thread, not the game thread.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace ranked
{
// Where the guest bridge listens (the game connects its Revival here). Not 127.0.0.1: see StartLocal.
inline constexpr const char* kGuestBridgeHost = "127.0.0.2";

struct UdpAddr
{
    std::string host;   // dotted IPv4
    uint16_t port = 0;
    bool valid() const { return !host.empty() && port != 0; }
    bool operator==(const UdpAddr& o) const { return host == o.host && port == o.port; }
};

enum class RouteKind : uint8_t { Failed = 0, Direct, Relay };

// A host name (e.g. the one derived from server_url when config.json has no udp_host) is turned into a dotted IPv4 once and remembered.
// ResolveHost may block on DNS (worker threads only); ResolveHostCached never blocks (returns false when the name has not been resolved yet).
// A dotted IPv4 is returned as is. The result is the same string a received packet's source address is turned into, so addresses compare equal.
bool ResolveHost(const std::string& host, std::string* ipv4);
bool ResolveHostCached(const std::string& host, std::string* ipv4);

// Control packet helpers (pure, unit-tested).
std::string BuildControlPacket(char kind, const std::string& payload);
// Returns true when `data` is a control packet; fills kind and payload.
// The payload of a choice packet: "C<round>:<choice>" (round 1..999, choice 0..2).
std::string BuildChoicePayload(int round, int choice);
bool ParseChoicePayload(const std::string& payload, int* round, int* choice);
// Sync check: "G<gameNo>:<h|g>:<p1>,<p2>" (role h = host = P1, g = guest = P2; characters are engine ids 0..254, 255 = unknown).
std::string BuildGamePayload(int gameNo, char role, int p1, int p2);
bool ParseGamePayload(const std::string& payload, int* gameNo, char* role, int* p1, int* p2);
bool ParseControlPacket(const uint8_t* data, size_t length, char* outKind, std::string* outPayload);

class UdpBridge
{
public:
    UdpBridge();
    ~UdpBridge();
    UdpBridge(const UdpBridge&) = delete;
    UdpBridge& operator=(const UdpBridge&) = delete;

    bool StartRemote(std::string* outError);              // binds 0.0.0.0:0 and starts the worker thread
    uint16_t RemotePort() const { return m_remotePort; }
    void Cancel();            // makes the blocking helpers return promptly (does not close sockets); then Close() later
    void Close();

    // Blocking helpers.
    bool Discover(const UdpAddr& server, int timeoutMs, UdpAddr* out);           // STUN-like: how the server sees us
    RouteKind ConnectPeer(const UdpAddr* peer, const UdpAddr& relayServer, const std::string& relayKey,
        int punchTimeoutMs, bool forceRelay);
    bool WaitReady(int timeoutMs);                         // guest: wait for the host's "Revival is listening" signal

    // Local side. Returns false on bind failure. bridgePortOut is the 127.0.0.1 port bound (guest connects Revival to it).
    bool StartLocal(bool hostRole, uint16_t revivalPort, uint16_t bridgePort, uint16_t* bridgePortOut, std::string* outError);
    // host: ゲームの待ち受けが、頼んだポート以外で開いたとき、橋の渡し先（127.0.0.1 のポート）を、そのポートへ向け直す。
    // 外（相手・中継）から見た宛先は、変わらない。
    void SetHostGamePort(uint16_t port);
    void SendReady();                                      // host: tell the opponent Revival is listening (repeat until the game connects)
    // Continue / quit between games. Sent as a READY ('Y') packet with a payload: the relay server already forwards those, and an older version ignores the payload.
    void SendHello(bool heard);                            // "this version can hold the result screen"; heard = the opponent's hello has arrived here
    int PeerHello() const { return m_peerHello.load(); }   // 0 = nothing yet (older version), 1 = the opponent supports it, 2 = and has heard our hello
    void SendBuild(const std::string& tag);                // this side's build (first 12 hex of the DLL hash); for the logs only
    std::string PeerBuild();                               // the opponent's, empty until it arrives (older versions never send it)
    void SendChoice(int round, int choice);
    void SendGame(int gameNo, char role, int p1, int p2);  // sync check: which game, this side's role, and the characters it sees (logs + the check; older versions ignore it)
    // Newest report from the opponent for a game (false = none yet). seenTick = GetTickCount at arrival. Older versions and the launcher never send it.
    bool PeerGame(int* gameNo, char* role, int* p1, int* p2, uint32_t* seenTick) const;
    int64_t PeerModAgoMs() const;                          // ms since the opponent's mod was last heard (hello / choice / game / build; about once a second). -1 = never (the launcher, older versions). Diagnosis only
    void PeerChoice(int* round, int* choice) const;        // newest state from the opponent (round 0 = none yet)
    void SendKeepalive(const UdpAddr& server);             // keeps the NAT mapping alive while queued

    uint64_t SentPackets() const { return m_sent; }
    uint64_t ReceivedPackets() const { return m_received; }

    // Diagnostics (no packet contents are recorded; only counts, sizes and the first byte of the first packets).
    // One line, for the log: how many game packets crossed in each direction, drops, send failures, how long ago the last one came.
    std::string DescribeStats();

private:
    struct Control { char kind; std::string payload; UdpAddr from; };
    void WorkerMain();
    bool SendTo(const UdpAddr& to, const std::string& bytes);
    bool WaitControl(const char* kinds, int timeoutMs, Control* out);

    uintptr_t m_remote = ~static_cast<uintptr_t>(0);       // SOCKET
    std::atomic<uintptr_t> m_local{~static_cast<uintptr_t>(0)};   // set once by StartLocal while the worker is running
    uint16_t m_remotePort = 0;
    bool m_winsock = false;

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Control> m_controls;
    UdpAddr m_remoteAddr;        // the confirmed opponent (or the relay server)
    UdpAddr m_localPeer;         // Revival's address on loopback
    bool m_learnLocal = false;
    std::atomic<bool> m_readySeen{false};
    std::string m_peerBuild;            // guarded by m_mutex
    struct PeerGameInfo { int gameNo = 0; char role = 0; int p1 = 255, p2 = 255; uint32_t seen = 0; };
    PeerGameInfo m_peerGame;            // newest sync-check report from the opponent; guarded by m_mutex
    std::atomic<int> m_peerHello{0};
    std::atomic<uint64_t> m_peerModMs{0};     // when the opponent's mod was last heard (READY packets with a payload, from the confirmed opponent only)
    std::atomic<int> m_peerChoice{0};   // round * 4 + choice; only grows (late or repeated packets are ignored)
    std::atomic<bool> m_acceptPunch{false};   // true only while this side itself is punching (peer known): then answer PUNCH with ACK
    std::atomic<bool> m_stop{false};
    std::atomic<uint64_t> m_sent{0};
    std::atomic<uint64_t> m_received{0};

    struct Dir
    {
        std::atomic<uint64_t> pkts{0}, bytes{0};
        std::atomic<uint64_t> dropA{0}, dropB{0}, fail{0};
        std::atomic<uint32_t> minSize{0xFFFFFFFFu}, maxSize{0};
        std::atomic<uint64_t> lastMs{0};
        std::atomic<int> lastErr{0};
    };
    Dir m_dIn;                   // opponent / relay  ->  game  (dropA: source is not the confirmed opponent, dropB: no game address yet, fail: sendto to the game failed)
    Dir m_dOut;                  // game  ->  opponent / relay  (dropA: no opponent address yet, fail: sendto to the opponent failed)
    int m_peerLogs = 0;           // worker thread only
    std::atomic<uint64_t> m_ctlIn{0};
    std::atomic<uint64_t> m_ctlFail{0};
    // link diagnosis (control packets received by kind, sent while linking, and when): shown in DescribeStats(). Counters only; no addresses, names or tokens.
    std::atomic<uint64_t> m_rxP{0}, m_rxA{0}, m_rxK{0}, m_rxY{0}, m_rxOther{0};   // received control packets by kind (other = any other kind)
    std::atomic<uint64_t> m_ctlQueueDrop{0};                                      // control packets thrown away because the waiting queue was full
    std::atomic<uint32_t> m_ctlQueueMax{0};                                       // the longest the waiting queue ever got
    std::atomic<uint64_t> m_txP{0}, m_txR{0};                                     // P (punch) / R (relay registration) sent while linking
    std::atomic<uint64_t> m_linkStartMs{0};                                       // ConnectPeer started
    std::atomic<uint64_t> m_relayStartMs{0};                                      // the relay stage started (0: never)
    std::atomic<uint64_t> m_firstKMs{0}, m_lastKMs{0};                            // the first / last K (the relay's answer to R) arrived
    // every sendto through SendTo (control and data): ok / failed (with the last WSA error) / not attempted (no socket or bad address)
    std::atomic<uint64_t> m_txOk{0}, m_txFail{0}, m_txSkipped{0};
    std::atomic<int> m_txLastErr{0};
    std::mutex m_statMutex;
    std::string m_headIn, m_headOut;   // first byte (hex) of the first packets in each direction
    void NoteData(Dir& d, int size, std::string* head, unsigned firstByte);
    std::thread m_thread;
};
}
