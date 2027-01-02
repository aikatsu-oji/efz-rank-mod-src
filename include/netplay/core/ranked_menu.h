#pragma once
// RANKED page (in-game ranked match, stage 2b).
// Fetches /stats, /leaderboard and /me on a worker thread and shows a copy of the result.
// Design: docs/ (efz-rank-mod repository).
#include <string>
#include <vector>

#include "netplay/core/menu_model.h"

namespace netplay::ranked_menu
{
const netplay::menu::NetplayMenuSpec* GetMenuSpec();

bool EnterMenu();   // start fetching (page opened)
void QuickToggleMode(bool ranked); // NETPLAY main menu: switch RANKED MATCH / FREE MATCH on or off (search starts or stops right away)
bool QuickModeOn(bool ranked);
std::string LobbyName(const std::string& fallback);   // the name to show in the lobby: the ranked name when registered (so the lobby and the ranked menu match), otherwise the given one
void OpenSettings(int row = 0); // row: 0 = Ranked Match, 1 = Free Match (cursor start) // open the settings screen (same one as F4) from the NETPLAY menu
void LeaveMenu();   // drop the result (page closed)

// REFRESH. Does nothing while a fetch is running.
bool ExecuteAction(netplay::menu::NetplayMenuAction action);
// Left/right on a switch row (Ranked Match / Free Match) flips it. Returns true when handled.
bool HandleInput(uint32_t screenContext, const uint8_t* inputBytes, uint32_t* inactivityCounter);

// In-game dialog (drawn over any screen while a ranked search / match offer is in progress and the RANKED page is closed).
// Keys: F2 = accept the match (only while the game window is in the foreground).
// Ranking / Players: rows per page. Left / right turns the page, and the drawing shows the page that holds the cursor, so both sides use this number.
inline constexpr int kRankPageRows = 6;
inline constexpr int kReplayPageRows = 5;   // the replay list (its rows show both players)

struct DialogInfo
{
    std::string title;     // main message
    std::string detail;    // second line (opponent, rank)
    std::string hint;      // small key help
    std::vector<std::string> note;   // several lines, drawn as a box at the bottom centre (nothing to answer): the server has paused the search
    std::string buttons[3];  // empty = not shown (the third one: result screen only, "stop searching too")
    std::string modeTag;     // "Ranked Match" / "Free Match" label on top of the match-found windows (empty = none)
    bool modeCustom = false; // custom match: purple
    bool modeRanked = false; // colours of that window: ranked = gold, free = light blue
    int buttonCount = 0;
    int selected = 0;        // highlighted button
    int countdown = -1;      // big number (seconds left), -1 = none
    bool urgent = false;   // a match is waiting for your answer
    bool searching = false;  // 探している間の帯（最初の画面では、札に出ているので描かない）
    // Result screen between two games (continue / quit / quit and stop searching): buttons[0..2], selected, countdown are used; the rest is below
    bool rematch = false;
    std::string rmMe, rmOpp;         // names (mine / the opponent's)
    int rmNeed = 2, rmLeftMs = 0, rmLimitMs = 20000;
    std::string detailRank;                  // shown after detail: the opponent's rank name (as an image when there is one)
    std::string rmMeRank, rmOppRank;         // rank names (both modes); empty = not known
    std::string rmPoints, rmDelta;           // ranked only: "45pt", "+12"
    int rmDeltaSign = 0;   // wins that decide the match, time left to answer
    int rmMineState = 0, rmPeerState = -1;   // ranked::BetweenChoice: -1 nothing known / 0 choosing / 1 continue / 2 quit
    std::string rmMineNote, rmPeerNote;      // short line under each side's buttons
    int rmMine = 0, rmTheirs = 0;    // wins so far, from my side
    bool compact = false;  // draw as a small box at the top left (no screen dimming)
    bool banner = false;   // draw as the slim banner at the bottom centre (auto-accept: nothing to answer, just a notice)
    // Settings screen (full screen, console-game style): switches, profile, help.
    bool settings = false;
    std::string header, tab;
    std::string onlineText;       // Multi Menu only: "Online: 12 ..." (top right). Empty = not known, draw nothing
    std::string rowLabel[5], rowValue[5];   // 0 Ranked Match / 1 Free Match / 2 Auto Accept / 3 Upload Replays / 4 Return to Training (ranked::kPanelRows)
    bool rowOn[5] = {false, false, false, false, false};
    std::string profileName, profileRank;
    std::string help, status, backHint;
    std::string tabs[8];
    int tabIndex = 0;             // 7 = Character, 0 = Matchmaking, 1 = Controller, 2 = Player Profile, 3 = Ranking, 4 = Replays, 5 = Chat
    // Chat tab (tabIndex 5): categories on the left, the phrases of the chosen category on the right, the recent messages below.
    std::vector<std::string> chatCats, chatItems, chatLog;
    struct ChatMsg { std::string name, title, text; bool mine = false; };
    std::vector<ChatMsg> chatMsgs;   // the message list as structured rows (name, title chip, text, mine); chatLog is kept for the plain lines
    // Multi Menu (tile screen): Profile / Ranking / Replays. The tiles are drawn instead of a tab body; a sub-screen has no tab row.
    bool multiGrid = false, tabless = false;
    bool netCards = false;   // EFZ Network screen: tall cards (Ranking / Replays), multiTile[0..1], multiSel
    bool subFull = false;    // a full-width sub screen without a tab row (Ranking / Replays opened from EFZ Network)
    std::string multiTile[7];   // [4] = Command List、[5] = Combo Trial（入れているビルドだけ。無ければ空）（マルチメニューだけ）
    int multiSel = 0;
    // News tile (Multi Menu): which tile it is (-1 = none; it is always the last one), and whether there is news the player has not opened yet (a small NEW mark on the tile)
    int multiNewsIdx = -1;
    bool multiNewsUnread = false;
    // News screen (opened from that tile): the lines of the news document (heading = a "■" line; empty text = blank line), the scroll position in drawn lines,
    // and a note shown in the middle when there are no lines (loading / none / failed)
    bool newsView = false;
    struct NewsRow { bool heading = false; std::string text; };
    std::vector<NewsRow> newsRows;
    int newsScroll = 0;
    std::string newsNote;
    int chatCatSel = 0;           // chosen category (always highlighted)
    int chatItemSel = -1;         // highlighted phrase, -1 when the cursor is not in the list
    std::string chatNote;
    // Character tab (tabIndex 7): the grid of icons (cursor = highlighted, chosen = the one that is kept; -1 = none). The chosen one is also drawn on the Matchmaking tab.
    int charCursor = 0, charChosen = -1;
    std::string charNote;         // small text under the grid (the name of the highlighted character)
    bool chatOnly = false;        // the chat screen on its own (no tab row)
    std::string chatHeadPhrases, chatHeadMessages;   // titles of the two boxes (phrases / messages)
    std::string chatOpenLabel;    // label of the bar that opens the phrase box (message view)
    bool chatPicker = false;      // the phrase box is open (otherwise only the message list is shown)
    // Controller tab (tabIndex 1): left menu (player / change keys / revert) and the 8 bindings of the chosen player.
    std::string ctrlTitle, ctrlNote;
    std::string ctrlMenu[3], ctrlMenuValue[3];
    int ctrlMenuSel = -1;         // highlighted item of the left menu, -1 when the cursor is not there
    int ctrlListSel = -1;         // highlighted binding, -1 when the cursor is not there
    bool ctrlCapture = false;     // waiting for a key / button / stick for the highlighted binding
    std::string ctrlSlot[8], ctrlBind[8];
    bool tabFocus = false;        // cursor is on the tab row
    bool backFocus = false;       // cursor is on the Back button
    std::string titleBtn;         // multi menu: label of the "back to title" button next to Back (empty = hidden: already on the title screen)
    bool titleBtnFocus = false;   // cursor is on that button
    std::string charBtn;          // multi menu on a battle screen: label of the "back to character select" button (empty = hidden)
    bool charBtnFocus = false;
    struct ProfLine { int kind = 0; std::string left, mid, right, b1, b2; bool b1On = true, b2On = true; std::string tag; std::string p1, p2, t1, t2; };   // p1 / p2, t1 / t2: a replay list row's two players and their titles   // tag: a small label next to the right text (the Win / Lose chip of a replay row)   // kind: 0 normal / 1 heading / 2 name / 3 gold / 4 win / 5 lose / 6 spacer
    std::vector<ProfLine> profLines;
    // Player profile screen (opened from the Multi Menu): the data of the SF6-style "fighter profile" panel. valid = false: the old line list is drawn instead (loading / error)
    struct ProfileCard
    {
        bool valid = false;
        std::string name, titleText, rankText, ratingText, gamesText, charName, rename, charLabel, presence;
        std::string userId;                                 // own profile only: the player id, already shortened ("USER ID" line). Never the token. Empty = not shown
        int charIdx = -1;                                   // the chosen character (chara_art index), -1 = none
        struct Slice { std::string name; int games = 0; };
        std::vector<Slice> slices;                          // most played characters (games, most first)
        struct Rec { std::string label, wl, rate; };
        Rec rec[3];
        struct Recent { std::string mode, opp, score, result; int kind = 0; };   // kind: 4 win / 5 lose / 0 other
        std::vector<Recent> recent;
        std::string noRecent;                               // shown when there is no match yet
    } prof;
    // Ranking / Replays full screens (subFull): a list on one side (subRows, subSel = cursor row, -1 = none), a card on the other (subCard).
    // subRows: kind 3 = my row (gold) / 4 win / 5 lose; left = name, mid = position or date, right = rank or result.
    std::vector<ProfLine> subRows, subCard;
    bool subPlayers = false;   // the players list (with subRank): the badge shows the online state (b2 = online / searching / in_match / ""), mid = its label
    bool subRank = false;   // the ranking list: rows with a rank badge (left = name, mid = position, right = rank, tag = title text)
    struct RankCard { bool valid = false; std::string name, title, tier, rating, pos; int charIdx = -1; std::vector<std::string> lines; } rkcard;   // my card on the ranking screen
    bool restartNeeded = false;   // a newer mod DLL was installed: it is used from the next game start (shows a notice at the top right)
    bool subFilterOn[3] = {false, false, false};   // replay filters: highlighted when a filter is applied
    // Replay card (list level): the two players with their characters, the score, and one line per game. valid = false: the plain subCard lines are drawn
    struct ReplayCard
    {
        bool valid = false;
        std::string host, guest, score, tag, mode, date;
        int kind = 0;                       // 4 win / 5 lose / 0 other (from my side)
        int hostIdx = -1, guestIdx = -1;    // chara_art index of the first game's characters, -1 = unknown
        std::string hostChar, guestChar;    // their names (shown under the faces)
        struct Game { int no = 0; std::string h, g; int hi = -1, gi = -1; int win = -1; };   // win: 0 host / 1 guest / -1 unknown
        std::vector<Game> games;
        int videos = 0;
    } rcard;
    int subSel = -1;
    // Profile screen: the title picker (two rows: the title, and its character / years when it takes one). titleFocus: 0 / 1 = the row with the cursor, -1 = none.
    bool titleEdit = false, titleHasParam = false;
    // Friends (EFZ Network > Friends). The card on the right is rkcard. stateKind: 0 offline / none, 1 online, 2 searching, 3 in a match
    struct FriendRow { std::string name, tag, tier, state; int stateKind = 0; std::string btn[2]; };
    int friendBadge = 0;            // requests waiting: a number on the Friends card and on its heading
    bool friendsView = false, friendOnHeads = false;
    std::string friendHeads[4], friendEmpty, friendNote;
    int friendSection = 0, friendSel = 0, friendCol = 0;   // friendCol: 0 = the name, 1.. = button
    std::vector<FriendRow> friendRows;
    // Buttons under another player's profile (empty = none), and the question asked before blocking
    std::vector<std::string> profBtns;
    int profBtnSel = -1, profDangerIdx = -1;
    std::string profState, profNote;
    bool confirmOn = false;
    int confirmSel = 1;             // 0 = yes, 1 = cancel
    bool confirmDanger = true;      // the "yes" button is red (block); blue for a friend request
    std::string confirmTag;         // label on top of the box (custom match), empty = none
    bool confirmOnly = false;       // no menu behind: only this box, on top of the game (an invite arrived / waiting for the answer)
    // The row above those buttons: invite to a custom match (empty = hidden). off = grey, the reason is in profNote
    std::string profInvite;
    bool profInviteOff = false, profInviteSel = false;
    std::string confirmTitle, confirmLine1, confirmLine2, confirmYes, confirmNo;
    bool profView = false;   // another player's profile (from the ranking / players list): the same panel, with a big standing art on the left instead of the multi menu tiles
    bool titleEditing = false;   // the title row is in edit mode (left/right choose; Enter saves, Esc cancels). Not editing: the row only shows the title, and no key changes it
    int titleFocus = -1;
    std::string titleLabel, titleValue, titleParamLabel, titleParamValue, titleNote;
    // The title list (opened with Enter on the title row): the names to choose from (drawn as plates when their image is ready), the cursor, and the heading.
    // Second step for a title that takes a character / years: the same list, with one entry per character / year.
    bool titleListOpen = false;
    std::vector<std::string> titleList;
    int titleListSel = 0;
    std::string titleListHead;
    std::string subFilter[3];   // Replays: the filter chips (mode / mine / video)
    int subCol = 0;             // Replays, game rows: the button with the cursor (0 = save, 1 = video)
    int subFilterSel = -1;      // chip with the cursor, -1 = none
    bool subReplayList = false;   // the replay list itself (not one match's games): tall rows, shown page by page
    bool subPrev = false, subNext = false;   // the replay list has a page before / after this one
    std::string subPage;        // e.g. "1-20 / 57"
    std::string subNote;      // short result line under the card (e.g. replays saved)
    bool subReplay = false;   // true: Replays (list on the left, detail card on the right); false: Ranking (my card on the left, list on the right)
};
bool HasDialog();                 // cheap; safe to call every frame

// NETPLAY の最初の画面の札に出す、自分の情報と探索の状態（文字は、表示する言語にしてある）
struct MainCardsInfo
{
    std::string name;                       // 空 = まだ分からない
    std::string rank;                       // 「8級 49pt」、未登録、サーバーにつながらない、など。空 = まだ分からない
    bool wantRanked = false, wantFree = false;          // 探すスイッチ
    bool searchingRanked = false, searchingFree = false; // 探している最中
    int queuedSeconds = 0;
    bool noticeShown = false;               // 「相手が対戦を取り消しました」などを、下の帯に出している（一言は休む）
    bool offerPending = false;              // 成立して、答え待ち・接続中
};
bool ChatScreenOpen();         // チャットだけの画面が開いている
std::string ChatKeyLabel();   // チャットを開くキーの表示名
bool GetMainCardsInfo(MainCardsInfo* out);  // ゲームの毎フレームから呼べる（ロックが取れなければ false）
void RefreshForMainCards();                 // 最初の画面が出たとき、段位などを取り直す（間隔は空ける）
// News screen: the overlay tells the menu how far the text can be scrolled (it does the line wrapping, so only it knows). Any thread.
void ReportNewsScrollMax(int maxScroll);
// True while a match offer is waiting for the player's answer: the game itself must not see the menu keys.
bool InputBlocked();
// True while a panel is open over an offline battle screen: the battle update is skipped (the game is held still).
bool IsBattleFrozen();
// メニュー用の入力（押している間 true）: キーボードの矢印・Enter・X、ゲームのキー設定（1P の方向・決定）、パッド（XInput の方向・A・B）。
// ランクのパネルの外（コンボトライアルのメニュー）から使う。ゲームの窓が前面のときだけ、キーボードを見る。
struct MenuKeys { bool up = false, down = false, left = false, right = false, ok = false, no = false, lb = false, rb = false, back = false, y = false; unsigned pad = 0; };   // lb / rb = パッドの L / R（肩のボタン）
MenuKeys ReadMenuKeys();
// コンボトライアルを、動かしてよいか（通信対戦・ランクの対戦の間は false。一覧を開くと対戦が止まるので、そのあいだは出さない）
bool TrialAllowed();
// コンボトライアルの一覧の「マルチメニュー」から: 次の更新で、マルチメニューを開く
void RequestMultiMenu(int tile = -1);   // tile: 開いたときに、カーソルを置くタイル（-1 = 先頭）
bool ExitRecoveryPending();       // the return to the menu after a match is waiting to be started (PostFrameTick starts it)
void FrameHookTick();             // frame hook, every call: keeps the ranked session moving while the game update is stalled
bool SoloFreezeWanted();          // frame hook: the opponent cannot hold the result screen; this side stops its own game update there
bool HoldResultAfterPeerGone(int signals);   // frame hook: true = the teardown after the opponent left is held back this frame (the result screen stays)
// Called every frame while the battle update is held still: refreshes the game's input bytes so the menu can read the game's own key / pad bindings.
void PumpInputWhileFrozen();
bool PreviewFreezeHold();   // 試験用: 見本のカードの間、ゲームの更新を止める
bool GetDialog(DialogInfo* out);  // false when nothing to show (or the state is busy)

// Esc while the settings panel is open: the panel closes and the game never sees the key (so it does not quit).
// Called from the window procedure for the Esc key messages. Returns true when the message must be swallowed.
bool CaptureEscKey(bool keyDown, bool keyUp);
bool NetplayCancelKeyPressed();   // NETPLAY の画面で、キーボードの X が押された瞬間。取り消しの判定のたびに 1 回だけ呼ぶ

// Called every frame from the session bridge tick (menu open or not): keeps the connection, the match and the game in step.
void BackgroundTick();

// Called right after the game's per-frame update finished (outside the update). Starts the pending "match over" return to the menu there,
// because the gameplay exit recovery is refused while the update is still running.
// Called every rendered frame (from the D3D9 overlay): keeps the ranked panel key and the search running on screens where the game input hook is silent (e.g. training).
bool SpectatorEscPressed(bool physical);   // 観戦の見張りのスレッドから、毎回呼ぶ。true = 観戦をやめる
void SpectatorEscIdle();                   // 同じ。観戦していない間
void RenderTick();
void PostFrameTick();

std::string BuildRowPrimaryText(netplay::menu::NetplayMenuAction action);
std::string BuildRowSecondaryText(netplay::menu::NetplayMenuAction action);
std::string BuildFooterText(netplay::menu::NetplayMenuAction selectedAction);
}
