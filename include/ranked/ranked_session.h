#pragma once
// Ranked-match session state machine (stage 3: search, found, accept/decline, cancel, maintenance notice;
// stage 4: match.start -> connecting/playing -> result).
// Pure logic: no I/O. The caller feeds connection events and server messages, and sends what TakeOutbox() returns.
#include "ranked/search_pause.h"
#include "ranked/titles.h"
#include <cstdint>
#include <string>
#include <vector>

namespace ranked
{
namespace json { struct Value; }
enum class SessionPhase : uint8_t
{
    Offline = 0,   // not connected
    Connecting,
    Connected,     // idle, ready to search
    Queued,
    Found,         // a match was found; waiting for our accept
    Accepted,      // we accepted; waiting for the opponent
    Failed,        // connection lost / replaced
    Starting,      // match.start received; the driver is connecting to the opponent and launching the game
    Playing,       // connected; the game is running
};

struct MatchOffer
{
    std::string matchId;
    std::string role;
    std::string mode;
    std::string opponentName;
    std::string opponentRank;
    int opponentTier = -1;         // the number of opponentRank; -1 = not sent (older server) or in placement games
    TitleRef opponentTitle;
    int acceptWithinMs = 20000;
    bool replayBoth = false;
};

// What the driver needs from match.start (stage 4).
struct MatchStart
{
    std::string matchId;
    std::string role;          // "host" / "guest"
    std::string mode;
    std::string relayKey;
    std::string peerHost;      // empty when the server has no direct endpoint for the opponent
    int peerPort = 0;
    bool custom = false;
    bool replayBoth = false;
};

struct SessionView
{
    SessionPhase phase = SessionPhase::Offline;
    std::string searchMode;        // "ranked" / "free" / "both"
    int queuedSeconds = 0;
    MatchOffer offer;
    int acceptSecondsLeft = 0;
    int missedOffers = 0;          // offers that ran out without an answer, in a row (cleared by an answer or a match)
    bool maintenance = false;
    std::string maintenanceMessage;
    std::string notice;            // last event, one short line (English, shown on the page)
    bool matchReady = false;       // match.start arrived
    bool matchActive = false;      // Starting or Playing: the connection and the game own the session
    // From the game.result / match.result of the running match (cleared at match.start)
    bool myRankKnown = false;      // false: no result has arrived yet
    bool myPlacement = false;      // still in placement games (no rank)
    std::string myRankName;        // tier name from the server (e.g. "二段")
    int myTier = -1;               // its number
    int myPoints = 0;
    bool pointsDeltaKnown = false; // ranked only: at least one game changed the points
    int pointsDelta = 0;           // sum over the games of this match
    std::string resultLine;        // last match.result summary (e.g. "WON 2-1"); empty until a result arrives
};

class Session
{
public:
    void Reset();
    void OnConnecting();
    void OnConnected();
    void OnClosed(int closeCode, const std::string& error);
    void OnMessage(const std::string& json, uint64_t nowMs);
    void Tick(uint64_t nowMs);
    // 対戦の結果で新しく付いた称号の id を、取り出す（取り出したら空になる）
    std::vector<std::string> TakeNewTitles() { std::vector<std::string> v; v.swap(m_newTitles); return v; }

    // Commands. Return false when the current phase does not allow them (nothing is queued for sending).
    bool Search(const std::string& mode, uint64_t nowMs);   // mode: "ranked", "free" or "both" (search both at once)
    bool Cancel();
    bool Accept();
    bool Decline();
    // Search pause (queue.paused): Search() refuses until it is over. Kept through Reset() (a reconnect does not end it).
    bool TakePaused() { const bool p = m_pausedNew; m_pausedNew = false; return p; }   // true once per message
    const SearchPause& Pause() const { return m_pause; }
    void ClearPause() { m_pause = SearchPause(); m_pausedNew = false; }                // another account
    void ClearMissedOffers() { m_missedOffers = 0; }
    // Lobby chat: send a preset phrase (by number), or ask the server for the recent messages. Both go through the outbox.
    void SayPhrase(int phraseId);
    void RequestChatHistory();

    std::vector<std::string> TakeOutbox();
    bool TakeAlert();                    // true once per found match (play the notification sound)
    SessionView View(uint64_t nowMs) const;

    // Stage 3 had no connection step: when the match starts, abort it politely instead of leaving the opponent waiting.
    void SetAbortOnStart(bool enable) { m_abortOnStart = enable; }

    // Stage 4. The observed public endpoint (from the UDP bridge) is sent with queue.join; digits and dots only.
    void SetEndpoint(const std::string& host, int port);
    // Declared with every queue.join (same field as the launcher: replayConsent). The server keeps replays only when both players consent.
    void SetReplayConsent(bool consent) { m_replayConsent = consent; }
    bool TakeStart(MatchStart* out);              // true once per match.start
    bool StartPending() const { return m_startPending; }   // a match.start has arrived and was not taken yet (does not take it)
    bool MatchConnected();                        // game connected: sends match.connected (non-custom)
    bool MatchAbort(const std::string& reason, const std::string& detail = std::string());   // "quit" / "self": sends match.abort and returns to Connected
    bool MatchLeave();                            // quit between two games ("match.leave"): only the finished games count. Returns to Connected
    int GamesSettled() const { return m_gamesSettled; }   // the last game the server has settled in this match (both reports arrived)
    // The match has ended in an orderly way and TakeMatchEnded has not been called yet: 0 = no (or aborted), 1 = decided by its games, 2 = the opponent left,
    // 3 = this side left (match.leave / quit sent, or the server said so)
    int EndedByResult() const { return m_ended ? m_endKind : 0; }
    int LastEndKind() const { return m_lastEndKind; }   // the same, kept until the next match starts
    bool TakeMatchEnded();                        // true once when the match is over (result/cancel/abort); the driver must clean up

private:
    void NoteProfile(const json::Value& v);
    SessionPhase m_phase = SessionPhase::Offline;
    std::string m_mode;
    uint64_t m_queuedAtMs = 0;
    MatchOffer m_offer;
    uint64_t m_foundAtMs = 0;
    bool m_maintenance = false;
    std::string m_maintenanceMessage;
    int m_missedOffers = 0;
    SearchPause m_pause;
    bool m_pausedNew = false;
    std::string m_notice;
    bool m_matchReady = false;
    bool m_alert = false;
    bool m_abortOnStart = true;
    bool m_replayConsent = false;
    std::string m_endpointHost;
    int m_endpointPort = 0;
    MatchStart m_start;
    bool m_startPending = false;
    bool m_ended = false;
    int m_endKind = 0, m_lastEndKind = 0;
    int m_gamesSettled = 0;
    bool m_myRankKnown = false, m_myPlacement = false, m_deltaKnown = false;
    std::string m_myRankName;
    int m_myPoints = 0, m_pointsDelta = 0, m_myTier = -1;
    std::string m_resultLine;
    std::vector<std::string> m_newTitles;   // 称号の id: game.result / match.result の newTitles（サーバーは1度しか知らせない）。取り出すまで、ためる
    std::vector<std::string> m_outbox;
};
}
