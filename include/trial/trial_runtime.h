#pragma once
// コンボトライアルの、ゲーム側（状態の読み取り・キー・画面に出す内容）。
// ゲームの処理には、手を入れない。メモリは、読み取りのほかに、オフラインの対戦画面（PRACTICE）でだけ、位置・ゲージ・体力を書き戻す（リセット）。
//
// キー（ゲームの窓が前面のときだけ）:
//   F6         トライアルの表示を、入・切
//   F11        次のお題（最後の次は、最初に戻る）
//   F5 / パッドの BACK   位置とゲージを戻す（お題を選んだとき・成功や失敗のあとにも、自動で戻す）
//   F7         お手本を再生する（trials\demos\<id>.demo があるお題だけ。一覧では、パッドの Y でも）
// お題の一覧: マルチメニュー（F9 / Start）の「Combo Trial」から開く（キーボードでも、コントローラーでも）。
// 通信対戦の間は、動かない（表示も一覧も出さない。対戦を止めないため）。
// クリアしたお題は、DLL と同じフォルダの combo_trial_progress.txt に、1行ずつ残す。
// お題のファイルは、DLL と同じフォルダの trials\*.json。
#include <string>
#include <vector>

namespace trial::runtime
{
// 描画のたびに呼ぶ（キーを見て、表示が入のときは、状態を読んで判定する）
void RenderTick();

struct Hud
{
    bool visible = false;
    struct Row { std::string label; int hits = 1; int state = 0; };   // state: 0 = まだ、1 = いまの段、2 = 決めた
    struct Item { std::string tag; int level = 1; std::string title; bool cleared = false; bool active = false; };

    // --- 対戦中の表示（左側の帯）---
    std::string tag;          // 例: "初級 1"。空 = お題が無い（title に、知らせを入れる）
    int level = 0;            // 1〜3（札の色）
    std::string title;        // お題の題
    bool cleared = false;     // このお題は、クリア済み
    std::vector<Row> rows;    // 手順（横に並べる）
    std::string status;       // 結果の1行（成功・失敗の理由 など）
    int statusKind = 0;       // 0 = ふつう、1 = 成功、2 = 失敗、3 = 記録中
    unsigned statusSeq = 0;   // 結果が変わるたびに増える（出るときの動きを、やり直すため）
    std::string hint;         // キーの案内
    // コンボの情報（画面の上・中央）。1行ずつ、「見出し + 値」の組を、横に並べる。空 = 出さない
    struct InfoCell { std::string label, value; };
    std::vector<std::vector<InfoCell>> info;
    bool infoLive = false;    // いま、コンボの最中（値の色を変える）
    bool notice = false;      // 対戦画面の外の、短い知らせ（title だけ。画面の下の中央に出す。キャラクター選択のマス目に、かぶせない）

    // --- お題の一覧（listOpen のとき、画面いっぱいに出す。対戦画面でだけ開く）---
    bool listOpen = false;
    std::string listTitle;
    std::vector<std::string> tabs;   // すべて / 初級 / 中級 / 上級
    int tab = 0;
    std::string character;    // いまのキャラの名前
    int characterArt = -1;    // そのキャラの画像の番号（chara_art。無ければ -1）
    std::string progress;     // 例: "クリア 1 / 3"
    std::vector<Item> items;  // いまのタブのお題
    int listSel = 0;          // カーソル。items.size() から順に、「キャラクター選択へ」「マルチメニュー」「トライアルを終わる」
    std::string emptyText;    // お題が無いときの知らせ
    std::string reselectLabel;   // 「キャラクター選択へ」
    std::string multiLabel;      // 「マルチメニュー」
    std::string endLabel;     // 「トライアルを終わる」
    std::string detailTag, detailTitle, detailNote, stepsLabel, clearedLabel;
    int detailLevel = 0;
    bool detailCleared = false;
    std::vector<Row> detailSteps;
    bool detailDemo = false;      // このお題に、お手本がある
    std::string demoLabel;        // 「お手本あり（Y / F7）」「お手本は、まだありません」
    std::string guide;        // 下の、キーの案内
};

// マルチメニューの「Combo Trial」のタイルから開く。
// 流れ: ゲームのキャラクター選択（PRACTICE）へ進める → 利用者が、いつもどおりキャラを決める → 対戦画面に入ったところで、そのキャラのお題の一覧を出す。
// （もう対戦画面にいるときは、その場で、お題の一覧を開く。一覧の「キャラクターを選び直す」で、キャラクター選択へ戻れる）
// コンボトライアルが、このビルドに入っているか（公開版は、まだ入れていない: CMake の EFZ_COMBO_TRIAL）。コマンドリストは、いつも入っている
bool Enabled();
void OpenMenu();
// ゲームを、PRACTICE のキャラクター選択まで進める必要があるか。ゲームを進める側（入力のフック）が、毎フレーム見る
bool SelectPending();
bool AwaitingBattle();                 // キャラクター選択に着いて、対戦が始まるのを待っている（この間、相手のキャラは、こちらで決める）
void SelectArrived();                  // キャラクター選択に着いた（ここからは、利用者が選ぶ）
void SelectFailed(const char* why);    // 進められなかった。理由を、表示に出す
int TestOpponentCell();                // 試験用の台本（opp:）: 相手のマス（列 + 行 * 16）。-1 = 既定
int OpponentCellForNumber(int number); // そのキャラ番号の自キャラに、お題のファイルが決めている相手のマス（列 + 行 * 16）。決めていなければ -1。安い（毎フレーム呼んでよい）
// お題の相手に合わせて、キャラクター選択を、こちらでやり直している間の、選ぶ内容（0.1.27）。active でなければ、自キャラは、利用者が選ぶ
struct AutoPick { bool active = false; int col = 0, row = 0; int color = -1; int opponentCell = -1; };   // color: -1 = そのまま決定。opponentCell = 列 + 行 * 16
AutoPick GetAutoPick();                // 安い。毎フレーム呼んでよい
bool TestPickPending();                // 試験用の台本（EFZ_TRIAL_TEST の pick）: キャラクター選択で、決定を押し続ける
char TestSelectNext();                 // 試験用の台本（sel:）: キャラクター選択で、次に押すもの（無ければ 0）
void PressBack();                        // Esc: same as the Cancel button of the open list
bool MenuOpen();              // 安い。毎フレーム呼んでよい
void CloseMenu();             // 一覧を閉じる（Start / F9 での開閉用）
bool ActiveInBattle();        // トライアルの表示が入で、対戦画面にいる（このとき、Start / F9 は、一覧の開閉になる）
bool HudVisible();            // 安い。毎フレーム呼んでよい
bool TrainingSuspended();     // コンボトライアルが、トレモ（efz_training_mode）を休ませている（この間、パッドの Start と Z は、トレモのものではない）
bool BlocksGameInput();       // 画面が開いている間と、閉じてから 0.4 秒（閉じるときに押していた決定が、ゲームに届かないように）
bool GetHud(Hud* out);
// フォントに入れておく文字: お題（trials\*.json）と、コマンドリスト（commands\*.json）の中身を、そのまま返す。
// 画面の文字は、訳語の表にある文字と、よく使う漢字だけを、フォントに入れている。技の名前の、珍しい漢字や記号（└ ☆ など）が欠けないように、起動時に足す
std::string GlyphText();
// 対戦画面にいるときの、1P のキャラの内部名（例: "nagamori"）。対戦画面でなければ、空
std::string BattleCharacter();
}
