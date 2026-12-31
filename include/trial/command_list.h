#pragma once
// コマンドリスト: キャラごとの、技とコマンドの表。マルチメニューの「Command List」から開く。
// 表のファイルは、DLL と同じフォルダの commands\<キャラの内部名>.json（共通の操作は、_common.json）。
// 対戦画面で開いたときは、いま使っているキャラの表から始まる。通信対戦の間は、開かない。
#include <string>
#include <vector>

namespace trial::commands
{
constexpr int kVisibleRows = 10;   // 1画面に出す行の数（描く側と、送りの計算で、同じ数を使う）

struct View
{
    struct Row { int kind = 0; std::string name, input, note; };   // kind: 0 = 区分の見出し（name だけ）、1 = 技
    std::string title;          // 「コマンドリスト」
    std::string character;      // いまの表の名前（キャラの名前・「共通システム」）
    int characterArt = -1;      // キャラの画像の番号（chara_art。無ければ -1）
    std::string page;           // 例: "3 / 24"
    std::string prevName, nextName;   // L / R で移る先の名前
    std::string draftLabel;     // 空でなければ、見出しに出す札（「未確認」）
    std::vector<Row> rows;
    int first = 0;              // いちばん上に出す行
    std::string emptyText;      // 表が無いときの知らせ
    std::string airLabel;       // 「空中」（入力の前に付ける札）
    std::string guide;          // 下の、キーの案内
};

// マルチメニューのタイルから開く
void Open();
void PressBack();                        // Esc: same as the Cancel button of the open list
bool MenuOpen();
// 閉じる（マルチメニューのキー・通信対戦の開始）
void CloseMenu();
// 開いている間（と、閉じた直後の少しの間）、ゲームの入力を止める
bool BlocksGameInput();
// 描画のたびに呼ぶ（開いている間だけ、キーを見る）
void MenuTick();
// 試験用の台本からの、1回分の押下（1 上 / 2 下 / 3 左 / 4 右 / 5 決定 / 6 キャンセル / 7 L / 8 R）
void TestKey(int key);
bool GetView(View* out);
// 表の中身を、まとめて返す（フォントに入れる文字を決めるため。起動時に1回）
std::string AllText();
}
