#include "netplay/core/video_player.h"

#include "logger.h"

#include <windows.h>
#include <d3d9.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mmsystem.h>
#include <propvarutil.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "propsys.lib")

namespace netplay::video_player
{
namespace
{
// ---- Media Foundation は、実行時に読み込む（DLL が無い Windows（N エディションなど）でも、mod 自体は動くように）
using PFN_MFStartup = HRESULT(WINAPI*)(ULONG, DWORD);
using PFN_MFShutdown = HRESULT(WINAPI*)();
using PFN_MFCreateAttributes = HRESULT(WINAPI*)(IMFAttributes**, UINT32);
using PFN_MFCreateMediaType = HRESULT(WINAPI*)(IMFMediaType**);
using PFN_MFCreateSourceReaderFromURL = HRESULT(WINAPI*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);

struct MfApi
{
    HMODULE plat = nullptr;
    HMODULE rw = nullptr;
    PFN_MFStartup startup = nullptr;
    PFN_MFShutdown shutdown = nullptr;
    PFN_MFCreateAttributes createAttributes = nullptr;
    PFN_MFCreateMediaType createMediaType = nullptr;
    PFN_MFCreateSourceReaderFromURL createReader = nullptr;
    bool tried = false;
    bool ok = false;
};
MfApi g_mf;

bool LoadMf()
{
    if (g_mf.tried) { return g_mf.ok; }
    g_mf.tried = true;
    g_mf.plat = LoadLibraryW(L"mfplat.dll");
    g_mf.rw = LoadLibraryW(L"mfreadwrite.dll");
    if (g_mf.plat == nullptr || g_mf.rw == nullptr) { return false; }
    g_mf.startup = reinterpret_cast<PFN_MFStartup>(GetProcAddress(g_mf.plat, "MFStartup"));
    g_mf.shutdown = reinterpret_cast<PFN_MFShutdown>(GetProcAddress(g_mf.plat, "MFShutdown"));
    g_mf.createAttributes = reinterpret_cast<PFN_MFCreateAttributes>(GetProcAddress(g_mf.plat, "MFCreateAttributes"));
    g_mf.createMediaType = reinterpret_cast<PFN_MFCreateMediaType>(GetProcAddress(g_mf.plat, "MFCreateMediaType"));
    g_mf.createReader = reinterpret_cast<PFN_MFCreateSourceReaderFromURL>(GetProcAddress(g_mf.rw, "MFCreateSourceReaderFromURL"));
    g_mf.ok = g_mf.startup && g_mf.shutdown && g_mf.createAttributes && g_mf.createMediaType && g_mf.createReader;
    return g_mf.ok;
}

template <typename T> void SafeRelease(T*& p)
{
    if (p != nullptr) { p->Release(); p = nullptr; }
}

struct Frame
{
    double ts = 0.0;               // 秒
    int w = 0, h = 0;
    std::vector<uint8_t> px;       // B,G,R,X の、上から下（w*h*4）
};

// ---- 再生の状態（Open から Close まで）
std::mutex g_mutex;                       // 状態と、映像の列を守る
std::atomic<bool> g_active{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_paused{false};
std::atomic<bool> g_ended{false};
std::atomic<int> g_volume{80};
std::atomic<bool> g_videoDone{false};
std::atomic<bool> g_audioDone{false};
std::atomic<bool> g_hasAudio{false};
std::atomic<bool> g_seekPending{false};   // 位置の移動を頼んだ（映像・音のスレッドが、それぞれ受け取る）
std::atomic<int> g_seekAcks{0};
std::atomic<long long> g_seekHns{0};
std::atomic<int> g_seekSerial{0};

double g_durSec = 0.0;
int g_vw = 0, g_vh = 0;
char g_error[96] = {};
std::deque<Frame> g_queue;                // これから見せる映像（時刻の順）
Frame g_shown;                            // いま見せている1枚
bool g_shownDirty = false;                // g_shown が新しい（テクスチャへ、まだ入れていない）
bool g_gotFirstFrame = false;

std::thread g_videoThread;
std::thread g_audioThread;
bool g_mfStarted = false;

// 時計: 音を出していれば、waveOut の再生した量。音が無い・終わった後は、壁の時計
HWAVEOUT g_wave = nullptr;
int g_rate = 44100;
double g_clockBase = 0.0;                 // 音の 0 サンプル目に当たる、動画の時刻（秒）
double g_tailBase = 0.0;                  // 音が終わった（または、無い）ときの、時計の基準
std::chrono::steady_clock::time_point g_tailWall;
bool g_tailMode = true;                   // true: 壁の時計
std::chrono::steady_clock::time_point g_pauseStart;
bool g_pauseHeld = false;

IDirect3DTexture9* g_tex = nullptr;
IDirect3DDevice9* g_texDevice = nullptr;
int g_texW = 0, g_texH = 0;
bool g_texReleasePending = false;

double ClockLocked()   // g_mutex を持って呼ぶ
{
    if (!g_tailMode && g_wave != nullptr)
    {
        MMTIME t = {};
        t.wType = TIME_SAMPLES;
        if (waveOutGetPosition(g_wave, &t, sizeof(t)) == MMSYSERR_NOERROR && t.wType == TIME_SAMPLES)
        {
            return g_clockBase + static_cast<double>(t.u.sample) / static_cast<double>(g_rate);
        }
    }
    const auto now = g_paused.load() && g_pauseHeld ? g_pauseStart : std::chrono::steady_clock::now();
    return g_tailBase + std::chrono::duration<double>(now - g_tailWall).count();
}

double Clock()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return ClockLocked();
}

void SetErrorLocked(const char* msg)
{
    std::snprintf(g_error, sizeof(g_error), "%s", msg);
}

// 映像の1枚を、読み取る型（RGB32）で取り出して、上から下の並びにする
bool ExtractFrame(IMFSample* sample, int w, int h, int stride, Frame* out)
{
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || buf == nullptr) { return false; }
    BYTE* data = nullptr;
    DWORD maxLen = 0, curLen = 0;
    bool ok = false;
    if (SUCCEEDED(buf->Lock(&data, &maxLen, &curLen)) && data != nullptr)
    {
        const int pitch = stride < 0 ? -stride : stride;
        if (w > 0 && h > 0 && pitch >= w * 4 && static_cast<size_t>(curLen) >= static_cast<size_t>(pitch) * static_cast<size_t>(h))
        {
            out->w = w; out->h = h;
            out->px.resize(static_cast<size_t>(w) * h * 4);
            for (int y = 0; y < h; ++y)
            {
                const BYTE* src = data + static_cast<size_t>(stride < 0 ? (h - 1 - y) : y) * pitch;
                std::memcpy(out->px.data() + static_cast<size_t>(y) * w * 4, src, static_cast<size_t>(w) * 4);
            }
            ok = true;
        }
        buf->Unlock();
    }
    buf->Release();
    return ok;
}

bool ReadVideoType(IMFSourceReader* reader, int* w, int* h, int* stride)
{
    IMFMediaType* mt = nullptr;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &mt)) || mt == nullptr) { return false; }
    UINT32 uw = 0, uh = 0;
    const bool ok = SUCCEEDED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &uw, &uh)) && uw > 0 && uh > 0;
    LONG st = static_cast<LONG>(uw) * 4;
    UINT32 raw = 0;
    if (SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw))) { st = static_cast<LONG>(static_cast<INT32>(raw)); }
    mt->Release();
    if (!ok) { return false; }
    *w = static_cast<int>(uw); *h = static_cast<int>(uh); *stride = static_cast<int>(st);
    return true;
}

void SeekReader(IMFSourceReader* reader, long long hns)
{
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = hns;
    reader->SetCurrentPosition(GUID_NULL, pv);
    PropVariantClear(&pv);
}

// ---- 映像のスレッド
void VideoThread(std::wstring path)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMFAttributes* attrs = nullptr;
    IMFSourceReader* reader = nullptr;
    int w = 0, h = 0, stride = 0;
    bool ready = false;
    if (SUCCEEDED(g_mf.createAttributes(&attrs, 2)) && attrs != nullptr)
    {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);   // H.264 の出力（YUV）を、RGB32 に変える
        if (SUCCEEDED(g_mf.createReader(path.c_str(), attrs, &reader)) && reader != nullptr)
        {
            reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
            reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
            IMFMediaType* mt = nullptr;
            if (SUCCEEDED(g_mf.createMediaType(&mt)) && mt != nullptr)
            {
                mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt))
                    && ReadVideoType(reader, &w, &h, &stride))
                {
                    ready = true;
                }
                mt->Release();
            }
        }
    }
    SafeRelease(attrs);
    if (!ready)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_error[0] == 0) { SetErrorLocked("The video could not be read"); }
        g_videoDone = true;
        SafeRelease(reader);
        CoUninitialize();
        return;
    }
    {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv)) && pv.vt == VT_UI8)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_durSec = static_cast<double>(pv.uhVal.QuadPart) / 10000000.0;
        }
        PropVariantClear(&pv);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_vw = w; g_vh = h;
    }

    int mySeek = g_seekSerial.load();
    while (!g_stop.load())
    {
        if (g_seekSerial.load() != mySeek)
        {
            mySeek = g_seekSerial.load();
            SeekReader(reader, g_seekHns.load());
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_queue.clear();
                g_gotFirstFrame = false;
            }
            g_videoDone = false;
            ++g_seekAcks;
        }
        if (g_videoDone.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(15)); continue; }

        DWORD streamIndex = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        const HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIndex, &flags, &ts, &sample);
        if (FAILED(hr)) { SafeRelease(sample); std::lock_guard<std::mutex> lock(g_mutex); SetErrorLocked("The video could not be played"); g_videoDone = true; continue; }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) { ReadVideoType(reader, &w, &h, &stride); }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { SafeRelease(sample); g_videoDone = true; continue; }
        if (sample == nullptr) { continue; }

        Frame f;
        f.ts = static_cast<double>(ts) / 10000000.0;
        const bool got = ExtractFrame(sample, w, h, stride, &f);
        sample->Release();
        if (!got) { continue; }
        // 見せる時刻まで、待つ（あまり先まで、貯めない）。待っている間に、移動・終了の頼みが来たら、やめる
        while (!g_stop.load() && g_seekSerial.load() == mySeek && f.ts > Clock() + 0.25)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        if (g_stop.load() || g_seekSerial.load() != mySeek) { continue; }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_queue.push_back(std::move(f));
    }
    SafeRelease(reader);
    CoUninitialize();
}

// ---- 音のスレッド
constexpr int kAudioBufs = 8;
constexpr size_t kAudioBufBytes = 44100 * 4 / 10;   // 約 0.1 秒

void AudioThread(std::wstring path)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMFSourceReader* reader = nullptr;
    bool ready = false;
    if (SUCCEEDED(g_mf.createReader(path.c_str(), nullptr, &reader)) && reader != nullptr)
    {
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (SUCCEEDED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE)))
        {
            IMFMediaType* mt = nullptr;
            if (SUCCEEDED(g_mf.createMediaType(&mt)) && mt != nullptr)
            {
                mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
                mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                mt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
                mt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 44100 * 4);
                ready = SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, mt));
                mt->Release();
            }
        }
    }
    WAVEFORMATEX fmt = {};
    fmt.wFormatTag = WAVE_FORMAT_PCM; fmt.nChannels = 2; fmt.nSamplesPerSec = 44100; fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4; fmt.nAvgBytesPerSec = 44100 * 4;
    HWAVEOUT wave = nullptr;
    if (ready && waveOutOpen(&wave, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { ready = false; wave = nullptr; }
    if (!ready)
    {
        // 音が無い（または、出せない）動画: 壁の時計で、映像だけ再生する
        SafeRelease(reader);
        g_audioDone = true;
        CoUninitialize();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_wave = wave;
        g_rate = 44100;
        g_hasAudio = true;
        g_tailMode = false;
        g_clockBase = 0.0;
    }
    waveOutSetVolume(wave, static_cast<DWORD>(g_volume.load() * 0xFFFF / 100) * 0x10001);

    WAVEHDR hdr[kAudioBufs] = {};
    std::vector<char> mem[kAudioBufs];
    for (int i = 0; i < kAudioBufs; ++i)
    {
        mem[i].resize(kAudioBufBytes);
        hdr[i].lpData = mem[i].data();
        hdr[i].dwBufferLength = static_cast<DWORD>(kAudioBufBytes);
        waveOutPrepareHeader(wave, &hdr[i], sizeof(WAVEHDR));
        hdr[i].dwFlags |= WHDR_DONE;   // 空き
    }
    int next = 0;
    std::vector<uint8_t> pending;   // まだ書いていない PCM
    int mySeek = g_seekSerial.load();
    int lastVol = g_volume.load();
    bool wasPaused = false;

    auto waitFree = [&](int idx) -> bool {
        while (!g_stop.load() && g_seekSerial.load() == mySeek && !(hdr[idx].dwFlags & WHDR_DONE))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return !g_stop.load() && g_seekSerial.load() == mySeek;
    };
    auto flushPending = [&](bool final) -> bool {
        while (pending.size() >= kAudioBufBytes || (final && !pending.empty()))
        {
            if (!waitFree(next)) { return false; }
            const size_t n = (std::min)(pending.size(), kAudioBufBytes);
            std::memcpy(hdr[next].lpData, pending.data(), n);
            hdr[next].dwBufferLength = static_cast<DWORD>(n);
            hdr[next].dwFlags &= ~WHDR_DONE;
            waveOutWrite(wave, &hdr[next], sizeof(WAVEHDR));
            pending.erase(pending.begin(), pending.begin() + static_cast<long long>(n));
            next = (next + 1) % kAudioBufs;
        }
        return true;
    };

    bool eof = false;
    while (!g_stop.load())
    {
        const int vol = g_volume.load();
        if (vol != lastVol) { lastVol = vol; waveOutSetVolume(wave, static_cast<DWORD>(vol * 0xFFFF / 100) * 0x10001); }
        const bool paused = g_paused.load();
        if (paused != wasPaused) { wasPaused = paused; if (paused) { waveOutPause(wave); } else { waveOutRestart(wave); } }

        if (g_seekSerial.load() != mySeek)
        {
            mySeek = g_seekSerial.load();
            waveOutReset(wave);
            for (int i = 0; i < kAudioBufs; ++i) { hdr[i].dwFlags |= WHDR_DONE; }
            pending.clear();
            next = 0;
            SeekReader(reader, g_seekHns.load());
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_clockBase = static_cast<double>(g_seekHns.load()) / 10000000.0;
                g_tailMode = false;
            }
            if (paused) { waveOutPause(wave); }
            eof = false;
            g_audioDone = false;
            ++g_seekAcks;
        }
        if (eof)
        {
            // 最後まで書いた。鳴り終わったら、壁の時計に切り替える（映像が、まだ続くとき用）
            bool allDone = true;
            for (int i = 0; i < kAudioBufs; ++i) { if (!(hdr[i].dwFlags & WHDR_DONE)) { allDone = false; } }
            if (allDone && !g_audioDone.load())
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_tailBase = ClockLocked();
                g_tailWall = std::chrono::steady_clock::now();
                g_tailMode = true;
                g_audioDone = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }

        DWORD si = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        const HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &si, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM))
        {
            SafeRelease(sample);
            if (!flushPending(true)) { continue; }
            eof = true;
            continue;
        }
        if (sample != nullptr)
        {
            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf != nullptr)
            {
                BYTE* data = nullptr;
                DWORD maxLen = 0, curLen = 0;
                if (SUCCEEDED(buf->Lock(&data, &maxLen, &curLen)) && data != nullptr)
                {
                    pending.insert(pending.end(), data, data + curLen);
                    buf->Unlock();
                }
                buf->Release();
            }
            sample->Release();
            if (!flushPending(false)) { continue; }
        }
    }
    waveOutReset(wave);
    for (int i = 0; i < kAudioBufs; ++i) { waveOutUnprepareHeader(wave, &hdr[i], sizeof(WAVEHDR)); }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_wave = nullptr;
    }
    waveOutClose(wave);
    SafeRelease(reader);
    CoUninitialize();
}

void ReleaseTextureNow()
{
    if (g_tex != nullptr) { g_tex->Release(); g_tex = nullptr; }
    g_texDevice = nullptr;
    g_texW = g_texH = 0;
}
} // namespace

bool Open(const std::wstring& path, std::string* err)
{
    Close();
    if (!LoadMf()) { if (err) { *err = "Media Foundation is not available"; } return false; }
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { if (err) { *err = "file not found"; } return false; }
    if (FAILED(g_mf.startup(MF_VERSION, 0))) { if (err) { *err = "MFStartup failed"; } return false; }
    g_mfStarted = true;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_queue.clear();
        g_shown = Frame();
        g_shownDirty = false;
        g_gotFirstFrame = false;
        g_durSec = 0.0;
        g_vw = g_vh = 0;
        g_error[0] = 0;
        g_wave = nullptr;
        g_hasAudio = false;
        g_tailBase = 0.0;
        g_tailWall = std::chrono::steady_clock::now();
        g_tailMode = true;
        g_pauseHeld = false;
    }
    g_stop = false; g_paused = false; g_ended = false; g_videoDone = false; g_audioDone = false;
    g_seekPending = false; g_seekAcks = 0; g_seekSerial = 0; g_seekHns = 0;
    g_active = true;
    g_videoThread = std::thread(VideoThread, path);
    g_audioThread = std::thread(AudioThread, path);
    mod::Log("video_player: opened");
    return true;
}

void Close()
{
    if (!g_active.load() && !g_videoThread.joinable() && !g_audioThread.joinable()) { return; }
    g_stop = true;
    if (g_videoThread.joinable()) { g_videoThread.join(); }
    if (g_audioThread.joinable()) { g_audioThread.join(); }
    if (g_mfStarted && g_mf.shutdown != nullptr) { g_mf.shutdown(); g_mfStarted = false; }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_queue.clear();
        g_shown = Frame();
        g_shownDirty = false;
        g_texReleasePending = true;
    }
    g_active = false;
    mod::Log("video_player: closed");
}

bool IsActive() { return g_active.load(); }

void TogglePause()
{
    if (!g_active.load()) { return; }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const bool now = !g_paused.load();
        if (now) { g_pauseStart = std::chrono::steady_clock::now(); g_pauseHeld = true; }
        else if (g_pauseHeld)
        {
            // 壁の時計: 止まっていた分だけ、基準をずらす
            g_tailWall += std::chrono::steady_clock::now() - g_pauseStart;
            g_pauseHeld = false;
        }
        g_paused = now;
    }
}

void SeekTo(double seconds)
{
    if (!g_active.load()) { return; }
    double dur = 0.0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        dur = g_durSec;
    }
    if (seconds < 0.0) { seconds = 0.0; }
    if (dur > 0.5 && seconds > dur - 0.5) { seconds = dur - 0.5; }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_tailBase = seconds;
        g_tailWall = std::chrono::steady_clock::now();
        if (g_paused.load()) { g_pauseStart = g_tailWall; g_pauseHeld = true; }
        if (g_hasAudio.load()) { g_clockBase = seconds; }
        g_queue.clear();
        g_gotFirstFrame = false;
    }
    g_ended = false;
    g_seekHns = static_cast<long long>(seconds * 10000000.0);
    ++g_seekSerial;
}

void SeekBy(double seconds)
{
    SeekTo(Clock() + seconds);
}

void AddVolume(int delta)
{
    int v = g_volume.load() + delta;
    if (v < 0) { v = 0; }
    if (v > 100) { v = 100; }
    g_volume = v;
}

Status GetStatus()
{
    Status s;
    s.active = g_active.load();
    if (!s.active) { return s; }
    std::lock_guard<std::mutex> lock(g_mutex);
    s.paused = g_paused.load();
    s.ended = g_ended.load();
    s.hasAudio = g_hasAudio.load();
    s.durSec = g_durSec;
    double c = ClockLocked();
    if (c < 0.0) { c = 0.0; }
    if (s.durSec > 0.0 && c > s.durSec) { c = s.durSec; }
    s.posSec = c;
    if (!s.ended && g_videoDone.load() && g_queue.empty() && g_error[0] == 0 && (g_audioDone.load() || !g_hasAudio.load())
        && s.durSec > 0.0 && ClockLocked() >= s.durSec - 0.1)
    {
        g_ended = true;
        s.ended = true;
    }
    s.volume = g_volume.load();
    s.width = g_vw; s.height = g_vh;
    s.loading = !g_gotFirstFrame && g_error[0] == 0 && !s.ended;
    std::snprintf(s.error, sizeof(s.error), "%s", g_error);
    return s;
}

void* AcquireTexture(IDirect3DDevice9* device, int* outWidth, int* outHeight)
{
    if (!g_active.load() || device == nullptr) { return nullptr; }
    bool upload = false;
    Frame frame;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const double clock = ClockLocked();
        // 見せる時刻になった枚数だけ、進める（最後の1枚を、見せる）
        while (!g_queue.empty() && g_queue.front().ts <= clock + 0.005)
        {
            g_shown = std::move(g_queue.front());
            g_queue.pop_front();
            g_shownDirty = true;
            g_gotFirstFrame = true;
        }
        // 動画の終わり: 映像も音も読み終わり、列も空で、時計が長さに届いた
        if (g_videoDone.load() && g_queue.empty() && g_error[0] == 0 && (g_audioDone.load() || !g_hasAudio.load())
            && g_durSec > 0.0 && clock >= g_durSec - 0.1)
        {
            g_ended = true;
        }
        if (g_shownDirty && g_shown.w > 0)
        {
            frame = g_shown;   // コピー（ロックを持っている間に、重い処理をしない）
            g_shownDirty = false;
            upload = true;
        }
    }
    if (g_tex != nullptr && (g_texDevice != device || (upload && (g_texW != frame.w || g_texH != frame.h))))
    {
        ReleaseTextureNow();
    }
    if (g_tex == nullptr && upload)
    {
        if (FAILED(device->CreateTexture(static_cast<UINT>(frame.w), static_cast<UINT>(frame.h), 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &g_tex, nullptr)))
        {
            g_tex = nullptr;
            return nullptr;
        }
        g_texDevice = device; g_texW = frame.w; g_texH = frame.h;
    }
    if (g_tex != nullptr && upload)
    {
        D3DLOCKED_RECT lr = {};
        if (SUCCEEDED(g_tex->LockRect(0, &lr, nullptr, 0)))
        {
            for (int y = 0; y < frame.h; ++y)
            {
                std::memcpy(static_cast<uint8_t*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch,
                    frame.px.data() + static_cast<size_t>(y) * frame.w * 4, static_cast<size_t>(frame.w) * 4);
            }
            g_tex->UnlockRect(0);
        }
    }
    if (g_tex == nullptr) { return nullptr; }
    if (outWidth) { *outWidth = g_texW; }
    if (outHeight) { *outHeight = g_texH; }
    return g_tex;
}

void RenderTick()
{
    bool release = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_texReleasePending && !g_active.load()) { g_texReleasePending = false; release = true; }
    }
    if (release) { ReleaseTextureNow(); }
}
} // namespace netplay::video_player
