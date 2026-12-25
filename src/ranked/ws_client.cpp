#include "ranked/ws_client.h"

#include "logger.h"
#include "mod_version.h"
#include "netplay/core/tls_http_client.h"

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>

#include <chrono>
#include <cstring>
#include <random>

namespace ranked
{
namespace
{
constexpr const char* kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr size_t kMaxIncomingQueue = 256;

std::string Base64(const unsigned char* data, size_t length)
{
    std::string out(((length + 2) / 3) * 4 + 4, '\0');
    size_t written = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&out[0]), out.size(), &written, data, length) != 0)
    {
        return std::string();
    }
    out.resize(written);
    return out;
}

bool TokenIsSafe(const std::string& token)
{
    if (token.empty() || token.size() > 512)
    {
        return false;
    }
    for (const char c : token)
    {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || c == '-' || c == '_' || c == '.' || c == '~' || c == '+' || c == '/' || c == '=';
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

// "https://host:port" -> host, port, tls
bool SplitServerUrl(const std::string& url, std::string* host, std::string* port, bool* tls)
{
    const size_t sep = url.find("://");
    if (sep == std::string::npos)
    {
        return false;
    }
    std::string scheme = url.substr(0, sep);
    for (char& c : scheme) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    if (scheme != "https" && scheme != "http")
    {
        return false;
    }
    *tls = (scheme == "https");
    std::string rest = url.substr(sep + 3);
    const size_t slash = rest.find('/');
    if (slash != std::string::npos)
    {
        rest = rest.substr(0, slash);
    }
    if (rest.empty())
    {
        return false;
    }
    const size_t colon = rest.rfind(':');
    if (colon != std::string::npos && rest.find(']') == std::string::npos)
    {
        *host = rest.substr(0, colon);
        *port = rest.substr(colon + 1);
    }
    else
    {
        *host = rest;
        port->clear();
    }
    if (port->empty())
    {
        *port = *tls ? "443" : "80";
    }
    return !host->empty();
}
}

std::string WebSocketAcceptKey(const std::string& clientKeyBase64)
{
    const std::string joined = clientKeyBase64 + kWsGuid;
    unsigned char digest[20] = {};
    if (mbedtls_sha1_ret(reinterpret_cast<const unsigned char*>(joined.data()), joined.size(), digest) != 0)
    {
        return std::string();
    }
    return Base64(digest, sizeof(digest));
}

std::string BuildClientFrame(uint8_t opcode, const std::string& payload, const uint8_t mask[4])
{
    std::string frame;
    frame.reserve(payload.size() + 14);
    frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));   // FIN + opcode
    const size_t len = payload.size();
    if (len < 126)
    {
        frame.push_back(static_cast<char>(0x80 | len));
    }
    else if (len <= 0xFFFF)
    {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((len >> 8) & 0xFF));
        frame.push_back(static_cast<char>(len & 0xFF));
    }
    else
    {
        frame.push_back(static_cast<char>(0x80 | 127));
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            frame.push_back(static_cast<char>((static_cast<uint64_t>(len) >> shift) & 0xFF));
        }
    }
    frame.append(reinterpret_cast<const char*>(mask), 4);
    for (size_t i = 0; i < len; ++i)
    {
        frame.push_back(static_cast<char>(static_cast<uint8_t>(payload[i]) ^ mask[i & 3]));
    }
    return frame;
}

void WsFrameParser::Feed(const uint8_t* data, size_t length)
{
    if (!m_failed && length > 0)
    {
        m_buffer.append(reinterpret_cast<const char*>(data), length);
    }
}

bool WsFrameParser::Next(WsFrame* out)
{
    if (m_failed || m_buffer.size() < 2)
    {
        return false;
    }
    const uint8_t b0 = static_cast<uint8_t>(m_buffer[0]);
    const uint8_t b1 = static_cast<uint8_t>(m_buffer[1]);
    if ((b0 & 0x70) != 0 || (b1 & 0x80) != 0)   // reserved bits / masked server frame
    {
        m_failed = true;
        return false;
    }
    uint64_t len = b1 & 0x7F;
    size_t header = 2;
    if (len == 126)
    {
        if (m_buffer.size() < 4) { return false; }
        len = (static_cast<uint64_t>(static_cast<uint8_t>(m_buffer[2])) << 8) | static_cast<uint8_t>(m_buffer[3]);
        header = 4;
    }
    else if (len == 127)
    {
        if (m_buffer.size() < 10) { return false; }
        len = 0;
        for (int i = 0; i < 8; ++i)
        {
            len = (len << 8) | static_cast<uint8_t>(m_buffer[2 + i]);
        }
        header = 10;
    }
    if (len > kMaxPayload)
    {
        m_failed = true;
        return false;
    }
    if (m_buffer.size() < header + len)
    {
        return false;
    }
    out->opcode = b0 & 0x0F;
    out->fin = (b0 & 0x80) != 0;
    out->payload.assign(m_buffer, header, static_cast<size_t>(len));
    m_buffer.erase(0, header + static_cast<size_t>(len));
    return true;
}

RankClient::RankClient() = default;

RankClient::~RankClient()
{
    Stop();
}

bool RankClient::Start(const std::string& serverUrl, const std::string& token)
{
    Stop();
    std::string host, port;
    bool tls = true;
    if (!SplitServerUrl(serverUrl, &host, &port, &tls) || !TokenIsSafe(token))
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::Failed;
        m_error = "bad server url or token";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::Connecting;
        m_error.clear();
        m_closeCode = 0;
        m_incoming.clear();
        m_outgoing.clear();
    }
    m_stop = false;
    // 版と経路（サーバーの運用ログ用）。サーバーは [0-9A-Za-z._-] だけ・24 字までに絞るので、こちらも同じにする
    std::string ver;
    for (const char* q = netplay::build_info::kVersion; *q != '\0' && ver.size() < 24; ++q)
    {
        const char c = *q;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-') { ver.push_back(c); }
    }
    if (ver.empty()) { ver = "unknown"; }
    const std::string path = "/ws?token=" + token + "&ver=" + ver + "&src=mod";   // the token is only ever put on the wire
    m_thread = std::thread(&RankClient::WorkerMain, this, host, port, tls, path);
    return true;
}

void RankClient::Stop()
{
    m_stop = true;
    if (m_thread.joinable())
    {
        m_thread.join();
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state == State::Open || m_state == State::Connecting)
    {
        m_state = State::Idle;
    }
}

RankClient::State RankClient::GetState(std::string* outError, int* outCloseCode) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (outError != nullptr) { *outError = m_error; }
    if (outCloseCode != nullptr) { *outCloseCode = m_closeCode; }
    return m_state;
}

void RankClient::Send(const std::string& jsonText)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_outgoing.size() < 64)
    {
        m_outgoing.push_back(jsonText);
    }
}

bool RankClient::Poll(std::string* outJson)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_incoming.empty())
    {
        return false;
    }
    *outJson = std::move(m_incoming.front());
    m_incoming.pop_front();
    return true;
}

void RankClient::WorkerMain(std::string host, std::string port, bool tls, std::string path)
{
    auto fail = [this](const std::string& why)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::Failed;
        m_error = why;
    };

    netplay::tls::SecureSocket socket;
    std::string err;
    if (!socket.Connect(host, port, tls, 8000, &err))
    {
        fail("connect: " + err);
        return;
    }

    std::random_device rd;
    unsigned char keyBytes[16];
    for (unsigned char& b : keyBytes) { b = static_cast<unsigned char>(rd() & 0xFF); }
    const std::string key = Base64(keyBytes, sizeof(keyBytes));

    std::string request = "GET " + path + " HTTP/1.1\r\nHost: " + host;
    if ((tls && port != "443") || (!tls && port != "80")) { request += ":" + port; }
    request += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key
        + "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: EFZRankMod/0.1\r\n\r\n";
    if (!socket.WriteAll(reinterpret_cast<const uint8_t*>(request.data()), request.size(), &err))
    {
        fail("handshake write: " + err);
        return;
    }

    // Read the HTTP upgrade response (until the blank line). Any bytes after it belong to the frame stream.
    std::string head;
    WsFrameParser parser;
    const auto handshakeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    uint8_t buffer[4096];
    for (;;)
    {
        if (m_stop) { return; }
        if (std::chrono::steady_clock::now() > handshakeDeadline) { fail("handshake timeout"); return; }
        const int n = socket.Read(buffer, sizeof(buffer), 250, &err);
        if (n < 0) { fail("handshake read: " + err); return; }
        if (n == 0) { continue; }
        head.append(reinterpret_cast<const char*>(buffer), static_cast<size_t>(n));
        const size_t end = head.find("\r\n\r\n");
        if (end != std::string::npos)
        {
            const std::string rest = head.substr(end + 4);
            head.resize(end);
            parser.Feed(reinterpret_cast<const uint8_t*>(rest.data()), rest.size());
            break;
        }
        if (head.size() > 16 * 1024) { fail("handshake too large"); return; }
    }
    if (head.compare(0, 12, "HTTP/1.1 101") != 0)
    {
        const size_t eol = head.find("\r\n");
        fail("server refused: " + head.substr(0, eol == std::string::npos ? head.size() : eol));
        return;
    }
    const std::string expect = WebSocketAcceptKey(key);
    if (head.find(expect) == std::string::npos)
    {
        fail("bad Sec-WebSocket-Accept");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::Open;
    }
    mod::Log("ranked: websocket open");

    auto sendFrame = [&](uint8_t opcode, const std::string& payload) -> bool
    {
        uint8_t mask[4];
        const uint32_t r = rd();
        std::memcpy(mask, &r, 4);
        const std::string frame = BuildClientFrame(opcode, payload, mask);
        std::string werr;
        return socket.WriteAll(reinterpret_cast<const uint8_t*>(frame.data()), frame.size(), &werr);
    };

    std::string pendingText;   // fragmented text message
    for (;;)
    {
        if (m_stop)
        {
            for (;;)   // 閉じる前に、溜まっている送信（queue.leave など）を、送り切る
            {
                std::string out;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_outgoing.empty()) { break; }
                    out = std::move(m_outgoing.front());
                    m_outgoing.pop_front();
                }
                if (!sendFrame(0x1, out)) { break; }
            }
            sendFrame(0x8, std::string("\x03\xE8", 2));   // close 1000
            return;
        }

        // outgoing
        for (;;)
        {
            std::string out;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_outgoing.empty()) { break; }
                out = std::move(m_outgoing.front());
                m_outgoing.pop_front();
            }
            if (!sendFrame(0x1, out)) { fail("write failed"); return; }
        }

        // incoming
        const int n = socket.Read(buffer, sizeof(buffer), 200, &err);
        if (n < 0)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_state = State::Closed;
            m_error = err;
            return;
        }
        if (n > 0)
        {
            parser.Feed(buffer, static_cast<size_t>(n));
        }
        WsFrame frame;
        while (parser.Next(&frame))
        {
            if (frame.opcode == 0x1 || frame.opcode == 0x0)   // text / continuation
            {
                pendingText += frame.payload;
                if (frame.fin)
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_incoming.size() < kMaxIncomingQueue)
                    {
                        m_incoming.push_back(std::move(pendingText));
                    }
                    pendingText.clear();
                }
            }
            else if (frame.opcode == 0x9)   // ping -> pong
            {
                if (!sendFrame(0xA, frame.payload)) { fail("write failed"); return; }
            }
            else if (frame.opcode == 0x8)   // close
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_state = State::Closed;
                if (frame.payload.size() >= 2)
                {
                    m_closeCode = (static_cast<uint8_t>(frame.payload[0]) << 8) | static_cast<uint8_t>(frame.payload[1]);
                }
                return;
            }
            // 0xA (pong) and binary frames are ignored
        }
        if (parser.failed())
        {
            fail("protocol error");
            return;
        }
    }
}
}
