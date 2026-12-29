#pragma once
// 名前の入力窓（登録用）。Windows の小さな窓（EDIT）なので、日本語（IME）と貼り付けが使える。
// 呼んだスレッドの上で、窓が閉じるまで、メッセージを回す（ゲームの描画スレッドからは呼ばないこと）。
#include <string>

namespace netplay::name_prompt
{
// initialUtf8 が空でなければ、それを入力欄の初期値にする（名前の変更）。空なら、EfzRevival.ini の名前（登録）。
// OK で閉じたら true（nameUtf8 に、前後の空白を除いた名前: 1〜20 文字）。キャンセル・閉じたら false。
// 環境変数 EFZ_RANK_TEST_NAME（変更のときは EFZ_RANK_TEST_RENAME）があれば、窓を出さずに、その名前を返す（自動試験用）。
bool Ask(std::string* nameUtf8, const std::string& initialUtf8 = std::string());

// 初めての登録: 入力欄の初期値を、呼ぶ側が決める（空でもよい。空なら、空の欄で出す）。OK で true。
// 環境変数 EFZ_RANK_TEST_NAME があれば、窓を出さずに、その名前を返す（自動試験用）。
bool AskNew(std::string* nameUtf8, const std::string& initialUtf8);

// 引き継ぎコードの入力窓（XXXXX-XXXXX）。OK で true。環境変数 EFZ_RANK_TEST_CLAIM_CODE があれば、窓を出さずに、それを返す（自動試験用）。
bool AskCode(std::string* codeUtf8);

// 初めての登録で使う名前（窓は出さない）: EfzRevival.ini の Name。空なら "EfzPlayer"。制御文字は除き、20 文字まで。
// 環境変数 EFZ_RANK_TEST_NAME があれば、それ（自動試験用）。
std::string AutoName();

// 入力窓（名前・引き継ぎコード）に文字を打っている間 true。閉じるのに使った Enter / Esc / スペースを離すまでも true。
// この間は、打った文字を、ゲームやショートカットの操作として扱わないこと（窓は同じプロセスなので、「ゲームが手前」の判定だけでは区別できない）。
bool Typing();

// 引き継ぎの確認などの小窓（MessageBox）を出している間も、同じ扱いにする。出す前に作り、閉じたら壊す。
struct OpenScope
{
    OpenScope();
    ~OpenScope();
    OpenScope(const OpenScope&) = delete;
    OpenScope& operator=(const OpenScope&) = delete;
};
}
