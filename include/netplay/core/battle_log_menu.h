#pragma once

#include <cstdint>
#include <map>
#include <utility>
#include <cstdint>
#include <string>
#include <vector>

#include "netplay/core/menu_model.h"

namespace netplay::battle_log
{
struct BattleLogMatch
{
    int lineNumber = 0;
    int matchIndex = 0;
    std::string date;
    std::string time;
    std::string p1CharacterRaw;
    std::string p2CharacterRaw;
    std::string p1CharacterDisplay;
    std::string p2CharacterDisplay;
    int p1Rounds = 0;
    int p2Rounds = 0;
    int p1Score = 0;
    int p2Score = 0;
    int durationSeconds = 0;
};

struct BattleLogSession
{
    int sessionIndex = 0;
    int lineNumber = 0;
    std::string date;
    std::string time;
    std::string p1Name;
    std::string p2Name;
    std::vector<BattleLogMatch> matches;
    std::string finalP1Character;
    std::string finalP2Character;
    std::vector<std::string> p1IconCharacters;
    std::vector<std::string> p2IconCharacters;
    bool p1SwitchedCharacter = false;
    bool p2SwitchedCharacter = false;
    int totalDurationSeconds = 0;
    int64_t sortKey = 0;
};

struct BattleLogFilter
{
    std::string playerName;
    std::string opponentName;
    std::string playerCharacter;
    std::string opponentCharacter;
    std::string setStatus;
    std::string gameCount;
    std::string characterSwitches;
};

struct BattleLogSummary
{
    std::string nickname;
    std::string secondaryNickname;
    int matchingSessions = 0;
    int totalSessions = 0;
    int completedSessions = 0;
    int emptySessions = 0;
    int setWins = 0;
    int setLosses = 0;
    int gameWins = 0;
    int gameLosses = 0;
    int totalGames = 0;
    int totalDurationSeconds = 0;
    double averageGamesPerCompletedSet = 0.0;
    int averageSetDurationSeconds = 0;
    int longestSetByDurationSeconds = 0;
    int longestSetByDurationSessionIndex = -1;
    int longestSetByGamesCount = 0;
    int longestSetByGamesSessionIndex = -1;
    std::string mostUsedCharacter;
    std::string mostUsedMatchup;
    std::vector<std::pair<std::string, int>> topCharacters;
    // Completed sets per name; consumed into topName when the summary is finalized.
    std::map<std::string, int> nameSetCounts;
    std::map<std::string, std::map<std::string, int>> nameCharacterCounts;
    std::string topName;
    std::string topNameCharacter;
    int topNameSets = 0;
    int64_t firstSortKey = 0;
    std::string firstTimestamp;
    std::string recentOpponent;
    std::string recentTimestamp;
    bool hasSessions = false;
    bool hasPerspective = false;
    bool isHeadToHead = false;
};

struct BattleLogDocument
{
    std::string sourcePath;
    std::string sourceEncoding;
    bool fileExists = false;
    bool saveBattleLogEnabled = true;
    std::vector<BattleLogSession> sessions;
    std::vector<std::string> characterOptions;
};

// 重ね描きする画面の中身（文字は、表示する言葉にしてある）
struct SetRowView
{
    std::string when, name, score;
    int outcome = 0;   // 0 なし / 1 勝ち / 2 負け
};
struct GameRowView
{
    std::string label, left, rounds, right, duration;
    int outcome = 0;
};
struct Snapshot
{
    int view = 0;       // 0 まとめ / 1 セット一覧 / 2 条件 / 3 セットの詳細
    int selected = 0;   // 画面ごとの項目の番号（GetMenuSpec の並び）
    std::string headerRight, description, keys;
    // まとめ
    std::string section;
    std::vector<std::pair<std::string, std::string>> stats;
    std::string recent;
    std::vector<std::string> buttons;   // まとめ: 4 つ。条件: 2 つ
    // セット一覧（行は、選べる順）
    std::string condition, empty;
    std::vector<SetRowView> sets;
    int preview = -1;                   // 右に中身を出す行
    std::string previewTitle, previewMeta, previewScore;
    std::vector<GameRowView> previewGames;
    bool hasPrev = false, hasNext = false;
    // 条件
    std::vector<std::pair<std::string, std::string>> fields;
    // 詳細
    std::string leftName, rightName, score, meta;
    std::vector<GameRowView> games;
};
Snapshot GetSnapshot(int selection);

const netplay::menu::NetplayMenuSpec* GetMenuSpec();

void ResetState();
bool EnterMenu();
void LeaveMenu();
bool ShutdownRenderOverlay();                       // only when the DLL is unloaded: really removes the hooks
bool SuspendRenderOverlayForOnlineSimulation();     // online match starts: the hooks stay installed but pass through until EnsureGameplayOverlayHook
bool EnsureGameplayOverlayHook();
// Draws one frame by ourselves (clear + EndScene, which draws our overlay + Present) when the battle update is held still for the menu. Returns false if no device is known yet.
bool WaitForGameDevice(uint32_t screenContext, uint32_t waitMs);   // 描画装置が失われていたら、作り直しを促して待つ。使えるなら true
bool RenderFrozenFrame();

std::string BuildRowLabel(netplay::menu::NetplayMenuAction action);
std::string BuildRowPrimaryText(netplay::menu::NetplayMenuAction action);
std::string BuildRowSecondaryText(netplay::menu::NetplayMenuAction action);
std::string BuildFooterText(netplay::menu::NetplayMenuAction selectedAction);

bool HandleVerticalNavigation(int currentSelection, int delta, int* outNextSelection);
bool HandleInput(uint32_t screenContext, const uint8_t* inputBytes, uint32_t* inactivityCounter);
bool HandleCancel(uint32_t screenContext);
bool ExecuteAction(uint32_t screenContext, netplay::menu::NetplayMenuAction action);

bool DrawOverlayGdi(uint32_t screenContext, bool allowWindowDc);
bool DrawImageOverlayGdi(uint32_t screenContext, bool allowWindowDc);
uint8_t GetMenuDetailForStateExport();

struct IconAdjust
{
    int offsetX = 0;
    int offsetY = 0;
    float scale = 1.0f;
};
IconAdjust& GetIconAdjust();
}
