#pragma once
// Ranked match driver (stage 4): from match.start to the end of the games.
//   link   : local UDP bridge + hole punch / relay to the opponent (worker thread)
//   launch : starts the netplay session (host listens on the Revival port, guest joins the local bridge)
//   play   : auto-confirms the recommended input delay, reports each finished game to the server
// The driver never talks to the server over the WebSocket: it hands events back to the caller (Poll),
// which feeds them into the ranked::Session. All functions except the link worker run on the game thread.
#include <string>

namespace ranked { class UdpBridge; }

namespace netplay::ranked_match
{
struct Params
{
    std::string matchId;
    std::string role;        // "host" / "guest"
    std::string peerHost;    // empty: no direct endpoint known (relay only)
    int peerPort = 0;
    std::string relayKey;
    std::string nickname;    // our player name (shown in-game)
    std::string serverUrl;   // REST base (game results)
    std::string token;       // never logged
    std::string udpHost;
    int udpPort = 0;
    bool forceRelay = false;
    bool custom = false;     // custom match: no limit of games, never decided by wins
};

enum class Event { None, Connected, Abort };

void Begin(ranked::UdpBridge* bridge, const Params& params);
Event Poll(std::string* abortReason, std::string* abortDetail = nullptr);   // "self" / "quit"
void Tick();
void RestoreIniWhenIdle();   // EfzRevival.ini の Port / Address の控えが残っていたら戻す（毎フレーム呼んでよい）
void End(const char* why, bool cancelSession = true);              // stops threads, cancels the netplay session; safe to call when idle
bool Active();

// Between two games of a running match (the match goes on): the player is asked "continue / quit" (result screen) before the next character select.
// Both answers are exchanged over the UDP bridge: "continue" closes the prompt only when the opponent continues too (see ranked/between_sync.h).
bool BetweenGames();
// Custom match against an opponent that cannot hold the result screen (the launcher): "continue / quit" is never asked, so quitting is offered on the character select.
bool OpponentCannotAsk();
void MaskForLeaveBox(bool on);                  // keep this PC's input away from the game while the quit box is open
int BetweenRound();                             // number of finished games
int BetweenSecondsLeft();                       // seconds left to answer (0 = time is up: treated as "quit")
int BetweenMsLeft();
int GamesToWin();                               // wins that decide the match
void BetweenScore(int* mine, int* theirs);      // wins so far, from my side
void BetweenChoose(bool quit);                  // my answer (only the first one counts)
int BetweenMine();                              // ranked::BetweenChoice
int BetweenPeer();                              // ranked::BetweenChoice (kBetweenUnknown: nothing heard from the opponent)
int BetweenSinceMineMs();                       // time since my answer
// Called by the input hook once per input update of the game, with the current screen. True: the button bytes of both players must be cleared on this frame
// (keeps the game's result screen behind the prompt; see ranked/result_gate.h).
bool ResultFrame(int screen, bool preview, bool nativeFrame = true);   // nativeFrame: called from the game's own update (false: from the mod's pump while the update is stopped)
bool ResultHeld();                              // the game's result screen is being kept on
void ReleasePreview();                          // [debug preview] go on, as if both players had chosen "continue"
bool PreviewReleased();
// The match is over (decided, or one side left): the result screen stays, with "quit" as the only choice, until the player presses it (or the game leaves that screen).
bool FinalOpen();
// After the opponent's game has gone (it left, or the connection died) the game's own teardown would pull this side back to the menu.
// While the result screen is on and the player has not pressed "quit", the frame hook holds that teardown back (ranked_menu::HoldResultAfterPeerGone).
bool HoldResultScreen();                        // the result screen is on and the final card / prompt is still to be answered
bool ResultScreenOn();                          // the game's result screen is being kept (for the snapshot behind the card)
void NotePeerGone(int signals);                            // called by the frame hook while it holds: the opponent's game is gone
// The opponent cannot keep the result screen in sync (launcher, or an older mod). When the match ends on the result screen, this side keeps
// it alone: the buttons are ignored on this side only (the match is over, so going out of sync does not matter).
// SoloFreezeNow: the final card is up and the game update has stalled (the opponent's game silently stopped answering, so the netplay waits for
// its input) - this side stops its own update and draws / reads the card itself. Never while the game still runs: stopping first would stall
// the opponent's side in turn.
bool SoloFreezeNow();
bool FinalLost();                               // the final card is shown because the connection was lost (no result from the server)
void ServerEnded();                             // the server has ended the match (decided, or one side left) while the result screen is on: keep it, with the final card
void FinalLeave();
bool ResultsPosted();                           // true when no game result is still being sent to the server

// True while the handshake is running (host listening / handshake). The delay overlay lives in the netplay menu's update, which does not run on the plain
// title screen, so the title hook enters the netplay menu for the duration (otherwise the delay prompt is never answered and the handshake stalls).
bool NeedsNetplayMenu();

// Read by the delay overlay: confirm the recommended delay without a key press.
bool AutoConfirmDelay();
}
