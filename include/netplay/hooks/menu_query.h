#pragma once

namespace netplay::hooks
{
bool IsNetplayMenuActive();

bool IsOnlineSimulationUiSuspended();

bool IsLobbyBackgrounded();
}

namespace netplay::debug_overlay { struct MainCardsView; }

namespace netplay::hooks
{
// NETPLAY の最初の画面の札を描く場面か（中の画面や、ゲーム側の確認の窓が出ている間は false）。out があれば、中身も入れる
bool GetMainCards(netplay::debug_overlay::MainCardsView* out);
// NETPLAY の「LOBBY BROWSER」の画面にいる（または、ロビーの部屋を開いたまま、対戦している）。ロビーにいる人の数を、サーバーに知らせるために使う。
bool IsInLobby();
bool IsLobbyPresenceLost();
const char* LobbyPresenceChallenger();
}
