#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "netplay/core/menu_model.h"
#include "netplay/core/options_cursor.h"

namespace netplay::options
{
constexpr int kVisibleRowCount = 8;

// 画面（重ね描き）が読む、いまの様子。文字は、翻訳済み
struct RowView
{
    bool header = false;
    std::string label;
    std::string value;
};
struct Snapshot
{
    std::vector<std::string> tabs;
    netplay::options_cursor::Cursor cursor;
    std::vector<RowView> rows;   // 画面に出る分（cursor.offset から）
    bool more = false;           // 下に続きがある
    std::string footer;
    // 小窓（保存・終了の確認、キーの割り当て、バージョン情報）。title が空なら、出さない
    std::string modalTitle;
    std::vector<std::string> modalLines;
    std::vector<std::string> modalChoices;
    int modalSelected = 0;
    std::string modalError;
};
Snapshot GetSnapshot();

const netplay::menu::NetplayMenuSpec* GetMenuSpec();

void ResetState();
bool EnterMenu();
void LeaveMenu();

bool IsVisibleRowAction(netplay::menu::NetplayMenuAction action);
bool IsHeaderRowAction(netplay::menu::NetplayMenuAction action);
std::string BuildRowLabel(netplay::menu::NetplayMenuAction action);
std::string BuildRowPrimaryText(netplay::menu::NetplayMenuAction action);
std::string BuildRowSecondaryText(netplay::menu::NetplayMenuAction action);
std::string BuildFooterText(netplay::menu::NetplayMenuAction selectedAction);

bool HandleVerticalNavigation(int currentSelection, int delta, int* outNextSelection);
bool HandleInput(uint32_t screenContext, const uint8_t* inputBytes, uint32_t* inactivityCounter, bool* escapeDown);
bool ExecuteAction(uint32_t screenContext, netplay::menu::NetplayMenuAction action);

bool DrawSaveOverlayGdi(uint32_t screenContext, bool allowWindowDc);
bool IsSaveOverlayActive();
int GetOptionsSlideOffsetX();
bool IsBusy();
// Rewrites the mod's [Others] section of EfzRevival.ini with comments; no-op when already tidy.
void TidyIniFile();
uint8_t GetMenuDetailForStateExport();
bool UseTournamentModeForOfflineVsHuman();
}
