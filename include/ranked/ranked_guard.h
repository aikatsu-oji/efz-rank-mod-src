#pragma once
// 通信対戦（ランク）の接続中の守り（純粋な判定。ゲームに依存しない。試験: ranked_tests）。
//  1. ランクの試合の接続中は、NETPLAY メニューの、セッションを始める操作（ホスト・参加・部屋・ロビー）を受け付けない。
//     （受け付けると、ゲーム自身のセッションと、ランクのセッションが、ぶつかる: "Session already active"）
//  2. ランクの host は、自分のポート（10800）の待ち受けだけを、自分のものとして認める。
//  3. セッションの開始が、いまの開始のあとで失敗したときは、待たずに中断する。
#include <cstdint>

#include "netplay/core/menu_model.h"

namespace ranked
{
inline bool BlocksDuringRanked(netplay::menu::NetplayMenuAction a)
{
    using A = netplay::menu::NetplayMenuAction;
    switch (a)
    {
    case A::OpenHost:
    case A::OpenJoin:
    case A::OpenPlayerRooms:
    case A::OpenLobby:
    case A::HostStart:
    case A::JoinConnect:
    case A::PlayerRoomsOpenJoin:
    case A::PlayerRoomsOpenCreate:
    case A::PlayerRoomsJoin:
    case A::PlayerRoomsCreate:
    case A::LobbySlot0:
    case A::LobbySlot1:
    case A::LobbySlot2:
    case A::LobbySlot3:
    case A::LobbySlot4:
    case A::LobbySlot5:
    case A::LobbyPlaying0:
        return true;
    default:
        return false;
    }
}

// host の待ち受け: 見えている待ち受けが、自分のポートのものか
inline bool HostListenerIsOurs(bool available, bool processMatches, bool portMatches, uint16_t observedPort, uint16_t ourPort)
{
    return available && processMatches && portMatches && observedPort == ourPort;
}

// セッションの開始の失敗: Failed になっていて、その印（phaseTick）が、開始を呼んだあとのものであること（前の試合の Failed を、拾わない）
inline bool StartFailedAfter(int phase, uint32_t phaseTick, uint32_t startTick)
{
    constexpr int kFailed = 4;
    return phase == kFailed && static_cast<int32_t>(phaseTick - startTick) >= -50;
}
}
