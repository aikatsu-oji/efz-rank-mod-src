#pragma once
// 試験用: ロビーに、架空の名前の一覧を出す。-DEFZ_LOBBY_DEMO=ON で作ったときだけ入る（公開用のビルドには入らない）。
// ゲームのフォルダーの lobby_demo.txt に場面の名前を書くと出る。その間、ロビーのサーバーへの通信はしない。
#include <fstream>
#include <string>

namespace netplay::lobby::demo
{
inline std::string Scenario()
{
    std::ifstream in("lobby_demo.txt");
    std::string s;
    in >> s;
    return s;
}

// 場面 rooms: プレイヤールームに、架空の公開ルームを出す（決定すると本当に参加しに行くので、押さない）
inline void Rooms(std::vector<PublicRoomSummary>& out)
{
    out = {{"SAMPLE1", 3}, {"SAMPLE2", 2}, {"SAMPLE3", 1}, {"SAMPLE4", 5}, {"SAMPLE5", 2}, {"SAMPLE6", 4}, {"SAMPLE7", 1}};
}

inline void Apply(const std::string& scene, LobbyStatus& st)
{
    st.pollState = PollState::Polling;
    st.statusMessage.clear();
    st.displayEntries.clear();
    st.playing.clear();
    st.idlePlayers.clear();
    st.challenges.clear();
    if (st.publicIp.empty()) { st.publicIp = "1.1.1.1"; }   // 申し込みの窓を出すための値（通信は止めているので、公開されない）
    st.publicIpDiscoveryComplete = true;
    st.publicIpDetectionFailed = false;
    const auto add = [&](const char* name, int id, bool challenge = false, bool self = false) {
        LobbyDisplayEntry e;
        e.name = name; e.playerId = id; e.isChallenge = challenge; e.isSelf = self;
        if (challenge) { e.ipPort = "192.0.2.20:46318"; }
        st.displayEntries.push_back(e);
        if (challenge) { st.challenges.push_back({name, id, e.ipPort}); }   // 申し込みの処理が見る一覧も、そろえる
        else { st.idlePlayers.push_back({name, id}); }
    };
    const auto pair = [&](const char* a, const char* b, int id) {
        LobbyPlayingPair p;
        p.p1Name = a; p.p2Name = b; p.p1Id = id; p.p2Id = id + 1; p.hostIp = "192.0.2.30:46318";
        st.playing.push_back(p);
        LobbyDisplayEntry e;
        e.name = p.p1Name + " vs " + p.p2Name; e.playerId = id; e.isPlaying = true; e.spectateIp = p.hostIp;
        st.displayEntries.push_back(e);
    };
    if (scene == "room") { st.roomOrigin = RoomOrigin::PlayerRooms; st.roomAlias = "見本の部屋"; st.roomCode = "SAMPLE"; }
    if (scene == "alone") { add("サンプル自分", 2, false, true); return; }
    if (scene == "challenge") { add("Hanako_sample", 9, true); }
    if (scene != "gone") { add("サンプル太郎", 1); }
    add("とても長い名前のプレイヤーさん_1234567890_ながいながい", 3);
    add("サンプル自分", 2, false, true);
    add("test_player_B", 4);
    add("字形★♪𩸽🎮한글", 5);
    add("Player-C", 6);
    add("名無しの見本", 7);
    add("Demo_D", 8);
    pair("見本一号", "見本二号", 20);
    pair("LongNamePlayer_Example_01", "ながいなまえの対戦者その二", 22);
}
}
