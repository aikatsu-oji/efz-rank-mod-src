#pragma once

namespace netplay::hooks
{
bool IsNetplayMenuActive();

bool IsOnlineSimulationUiSuspended();

bool IsLobbyBackgrounded();
// NETPLAY の「LOBBY BROWSER」の画面にいる（または、ロビーの部屋を開いたまま、対戦している）。ロビーにいる人の数を、サーバーに知らせるために使う。
bool IsInLobby();
bool IsLobbyPresenceLost();
const char* LobbyPresenceChallenger();
}
