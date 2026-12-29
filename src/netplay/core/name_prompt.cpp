#include "netplay/core/name_prompt.h"

#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <mutex>
#include <string>

namespace netplay::name_prompt
{
namespace
{
constexpr wchar_t kClassName[] = L"EfzRankNamePrompt";
constexpr int kIdEdit = 101;
constexpr int kMaxChars = 20;   // サーバーの上限（1〜20 文字）

struct State
{
    std::wstring initial;   // 入力欄の初期値（EfzRevival.ini の Name）
    HWND edit = nullptr;
    HFONT font = nullptr;
    bool ok = false;
    std::wstring text;
    bool done = false;
    const wchar_t* caption = nullptr;   // nullptr = the name registration window
    const wchar_t* prompt = nullptr;
    const wchar_t* okLabel = nullptr;
    int maxChars = 20;
};

using GetAsyncKeyStateFn = SHORT(WINAPI*)(int);
GetAsyncKeyStateFn g_origAsyncKeyState = nullptr;
std::atomic<int> g_openCount{0};
std::atomic<ULONGLONG> g_closedAtMs{0};
constexpr ULONGLONG kReleaseWaitMs = 1500;   // 押しっぱなしでも、これより長くは待たない

// 手前の窓が、この入力窓（または、引き継ぎの確認の小窓 = #32770）か（窓のスレッドも返す）
bool PromptInFront(DWORD* thread)
{
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr) { return false; }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) { return false; }
    wchar_t cls[32] = {};
    if (GetClassNameW(fg, cls, 32) <= 0 || (wcscmp(cls, kClassName) != 0 && wcscmp(cls, L"#32770") != 0)) { return false; }
    if (thread != nullptr) { *thread = tid; }
    return true;
}

bool RawDown(int vk) { return ((g_origAsyncKeyState != nullptr ? g_origAsyncKeyState(vk) : GetAsyncKeyState(vk)) & 0x8000) != 0; }

bool TypingFor(DWORD callerThread)
{
    DWORD promptThread = 0;
    if (g_openCount.load() > 0 && PromptInFront(&promptThread))
    {
        g_closedAtMs = GetTickCount64();   // 最後に手前だった時刻。窓が消えてから OpenScope が終わるまでの一瞬に、閉じた Enter が漏れないように
        return callerThread == 0 || callerThread != promptThread;
    }
    const ULONGLONG closed = g_closedAtMs.load();
    if (closed == 0) { return false; }
    if (GetTickCount64() - closed < kReleaseWaitMs && (RawDown(VK_RETURN) || RawDown(VK_ESCAPE) || RawDown(VK_SPACE))) { return true; }
    g_closedAtMs = 0;
    return false;
}

// ほかの mod（トレーニング・画面の設定など）も、文字のキーをショートカットに使い、「ゲームのプロセスが手前か」だけを見ている。
// 入力窓に打っている間は、キーが押されていないことにする。入力窓のスレッド（文字の入力・IME）には、そのまま返す。
SHORT WINAPI HookedGetAsyncKeyState(int vk)
{
    if ((g_openCount.load() > 0 || g_closedAtMs.load() != 0) && TypingFor(GetCurrentThreadId())) { return 0; }
    return g_origAsyncKeyState(vk);
}

void EnsureKeyHook()
{
    static std::once_flag s_once;
    std::call_once(s_once, []
    {
        MH_STATUS st = MH_Initialize();
        void* const target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetAsyncKeyState"));
        if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) && target != nullptr)
        {
            st = MH_CreateHook(target, reinterpret_cast<LPVOID>(&HookedGetAsyncKeyState), reinterpret_cast<LPVOID*>(&g_origAsyncKeyState));
            if (st == MH_OK) { st = MH_EnableHook(target); }
        }
        mod::Log("name_prompt: other shortcuts are held while typing (hook status=%d)", static_cast<int>(st));
    });
}

std::string ToUtf8(const std::wstring& w)
{
    if (w.empty()) { return std::string(); }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring Trim(std::wstring s)
{
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == 0x3000)) { s.pop_back(); }
    size_t i = 0;
    while (i < s.size() && (s[i] == L' ' || s[i] == L'\t' || s[i] == 0x3000)) { ++i; }
    return s.substr(i);
}

// EfzRevival.ini（efz.exe と同じフォルダー。実機は UTF-16LE・BOM 付き）の「Name = …」。無ければ空。
std::wstring ReadRevivalName()
{
    wchar_t exe[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2 - 1);
    if (n == 0) { return std::wstring(); }
    std::wstring path(exe, n);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) { return std::wstring(); }
    path.resize(slash + 1);
    path += L"EfzRevival.ini";
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return std::wstring(); }
    LARGE_INTEGER sz = {};
    std::string raw;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1 << 20))
    {
        raw.assign(static_cast<size_t>(sz.QuadPart), '\0');
        DWORD got = 0;
        if (!ReadFile(h, &raw[0], static_cast<DWORD>(raw.size()), &got, nullptr)) { raw.clear(); } else { raw.resize(got); }
    }
    CloseHandle(h);
    std::wstring text;
    if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF && static_cast<unsigned char>(raw[1]) == 0xFE)
    {
        text.assign(reinterpret_cast<const wchar_t*>(raw.data() + 2), (raw.size() - 2) / 2);
    }
    else if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFE && static_cast<unsigned char>(raw[1]) == 0xFF)
    {
        for (size_t i = 2; i + 1 < raw.size(); i += 2) { text.push_back(static_cast<wchar_t>((static_cast<unsigned char>(raw[i]) << 8) | static_cast<unsigned char>(raw[i + 1]))); }
    }
    else
    {
        size_t off = (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF && static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) ? 3 : 0;
        const char* d = raw.data() + off; const int len = static_cast<int>(raw.size() - off);
        int w = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, d, len, nullptr, 0);
        UINT cp = CP_UTF8;
        if (w <= 0) { cp = 932; w = MultiByteToWideChar(cp, 0, d, len, nullptr, 0); }
        if (w > 0) { text.assign(static_cast<size_t>(w), L'\0'); MultiByteToWideChar(cp, 0, d, len, &text[0], w); }
    }
    size_t pos = 0;
    while (pos <= text.size())
    {
        size_t eol = text.find_first_of(L"\r\n", pos);
        if (eol == std::wstring::npos) { eol = text.size(); }
        std::wstring line = text.substr(pos, eol - pos);
        pos = eol + 1;
        size_t i = line.find_first_not_of(L" \t");
        if (i == std::wstring::npos || line[i] == L';' || line[i] == L'[') { continue; }
        const size_t eq = line.find(L'=', i);
        if (eq == std::wstring::npos) { continue; }
        std::wstring key = Trim(line.substr(i, eq - i));
        if (key.size() == 4 && _wcsicmp(key.c_str(), L"Name") == 0)
        {
            std::wstring v = Trim(line.substr(eq + 1));
            if (v.size() > static_cast<size_t>(kMaxChars)) { v.resize(kMaxChars); }
            return v;
        }
    }
    return std::wstring();
}

HWND MakeChild(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle, int x, int y, int w, int h, int id, HFONT font)
{
    HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (c != nullptr && font != nullptr) { SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE); }
    return c;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    State* st = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg)
    {
    case WM_CREATE:
    {
        const CREATESTRUCTW* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        st = static_cast<State*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        NONCLIENTMETRICSW ncm = {};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) { st->font = CreateFontIndirectW(&ncm.lfMessageFont); }
        MakeChild(hwnd, L"STATIC", (st->prompt != nullptr ? st->prompt : L"ランクマッチで使う名前を入れてください（1〜20文字）。\n（新しく登録するときは、EfzRevival.ini の名前が入っています）"), 0, 0, 16, 12, 388, 38, 0, st->font);
        st->edit = MakeChild(hwnd, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, 16, 58, 388, 26, kIdEdit, st->font);
        SendMessageW(st->edit, EM_LIMITTEXT, st->maxChars, 0);
        if (!st->initial.empty()) { SetWindowTextW(st->edit, st->initial.c_str()); SendMessageW(st->edit, EM_SETSEL, 0, -1); }   // 初期値は、選択済み（そのまま「登録」でも、打ち直しても、よい）
        MakeChild(hwnd, L"BUTTON", st->okLabel != nullptr ? st->okLabel : L"登録", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 212, 100, 90, 28, IDOK, st->font);
        MakeChild(hwnd, L"BUTTON", L"キャンセル", WS_TABSTOP | BS_PUSHBUTTON, 0, 312, 100, 92, 28, IDCANCEL, st->font);
        return 0;
    }
    case WM_COMMAND:
        if (st != nullptr && LOWORD(wp) == IDOK)
        {
            wchar_t buf[64] = {};
            GetWindowTextW(st->edit, buf, 63);
            const std::wstring t = Trim(buf);
            if (t.empty()) { MessageBeep(MB_ICONEXCLAMATION); SetFocus(st->edit); return 0; }
            st->text = t; st->ok = true; st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (st != nullptr && LOWORD(wp) == IDCANCEL) { st->done = true; DestroyWindow(hwnd); return 0; }
        break;
    case WM_CLOSE:
        if (st != nullptr) { st->done = true; }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

std::string AutoName()
{
    wchar_t testName[64] = {};
    std::wstring w;
    if (GetEnvironmentVariableW(L"EFZ_RANK_TEST_NAME", testName, 63) > 0) { w = testName; }
    else { w = ReadRevivalName(); }
    std::wstring clean;
    for (const wchar_t ch : w) { if (ch >= 0x20 && ch != 0x7F) { clean.push_back(ch); } }
    clean = Trim(clean);
    if (clean.size() > static_cast<size_t>(kMaxChars)) { clean.resize(kMaxChars); clean = Trim(clean); }
    if (clean.empty()) { clean = L"EfzPlayer"; }
    return ToUtf8(clean);
}

bool Typing() { return TypingFor(0); }

OpenScope::OpenScope() { EnsureKeyHook(); ++g_openCount; }
OpenScope::~OpenScope() { g_closedAtMs = GetTickCount64(); --g_openCount; }

bool RunPrompt(State& st, std::string* nameUtf8)
{
    const OpenScope open;
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))   /* IDC_ARROW */;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kClassName;
    RegisterClassW(&wc);   // 2回目以降は、失敗するが、無害（登録済み）

    RECT rc = {0, 0, 420, 146};
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD ex = WS_EX_TOPMOST | WS_EX_DLGMODALFRAME;
    AdjustWindowRectEx(&rc, style, FALSE, ex);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - h) / 3;
    HWND hwnd = CreateWindowExW(ex, kClassName, st.caption != nullptr ? st.caption : L"EFZ ランクマッチ - 名前の登録", style, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), &st);
    if (hwnd == nullptr)
    {
        mod::Log("name_prompt: CreateWindow failed (%lu)", GetLastError());
        return false;
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    SetFocus(st.edit);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (!IsDialogMessageW(hwnd, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (st.font != nullptr) { DeleteObject(st.font); }
    if (!st.ok) { return false; }
    *nameUtf8 = ToUtf8(st.text);
    return !nameUtf8->empty();
}

bool Ask(std::string* nameUtf8, const std::string& initialUtf8)
{
    if (nameUtf8 == nullptr) { return false; }
    wchar_t testName[64] = {};
    // 自動試験用: 名前の変更（initialUtf8 あり）は EFZ_RANK_TEST_RENAME、登録は EFZ_RANK_TEST_NAME
    if (GetEnvironmentVariableW(initialUtf8.empty() ? L"EFZ_RANK_TEST_NAME" : L"EFZ_RANK_TEST_RENAME", testName, 63) > 0)
    {
        *nameUtf8 = ToUtf8(Trim(testName));
        return !nameUtf8->empty();
    }

    State st;
    if (!initialUtf8.empty())
    {
        const int wn = MultiByteToWideChar(CP_UTF8, 0, initialUtf8.data(), static_cast<int>(initialUtf8.size()), nullptr, 0);
        if (wn > 0) { st.initial.assign(static_cast<size_t>(wn), L'\0'); MultiByteToWideChar(CP_UTF8, 0, initialUtf8.data(), static_cast<int>(initialUtf8.size()), &st.initial[0], wn); }
        if (st.initial.size() > static_cast<size_t>(kMaxChars)) { st.initial.resize(kMaxChars); }
    }
    else { st.initial = ReadRevivalName(); }
    return RunPrompt(st, nameUtf8);
}

bool AskNew(std::string* nameUtf8, const std::string& initialUtf8)
{
    if (nameUtf8 == nullptr) { return false; }
    wchar_t testName[64] = {};
    if (GetEnvironmentVariableW(L"EFZ_RANK_TEST_NAME", testName, 63) > 0)   // 自動試験用
    {
        *nameUtf8 = ToUtf8(Trim(testName));
        return !nameUtf8->empty();
    }
    State st;
    if (!initialUtf8.empty())
    {
        const int wn = MultiByteToWideChar(CP_UTF8, 0, initialUtf8.data(), static_cast<int>(initialUtf8.size()), nullptr, 0);
        if (wn > 0) { st.initial.assign(static_cast<size_t>(wn), L'\0'); MultiByteToWideChar(CP_UTF8, 0, initialUtf8.data(), static_cast<int>(initialUtf8.size()), &st.initial[0], wn); }
        if (st.initial.size() > static_cast<size_t>(kMaxChars)) { st.initial.resize(kMaxChars); }
    }
    st.prompt = L"ランクマッチで使う名前を決めてください（1〜20文字）。\nランキングや対戦相手に、この名前が出ます。あとから、プロフィールで変えられます。";
    return RunPrompt(st, nameUtf8);
}

bool AskCode(std::string* codeUtf8)
{
    if (codeUtf8 == nullptr) { return false; }
    wchar_t testCode[64] = {};
    if (GetEnvironmentVariableW(L"EFZ_RANK_TEST_CLAIM_CODE", testCode, 63) > 0) { *codeUtf8 = ToUtf8(Trim(testCode)); return !codeUtf8->empty(); }   // 自動試験用
    State st;
    st.caption = L"EFZ ランクマッチ - 引き継ぎコード";
    st.prompt = L"別のPCで出した「引き継ぎコード」を入れてください（XXXXX-XXXXX）。\n（このPCのトークンが替わります。コードを出したアカウントになります）";
    st.okLabel = L"引き継ぐ";
    st.maxChars = 16;
    return RunPrompt(st, codeUtf8);
}
}
