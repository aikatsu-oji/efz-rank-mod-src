#pragma once

#include <string>

struct IDirect3DDevice9;

// ゲームの中で、リプレイの動画（mp4。映像＋音）を再生する。
// Windows の Media Foundation で読み込む（DLL が無い Windows では、Open が失敗するだけで、mod は動く）。
// 映像は、別のスレッドで読んで、描画のスレッドが、音の再生位置に合う1枚を、テクスチャに入れる。
namespace netplay::video_player
{
struct Status
{
    bool active = false;     // 再生画面が開いている
    bool loading = false;    // 読み込み中（最初の1枚がまだ）
    bool paused = false;
    bool ended = false;      // 最後まで再生した
    bool hasAudio = false;
    double posSec = 0.0;
    double durSec = 0.0;
    int volume = 80;         // 0..100
    int width = 0;
    int height = 0;
    char error[96] = {};     // 空でなければ、失敗の理由
};

// path の mp4 を開いて、再生を始める。失敗したら false（err に理由）。すでに開いていれば、閉じてから開く
bool Open(const std::wstring& path, std::string* err);
void Close();
bool IsActive();

void TogglePause();
void SeekBy(double seconds);   // いまの位置から（負で戻る）
void SeekTo(double seconds);
void AddVolume(int delta);     // 10 ずつなど。0..100 に収める

Status GetStatus();

// 描画のスレッドから、毎フレーム呼ぶ。いま見せる1枚を、テクスチャ（IDirect3DTexture9*）に入れて返す。まだ無ければ nullptr
void* AcquireTexture(IDirect3DDevice9* device, int* outWidth, int* outHeight);

// 描画のスレッドから、毎フレーム呼ぶ。再生を閉じたあとの、テクスチャの解放をする
void RenderTick();
} // namespace netplay::video_player
