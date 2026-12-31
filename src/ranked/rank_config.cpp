#include "ranked/rank_config.h"
#include "ranked/json_lite.h"

#include <cstdio>
#include <map>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace ranked
{
namespace
{
std::wstring DefaultDirectory()
{
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", buffer, static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])));
    if (n == 0 || n >= sizeof(buffer) / sizeof(buffer[0])) { return std::wstring(); }
    return std::wstring(buffer) + L"\\efzrank";
}

bool ReadWholeFile(const std::wstring& path, std::string* out)
{
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > (1 << 20))   // 1MB まで
    {
        CloseHandle(h);
        return false;
    }
    out->assign(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const bool ok = size.QuadPart == 0
        || (ReadFile(h, &(*out)[0], static_cast<DWORD>(size.QuadPart), &read, nullptr) && read == size.QuadPart);
    CloseHandle(h);
    return ok;
}

std::string TrimTrailingSlash(std::string s)
{
    while (!s.empty() && s.back() == '/') { s.pop_back(); }
    return s;
}
}

bool LoadRankConfig(RankConfig* out, bool dev, const std::wstring& directoryOverride)
{
    if (out == nullptr) { return false; }
    *out = RankConfig();
    const std::wstring dir = directoryOverride.empty() ? DefaultDirectory() : directoryOverride;
    if (dir.empty()) { return false; }
    std::string text;
    if (!ReadWholeFile(dir + (dev ? L"\\config_dev.json" : L"\\config.json"), &text)) { return false; }
    json::Value root;
    if (!json::Parse(text, &root) || !root.IsObject()) { return false; }
    out->serverUrl = TrimTrailingSlash(root.StringOr("server_url"));
    out->playerName = root.StringOr("player_name");
    out->token = root.StringOr("token");
    out->udpHost = root.StringOr("udp_host");
    // auto_accept は読まない: ランチャーは、本人が選んでいなくても false を書くので、引き継ぐと、MOD で成立に気づかず、時間切れになる。
    // MOD での「承諾する前に確認」は、MOD の設定（mod_settings.json）だけで決める
    out->uploadReplays = root.BoolOr("upload_replays", false);
    const int udpPort = static_cast<int>(root.NumberOr("udp_port", 18081.0));
    out->udpPort = (udpPort > 0 && udpPort < 65536) ? udpPort : 18081;
    if (out->udpHost.empty())
    {
        // serverUrl のホスト部分（https://host[:port]/…）
        const size_t s = out->serverUrl.find("://");
        if (s != std::string::npos)
        {
            std::string hp = out->serverUrl.substr(s + 3);
            const size_t slash = hp.find('/');
            if (slash != std::string::npos) { hp.resize(slash); }
            const size_t colon = hp.find(':');
            if (colon != std::string::npos) { hp.resize(colon); }
            out->udpHost = hp;
        }
    }
    out->loaded = true;
    return true;
}

void ApplyDefaultConfig(RankConfig* cfg, bool dev)
{
    if (cfg == nullptr) { return; }
    if (cfg->serverUrl.empty()) { cfg->serverUrl = dev ? "http://127.0.0.1:28080" : "https://133-167-68-44.sslip.io"; }
    if (cfg->udpHost.empty())
    {
        std::string hp = cfg->serverUrl;
        const size_t s = hp.find("://");
        if (s != std::string::npos) { hp = hp.substr(s + 3); }
        const size_t slash = hp.find('/');
        if (slash != std::string::npos) { hp.resize(slash); }
        const size_t colon = hp.find(':');
        if (colon != std::string::npos) { hp.resize(colon); }
        cfg->udpHost = hp;
    }
    if (dev && cfg->udpPort == 18081) { cfg->udpPort = 28081; }
}

namespace
{
std::string JsonQuote(const std::string& in)
{
    std::string out = "\"";
    for (const char ch : in)
    {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (ch == '"') { out += "\\\""; }
        else if (ch == '\\') { out += "\\\\"; }
        else if (u < 0x20) { char tmp[8] = {}; std::snprintf(tmp, sizeof(tmp), "\\u%04x", u); out += tmp; }
        else { out += ch; }   // UTF-8 は、そのまま（ランチャーも、日本語をそのまま書く）
    }
    return out + "\"";
}

bool EmitScalar(const json::Value& v, std::string* out)
{
    switch (v.type)
    {
    case json::Value::Type::String: *out = JsonQuote(v.string); return true;
    case json::Value::Type::Bool: *out = v.boolean ? "true" : "false"; return true;
    case json::Value::Type::Number:
    {
        char tmp[48] = {};
        if (v.number == static_cast<double>(static_cast<long long>(v.number))) { std::snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(v.number)); }
        else { std::snprintf(tmp, sizeof(tmp), "%.17g", v.number); }
        *out = tmp;
        return true;
    }
    case json::Value::Type::Null: *out = "null"; return true;
    default: return false;   // 入れ子は、書き直せない（ランチャーの設定は、平らな形）
    }
}
}

bool SaveRegistration(const std::string& name, const std::string& token, bool dev, const std::wstring& directoryOverride)
{
    if (name.empty() || token.empty()) { return false; }
    const std::wstring dir = directoryOverride.empty() ? DefaultDirectory() : directoryOverride;
    if (dir.empty()) { return false; }
    const std::wstring path = dir + (dev ? L"\\config_dev.json" : L"\\config.json");

    std::map<std::string, json::Value> items;   // ランチャーが書いたほかの項目は、そのまま残す
    std::string text;
    if (ReadWholeFile(path, &text))
    {
        json::Value root;
        if (!json::Parse(text, &root) || !root.IsObject()) { return false; }   // 読めないファイルは、壊さない
        items = root.object;
    }
    RankConfig defaults;
    defaults.serverUrl = items.count("server_url") ? items["server_url"].string : std::string();
    ApplyDefaultConfig(&defaults, dev);
    auto setString = [&](const char* key, const std::string& v) { json::Value x; x.type = json::Value::Type::String; x.string = v; items[key] = x; };
    auto setNumber = [&](const char* key, double v) { json::Value x; x.type = json::Value::Type::Number; x.number = v; items[key] = x; };
    if (!items.count("server_url") || items["server_url"].string.empty()) { setString("server_url", defaults.serverUrl); }
    if (!items.count("udp_host") || items["udp_host"].string.empty()) { setString("udp_host", defaults.udpHost); }
    if (!items.count("udp_port")) { setNumber("udp_port", defaults.udpPort); }
    setString("player_name", name);
    setString("token", token);

    std::string outText = "{\n";
    bool first = true;
    for (const auto& kv : items)
    {
        std::string scalar;
        if (!EmitScalar(kv.second, &scalar)) { return false; }
        if (!first) { outText += ",\n"; }
        first = false;
        outText += "  " + JsonQuote(kv.first) + ": " + scalar;
    }
    outText += "\n}\n";

    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring tmp = path + L".tmp";
    const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD written = 0;
    const bool wrote = WriteFile(h, outText.data(), static_cast<DWORD>(outText.size()), &written, nullptr) && written == outText.size();
    CloseHandle(h);
    if (!wrote) { DeleteFileW(tmp.c_str()); return false; }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileW(tmp.c_str()); return false; }
    return true;
}

std::wstring ConfigDirOverrideFromEnv()
{
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n = GetEnvironmentVariableW(L"EFZ_RANK_CONFIG_DIR", buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) { return std::wstring(); }
    return std::wstring(buf);
}

namespace
{
constexpr int kModSettingsVersion = 2;

std::wstring ModSettingsPath(bool dev, const std::wstring& directoryOverride)
{
    const std::wstring dir = directoryOverride.empty() ? DefaultDirectory() : directoryOverride;
    if (dir.empty()) { return std::wstring(); }
    return dir + (dev ? L"\\mod_settings_dev.json" : L"\\mod_settings.json");
}
}

bool LoadModSettings(bool* autoAccept, bool* uploadReplays, bool dev, const std::wstring& directoryOverride, std::string* character, ModSettingsMigration* migration, bool* returnTraining)
{
    const std::wstring path = ModSettingsPath(dev, directoryOverride);
    std::string text;
    if (path.empty() || !ReadWholeFile(path, &text)) { return false; }
    json::Value root;
    if (!json::Parse(text, &root) || !root.IsObject()) { return false; }
    bool accept = root.BoolOr("auto_accept", true);
    const bool upload = root.BoolOr("upload_replays", false);
    const std::string chara = root.StringOr("character");
    const bool training = root.BoolOr("return_training", true);
    ModSettingsMigration result = ModSettingsMigration::None;
    if (root.NumberOr("settings_version", 0.0) < kModSettingsVersion)
    {
        result = accept ? ModSettingsMigration::Marked : ModSettingsMigration::Reset;
        accept = true;
        if (!SaveModSettings(accept, upload, dev, directoryOverride, chara, training)) { result = ModSettingsMigration::SaveFailed; }
    }
    if (autoAccept != nullptr) { *autoAccept = accept; }
    if (uploadReplays != nullptr) { *uploadReplays = upload; }
    if (character != nullptr) { *character = chara; }
    if (migration != nullptr) { *migration = result; }
    if (returnTraining != nullptr) { *returnTraining = training; }
    return true;
}

bool SaveModSettings(bool autoAccept, bool uploadReplays, bool dev, const std::wstring& directoryOverride, const std::string& character, bool returnTraining)
{
    const std::wstring path = ModSettingsPath(dev, directoryOverride);
    if (path.empty()) { return false; }
    const std::string text = "{\"settings_version\":" + std::to_string(kModSettingsVersion) + ",\"auto_accept\":" + (autoAccept ? "true" : "false")
        + ",\"upload_replays\":" + (uploadReplays ? "true" : "false")
        + ",\"return_training\":" + (returnTraining ? "true" : "false")
        + (character.empty() ? std::string() : std::string(",\"character\":\"") + character + "\"") + "}\n";
    // 一時ファイルに書いてから、置き換える（途中で失敗しても、前の設定が消えない）
    const std::wstring tmp = path + L".tmp";
    const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD written = 0;
    const bool wrote = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
    CloseHandle(h);
    if (!wrote || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileW(tmp.c_str()); return false; }
    return true;
}

bool UseDevConfig()
{
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA("EFZ_RANK_ENV", buf, sizeof(buf));
    return n == 3 && buf[0] == 'd' && buf[1] == 'e' && buf[2] == 'v';
}
}
