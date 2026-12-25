#include "netplay/core/chara_art.h"

#include "logger.h"
#include "netplay_resource_ids.h"
#include "netplay/hooks/internal/shared.h"

#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <memory>
#include <vector>
using std::max;
using std::min;
#include <gdiplus.h>

namespace netplay::chara_art
{
namespace
{
// ゲームのキャラ選択の順（3列×8行。左上から右へ、下へ。最後の行の真ん中は「?」（ランダム）で、キャラはいない）
const Entry kEntries[] = {
    {"nagamori", "Nagamori", "nagamori.png", "nagamori.png"},
    {"rumi", "Rumi", "rumi.png", "rumi.png"},
    {"akane", "Akane", "akane.png", "akane.png"},
    {"misaki", "Misaki", "misaki.png", "misaki.png"},
    {"mayu", "Mayu", "mayu.png", "mayu.png"},
    {"mio", "Mio", "mio.png", "mio.png"},
    {"ayu", "Ayu", "ayu.png", "ayu.png"},
    {"nayuki_sleepy", "Nayuki (Sleepy)", "nayuki_sleepy.png", "nayuki_sleepy.png"},
    {"makoto", "Makoto", "makoto.png", "makoto.png"},
    {"shiori", "Shiori", "shiori.png", "shiori.png"},
    {"mai", "Mai", "mai.png", "mai.png"},
    {"sayuri", "Sayuri", "sayuri.png", "sayuri.png"},
    {"misuzu", "Misuzu", "misuzu.png", "misuzu.png"},
    {"kano", "Kano", "kano.png", "kano.png"},
    {"minagi", "Minagi", "minagi.png", "minagi.png"},
    {"ikumi", "Ikumi", "ikumi.png", "ikumi.png"},
    {"doppel", "Doppel", "doppel.png", "doppel.png"},
    {"unknown", "Unknown", "unknown.png", "unknown.png"},
    {"nayuki_awake", "Nayuki (Awake)", "nayuki_awake.png", "nayuki_awake.png"},
    {"mishio", "Mishio", "mishio.png", "mishio.png"},
    {"kaori", "Kaori", "kaori.png", "kaori.png"},
    {"akiko", "Akiko", "akiko.png", "akiko.png"},
    {"kanna", "Kanna", "kanna.png", "kanna.png"},
};
constexpr int kCount = static_cast<int>(sizeof(kEntries) / sizeof(kEntries[0]));

struct Tex
{
    IDirect3DTexture9* tex = nullptr;
    int w = 0, h = 0;
    bool tried = false;   // 一度読んで、無かった・失敗した（毎フレーム、読み直さない）
};
Tex g_icon[kCount];
Tex g_art[kCount];
IDirect3DDevice9* g_device = nullptr;
ULONG_PTR g_gdiToken = 0;
bool g_gdiStarted = false;

bool EnsureGdi()
{
    if (g_gdiStarted) { return true; }
    Gdiplus::GdiplusStartupInput in;
    if (Gdiplus::GdiplusStartup(&g_gdiToken, &in, nullptr) != Gdiplus::Ok) { return false; }
    g_gdiStarted = true;
    return true;
}

std::wstring Widen(const std::string& s)
{
    if (s.empty()) { return std::wstring(); }
    const int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

// DLL に埋め込んだ画像（RCDATA）を、メモリの上の流れ（IStream）として開く
IStream* OpenEmbedded(int resId)
{
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(&OpenEmbedded), &self);
    if (self == nullptr) { return nullptr; }
    HRSRC res = FindResourceA(self, MAKEINTRESOURCEA(resId), MAKEINTRESOURCEA(10));
    if (res == nullptr) { return nullptr; }
    HGLOBAL hres = LoadResource(self, res);
    const DWORD size = SizeofResource(self, res);
    const void* data = hres != nullptr ? LockResource(hres) : nullptr;
    if (data == nullptr || size == 0) { return nullptr; }
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (mem == nullptr) { return nullptr; }
    void* dst = GlobalLock(mem);
    if (dst == nullptr) { GlobalFree(mem); return nullptr; }
    std::memcpy(dst, data, size);
    GlobalUnlock(mem);
    IStream* stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(mem, TRUE, &stream)) || stream == nullptr) { GlobalFree(mem); return nullptr; }
    return stream;
}

// 先に、フォルダの画像（差し替えたいとき用）。無ければ、DLL に埋め込んだもの
void Load(IDirect3DDevice9* device, Tex* t, const char* subdir, const char* file, int resId)
{
    t->tried = true;
    if (!EnsureGdi()) { return; }
    struct StreamGuard { IStream* s = nullptr; ~StreamGuard() { if (s != nullptr) { s->Release(); } } } sg;
    const std::wstring path = Widen(netplay::hooks::internal::g_moduleDirectory + "\\assets\\" + subdir + "\\" + file);
    std::unique_ptr<Gdiplus::Bitmap> bmpPtr(new Gdiplus::Bitmap(path.c_str(), FALSE));
    if (bmpPtr->GetLastStatus() != Gdiplus::Ok)
    {
        bmpPtr.reset();
        sg.s = OpenEmbedded(resId);
        if (sg.s == nullptr) { return; }
        bmpPtr.reset(new Gdiplus::Bitmap(sg.s, FALSE));
        if (bmpPtr->GetLastStatus() != Gdiplus::Ok) { return; }
    }
    Gdiplus::Bitmap& bmp = *bmpPtr;
    const int w = static_cast<int>(bmp.GetWidth()), h = static_cast<int>(bmp.GetHeight());
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) { return; }
    Gdiplus::BitmapData data;
    const Gdiplus::Rect rc(0, 0, w, h);
    if (bmp.LockBits(&rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) { return; }
    IDirect3DTexture9* tex = nullptr;
    if (SUCCEEDED(device->CreateTexture(static_cast<UINT>(w), static_cast<UINT>(h), 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) && tex != nullptr)
    {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, 0)))
        {
            for (int y = 0; y < h; ++y)
            {
                std::memcpy(static_cast<unsigned char*>(lr.pBits) + static_cast<size_t>(y) * static_cast<size_t>(lr.Pitch),
                            static_cast<unsigned char*>(data.Scan0) + static_cast<size_t>(y) * static_cast<size_t>(data.Stride),
                            static_cast<size_t>(w) * 4);
            }
            tex->UnlockRect(0);
            t->tex = tex; t->w = w; t->h = h;
        }
        else { tex->Release(); }
    }
    bmp.UnlockBits(&data);
}
}

int Count() { return kCount; }
int SlotOf(int index) { return index < kHoleSlot ? index : index + 1; }
int IndexOfSlot(int slot) { return (slot < 0 || slot == kHoleSlot || slot > kCount) ? -1 : (slot < kHoleSlot ? slot : slot - 1); }
const Entry& Get(int index) { return kEntries[(index < 0 || index >= kCount) ? 0 : index]; }
int FindByKey(const std::string& key)
{
    for (int i = 0; i < kCount; ++i) { if (key == kEntries[i].key) { return i; } }
    return -1;
}

void* Icon(IDirect3DDevice9* device, int index, int* w, int* h)
{
    if (device == nullptr || index < 0 || index >= kCount) { return nullptr; }
    if (g_device != device) { ReleaseAll(); g_device = device; }
    Tex& t = g_icon[index];
    if (!t.tried) { Load(device, &t, "sprites", kEntries[index].icon, IDR_CHARA_ICON_BASE + index); }
    if (t.tex == nullptr) { return nullptr; }
    if (w != nullptr) { *w = t.w; }
    if (h != nullptr) { *h = t.h; }
    return t.tex;
}

void* Art(IDirect3DDevice9* device, int index, int* w, int* h)
{
    if (device == nullptr || index < 0 || index >= kCount) { return nullptr; }
    if (g_device != device) { ReleaseAll(); g_device = device; }
    Tex& t = g_art[index];
    if (!t.tried) { Load(device, &t, "chara", kEntries[index].art, IDR_CHARA_ART_BASE + index); }
    if (t.tex == nullptr) { return nullptr; }
    if (w != nullptr) { *w = t.w; }
    if (h != nullptr) { *h = t.h; }
    return t.tex;
}

void ReleaseAll()
{
    for (int i = 0; i < kCount; ++i)
    {
        if (g_icon[i].tex != nullptr) { g_icon[i].tex->Release(); }
        if (g_art[i].tex != nullptr) { g_art[i].tex->Release(); }
        g_icon[i] = Tex();
        g_art[i] = Tex();
    }
    g_device = nullptr;
}
}
