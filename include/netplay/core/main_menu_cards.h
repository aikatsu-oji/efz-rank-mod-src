#pragma once
// NETPLAY の最初の画面（札の並び）の決まり。ゲームに依存しない（試験: ranked_tests）。
#include <string>

#include "netplay/core/menu_model.h"

namespace netplay::main_cards
{
using A = netplay::menu::NetplayMenuAction;

// 並びの番号が、そのまま選択の番号になる。段: {0,1} 大きな 2 枚 / {2,3} / {4,5,6}
constexpr A kCards[] = {A::RankedSearchRanked, A::RankedSearchFree, A::OpenPlayerRooms, A::OpenLobby,
                        A::OpenBattleLog, A::OpenOptions, A::LeaveNetplay};
constexpr int kCount = static_cast<int>(sizeof(kCards) / sizeof(kCards[0]));

// dx: 左 -1 / 右 +1、dy: 上 -1 / 下 +1。斜めは、上下を先に見る
inline int Move(int current, int dx, int dy)
{
    if (current < 0 || current >= kCount) { return 0; }
    static constexpr int kUp[kCount] = {4, 6, 0, 1, 2, 2, 3};
    static constexpr int kDown[kCount] = {2, 3, 4, 6, 0, 0, 1};
    static constexpr int kRight[kCount] = {1, 0, 3, 2, 5, 6, 4};
    static constexpr int kLeft[kCount] = {1, 0, 3, 2, 6, 4, 5};
    if (dy != 0) { return dy < 0 ? kUp[current] : kDown[current]; }
    if (dx != 0) { return dx < 0 ? kLeft[current] : kRight[current]; }
    return current;
}

// ゲーム側の窓が出ているかどうか
struct Windows { bool stopConfirm = false, delaySetup = false, hosting = false, joining = false, spectateConfirm = false; };

// NETPLAY の最初の画面で、札を描くか。窓は重ね描きで札の上に出る（netplay_views）ので、窓があっても描く
inline bool ShowCards(const Windows&) { return true; }

// 最初の画面の、下の細い帯（承諾の知らせなど）
struct Banner { std::string title; bool tagAbove = false; };
inline Banner SlimBanner(bool onCards, const std::string& modeTag, const std::string& title)
{
    if (modeTag.empty()) { return {title, false}; }
    if (onCards) { return {modeTag + "    " + title, false}; }
    return {title, true};
}

// 成立の帯の位置。NETPLAY の画面では、下の案内の欄に重ね、札は帯の中のいちばん上の行に入れる（下の段のボタンを、ふさがない）
// 細い知らせの下端。2 行のときも、下の段のボタンに重ねない（説明欄の側に伸ばす）
inline float SlimBannerBottom(bool onNetplay, float screenH, float boxH)
{
    if (!onNetplay) { return screenH * 0.91f; }
    const float low = screenH * 0.828f + boxH;
    return low > screenH * 0.87f ? low : screenH * 0.87f;
}
// 中身の高さ（札の行を除く）。大きな数字は、札の行も含めた高さに入れる
inline float FoundBandContent(bool onNetplay, float textH, float numberH, float tagH)
{
    const float number = onNetplay ? numberH - tagH : numberH;
    return textH > number ? textH : number;
}
struct FoundBand { float top = 0.0f, bottom = 0.0f; bool tagInside = false; };
inline FoundBand PlaceFoundBand(bool onNetplay, float screenH, float bandH, float tagH)
{
    if (!onNetplay) { return {screenH * 0.91f - bandH, screenH * 0.91f, false}; }
    const float bottom = screenH * 0.9875f;
    return {bottom - bandH - tagH, bottom, true};
}

// チャットの画面は半透明なので、後ろの文字が透けて見出しが重なる。開いている間は、後ろは地の色だけにする
inline bool BackdropOnly(bool chatScreenOpen) { return chatScreenOpen; }

// 裏で待っている間に、札の下に出す一言（何を待っているかと、戻り方）。待っていなければ空
struct Waiting { bool minimized = false, timedOut = false, peerFound = false, roomOpen = false; };
inline const char* WaitingText(const Waiting& w)
{
    if (w.minimized && w.peerFound) { return "Opponent found! Open LOBBY to start."; }
    if (w.minimized && w.timedOut) { return "The opponent did not answer. Open LOBBY to go back."; }
    if (w.minimized) { return "Waiting for an answer to your challenge. Open LOBBY to go back."; }
    if (w.roomOpen) { return "Your room is still open. Open LOBBY to go back."; }
    return "";
}

// 札を開いて、中の画面から戻ったときに選ぶ位置
inline int ReturnSelection(A opened)
{
    for (int i = 0; i < kCount; ++i)
    {
        if (kCards[i] == opened) { return i; }
    }
    return 0;
}
}
