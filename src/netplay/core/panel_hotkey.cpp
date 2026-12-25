#include "netplay/core/panel_hotkey.h"
#include "mod_identity.h"



#include "netplay/core/options_keybinds.h"



#include <windows.h>



namespace netplay::panel_hotkey

{

namespace

{

std::wstring IniPath()

{

    HMODULE self = nullptr;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,

                            reinterpret_cast<LPCWSTR>(&IniPath), &self))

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

    return dir + EFZ_MOD_NAME_W L".ini";

}



std::string ToNarrow(const wchar_t* text)

{

    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);

    if (n <= 1) { return std::string(); }

    std::string out(static_cast<size_t>(n - 1), '\0');

    WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], n, nullptr, nullptr);

    return out;

}



std::wstring ToWide(const std::string& text)

{

    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);

    if (n <= 1) { return std::wstring(); }

    std::wstring out(static_cast<size_t>(n - 1), L'\0');

    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, &out[0], n);

    return out;

}

}



std::string Load()

{

    const std::wstring path = IniPath();

    if (path.empty()) { return kDefault; }

    wchar_t buf[64] = {};

    GetPrivateProfileStringW(L"RankedPanel", L"Hotkey", L"", buf, 64, path.c_str());

    std::string value = ToNarrow(buf);

    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) { value.pop_back(); }

    if (value.empty()) { return kDefault; }

    const std::string normalized = netplay::options::keybinds::NormalizeBindingValue(value);

    if (netplay::options::keybinds::IsBindableValue(normalized)) { return normalized; }

    if (value == "None" || value == "NONE" || value == "none") { return "None"; }

    return kDefault;

}



std::string LoadChat()
{
    const std::wstring path = IniPath();
    if (path.empty()) { return kChatDefault; }
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"Chat", L"Hotkey", L"", buf, 64, path.c_str());
    std::string value = ToNarrow(buf);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) { value.pop_back(); }
    if (value.empty()) { return kChatDefault; }
    const std::string normalized = netplay::options::keybinds::NormalizeBindingValue(value);
    if (netplay::options::keybinds::IsBindableValue(normalized)) { return normalized; }
    if (value == "None" || value == "NONE" || value == "none") { return "None"; }
    return kChatDefault;
}

bool LoadDumpInput()
{
    const std::wstring path = IniPath();
    if (path.empty()) { return false; }
    return GetPrivateProfileIntW(L"Debug", L"DumpInput", 0, path.c_str()) != 0;
}

bool LoadPreviewOffer()
{
    const std::wstring path = IniPath();
    if (path.empty()) { return false; }
    return GetPrivateProfileIntW(L"Debug", L"PreviewOffer", 0, path.c_str()) != 0;
}

std::string LoadMulti()
{
    const std::wstring path = IniPath();
    if (path.empty()) { return kMultiDefault; }
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"MultiMenu", L"Hotkey", L"", buf, 64, path.c_str());
    std::string value = ToNarrow(buf);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) { value.pop_back(); }
    if (value.empty()) { return kMultiDefault; }
    const std::string normalized = netplay::options::keybinds::NormalizeBindingValue(value);
    if (netplay::options::keybinds::IsBindableValue(normalized)) { return normalized; }
    if (value == "None" || value == "NONE" || value == "none") { return "None"; }
    return kMultiDefault;
}

bool Save(const std::string& value)

{

    const std::wstring path = IniPath();

    if (path.empty()) { return false; }

    return WritePrivateProfileStringW(L"RankedPanel", L"Hotkey", ToWide(value).c_str(), path.c_str()) != FALSE;

}



std::string LoadTrialText(const wchar_t* name, const char* fallback)
{
    const std::wstring path = IniPath();
    if (path.empty()) { return fallback; }
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"ComboTrial", name, L"", buf, 64, path.c_str());
    std::string value = ToNarrow(buf);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) { value.pop_back(); }
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) { value.erase(value.begin()); }
    return value.empty() ? std::string(fallback) : value;
}

std::string LoadTrialKey(const wchar_t* name, const char* fallback)
{
    const std::wstring path = IniPath();
    if (path.empty()) { return fallback; }
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"ComboTrial", name, L"", buf, 64, path.c_str());
    std::string value = ToNarrow(buf);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) { value.pop_back(); }
    if (value.empty()) { return fallback; }
    const std::string normalized = netplay::options::keybinds::NormalizeBindingValue(value);
    if (netplay::options::keybinds::IsBindableValue(normalized)) { return normalized; }
    if (value == "None" || value == "NONE" || value == "none") { return "None"; }
    return fallback;
}

std::string Display(const std::string& value)

{

    if (value == "None") { return "None"; }

    return netplay::options::keybinds::FormatBindingValue(value);

}


int LoadRoundsOverride()
{
    const std::wstring path = IniPath();
    if (path.empty()) { return 0; }
    const int v = static_cast<int>(GetPrivateProfileIntW(L"RankedMatch", L"RoundsOverride", 0, path.c_str()));
    return (v >= 1 && v <= 9) ? v : 0;
}

int LoadGamesToWin()
{
    const std::wstring path = IniPath();
    if (path.empty()) { return 2; }
    const int v = static_cast<int>(GetPrivateProfileIntW(L"RankedMatch", L"GamesToWin", 2, path.c_str()));
    return (v == 1) ? 1 : 2;
}
}

