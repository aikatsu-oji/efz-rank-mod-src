#pragma once
// NETPLAY のロビーと、ゲーム側の窓（申し込み中・参加中・観戦の確認など）を、重ね描きするための中身。
// windows.h を読むので、winsock2.h より後に読むこと。
#include <string>
#include <utility>
#include <vector>

#include "netplay/core/lobby_list.h"
#include "netplay/core/player_rooms_menu.h"
#include "netplay/core/options_menu.h"
#include "netplay/core/battle_log_menu.h"

namespace netplay::hooks
{
struct LobbyView
{
    bool japanese = false;
    bool playerRoom = false;
    float brightness = 1.0f;
    std::string title, roomCode, chatKey;
    int people = 0;
    std::vector<netplay::lobby_list::Entry> entries;
    std::vector<std::pair<std::string, std::string>> pairs;   // entries と同じ並び。対戦中の組の 2 人（それ以外は空）
    netplay::lobby_list::Selection selection;
    std::string status;        // 一覧が取れないときに、真ん中に出す
    std::string description;   // 下の説明・状態の知らせ
};

// プレイヤー部屋（公開部屋の一覧と、作る・コード・更新・戻るを 1 画面に）
struct RoomsView
{
    bool japanese = false;
    float brightness = 1.0f;
    netplay::player_rooms::Snapshot rooms;
    std::string description;
};

struct OptionsView
{
    bool japanese = false;
    float brightness = 1.0f;
    netplay::options::Snapshot options;
    std::string description;
};

struct LogView
{
    bool japanese = false;
    float brightness = 1.0f;
    netplay::battle_log::Snapshot log;
};

// 窓の文字の色
enum class Tone { Body, Bright, Dim, Error, Warn, Ok };

struct WindowLine
{
    std::string text;
    Tone tone = Tone::Body;
    bool minor = false;   // 小さい字（small は windows.h のマクロ）
};

struct WindowView
{
    bool open = false;                  // 真ん中の窓を出す
    float brightness = 1.0f;
    std::string title;
    Tone titleTone = Tone::Bright;
    std::vector<WindowLine> lines;
    std::vector<std::string> options;   // 上下で選ぶ項目
    int selected = 0;
    std::string hint;
    Tone hintTone = Tone::Dim;
    std::string badge;                  // 裏に回した募集・申し込みの印（右上）
    Tone badgeTone = Tone::Body;
};

// ロビーの画面を重ね描きする場面か。out があれば、中身も入れる
bool GetLobbyView(LobbyView* out);
bool GetRoomsView(RoomsView* out);
bool GetOptionsView(OptionsView* out);
bool GetLogView(LogView* out);
// 窓（か印）を重ね描きする場面か。out があれば、中身も入れる
bool GetNetplayWindow(WindowView* out);
}
