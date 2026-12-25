#pragma once
// Ranked-match WebSocket client (RFC 6455, client side only, text frames).
// Transport: tls::SecureSocket (TLS with certificate verification; plain TCP only for loopback dev servers).
// All network I/O runs on one worker thread; the game thread only calls Start/Stop/Send/Poll/GetState.
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>

namespace ranked
{
// ---- pure helpers (unit-tested without a network) ----
// Sec-WebSocket-Accept value for a client key (base64).
std::string WebSocketAcceptKey(const std::string& clientKeyBase64);
// One client->server frame (FIN=1), masked with `mask`.
std::string BuildClientFrame(uint8_t opcode, const std::string& payload, const uint8_t mask[4]);

struct WsFrame
{
    uint8_t opcode = 0;
    bool fin = true;
    std::string payload;
};

// Incremental server->client frame parser. Frames from a server must not be masked.
class WsFrameParser
{
public:
    void Feed(const uint8_t* data, size_t length);
    // Returns true and fills `out` when a complete frame is available. Sets `error()` on protocol violations.
    bool Next(WsFrame* out);
    bool failed() const { return m_failed; }
    static constexpr size_t kMaxPayload = 64 * 1024;

private:
    std::string m_buffer;
    bool m_failed = false;
};

class RankClient
{
public:
    enum class State : uint8_t { Idle = 0, Connecting, Open, Closed, Failed };

    RankClient();
    ~RankClient();
    RankClient(const RankClient&) = delete;
    RankClient& operator=(const RankClient&) = delete;

    // serverUrl: https://host[:port] (or http://127.0.0.1:port for a local dev server). token is never logged.
    bool Start(const std::string& serverUrl, const std::string& token);
    void Stop();

    State GetState(std::string* outError = nullptr, int* outCloseCode = nullptr) const;
    void Send(const std::string& jsonText);   // queued; sent by the worker
    bool Poll(std::string* outJson);          // next received text message, if any

private:
    void WorkerMain(std::string host, std::string port, bool tls, std::string path);

    mutable std::mutex m_mutex;
    State m_state = State::Idle;
    std::string m_error;
    int m_closeCode = 0;
    std::deque<std::string> m_incoming;
    std::deque<std::string> m_outgoing;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
};
}
