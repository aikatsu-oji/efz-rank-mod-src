#include "ranked/mod_updater.h"

#include <windows.h>

#include <cstdlib>

#include "mbedtls/sha256.h"
#include "ranked/json_lite.h"

namespace ranked
{
namespace modupdate
{
namespace
{
constexpr size_t kMaxDllBytes = 64u * 1024u * 1024u;

bool SafeVersion(const std::string& v)
{
    if (v.empty() || v.size() > 32) { return false; }
    for (char c : v)
    {
        const bool ok = (c >= '0' && c <= '9') || c == '.';      // 数字と「.」だけ（比べられる形）
        if (!ok) { return false; }
    }
    return v.front() != '.' && v.back() != '.';
}
}

std::string ReleasesUrl(const std::string& overrideBase)
{
    if (!overrideBase.empty()) { return overrideBase + "/releases"; }
    return std::string("https://api.github.com/repos/") + kRepo + "/releases";
}

std::string AllowedPrefix(const std::string& overrideBase)
{
    if (!overrideBase.empty()) { return overrideBase + "/download/"; }
    return std::string("https://github.com/") + kRepo + "/releases/download/";
}

int CompareVersions(const std::string& a, const std::string& b)
{
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size())
    {
        long x = 0, y = 0;
        while (i < a.size() && a[i] != '.') { x = x * 10 + (a[i] - '0'); ++i; }
        while (j < b.size() && b[j] != '.') { y = y * 10 + (b[j] - '0'); ++j; }
        if (x != y) { return x > y ? 1 : -1; }
        if (i < a.size()) { ++i; }
        if (j < b.size()) { ++j; }
    }
    return 0;
}

bool FindUpdate(const std::string& releasesJson, const std::string& currentVersion, const std::string& allowedPrefix, Release* out)
{
    if (out == nullptr) { return false; }
    json::Value root;
    if (!json::Parse(releasesJson, &root) || !root.IsArray()) { return false; }
    bool found = false;
    Release best;
    for (const json::Value& r : root.array)
    {
        if (!r.IsObject() || r.BoolOr("draft")) { continue; }
        const std::string tag = r.StringOr("tag_name");
        const std::string prefix = kTagPrefix;
        if (tag.compare(0, prefix.size(), prefix) != 0) { continue; }      // ランチャーのリリースは、見ない
        const std::string version = tag.substr(prefix.size());
        if (!SafeVersion(version)) { continue; }
        if (CompareVersions(version, currentVersion) <= 0) { continue; }
        const json::Value* assets = r.Find("assets");
        if (assets == nullptr || !assets->IsArray()) { continue; }
        std::string dll, sha;
        for (const json::Value& a : assets->array)
        {
            const std::string name = a.StringOr("name"), url = a.StringOr("browser_download_url");
            if (name == kDllAsset) { dll = url; }
            else if (name == kShaAsset) { sha = url; }
        }
        if (dll.empty() || sha.empty()) { continue; }
        if (dll.compare(0, allowedPrefix.size(), allowedPrefix) != 0 || sha.compare(0, allowedPrefix.size(), allowedPrefix) != 0) { continue; }   // ここ以外からは、取らない
        if (!found || CompareVersions(version, best.version) > 0)
        {
            best.tag = tag; best.version = version; best.dllUrl = dll; best.shaUrl = sha;
            found = true;
        }
    }
    if (found) { *out = best; }
    return found;
}

bool ParseSha256(const std::string& text, std::string* hex)
{
    size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n' || text[i] == '\xEF' || text[i] == '\xBB' || text[i] == '\xBF')) { ++i; }   // 空白と BOM
    if (text.size() < i + 64) { return false; }
    std::string h = text.substr(i, 64);
    for (char& ch : h)
    {
        if (ch >= 'A' && ch <= 'F') { ch = static_cast<char>(ch - 'A' + 'a'); }
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) { return false; }
    }
    if (text.size() > i + 64 && text[i + 64] != ' ' && text[i + 64] != '\t' && text[i + 64] != '\r' && text[i + 64] != '\n') { return false; }
    if (hex != nullptr) { *hex = h; }
    return true;
}

std::string Sha256Hex(const std::string& data)
{
    unsigned char digest[32] = {};
    mbedtls_sha256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest, 0);
    static const char* kHex = "0123456789abcdef";
    std::string hex;
    for (unsigned char b : digest) { hex += kHex[b >> 4]; hex += kHex[b & 15]; }
    return hex;
}

bool SwapFiles(const std::wstring& dllPath, const std::string& newBytes, std::string* error)
{
    const std::wstring newPath = dllPath + L".new";
    const std::wstring oldPath = dllPath + L".old";
    auto fail = [&](const char* why) { if (error != nullptr) { *error = why; } return false; };

    HANDLE f = CreateFileW(newPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { return fail("cannot write the new file"); }
    DWORD written = 0;
    const BOOL wrote = WriteFile(f, newBytes.data(), static_cast<DWORD>(newBytes.size()), &written, nullptr);
    const BOOL flushed = wrote && FlushFileBuffers(f);
    CloseHandle(f);
    if (!wrote || !flushed || written != newBytes.size())
    {
        DeleteFileW(newPath.c_str());
        return fail("incomplete write");
    }
    DeleteFileW(oldPath.c_str());      // 前回の残り（無ければ、何もしない）
    // 対戦の開始で、補助プロセスがこの DLL を読んでいる間は、動かせない（self_image.h）。読み終わるまで待つ（読み込みの上限は 10 秒）
    BOOL moved = FALSE;
    for (int i = 0; i < 150; ++i)
    {
        moved = MoveFileExW(dllPath.c_str(), oldPath.c_str(), 0);
        if (moved || GetLastError() != ERROR_SHARING_VIOLATION) { break; }
        Sleep(100);
    }
    if (!moved)
    {
        DeleteFileW(newPath.c_str());
        return fail("cannot move the running DLL aside");
    }
    if (!MoveFileExW(newPath.c_str(), dllPath.c_str(), 0))
    {
        MoveFileExW(oldPath.c_str(), dllPath.c_str(), 0);      // 元に戻す
        DeleteFileW(newPath.c_str());
        return fail("cannot place the new DLL");
    }
    return true;
}

void CleanupLeftovers(const std::wstring& dllPath)
{
    DeleteFileW((dllPath + L".old").c_str());      // 読み込み中の DLL ではないので、消せる（消せなければ、次回）
    DeleteFileW((dllPath + L".new").c_str());
}

bool Check(const Fetcher& fetch, const std::string& currentVersion, const std::string& overrideBase, bool* newer, Release* release, std::string* error)
{
    if (newer != nullptr) { *newer = false; }
    std::string body;
    if (!fetch(ReleasesUrl(overrideBase), &body) || body.empty())
    {
        if (error != nullptr) { *error = "no response"; }
        return false;
    }
    // GitHub answers an error as a JSON object. That is a failed check (looked at again soon), not "up to date".
    // Its own text is not passed on: the rate limit message contains the user's address.
    json::Value root;
    if (!json::Parse(body, &root) || !root.IsArray())
    {
        const bool limited = root.IsObject() && root.StringOr("message").find("rate limit") != std::string::npos;
        if (error != nullptr) { *error = limited ? "GitHub rate limit" : "not a list of releases"; }
        return false;
    }
    Release r;
    const bool found = FindUpdate(body, currentVersion, AllowedPrefix(overrideBase), &r);
    if (newer != nullptr) { *newer = found; }
    if (found && release != nullptr) { *release = r; }
    return true;
}

bool Install(const Fetcher& fetch, const Release& release, const std::wstring& dllPath, std::string* error)
{
    auto fail = [&](const std::string& why) { if (error != nullptr) { *error = why; } return false; };
    std::string shaText, expected;
    if (!fetch(release.shaUrl, &shaText) || !ParseSha256(shaText, &expected)) { return fail("cannot read the hash file"); }
    std::string body;
    if (!fetch(release.dllUrl, &body) || body.empty()) { return fail("download failed"); }
    if (body.size() > kMaxDllBytes) { return fail("file too large"); }
    if (Sha256Hex(body) != expected) { return fail("hash mismatch"); }
    if (body.size() < 2 || body[0] != 'M' || body[1] != 'Z') { return fail("not a DLL"); }
    return SwapFiles(dllPath, body, error);
}
}
}
