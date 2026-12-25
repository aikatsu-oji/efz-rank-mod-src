#pragma once

#include <string>

struct IDirect3DDevice9;

// 設定画面の「キャラクター」タブ用: キャラクターの一覧と、その画像。
//  アイコン: <mod の場所>\assets\sprites\<名前>.png（ゲームのキャラ選択と同じ絵。29x29）
//  立ち絵  : <mod の場所>\assets\chara\<名前>.png（320x240。無いキャラは、アイコンを拡大して代わりにする）
// 画像は PNG を GDI+ で読み、D3D9 のテクスチャにして、使い回す。ファイルが無ければ、nullptr（描かないだけ）。
namespace netplay::chara_art
{
struct Entry
{
    const char* key;       // 保存する名前（設定ファイルにも、これを書く）
    const char* name;      // 画面に出す英語名（i18n の鍵）
    const char* icon;      // アイコンのファイル名
    const char* art;       // 立ち絵のファイル名
};

int Count();
// ゲームのキャラ選択と同じ格子（3列×8行）。真ん中の最後の1マス（番号22）は「?」で、キャラが無い
constexpr int kGridCols = 3;
constexpr int kHoleSlot = 22;
int SlotOf(int index);        // キャラの番号 → 格子のマス
int IndexOfSlot(int slot);    // 格子のマス → キャラの番号（「?」や範囲外は -1）
const Entry& Get(int index);
// key から番号を探す。無ければ -1
int FindByKey(const std::string& key);

// テクスチャ（ImGui の ImTextureID に、そのまま入れる）。w / h は、画像の大きさ
void* Icon(IDirect3DDevice9* device, int index, int* w, int* h);
void* Art(IDirect3DDevice9* device, int index, int* w, int* h);   // 立ち絵が無いときは nullptr
// 画面の再初期化（デバイスのリセット）や終了のとき、テクスチャを捨てる
void ReleaseAll();
}
