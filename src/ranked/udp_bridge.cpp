#include "ranked/udp_bridge.h"
#include "ranked/json_lite.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>

#include "logger.h"   // winsock より後（windows.h の取り込み順で、型が重複するため）

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace ranked
{
namespace
{
std::mutex g_dnsMutex;
std::map<std::string, std::string> g_dnsCache;       // host name -> dotted IPv4
std::map<std::string, uint64_t> g_dnsFailLoggedAt;   // log a failure for a name at most every 30 s
}

bool ResolveHostCached(const std::string& host, std::string* ipv4)
{
    if (ipv4 == nullptr || host.empty()) { return false; }
    IN_ADDR probe = {};
    if (InetPtonA(AF_INET, host.c_str(), &probe) == 1) { *ipv4 = host; return true; }
    std::lock_guard<std::mutex> lock(g_dnsMutex);
    const auto it = g_dnsCache.find(host);
    if (it == g_dnsCache.end()) { return false; }
    *ipv4 = it->second;
    return true;
}

bool ResolveHost(const std::string& host, std::string* ipv4)
{
    if (ipv4 == nullptr || host.empty()) { return false; }
    if (ResolveHostCached(host, ipv4)) { return true; }
    WSADATA wsa = {};
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);   // reference counted; harmless if the bridge already started it
    ADDRINFOA hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    ADDRINFOA* res = nullptr;
    const int rc = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    std::string found;
    if (rc == 0)
    {
        for (ADDRINFOA* p = res; p != nullptr; p = p->ai_next)
        {
            if (p->ai_family == AF_INET && p->ai_addr != nullptr)
            {
                char buf[INET_ADDRSTRLEN] = {};
                const sockaddr_in* sa = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
                InetNtopA(AF_INET, const_cast<IN_ADDR*>(&sa->sin_addr), buf, sizeof(buf));
                found = buf;
                break;
            }
        }
    }
    if (res != nullptr) { freeaddrinfo(res); }
    const uint64_t now = static_cast<uint64_t>(GetTickCount64());
    if (found.empty())
    {
        bool logIt = false;
        {
            std::lock_guard<std::mutex> lock(g_dnsMutex);
            uint64_t& at = g_dnsFailLoggedAt[host];
            if (at == 0 || now - at >= 30000u) { at = now; logIt = true; }
        }
        if (logIt) { mod::Log("ranked_udp: could not resolve the server name '%s' to an IPv4 address (getaddrinfo error %d)", host.c_str(), rc); }
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_dnsMutex);
        g_dnsCache[host] = found;
    }
    mod::Log("ranked_udp: server name '%s' resolved to an IPv4 address", host.c_str());   // the address itself is not logged
    *ipv4 = found;
    return true;
}

namespace
{
constexpr uint8_t kMagic[4] = {0xef, 'Z', 'P', 0x01};
constexpr size_t kMaxControlQueue = 64;

SOCKET AsSocket(uintptr_t v) { return static_cast<SOCKET>(v); }
const uintptr_t kInvalid = ~static_cast<uintptr_t>(0);

// 診断: ゲームのパケットの中身を、最初の数十個だけ、ログに出す（握手が進まない原因を、中身から見るため）。
// 先頭 48 バイトの 16 進。ゲームのデータで、個人情報は含まない（名前などが入る場合があるので、ログは共有前に確認する）。
void DumpPacket(const char* dir, uint64_t index, const char* data, int size)
{
    char hex[48 * 3 + 4] = {};
    const int n = size < 48 ? size : 48;
    int o = 0;
    for (int i = 0; i < n; ++i) { o += std::snprintf(hex + o, sizeof(hex) - static_cast<size_t>(o), "%02x ", static_cast<uint8_t>(data[i])); }
    mod::Log("ranked_udp: pkt %s #%llu size=%d | %s", dir, static_cast<unsigned long long>(index), size, hex);
}
constexpr uint64_t kDumpCount = 24;

bool ToSockAddr(const UdpAddr& a, sockaddr_in* out)
{
    std::memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(a.port);
    if (InetPtonA(AF_INET, a.host.c_str(), &out->sin_addr) == 1) { return true; }
    // Not a dotted IPv4: a host name. Use only what is already resolved here (this may run on the game thread; DNS is done by ResolveHost on a worker thread).
    std::string ip;
    return ResolveHostCached(a.host, &ip) && InetPtonA(AF_INET, ip.c_str(), &out->sin_addr) == 1;
}

UdpAddr FromSockAddr(const sockaddr_in& sa)
{
    char buf[INET_ADDRSTRLEN] = {};
    InetNtopA(AF_INET, const_cast<IN_ADDR*>(&sa.sin_addr), buf, sizeof(buf));
    UdpAddr a;
    a.host = buf;
    a.port = ntohs(sa.sin_port);
    return a;
}

SOCKET MakeUdpSocket(const char* bindHost, uint16_t port, uint16_t* outPort, std::string* err)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) { if (err) { *err = "socket failed"; } return INVALID_SOCKET; }
    // Windows では、相手が閉じているポートへ送ると ICMP 到達不能で、受信が落ちる（WSAECONNRESET）。パンチ中は普通なので、切る。
    DWORD bytes = 0;
    BOOL off = FALSE;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &bytes, nullptr, nullptr);
    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    InetPtonA(AF_INET, bindHost, &sa.sin_addr);
    if (bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0)
    {
        if (err) { *err = "bind failed (" + std::to_string(WSAGetLastError()) + ")"; }
        closesocket(s);
        return INVALID_SOCKET;
    }
    sockaddr_in got = {};
    int len = sizeof(got);
    getsockname(s, reinterpret_cast<sockaddr*>(&got), &len);
    if (outPort) { *outPort = ntohs(got.sin_port); }
    u_long nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);
    return s;
}
}

std::string BuildControlPacket(char kind, const std::string& payload)
{
    std::string out(reinterpret_cast<const char*>(kMagic), 4);
    out.push_back(kind);
    out += payload;
    return out;
}

bool ParseControlPacket(const uint8_t* data, size_t length, char* outKind, std::string* outPayload)
{
    if (length < 5 || std::memcmp(data, kMagic, 4) != 0) { return false; }
    if (outKind) { *outKind = static_cast<char>(data[4]); }
    if (outPayload) { outPayload->assign(reinterpret_cast<const char*>(data) + 5, length - 5); }
    return true;
}

std::string BuildChoicePayload(int round, int choice)
{
    return "C" + std::to_string(round) + ":" + std::to_string(choice);
}

bool ParseChoicePayload(const std::string& payload, int* round, int* choice)
{
    const size_t colon = payload.find(':');
    if (payload.empty() || payload[0] != 'C' || colon == std::string::npos || colon < 2 || colon > 4 || payload.size() != colon + 2) { return false; }
    int r = 0;
    for (size_t i = 1; i < colon; ++i)
    {
        if (payload[i] < '0' || payload[i] > '9') { return false; }
        r = r * 10 + (payload[i] - '0');
    }
    const char ch = payload[colon + 1];
    if (r < 1 || ch < '0' || ch > '2') { return false; }
    *round = r;
    *choice = ch - '0';
    return true;
}

std::string BuildGamePayload(int gameNo, char role, int p1, int p2)
{
    return "G" + std::to_string(gameNo) + ":" + std::string(1, role) + ":" + std::to_string(p1) + "," + std::to_string(p2);
}

bool ParseGamePayload(const std::string& payload, int* gameNo, char* role, int* p1, int* p2)
{
    // G<n>:<h|g>:<a>,<b>
    if (payload.size() < 8 || payload.size() > 24 || payload[0] != 'G') { return false; }
    size_t i = 1;
    auto num = [&](int* out, size_t maxDigits) -> bool
    {
        size_t start = i;
        int v = 0;
        while (i < payload.size() && payload[i] >= '0' && payload[i] <= '9' && i - start < maxDigits) { v = v * 10 + (payload[i] - '0'); ++i; }
        if (i == start) { return false; }
        *out = v;
        return true;
    };
    int n = 0, a = 0, b = 0;
    if (!num(&n, 3) || i >= payload.size() || payload[i] != ':') { return false; }
    ++i;
    if (i + 1 >= payload.size() || (payload[i] != 'h' && payload[i] != 'g') || payload[i + 1] != ':') { return false; }
    const char r = payload[i];
    i += 2;
    if (!num(&a, 3) || i >= payload.size() || payload[i] != ',') { return false; }
    ++i;
    if (!num(&b, 3) || i != payload.size()) { return false; }
    if (n < 1 || n > 99 || a > 255 || b > 255) { return false; }
    *gameNo = n; *role = r; *p1 = a; *p2 = b;
    return true;
}

UdpBridge::UdpBridge() = default;

UdpBridge::~UdpBridge()
{
    Close();
}

bool UdpBridge::StartRemote(std::string* outError)
{
    std::string localError;
    std::string* err = outError ? outError : &localError;
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { *err = "WSAStartup failed"; return false; }
    m_winsock = true;
    SOCKET s = MakeUdpSocket("0.0.0.0", 0, &m_remotePort, err);
    if (s == INVALID_SOCKET) { return false; }
    m_remote = static_cast<uintptr_t>(s);
    m_stop = false;
    m_thread = std::thread(&UdpBridge::WorkerMain, this);
    return true;
}

void UdpBridge::Cancel()
{
    m_stop = true;
    m_cv.notify_all();
}

void UdpBridge::Close()
{
    m_stop = true;
    m_cv.notify_all();
    if (m_thread.joinable()) { m_thread.join(); }
    if (m_remote != kInvalid) { closesocket(AsSocket(m_remote)); m_remote = kInvalid; }
    if (m_local.load() != kInvalid) { closesocket(AsSocket(m_local.load())); m_local = kInvalid; }
    if (m_winsock) { WSACleanup(); m_winsock = false; }
}

namespace
{
uint64_t NowMs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
}

bool UdpBridge::SendTo(const UdpAddr& to, const std::string& bytes)
{
    sockaddr_in sa;
    if (m_remote == kInvalid || !ToSockAddr(to, &sa)) { ++m_txSkipped; return false; }
    const int r = sendto(AsSocket(m_remote), bytes.data(), static_cast<int>(bytes.size()), 0, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    if (r == SOCKET_ERROR)
    {
        ++m_ctlFail;
        ++m_txFail;
        const int e = WSAGetLastError();
        m_txLastErr = e;
        m_dOut.lastErr = e;
        return false;
    }
    ++m_txOk;
    return true;
}

void UdpBridge::NoteData(Dir& d, int size, std::string* head, unsigned firstByte)
{
    ++d.pkts;
    d.bytes += static_cast<uint64_t>(size);
    const uint32_t sz = static_cast<uint32_t>(size);
    if (sz < d.minSize.load()) { d.minSize = sz; }
    if (sz > d.maxSize.load()) { d.maxSize = sz; }
    d.lastMs = NowMs();
    if (head != nullptr)
    {
        std::lock_guard<std::mutex> lock(m_statMutex);
        if (head->size() < 8 * 3)
        {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "%02x ", firstByte & 0xFFu);
            *head += hex;
        }
    }
}

std::string UdpBridge::DescribeStats()
{
    const uint64_t now = NowMs();
    auto ago = [&](const Dir& d) -> long long { const uint64_t t = d.lastMs.load(); return t == 0 ? -1LL : static_cast<long long>(now - t); };
    auto minOf = [](const Dir& d) -> unsigned { const uint32_t v = d.minSize.load(); return v == 0xFFFFFFFFu ? 0u : v; };
    std::string headIn, headOut;
    {
        std::lock_guard<std::mutex> lock(m_statMutex);
        headIn = m_headIn;
        headOut = m_headOut;
    }
    // link diagnosis: milliseconds from the start of the link (-1: never)
    const uint64_t ls = m_linkStartMs.load();
    auto since = [&](uint64_t t) -> long long { return (t == 0 || ls == 0 || t < ls) ? -1LL : static_cast<long long>(t - ls); };
    char linkDiag[320];
    std::snprintf(linkDiag, sizeof(linkDiag),
        " | link rx P=%llu A=%llu K=%llu Y=%llu other=%llu queueDrop=%llu queueMax=%u | link tx P=%llu R=%llu | link relayStart=%lldms firstK=%lldms lastK=%lldms",
        static_cast<unsigned long long>(m_rxP.load()), static_cast<unsigned long long>(m_rxA.load()), static_cast<unsigned long long>(m_rxK.load()),
        static_cast<unsigned long long>(m_rxY.load()), static_cast<unsigned long long>(m_rxOther.load()),
        static_cast<unsigned long long>(m_ctlQueueDrop.load()), static_cast<unsigned>(m_ctlQueueMax.load()),
        static_cast<unsigned long long>(m_txP.load()), static_cast<unsigned long long>(m_txR.load()),
        since(m_relayStartMs.load()), since(m_firstKMs.load()), since(m_lastKMs.load()));
    char line[760];
    std::snprintf(line, sizeof(line),
        "in(opp->game) pk=%llu B=%llu size=%u..%u lastAgo=%lldms dropSrc=%llu dropNoGame=%llu sendFail=%llu err=%d head=[%s] | "
        "out(game->opp) pk=%llu B=%llu size=%u..%u lastAgo=%lldms dropNoOpp=%llu sendFail=%llu err=%d head=[%s] | ctl=%llu ctlSendFail=%llu | "
        "tx ok=%llu fail=%llu skipped=%llu lastErr=%d",
        static_cast<unsigned long long>(m_dIn.pkts.load()), static_cast<unsigned long long>(m_dIn.bytes.load()),
        minOf(m_dIn), static_cast<unsigned>(m_dIn.maxSize.load()), ago(m_dIn),
        static_cast<unsigned long long>(m_dIn.dropA.load()), static_cast<unsigned long long>(m_dIn.dropB.load()),
        static_cast<unsigned long long>(m_dIn.fail.load()), m_dIn.lastErr.load(), headIn.c_str(),
        static_cast<unsigned long long>(m_dOut.pkts.load()), static_cast<unsigned long long>(m_dOut.bytes.load()),
        minOf(m_dOut), static_cast<unsigned>(m_dOut.maxSize.load()), ago(m_dOut),
        static_cast<unsigned long long>(m_dOut.dropA.load()),
        static_cast<unsigned long long>(m_dOut.fail.load()), m_dOut.lastErr.load(), headOut.c_str(),
        static_cast<unsigned long long>(m_ctlIn.load()), static_cast<unsigned long long>(m_ctlFail.load()),
        static_cast<unsigned long long>(m_txOk.load()), static_cast<unsigned long long>(m_txFail.load()),
        static_cast<unsigned long long>(m_txSkipped.load()), m_txLastErr.load());
    return std::string(line) + linkDiag;
}

void UdpBridge::WorkerMain()
{
    std::string buf(65536, '\0');
    while (!m_stop)
    {
        fd_set rd;
        FD_ZERO(&rd);
        SOCKET r = AsSocket(m_remote);
        SOCKET l = AsSocket(m_local.load());   // 開く前は、無効値
        if (r != INVALID_SOCKET) { FD_SET(r, &rd); }
        if (l != INVALID_SOCKET) { FD_SET(l, &rd); }
        timeval tv = {0, 50 * 1000};
        const int n = select(0, &rd, nullptr, nullptr, &tv);
        if (n <= 0) { continue; }

        if (r != INVALID_SOCKET && FD_ISSET(r, &rd))
        {
            for (int burst = 0; burst < 64; ++burst)
            {
                sockaddr_in from = {};
                int fl = sizeof(from);
                const int got = recvfrom(r, &buf[0], static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (got <= 0) { break; }
                const UdpAddr src = FromSockAddr(from);
                char kind = 0;
                std::string payload;
                if (ParseControlPacket(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(got), &kind, &payload))
                {
                    ++m_ctlIn;
                    switch (kind)
                    {
                    case 'P': ++m_rxP; break;
                    case 'A': ++m_rxA; break;
                    case 'K': { ++m_rxK; const uint64_t t = NowMs(); uint64_t z = 0; m_firstKMs.compare_exchange_strong(z, t); m_lastKMs = t; break; }
                    case 'Y': ++m_rxY; break;
                    default: ++m_rxOther; break;
                    }
                    if (kind == 'P' && m_acceptPunch)        // パンチが届いた: 受け取ったと、すぐ返す（自分もパンチ中のときだけ。中継に回っている側が返すと、相手だけ「直結できた」と思い、食い違う）。相手が「両方向が通じた」と分かる）
                    {
                        SendTo(src, BuildControlPacket('A', std::string()));
                    }
                    else if (kind == 'Y')   // ホストの Revival が待ち受けを始めた合図
                    {
                        if (!payload.empty())   // 相手の MOD が動いているしるし（中身は問わない。切れたときの記録用）
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            if (src == m_remoteAddr) { m_peerModMs = NowMs(); }
                        }
                        if (payload.size() >= 2 && payload.size() <= 25 && payload[0] == 'V')   // 相手の版（ログ用）。古い版は、これを「準備できた」の合図として読む（害は無い）
                        {
                            bool ok = true;
                            for (size_t i = 1; i < payload.size(); ++i) { const char ch = payload[i]; if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) { ok = false; } }
                            std::lock_guard<std::mutex> lock(m_mutex);
                            if (ok && src == m_remoteAddr) { m_peerBuild = payload.substr(1); }
                            continue;
                        }
                        if (payload == "H0" || payload == "H1")   // 相手の版が、リザルト画面での確認に対応している（H1 = こちらの H も届いている）
                        {
                            bool fromPeer = false;
                            {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                fromPeer = (src == m_remoteAddr);
                            }
                            const int level = payload == "H1" ? 2 : 1;
                            if (fromPeer && level > m_peerHello.load()) { m_peerHello = level; }
                            continue;
                        }
                        {
                            int gn = 0, gp1 = 255, gp2 = 255;
                            char gr = 0;
                            if (ParseGamePayload(payload, &gn, &gr, &gp1, &gp2))   // sync check: the opponent's game number / role / characters (only from the confirmed opponent or the relay)
                            {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                if (src == m_remoteAddr && gn >= m_peerGame.gameNo)   // a late packet of an earlier game never replaces a newer one
                                {
                                    const uint32_t t = GetTickCount();
                                    m_peerGame.gameNo = gn; m_peerGame.role = gr; m_peerGame.p1 = gp1; m_peerGame.p2 = gp2; m_peerGame.seen = t == 0 ? 1 : t;
                                }
                                continue;
                            }
                        }
                        int round = 0, choice = 0;
                        if (ParseChoicePayload(payload, &round, &choice))   // 1本ごとの「続ける／やめる」。確定した相手（または中継）からだけ、受ける
                        {
                            bool fromPeer = false;
                            {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                fromPeer = (src == m_remoteAddr);
                            }
                            const int packed = round * 4 + choice;
                            if (fromPeer && packed > m_peerChoice.load()) { m_peerChoice = packed; }
                            continue;
                        }
                        m_readySeen = true;
                        m_cv.notify_all();
                    }
                    else
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        // 誰も読まない種類（P。A はワーカーがその場で返す）は、列に入れない。列が一杯なら、古いものを捨てて、新しいものを入れる。
                        // 以前は、新しいものを捨てていた: 探している間の W への返事（I。10 秒ごと）が 64 個たまると（約 11 分）、
                        // あとから来る A・K がすべて捨てられ、直結も中継も必ず失敗した（link_failed_host / link_failed_guest）。
                        if (kind != 'P')
                        {
                            if (m_controls.size() >= kMaxControlQueue) { m_controls.erase(m_controls.begin()); ++m_ctlQueueDrop; }
                            m_controls.push_back({kind, payload, src});
                        }
                        if (m_controls.size() > m_ctlQueueMax.load()) { m_ctlQueueMax = static_cast<uint32_t>(m_controls.size()); }
                        m_cv.notify_all();
                    }
                    continue;
                }
                // ゲームのデータ: 確定した相手（または中継サーバー）から来たものだけ、通す
                UdpAddr localPeer;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!(src == m_remoteAddr)) { ++m_dIn.dropA; continue; }
                    localPeer = m_localPeer;
                }
                if (localPeer.valid() && l != INVALID_SOCKET)
                {
                    sockaddr_in to;
                    if (ToSockAddr(localPeer, &to))
                    {
                        const int sr = sendto(l, buf.data(), got, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
                        if (sr == SOCKET_ERROR) { ++m_dIn.fail; m_dIn.lastErr = WSAGetLastError(); }
                        else
                        {
                            ++m_received;
                            NoteData(m_dIn, got, &m_headIn, static_cast<uint8_t>(buf[0]));
                            if (m_dIn.pkts.load() <= kDumpCount) { DumpPacket("opp->game", m_dIn.pkts.load(), buf.data(), got); }
                        }
                    }
                }
                else
                {
                    ++m_dIn.dropB;
                }
            }
        }
        if (l != INVALID_SOCKET && FD_ISSET(l, &rd))
        {
            for (int burst = 0; burst < 64; ++burst)
            {
                sockaddr_in from = {};
                int fl = sizeof(from);
                const int got = recvfrom(l, &buf[0], static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (got <= 0) { break; }
                UdpAddr remote;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (!m_localPeer.valid() || m_learnLocal)
                    {
                        const UdpAddr nowPeer = FromSockAddr(from);
                        if (!(nowPeer == m_localPeer) && m_peerLogs < 4)
                        {
                            ++m_peerLogs;
                            mod::Log("ranked_udp: game address learned %s:%u", nowPeer.host.c_str(), static_cast<unsigned>(nowPeer.port));
                        }
                        m_localPeer = nowPeer;   // ゲスト: ゲームの送信元を覚える
                    }
                    remote = m_remoteAddr;
                }
                if (remote.valid() && m_remote != kInvalid)
                {
                    if (SendTo(remote, std::string(buf.data(), static_cast<size_t>(got))))
                    {
                        ++m_sent;
                        NoteData(m_dOut, got, &m_headOut, static_cast<uint8_t>(buf[0]));
                        if (m_dOut.pkts.load() <= kDumpCount) { DumpPacket("game->opp", m_dOut.pkts.load(), buf.data(), got); }
                    }
                    else
                    {
                        ++m_dOut.fail;
                    }
                }
                else
                {
                    ++m_dOut.dropA;
                }
            }
        }
    }
}

bool UdpBridge::WaitControl(const char* kinds, int timeoutMs, Control* out)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
        for (auto it = m_controls.begin(); it != m_controls.end(); ++it)
        {
            if (std::strchr(kinds, it->kind) != nullptr)
            {
                *out = *it;
                m_controls.erase(it);
                return true;
            }
        }
        if (m_stop || m_cv.wait_until(lock, deadline) == std::cv_status::timeout)
        {
            return false;
        }
    }
}

bool UdpBridge::Discover(const UdpAddr& serverIn, int timeoutMs, UdpAddr* out)
{
    UdpAddr server = serverIn;
    if (!ResolveHost(serverIn.host, &server.host)) { return false; }   // a host name from server_url: turn it into an IPv4 first (worker thread)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!m_stop && std::chrono::steady_clock::now() < deadline)
    {
        SendTo(server, BuildControlPacket('W', std::string()));
        Control c;
        if (WaitControl("I", 300, &c))
        {
            json::Value v;
            if (!json::Parse(c.payload, &v) || !v.IsObject()) { continue; }
            UdpAddr a;
            a.host = v.StringOr("host");
            a.port = static_cast<uint16_t>(v.NumberOr("port", 0.0));
            if (a.valid()) { *out = a; return true; }
        }
    }
    return false;
}

RouteKind UdpBridge::ConnectPeer(const UdpAddr* peer, const UdpAddr& relayServerIn, const std::string& relayKey,
    int punchTimeoutMs, bool forceRelay)
{
    m_linkStartMs = NowMs();
    {
        // 接続を始める前に届いていた制御（探している間の I など）は、もう要らない。古い A・K を、今回の返事と取り違えないためにも、捨てる。
        std::lock_guard<std::mutex> lock(m_mutex);
        m_controls.clear();
    }
    UdpAddr relayServer = relayServerIn;
    const bool relayResolved = ResolveHost(relayServerIn.host, &relayServer.host);   // m_remoteAddr must equal the packets' source (an IPv4 string)
    m_acceptPunch = (peer != nullptr && peer->valid() && !forceRelay);
    if (m_acceptPunch)
    {
        // 成功にするのは「相手からの ACK を受け取ったとき」だけ。ACK は、相手が自分の PUNCH を受け取ったときにしか返らない。
        // 両方向が通じた証拠になる（片側だけ「直結できた」と思うと、もう片側は中継に回り、接続がタイムアウトする）。
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(punchTimeoutMs);
        while (!m_stop && std::chrono::steady_clock::now() < deadline)
        {
            ++m_txP;
            SendTo(*peer, BuildControlPacket('P', std::string()));
            Control c;
            if (WaitControl("A", 100, &c))
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_remoteAddr = c.from;
                }
                for (int i = 0; i < 5 && !m_stop; ++i)    // 相手がまだ ACK を受け取れていないときに備えて、数回返す
                {
                    SendTo(c.from, BuildControlPacket('A', std::string()));
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                return RouteKind::Direct;
            }
        }
    }
    // 中継: キーを登録して、OK が返るまで繰り返す（ここから先は、PUNCH に ACK を返さない）
    m_acceptPunch = false;
    if (!relayResolved) { return RouteKind::Failed; }   // the relay's host name could not be resolved (the direct route above was already tried)
    // 登録（R）は、200ms ごとに繰り返す。サーバーは、R を受けるたびに K を返す。返事が落ちても、数を稼げるように、10 秒まで待つ（以前は 5 秒）。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
    while (!m_stop && std::chrono::steady_clock::now() < deadline)
    {
        if (m_relayStartMs.load() == 0) { m_relayStartMs = NowMs(); }
        ++m_txR;
        SendTo(relayServer, BuildControlPacket('R', relayKey));
        Control c;
        if (WaitControl("K", 200, &c))
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_remoteAddr = relayServer;
            return RouteKind::Relay;
        }
    }
    return RouteKind::Failed;
}

bool UdpBridge::StartLocal(bool hostRole, uint16_t revivalPort, uint16_t bridgePort, uint16_t* bridgePortOut, std::string* outError)
{
    std::string localError;
    std::string* err = outError ? outError : &localError;
    uint16_t bound = 0;
    // ゲスト: ゲームの Revival は、ini のポート（bridgePort）を、自分のソケットの番号にも使うらしい（10801 から 10801 へ送る）。
    // 橋が同じ 127.0.0.1:bridgePort を取ると、ゲームの送信元＝橋の宛先になり、橋が、相手から来たパケットを、自分自身へ送り返す
    // （=相手へ反射する）。ゲームには、何も届かず、握手が進まない。橋は、別の loopback アドレス 127.0.0.2 に置いて、避ける。
    SOCKET s = MakeUdpSocket(hostRole ? "127.0.0.1" : kGuestBridgeHost, hostRole ? 0 : bridgePort, &bound, err);
    if (s == INVALID_SOCKET) { return false; }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_learnLocal = !hostRole;
        m_localPeer = hostRole ? UdpAddr{"127.0.0.1", revivalPort} : UdpAddr();
    }
    m_local = static_cast<uintptr_t>(s);   // 以降、ワーカーが、このソケットも見る
    if (bridgePortOut) { *bridgePortOut = bound; }
    return true;
}

void UdpBridge::SetHostGamePort(uint16_t port)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_learnLocal && m_localPeer.valid() && port != 0) { m_localPeer.port = port; }
}

bool UdpBridge::WaitReady(int timeoutMs)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!m_readySeen && !m_stop)
    {
        if (m_cv.wait_until(lock, deadline) == std::cv_status::timeout) { break; }
    }
    return m_readySeen;
}

void UdpBridge::SendReady()
{
    UdpAddr to;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        to = m_remoteAddr;
    }
    if (to.valid()) { SendTo(to, BuildControlPacket('Y', std::string())); }
}

void UdpBridge::SendHello(bool heard)
{
    UdpAddr to;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        to = m_remoteAddr;
    }
    if (to.valid()) { SendTo(to, BuildControlPacket('Y', heard ? "H1" : "H0")); }
}

void UdpBridge::SendBuild(const std::string& tag)
{
    UdpAddr to;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        to = m_remoteAddr;
    }
    if (to.valid() && !tag.empty() && tag.size() <= 24) { SendTo(to, BuildControlPacket('Y', "V" + tag)); }
}

std::string UdpBridge::PeerBuild()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_peerBuild;
}

void UdpBridge::SendChoice(int round, int choice)
{
    UdpAddr to;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        to = m_remoteAddr;
    }
    if (to.valid()) { SendTo(to, BuildControlPacket('Y', BuildChoicePayload(round, choice))); }
}

void UdpBridge::SendGame(int gameNo, char role, int p1, int p2)
{
    UdpAddr to;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        to = m_remoteAddr;
    }
    if (to.valid()) { SendTo(to, BuildControlPacket('Y', BuildGamePayload(gameNo, role, p1, p2))); }
}

bool UdpBridge::PeerGame(int* gameNo, char* role, int* p1, int* p2, uint32_t* seenTick) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_peerGame.gameNo < 1) { return false; }
    *gameNo = m_peerGame.gameNo; *role = m_peerGame.role; *p1 = m_peerGame.p1; *p2 = m_peerGame.p2; *seenTick = m_peerGame.seen;
    return true;
}

int64_t UdpBridge::PeerModAgoMs() const
{
    const uint64_t t = m_peerModMs.load();
    return t == 0 ? -1 : static_cast<int64_t>(NowMs() - t);
}

void UdpBridge::PeerChoice(int* round, int* choice) const
{
    const int packed = m_peerChoice.load();
    *round = packed / 4;
    *choice = packed % 4;
}

void UdpBridge::SendKeepalive(const UdpAddr& server)
{
    SendTo(server, BuildControlPacket('W', std::string()));
}
}
