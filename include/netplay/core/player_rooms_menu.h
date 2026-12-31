#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "netplay/core/lobby_client.h"
#include "netplay/core/menu_model.h"
#include "netplay/core/rooms_list.h"

namespace netplay::player_rooms
{
// 画面（重ね描き）が読む、いまの様子
struct Snapshot
{
    std::vector<netplay::lobby::PublicRoomSummary> rooms;
    netplay::rooms_list::Selection selection;
    bool createPublic = false;
    bool refreshing = false;
    bool editingCode = false;
    std::string codeText;   // 入力中の文字（カーソルつき）
    std::string codeError;
};
Snapshot GetSnapshot();
// コードの入力を確定したら、そのまま参加する
void OnRoomCodeCommitted(uint32_t screenContext);

const netplay::menu::NetplayMenuSpec* GetMenuSpec();

void ResetState();
bool EnterMenu();
void LeaveMenu();
void NotifyLobbySessionShutdownStarted();
void NotifyLobbySessionShutdownCompleted();

std::string BuildRowLabel(netplay::menu::NetplayMenuAction action);
std::string BuildRowPrimaryText(netplay::menu::NetplayMenuAction action);
std::string BuildRowSecondaryText(netplay::menu::NetplayMenuAction action);
std::string BuildFooterText(netplay::menu::NetplayMenuAction selectedAction);

bool HandleVerticalNavigation(int currentSelection, int delta, int* outNextSelection);
bool HandleInput(uint32_t screenContext, const uint8_t* inputBytes, uint32_t* inactivityCounter);
bool HandleCancel(uint32_t screenContext);
bool ExecuteAction(uint32_t screenContext, netplay::menu::NetplayMenuAction action);

bool GetInlineEditDisplayValue(
    netplay::menu::NetplayMenuAction action,
    std::string* outValue,
    bool includeCaret);
std::string GetRoomCode();
void SetRoomCode(std::string value);
uint8_t GetMenuDetailForStateExport();

bool ConsumePendingJoinedRoom(netplay::lobby::LobbyJoinedRoom* outJoinedRoom);
}
