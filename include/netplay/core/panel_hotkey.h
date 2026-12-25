#pragma once

// The key that opens the ranked settings panel from any screen (F4 always works too, except where the game uses it).

// Stored in efz_rank_mod.ini next to the DLL, section [RankedPanel], key Hotkey, as DIK_xxx or BUTTON_n (or None),

// so that EfzConfig+ (Aquat1c/EfzConfigPlus) can edit it through the settings table exported by this DLL.

#include <string>



namespace netplay::panel_hotkey

{

constexpr const char* kDefault = "DIK_F9";
constexpr const char* kChatDefault = "None";   // no extra key: the chat opens from the Multi Menu or the pad (hold Back)
constexpr const char* kMultiDefault = "None";  // no extra key: the Multi Menu opens with kDefault (F9) or the pad (Start)



// Value from the ini (normalized). kDefault when the file or the key is missing or not a key. "None" = no extra key.

std::string Load();

bool Save(const std::string& value);
// The key that opens the chat screen: ini section [Chat], key Hotkey (DIK_xxx or BUTTON_n, or None). kChatDefault when missing.
std::string LoadChat();
// The key that opens the Multi Menu: ini section [MultiMenu], key Hotkey. kMultiDefault when missing.
std::string LoadMulti();
// Combo trial keyboard keys: ini section [ComboTrial], key `name` (KeyReset / KeyPrev / KeyNext / KeyDemo), as DIK_xxx or None. `fallback` when missing or not a key.
std::string LoadTrialKey(const wchar_t* name, const char* fallback);
std::string LoadTrialText(const wchar_t* name, const char* fallback);   // [ComboTrial] の値を、そのまま（前後の空白は除く。無ければ fallback）
bool LoadDumpInput();      // [Debug] DumpInput=1: log every change of the game system input bytes (for investigating the input layout)
bool LoadPreviewOffer();   // [Debug] PreviewOffer=1: show a sample "opponent found" dialog (for screenshots; no match is made)

// Shown in the settings panel (e.g. "F9", "Pad Button 3", "None").

std::string Display(const std::string& value);

// 機能テスト用: efz_rank_mod.ini の [RankedMatch] RoundsOverride=1 で、ランクマの対戦のラウンド数（何本先取か）を上書きする。
// 0 または項目なしなら、上書きしない（ゲームの設定どおり）。対戦の両側が、同じ値でないと、食い違う。
int LoadRoundsOverride();
// 機能テスト用: efz_rank_mod.ini の [RankedMatch] GamesToWin=1 で、試合が決まる勝ち数（既定 2）を 1 にする。
// 開発サーバー（WINS_NEEDED=1）と、合わせて使う。両側の PC で、同じ値にする。
int LoadGamesToWin();
}

