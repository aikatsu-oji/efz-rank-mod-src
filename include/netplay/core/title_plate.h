#pragma once

#include <string>

struct IDirect3DDevice9;

// 称号のプレート画像（480x96 の透過 PNG）と、段位の画像（256x128）。本体は Google ドライブ。
//  fileId を名前にして、<mod の場所>\cache\titles\<fileId>.png に保存する。手元に無いものだけ、裏で取りに行く。
//  取れていない間・取れなかったときは nullptr（呼ぶ側は、文字で出す）。表示は待たせない。
namespace netplay::title_plate
{
// テクスチャ（ImGui の ImTextureID に、そのまま入れる）。まだ無ければ nullptr を返し、裏で取り始める。描画のスレッドから呼ぶ。
// drawH: 描く高さ。小さく描くとき、1/2・1/4 に縮めた版から近いものを選ぶ（大きく縮めると、縁がぎざぎざになるため）。0 = 元の大きさ
void* Get(IDirect3DDevice9* device, const std::string& fileId, int* w, int* h, float drawH = 0.0f);
// 画像が、いますぐ描けるか（テクスチャになっている）。どのスレッドからでも
bool Ready(const std::string& fileId);
// 画像を取っている最中か（呼ぶ側は、文字を出さず、画像と同じ場所に、回るアイコンを出す）。先に Get を呼ぶこと。
// 初めて頼んでから kWaitMs たっても取れなければ false（文字に戻す。あとで取れたら、画像に替わる）。取れなかった画像の取り直し中も false
bool Loading(const std::string& fileId);
// 称号の文字（画面に出している言語のもの） → 画像の fileId の対応。メニュー側が、文字を作るときに覚えさせ、描画側が、文字から引く。
// fileId が空なら、その文字の対応を消す。どのスレッドからでも
void NoteText(const std::string& titleText, const std::string& fileId);
std::string IdForText(const std::string& titleText);
// 段位そのものの画像（称号とは別。256x128）。段位の名前 → 画像の fileId。同じ文字の称号とは、混ざらない
void NoteRank(const std::string& rankName, const std::string& fileId);
std::string IdForRank(const std::string& rankName);
}
