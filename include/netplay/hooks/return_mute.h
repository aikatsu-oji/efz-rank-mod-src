// 元のトレーニングへ戻している間だけ、このゲームの音を消す（Windows の音量ミキサーと同じ仕組み）。判断は include/ranked/return_mute.h
#pragma once

namespace netplay::return_mute
{
void Tick(bool covering);   // 描画のたび。はじめの 1 回で、前の起動で消したまま終わっていないかも確かめる
}
