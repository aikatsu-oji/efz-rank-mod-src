// video_player の確認用: mp4 を開いて、数秒再生し、映像（枚数・時刻）と音（時計が進むか）を調べる。
// 使い方: video_probe.exe <mp4 のパス>   （D3D は使わない。テクスチャへの入れ方は、ゲームの中で確かめる）
#include "netplay/core/video_player.h"
#include <windows.h>
#include <cstdio>
#include <string>

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: video_probe <mp4>\n"); return 2; }
    const int n = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0);
    std::wstring path(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, path.data(), n);
    std::string err;
    namespace vp = netplay::video_player;
    if (!vp::Open(path.c_str(), &err)) { std::printf("FAIL open: %s\n", err.c_str()); return 1; }
    int fails = 0;
    Sleep(1500);
    vp::Status s = vp::GetStatus();
    std::printf("t=1.5s pos=%.2f dur=%.2f size=%dx%d audio=%d err='%s'\n", s.posSec, s.durSec, s.width, s.height, s.hasAudio ? 1 : 0, s.error);
    if (s.error[0] != 0) { ++fails; }
    if (s.durSec < 5.0 || s.durSec > 7.0) { std::printf("FAIL duration\n"); ++fails; }
    if (s.width != 640 || s.height != 480) { std::printf("FAIL size\n"); ++fails; }
    if (!s.hasAudio) { std::printf("FAIL audio missing\n"); ++fails; }
    if (s.posSec < 0.8 || s.posSec > 2.6) { std::printf("FAIL clock (1.5s)\n"); ++fails; }
    vp::TogglePause();
    Sleep(300);
    const double p1 = vp::GetStatus().posSec;
    Sleep(800);
    const double p2 = vp::GetStatus().posSec;
    std::printf("paused: %.3f -> %.3f\n", p1, p2);
    if (p2 - p1 > 0.05) { std::printf("FAIL pause\n"); ++fails; }
    vp::TogglePause();
    vp::SeekTo(4.0);
    Sleep(1000);
    s = vp::GetStatus();
    std::printf("after seek(4.0)+1s: pos=%.2f\n", s.posSec);
    if (s.posSec < 4.5 || s.posSec > 5.8) { std::printf("FAIL seek\n"); ++fails; }
    Sleep(2600);
    s = vp::GetStatus();
    std::printf("end: pos=%.2f ended=%d\n", s.posSec, s.ended ? 1 : 0);
    vp::Close();
    std::printf(fails == 0 ? "video_probe: OK\n" : "video_probe: %d FAILED\n", fails);
    return fails == 0 ? 0 : 1;
}
