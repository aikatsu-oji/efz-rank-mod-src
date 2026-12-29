#include "netplay/core/title_plate.h"

#include "logger.h"
#include "netplay/core/lobby_client.h"
#include "netplay/hooks/internal/shared.h"
#include "ranked/exit_safe_thread.h"
#include "ranked/titles.h"

#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
using std::max;
using std::min;
#include <gdiplus.h>

namespace netplay::title_plate
{
namespace
{
enum class State { Unknown, Queued, OnDisk, Loaded, Failed };
struct Entry
{
    State state = State::Unknown;
    IDirect3DTexture9* tex = nullptr;
    IDirect3DTexture9* reduced[2] = {};   // 1/2 と 1/4
    int w = 0, h = 0;
    DWORD failedAt = 0;
    ULONGLONG askedAt = 0;   // 初めて頼んだ時刻（回るアイコンを出す長さ）
    int failures = 0;
};
constexpr DWORD kRetryMs = 10 * 60 * 1000;   // 取れなかった画像は、10 分あけて取り直す
constexpr int kMaxFailures = 3;              // 同じ画像は、起動 1 回につき 3 回まで
constexpr ULONGLONG kWaitMs = 8000;          // 回るアイコンを出す長さの上限。これを過ぎたら文字にする
constexpr size_t kMaxBytes = 2u * 1024u * 1024u;

std::mutex g_mutex;
std::map<std::string, Entry> g_entries;
std::deque<std::string> g_queue;
std::map<std::string, std::string> g_textToId;
std::condition_variable g_wake;
ranked::ExitSafeThread g_worker;
bool g_workerStarted = false;
IDirect3DDevice9* g_device = nullptr;
bool g_gdiStarted = false;
ULONG_PTR g_gdiToken = 0;

std::wstring Widen(const std::string& s)
{
    if (s.empty()) { return std::wstring(); }
    const int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::wstring CacheDir() { return Widen(netplay::hooks::internal::g_moduleDirectory + "\\cache\\titles"); }
std::wstring PathOf(const std::string& fileId) { return CacheDir() + L"\\" + Widen(fileId) + L".png"; }

bool IsPng(const std::string& body)
{
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return body.size() > 64 && body.size() <= kMaxBytes && std::memcmp(body.data(), sig, 8) == 0;
}

bool SaveFile(const std::string& fileId, const std::string& body)
{
    const std::wstring dir = CacheDir();
    const size_t cut = dir.find_last_of(L'\\');
    if (cut != std::wstring::npos) { CreateDirectoryW(dir.substr(0, cut).c_str(), nullptr); }
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = PathOf(fileId), tmp = path + L".part";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { return false; }
    DWORD wrote = 0;
    const bool ok = WriteFile(f, body.data(), static_cast<DWORD>(body.size()), &wrote, nullptr) && wrote == body.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp.c_str()); return false; }
    return true;
}

void Worker()
{
    for (;;)
    {
        std::string id;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_wake.wait(lock, [] { return !g_queue.empty(); });
            id = g_queue.front();
            g_queue.pop_front();
        }
        {
            // 試験用: 取りに行く前に待つ（回るアイコンと、時間切れで文字になるところを見る）
            char wait[16] = {};
            if (GetEnvironmentVariableA("EFZ_TEST_PLATE_DELAY_MS", wait, sizeof(wait)) > 0) { Sleep(static_cast<DWORD>((std::min)(60000, (std::max)(0, std::atoi(wait))))); }
        }
        bool ok = false;
        const auto cat = ranked::GetTitleCatalog();
        const std::string url = cat ? ranked::TitleImageAddress(*cat, id) : std::string();
        if (!url.empty())
        {
            const std::string body = netplay::lobby::HttpGetViaWinInet(url, 10000, 30000);
            ok = IsPng(body) && SaveFile(id, body);
            if (!ok) { mod::Log("title_plate: could not get an image (%u bytes, png=%d)", static_cast<unsigned>(body.size()), IsPng(body) ? 1 : 0); }
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        Entry& e = g_entries[id];
        if (ok) { e.state = State::OnDisk; }
        else { e.state = State::Failed; e.failedAt = GetTickCount(); ++e.failures; }
    }
}

IDirect3DTexture9* MakeTexture(IDirect3DDevice9* device, const std::vector<unsigned char>& px, int w, int h)
{
    IDirect3DTexture9* tex = nullptr;
    if (FAILED(device->CreateTexture(static_cast<UINT>(w), static_cast<UINT>(h), 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) || tex == nullptr) { return nullptr; }
    D3DLOCKED_RECT lr;
    if (FAILED(tex->LockRect(0, &lr, nullptr, 0))) { tex->Release(); return nullptr; }
    for (int y = 0; y < h; ++y)
    {
        std::memcpy(static_cast<unsigned char*>(lr.pBits) + static_cast<size_t>(y) * static_cast<size_t>(lr.Pitch), px.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4, static_cast<size_t>(w) * 4);
    }
    tex->UnlockRect(0);
    return tex;
}

// 縦横を半分にする（2x2 の平均。色は、透け具合で重みを付ける: 透明な所の色が、縁ににじまないように）
std::vector<unsigned char> Halve(const std::vector<unsigned char>& px, int w, int h)
{
    const int nw = w / 2, nh = h / 2;
    std::vector<unsigned char> out(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4);
    for (int y = 0; y < nh; ++y)
    {
        for (int x = 0; x < nw; ++x)
        {
            unsigned a = 0, c[3] = {};
            for (int k = 0; k < 4; ++k)
            {
                const unsigned char* q = px.data() + (static_cast<size_t>(y * 2 + k / 2) * static_cast<size_t>(w) + static_cast<size_t>(x * 2 + k % 2)) * 4;
                a += q[3];
                for (int i = 0; i < 3; ++i) { c[i] += static_cast<unsigned>(q[i]) * q[3]; }
            }
            unsigned char* o = out.data() + (static_cast<size_t>(y) * static_cast<size_t>(nw) + static_cast<size_t>(x)) * 4;
            for (int i = 0; i < 3; ++i) { o[i] = static_cast<unsigned char>(a != 0 ? (c[i] + a / 2) / a : 0); }
            o[3] = static_cast<unsigned char>((a + 2) / 4);
        }
    }
    return out;
}

void ReleaseTextures(Entry* e)
{
    if (e->tex != nullptr) { e->tex->Release(); e->tex = nullptr; }
    for (IDirect3DTexture9*& t : e->reduced) { if (t != nullptr) { t->Release(); t = nullptr; } }
}

// PNG を GDI+ で読み、テクスチャにする（描画のスレッド）
bool LoadTexture(IDirect3DDevice9* device, const std::string& fileId, Entry* e)
{
    if (!g_gdiStarted)
    {
        Gdiplus::GdiplusStartupInput in;
        if (Gdiplus::GdiplusStartup(&g_gdiToken, &in, nullptr) != Gdiplus::Ok) { return false; }
        g_gdiStarted = true;
    }
    std::unique_ptr<Gdiplus::Bitmap> bmp(new Gdiplus::Bitmap(PathOf(fileId).c_str(), FALSE));
    if (bmp->GetLastStatus() != Gdiplus::Ok) { return false; }
    const int w = static_cast<int>(bmp->GetWidth()), h = static_cast<int>(bmp->GetHeight());
    if (w <= 0 || h <= 0 || w > 1024 || h > 512) { return false; }
    Gdiplus::BitmapData data;
    const Gdiplus::Rect rc(0, 0, w, h);
    if (bmp->LockBits(&rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) { return false; }
    std::vector<unsigned char> px(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    for (int y = 0; y < h; ++y)
    {
        std::memcpy(px.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4,
                    static_cast<unsigned char*>(data.Scan0) + static_cast<ptrdiff_t>(y) * data.Stride, static_cast<size_t>(w) * 4);
    }
    bmp->UnlockBits(&data);
    ReleaseTextures(e);
    e->tex = MakeTexture(device, px, w, h);
    if (e->tex == nullptr) { return false; }
    e->w = w; e->h = h;
    int rw = w, rh = h;
    for (IDirect3DTexture9*& t : e->reduced)   // 作れなくても、元の大きさで描ける
    {
        if (rw < 4 || rh < 4) { break; }
        px = Halve(px, rw, rh);
        rw /= 2; rh /= 2;
        t = MakeTexture(device, px, rw, rh);
    }
    return true;
}
}

void* Get(IDirect3DDevice9* device, const std::string& fileId, int* w, int* h, float drawH)
{
    if (device == nullptr || !ranked::ImageIdOk(fileId)) { return nullptr; }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_device != device)
    {
        // デバイスが替わった: テクスチャを捨てて、ファイルから作り直す
        for (auto& kv : g_entries)
        {
            ReleaseTextures(&kv.second);
            if (kv.second.state == State::Loaded) { kv.second.state = State::OnDisk; }
        }
        g_device = device;
    }
    Entry& e = g_entries[fileId];
    if (e.state == State::Failed && e.failures < kMaxFailures && GetTickCount() - e.failedAt >= kRetryMs) { e.state = State::Unknown; }
    if (e.state == State::Unknown)
    {
        if (GetFileAttributesW(PathOf(fileId).c_str()) != INVALID_FILE_ATTRIBUTES) { e.state = State::OnDisk; }
        else
        {
            e.state = State::Queued;
            if (e.askedAt == 0) { e.askedAt = GetTickCount64(); }
            g_queue.push_back(fileId);
            if (!g_workerStarted) { g_workerStarted = true; g_worker = std::thread(Worker); }
            g_wake.notify_one();
        }
    }
    if (e.state == State::OnDisk)
    {
        if (LoadTexture(device, fileId, &e)) { e.state = State::Loaded; }
        else
        {
            // 壊れたファイル: 消して、取り直しの対象にする
            DeleteFileW(PathOf(fileId).c_str());
            e.state = State::Failed; e.failedAt = GetTickCount(); ++e.failures;
            mod::Log("title_plate: a cached image could not be read - removed it");
        }
    }
    if (e.state != State::Loaded || e.tex == nullptr) { return nullptr; }
    if (w != nullptr) { *w = e.w; }
    if (h != nullptr) { *h = e.h; }
    if (drawH > 0.0f)
    {
        // 描く高さ以上で、いちばん小さい版
        if (e.reduced[1] != nullptr && static_cast<float>(e.h / 4) >= drawH) { return e.reduced[1]; }
        if (e.reduced[0] != nullptr && static_cast<float>(e.h / 2) >= drawH) { return e.reduced[0]; }
    }
    return e.tex;
}

void NoteText(const std::string& titleText, const std::string& fileId)
{
    if (titleText.empty()) { return; }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (fileId.empty()) { g_textToId.erase(titleText); return; }
    if (g_textToId.size() > 600) { g_textToId.clear(); }   // 称号の総数（言語ごとに 113）を大きく超えたら、作り直す
    g_textToId[titleText] = fileId;
}

std::string IdForText(const std::string& titleText)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_textToId.find(titleText);
    return it != g_textToId.end() ? it->second : std::string();
}

void NoteRank(const std::string& rankName, const std::string& fileId) { if (!rankName.empty()) { NoteText("\x01" + rankName, fileId); } }
std::string IdForRank(const std::string& rankName) { return rankName.empty() ? std::string() : IdForText("\x01" + rankName); }

bool Loading(const std::string& fileId)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_entries.find(fileId);
    if (it == g_entries.end()) { return false; }
    const Entry& e = it->second;
    return (e.state == State::Queued || e.state == State::OnDisk) && e.failures == 0 && e.askedAt != 0 && GetTickCount64() - e.askedAt < kWaitMs;
}

bool Ready(const std::string& fileId)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_entries.find(fileId);
    return it != g_entries.end() && it->second.state == State::Loaded;
}
}
