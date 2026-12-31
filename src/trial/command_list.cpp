#include "trial/command_list.h"

#include "trial/combo_trial.h"
#include "trial/trial_runtime.h"
#include "netplay/core/chara_art.h"
#include "netplay/core/i18n.h"
#include "netplay/core/ranked_menu.h"
#include "logger.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace trial::commands
{
namespace
{
struct Page
{
    std::string key;        // 内部名（ファイル名）
    int art = -1;
    bool has = false;       // 表のファイルが読めた
    CommandSheet sheet;
};

std::mutex g_mutex;
std::atomic<bool> g_open{false};
std::atomic<ULONGLONG> g_closedAt{0};
std::atomic<int> g_testKey{0};
bool g_loaded = false;
std::vector<Page> g_pages;
int g_page = 0, g_first = 0;
netplay::ranked_menu::MenuKeys g_prev;
int g_repeatDir = 0;
ULONGLONG g_repeatAt = 0;

std::wstring ModDir()
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ModDir), &self))
    {
        return L"";
    }
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { return L""; }
    std::wstring dir(path);
    const size_t sep = dir.find_last_of(L"\\/");
    if (sep == std::wstring::npos) { return L""; }
    dir.resize(sep + 1);
    return dir;
}

bool ReadFileAll(const std::wstring& path, std::string* out)
{
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= 0 && size.QuadPart <= 512 * 1024;
    if (ok)
    {
        out->resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = out->empty() || (ReadFile(h, &(*out)[0], static_cast<DWORD>(out->size()), &got, nullptr) && got == out->size());
    }
    CloseHandle(h);
    if (ok && out->size() >= 3 && static_cast<unsigned char>((*out)[0]) == 0xEF && static_cast<unsigned char>((*out)[1]) == 0xBB
        && static_cast<unsigned char>((*out)[2]) == 0xBF)
    {
        out->erase(0, 3);   // BOM
    }
    return ok;
}

// DLL に埋め込んだ表（RCDATA 3200+番号。番号は、立ち絵と同じ並び）
bool ReadEmbedded(int art, std::string* out)
{
    if (art < 0) { return false; }
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&ModDir), &self);
    if (self == nullptr) { return false; }
    HRSRC res = FindResourceA(self, MAKEINTRESOURCEA(3200 + art), MAKEINTRESOURCEA(10));
    if (res == nullptr) { return false; }
    HGLOBAL hres = LoadResource(self, res);
    const DWORD size = SizeofResource(self, res);
    const char* data = hres != nullptr ? static_cast<const char*>(LockResource(hres)) : nullptr;
    if (data == nullptr || size == 0 || size > 512 * 1024) { return false; }
    out->assign(data, size);
    if (out->size() >= 3 && static_cast<unsigned char>((*out)[0]) == 0xEF && static_cast<unsigned char>((*out)[1]) == 0xBB && static_cast<unsigned char>((*out)[2]) == 0xBF) { out->erase(0, 3); }
    return true;
}

// 表の文字を読む: mod のフォルダの commands\<名前>.json があれば、そちら（作る側の差し替え用）。無ければ、DLL に埋め込んだもの
bool ReadSheetText(const std::wstring& dir, const std::string& key, int art, std::string* text)
{
    std::wstring name;
    for (char ch : key) { name += static_cast<wchar_t>(static_cast<unsigned char>(ch)); }
    if (!dir.empty() && ReadFileAll(dir + L"commands\\" + name + L".json", text)) { return true; }
    return ReadEmbedded(art, text);
}

void LoadPage(const std::wstring& dir, Page* page)
{
    std::string text, err;
    if (!ReadSheetText(dir, page->key, page->art, &text)) { return; }
    CommandSheet sheet;
    if (!ParseCommandSheet(text, &sheet, &err))
    {
        mod::Log("command_list: '%s' could not be read (%s)", page->key.c_str(), err.c_str());
        return;
    }
    page->sheet = sheet;
    page->has = !sheet.sections.empty();
}

void LoadOnceLocked()
{
    if (g_loaded) { return; }
    g_loaded = true;
    const std::wstring dir = ModDir();
    // キャラの並びは、ゲームのキャラクター選択と同じ（chara_art の順）。画像の名前と、ゲームの内部名（フォルダ名）が違うものは、読み替える
    static const char* const kRename[][2] = {{"rumi", "nanase"}, {"nayuki_sleepy", "nayuki"}, {"doppel", "exnanase"}, {"unknown", "mizukab"}, {"nayuki_awake", "nayukib"}};
    int found = 0;
    for (int i = 0; i < netplay::chara_art::Count(); ++i)
    {
        Page page;
        page.key = netplay::chara_art::Get(i).key;
        for (const auto& r : kRename) { if (page.key == r[0]) { page.key = r[1]; } }
        page.art = i;
        LoadPage(dir, &page);
        if (page.has) { ++found; }
        g_pages.push_back(page);
    }
    {
        Page common;   // どのキャラにも共通の操作（最後のページ）
        common.key = "_common";
        if (!dir.empty()) { LoadPage(dir, &common); }
        if (common.has) { ++found; g_pages.push_back(common); }
    }
    mod::Log("command_list: %d sheet(s) loaded (%d page(s))", found, static_cast<int>(g_pages.size()));
}

std::string PageName(const Page& page)
{
    if (page.art >= 0) { return netplay::i18n::Tr(netplay::chara_art::Get(page.art).name); }
    if (!page.sheet.name.empty()) { return page.sheet.name; }
    return netplay::i18n::Tr("Common system");
}

int RowCount(const Page& page)
{
    int n = 0;
    for (const CommandSection& sec : page.sheet.sections) { n += 1 + static_cast<int>(sec.moves.size()); }
    return n;
}

void CloseLocked(const char* why)
{
    if (!g_open.exchange(false)) { return; }
    g_closedAt = GetTickCount64();
    mod::Log("command_list: closed (%s)", why);
}
}

void Open()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadOnceLocked();
    if (g_pages.empty()) { return; }
    // 対戦画面では、いま使っているキャラの表から
    const std::string now = trial::runtime::BattleCharacter();
    if (!now.empty())
    {
        for (size_t i = 0; i < g_pages.size(); ++i) { if (_stricmp(g_pages[i].key.c_str(), now.c_str()) == 0) { g_page = static_cast<int>(i); break; } }
    }
    if (g_page < 0 || g_page >= static_cast<int>(g_pages.size())) { g_page = 0; }
    g_first = 0;
    g_prev = netplay::ranked_menu::ReadMenuKeys();   // 開くのに使った「決定」を、読み飛ばす
    g_prev.ok = true;
    g_repeatDir = 0;
    g_open = true;
    mod::Log("command_list: opened ('%s', battle character '%s')", g_pages[static_cast<size_t>(g_page)].key.c_str(), now.c_str());
}

void PressBack() { g_testKey = 6; }   // 一覧の「戻る」を、1 回押したことにする

bool MenuOpen()
{
    return g_open.load();
}

void CloseMenu()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    CloseLocked("menu key / online session");
}

bool BlocksGameInput()
{
    if (g_open.load()) { return true; }
    const ULONGLONG closed = g_closedAt.load();
    return closed != 0 && GetTickCount64() - closed < 400;
}

void TestKey(int key)
{
    g_testKey = key;
}

void MenuTick()
{
    if (!g_open.load()) { return; }
    const netplay::ranked_menu::MenuKeys k = netplay::ranked_menu::ReadMenuKeys();
    const netplay::ranked_menu::MenuKeys p = g_prev;
    g_prev = k;
    bool eUp = k.up && !p.up, eDown = k.down && !p.down, eLeft = k.left && !p.left, eRight = k.right && !p.right;
    bool eOk = k.ok && !p.ok, eNo = k.no && !p.no, eLb = k.lb && !p.lb, eRb = k.rb && !p.rb;
    {
        const int key = g_testKey.exchange(0);
        if (key == 1) { eUp = true; } else if (key == 2) { eDown = true; } else if (key == 3) { eLeft = true; } else if (key == 4) { eRight = true; }
        else if (key == 5) { eOk = true; } else if (key == 6) { eNo = true; } else if (key == 7) { eLb = true; } else if (key == 8) { eRb = true; }
    }
    const ULONGLONG now = GetTickCount64();
    const int held = (k.up ? 1 : 0) + (k.down ? 1 : 0) + (k.left ? 1 : 0) + (k.right ? 1 : 0);
    const int dir = held != 1 ? 0 : k.up ? 1 : k.down ? 2 : k.left ? 3 : 4;
    if (dir == 0 || dir != g_repeatDir) { g_repeatDir = dir; g_repeatAt = now + 380; }
    else if (now >= g_repeatAt)
    {
        g_repeatAt = now + 95;
        if (dir == 1) { eUp = true; } else if (dir == 2) { eDown = true; }   // キャラの切り替え（左右）は、押し続けても、送らない
    }
    if (!eUp && !eDown && !eLeft && !eRight && !eOk && !eNo && !eLb && !eRb) { return; }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_pages.empty()) { CloseLocked("no pages"); return; }
    if (eNo || eOk)
    {
        // 戻る: マルチメニューへ（カーソルは、コマンドリストのタイルに）
        CloseLocked("back to the multi menu");
        netplay::ranked_menu::RequestMultiMenu(4);
        return;
    }
    const int pages = static_cast<int>(g_pages.size());
    if (eLeft || eLb) { g_page = (g_page + pages - 1) % pages; g_first = 0; }
    else if (eRight || eRb) { g_page = (g_page + 1) % pages; g_first = 0; }
    else
    {
        const int rows = RowCount(g_pages[static_cast<size_t>(g_page)]);
        const int last = rows > kVisibleRows ? rows - kVisibleRows : 0;
        if (eUp && g_first > 0) { --g_first; }
        if (eDown && g_first < last) { ++g_first; }
    }
}

std::string AllText()
{
    std::string all;
    const std::wstring dir = ModDir();
    static const char* const kRename[][2] = {{"rumi", "nanase"}, {"nayuki_sleepy", "nayuki"}, {"doppel", "exnanase"}, {"unknown", "mizukab"}, {"nayuki_awake", "nayukib"}};
    for (int i = 0; i < netplay::chara_art::Count(); ++i)
    {
        std::string key = netplay::chara_art::Get(i).key, text;
        for (const auto& r : kRename) { if (key == r[0]) { key = r[1]; } }
        if (ReadSheetText(dir, key, i, &text)) { all += text; all += '\n'; }
    }
    std::string common;
    if (ReadSheetText(dir, "_common", -1, &common)) { all += common; }
    return all;
}

bool GetView(View* out)
{
    if (out == nullptr || !g_open.load()) { return false; }
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock() || g_pages.empty()) { return false; }
    const int pages = static_cast<int>(g_pages.size());
    const Page& page = g_pages[static_cast<size_t>(g_page)];
    View v;
    v.title = netplay::i18n::Tr("Command List");
    v.character = PageName(page);
    v.characterArt = page.art;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d / %d", g_page + 1, pages);
    v.page = buf;
    v.prevName = PageName(g_pages[static_cast<size_t>((g_page + pages - 1) % pages)]);
    v.nextName = PageName(g_pages[static_cast<size_t>((g_page + 1) % pages)]);
    if (page.has && page.sheet.draft) { v.draftLabel = netplay::i18n::Tr("Unverified"); }
    for (const CommandSection& sec : page.sheet.sections)
    {
        View::Row head;
        head.kind = 0;
        head.name = sec.title;
        v.rows.push_back(head);
        for (const CommandMove& m : sec.moves)
        {
            View::Row row;
            row.kind = 1;
            row.name = m.name;
            row.input = m.input;
            row.note = m.note;
            v.rows.push_back(row);
        }
    }
    v.first = g_first;
    if (!page.has) { v.emptyText = netplay::i18n::Tr("The command list for this character is not ready yet"); }
    v.airLabel = netplay::i18n::Tr("Air");
    v.guide = netplay::i18n::Tr("Left / Right, L / R: character   Up / Down: scroll   OK / Cancel: back   Start: close");
    *out = v;
    return true;
}
}
