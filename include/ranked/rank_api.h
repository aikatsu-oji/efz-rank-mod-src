#pragma once
// ランクマッチ用サーバーの REST クライアント（読み取りだけ: /stats, /leaderboard, /me）。
// すべて、ブロックする（通信が終わるまで返らない）。呼び出し側は、必ず、作業用スレッドで呼ぶこと。
// 通信は、同梱の mbedTLS（tls::HttpGet）。サーバー証明書は、検証する（verifyPeer=true）。
#include <string>
#include <utility>
#include <vector>

#include "ranked/chat_phrases.h"
#include "ranked/titles.h"

namespace ranked
{
namespace json { struct Value; }

struct ServerStats
{
    bool ok = false;
    int online = 0;
    int queueRanked = 0;
    int queueFree = 0;
    int matches = 0;               // いま対戦中
    int lobbyUsers = 0;            // Concerto 本家のロビーではなく、このサーバーの presence
    int playersTotal = 0;
    int done24h = 0;
    bool maintenance = false;
    std::string maintenanceMessage;
    std::string notice;
    std::string error;
};

struct RankInfo
{
    bool placement = false;        // 認定戦の途中（段位なし）
    int placementGamesLeft = 0;
    bool hasRank = false;
    int tier = 0;
    std::string tierName;          // サーバーが返す表示名（例: 二段、1級）
    int points = 0;
    int games = 0;
    int freeGames = 0;
    int freeWins = 0;
};

struct LeaderRow
{
    std::string id;
    int position = 0;
    std::string name;
    TitleRef title;
    RankInfo rank;
    std::string presence;   // players list only: offline / online / searching / in_match
};

struct Profile
{
    bool ok = false;
    std::string id;     // the player id (GET /me and the profile responses). Not the token. Shown only on one's own profile screen
    std::string name;
    TitleRef title;
    std::vector<std::string> titles;   // the titles this player owns (ids)
    RankInfo rank;
    std::string error;
};

struct WinLoss { int wins = 0, losses = 0, draws = 0; };
struct RecentMatch
{
    std::string mode;        // ranked / free / custom
    std::string opponent;
    std::string opponentId;  // empty when the server did not send one
    std::string result;      // win / lose / draw
    int scoreMe = 0, scoreOpp = 0;
    bool hasDelta = false;   // ランクの増減（ランク戦だけ）
    int delta = 0;
};
struct ProfileDetail         // GET /me/profile（自分の戦績・直近の対戦）
{
    bool ok = false;
    bool hasRating = false;
    int rating = 0;
    int games = 0;
    WinLoss rankedRecord, freeRecord, customRecord;
    std::vector<RecentMatch> recent;
    struct CharStat { std::string name; int games = 0, wins = 0; };
    std::vector<CharStat> characters;   // 使用キャラ（試合数の多い順）
    std::string presence;               // offline / online / searching / in_match（他人のプロフィールだけ）
    std::string error;
};

struct ReplayRow             // GET /me/replays（自分の対戦のうち、リプレイがあるもの。新しい順）
{
    std::string mode;        // ranked / free / custom
    std::string opponent;
    long long at = 0;        // 終了（または成立）の時刻（ミリ秒）
    int result = -1;         // 1 = 勝ち / 0 = 負け / -1 = 引き分け・不明
    int games = 0;
    int replays = 0;         // リプレイがある本数
    int videos = 0;          // 動画になっている本数
    std::vector<std::pair<int, std::string>> replayIds;   // (何本目, リプレイの id)。ゲームの REPLAY に入れるために、ダウンロードする
};

// ---- friends / blocks ----
// One person of the friend and block lists. presence: in_match / searching / online / offline (friends only). at: since / at (ms).
struct Person { std::string id, name; RankInfo rank; TitleRef title; std::string presence; long long at = 0; };
struct FriendList { std::vector<Person> friends, incoming, outgoing; int maxFriends = 200, maxOutgoing = 30; };
struct ApiResult { bool ok = false; int status = 0; std::string code, state, error; };   // status 0 = nothing was answered; code: the server's "error"
bool ParseFriends(const std::string& body, FriendList* out);
bool ParseBlocks(const std::string& body, std::vector<Person>* out);
// Blocking. status (may be null): the HTTP status, so that 404 (a server without the API) can be told apart.
bool FetchFriends(const std::string& serverUrl, const std::string& token, FriendList* out, int* status = nullptr);
bool FetchBlocks(const std::string& serverUrl, const std::string& token, std::vector<Person>* out, int* status = nullptr);
ApiResult PutFriend(const std::string& serverUrl, const std::string& token, const std::string& id);      // request, or accept
ApiResult DeleteFriend(const std::string& serverUrl, const std::string& token, const std::string& id);   // remove / cancel / reject
ApiResult PutBlock(const std::string& serverUrl, const std::string& token, const std::string& id);
ApiResult DeleteBlock(const std::string& serverUrl, const std::string& token, const std::string& id);

bool FetchStats(const std::string& serverUrl, ServerStats* out);
bool FetchLeaderboard(const std::string& serverUrl, int page, std::vector<LeaderRow>* out, std::string* error);
// Every registered player (online first), 50 per page. Same row shape as the leaderboard plus "presence".
bool FetchPlayers(const std::string& serverUrl, int page, std::vector<LeaderRow>* out, std::string* error);
bool FetchMe(const std::string& serverUrl, const std::string& token, Profile* out);

// 名前を登録して、トークンを受け取る（POST /auth/register）。トークンは、ログにも画面にも出さない。
bool RegisterPlayer(const std::string& serverUrl, const std::string& name, std::string* token, std::string* error);

// 表示名を変える（PATCH /me）。探している間・対戦中は、サーバーが断る（error に "http 409" など）。
bool RenamePlayer(const std::string& serverUrl, const std::string& token, const std::string& name, std::string* error);
// PUT /me/title: choose the displayed title (id empty = automatic). chr / years: the parameter of a title that takes one. Blocking.
bool PutMyTitle(const std::string& serverUrl, const std::string& token, const std::string& id, const std::string& chr, int years, std::string* error);
bool FetchTitles(const std::string& serverUrl, TitleCatalog* out);   // GET /titles (no login)
bool FetchChatPhrases(const std::string& serverUrl, ChatCatalog* out);   // GET /chat/phrases (no login)
// GET /replays (search over every match on the server that has replays), like the launcher's Replay screen.
struct ReplayGame { int no = 0; std::string winner, hostChar, guestChar, replayId; bool video = false; };   // winner: host / guest / ""
struct ReplayMatch
{
    std::string matchId, mode, host, guest, role, winner;   // mode: ranked / free / custom; role: host / guest / "" (not mine)
    long long at = 0;
    TitleRef hostTitle, guestTitle;   // empty id = the server did not send it
    std::vector<ReplayGame> games;
    int hostWins() const { int n = 0; for (const ReplayGame& g : games) { if (g.winner == "host") { ++n; } } return n; }
    int guestWins() const { int n = 0; for (const ReplayGame& g : games) { if (g.winner == "guest") { ++n; } } return n; }
    bool anyVideo() const { for (const ReplayGame& g : games) { if (g.video) { return true; } } return false; }
};
struct ReplaySearch { std::vector<ReplayMatch> items; int total = 0; };
// mode: "" / "ranked" / "free". Blocking: call from a worker thread.
bool FetchReplaySearch(const std::string& serverUrl, const std::string& token, const std::string& mode, bool mine, bool videoOnly, int offset, int limit, ReplaySearch* out, std::string* error);
bool ParseReplaySearch(const std::string& body, ReplaySearch* out);
// GET /replays/{id}/video: the Google Drive download address of the video and its size (0 = unknown). The address is checked to be the Drive download address.
bool FetchVideoInfo(const std::string& serverUrl, const std::string& token, const std::string& replayId, std::string* url, long long* size, std::string* error);
// GET /replays/{id}: the raw .rep bytes of one game. Blocking: call from a worker thread.
bool DownloadReplay(const std::string& serverUrl, const std::string& token, const std::string& replayId, std::string* bytes, std::string* error);
bool FetchMyReplays(const std::string& serverUrl, const std::string& token, std::vector<ReplayRow>* out);
// GET /players/{id}/profile: another player's profile (name / title / rank) and record. Blocking.
bool FetchPlayerProfile(const std::string& serverUrl, const std::string& token, const std::string& id, Profile* prof, ProfileDetail* detail, std::string* error);
// Handover code (reissue the token). IssueClaimCode: POST /me/claim-code (own token) -> a one-time "XXXXX-XXXXX" code and its expiry (ms).
// RedeemClaimCode: POST /auth/claim (no auth) -> the id / name / NEW token of the account that issued the code (the old token stops working).
// On failure *error is "invalid_code" (wrong / expired), "rate_limited", or a generic text. The code and the token are never logged. Blocking.
bool IssueClaimCode(const std::string& serverUrl, const std::string& token, std::string* code, long long* expiresAtMs, std::string* error);
struct ClaimResult { std::string id, name, token; };
bool RedeemClaimCode(const std::string& serverUrl, const std::string& code, ClaimResult* out, std::string* error);
bool FetchMyProfileDetail(const std::string& serverUrl, const std::string& token, ProfileDetail* out);
// Reports one finished game (POST /matches/{id}/games). winner: "host" / "guest". Blocking: call from a worker thread.
bool PostGameResult(const std::string& serverUrl, const std::string& token, const std::string& matchId, int gameNo,
    const std::string& winner, std::string* error, const std::string& hostChar = std::string(), const std::string& guestChar = std::string());
// hostChar / guestChar: the character names (e.g. "Akane", "Nayuki (Awake)"); empty = not known (sent as null).

// 解析だけ（通信なし）。試験用に公開。
bool ParseStats(const std::string& body, ServerStats* out);
TitleRef ParseTitleRef(const json::Value& v);   // "title" / "titleChar" / "titleYears" of a server object
bool ParseLeaderboard(const std::string& body, std::vector<LeaderRow>* out);
bool ParseTitleCatalog(const std::string& body, TitleCatalog* out);
bool ParseProfile(const std::string& body, Profile* out);
bool ParseProfileDetail(const std::string& body, ProfileDetail* out);
bool ParseMyReplays(const std::string& body, std::vector<ReplayRow>* out);
}
