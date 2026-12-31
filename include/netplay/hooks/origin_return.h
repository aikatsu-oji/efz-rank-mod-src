// 対戦のあと、探索を始めたトレーニングへ自動で戻す（対戦設定の「トレーニングに戻る」）。判断は include/ranked/origin_return.h
#pragma once

namespace netplay::origin_return
{
void SetEnabled(bool on);            // 対戦設定の値。読み込むまでは OFF
bool Enabled();                      // 設定が ON（または、環境変数 EFZ_RANK_ORIGIN_RETURN=1・試験の台本）
void OnMatchStart(bool inGame);      // 成立した。inGame = ゲームの画面にいる（これから出る）: トレーニングの対戦なら控える
void RequestRestore(const char* why);// 対戦が終わった: 控えがあれば、戻し始める
bool WantsTitle();                   // NETPLAY メニューを閉じて、タイトルへ出てよい
void InputTick(void* gameSystem);    // ゲームの入力の更新から: タイトルとキャラクター選択を進める
void RenderTick();                   // 描画のたび: 着いたかの確認と、試験の台本
bool Covering();                     // 途中の画面を隠している間
}
