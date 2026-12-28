#pragma once
// ランク対戦は、開始のたびに EfzRevival.ini の [Network] Port（ゲストは Address も）を書き換える。
// 対戦が終わったら、書き換える前の値へ戻す。控えは別のファイルに置くので、異常終了のあとも、
// 次の起動で戻せる。利用者がそのあいだに自分で値を変えていたら（＝ MOD が書いた値と違う）、触らない。
#include <windows.h>

#include <string>

namespace ranked
{
namespace ini_restore
{
constexpr const wchar_t* kSection = L"Backup";
constexpr const wchar_t* kNone = L"\x01none";

inline std::wstring ReadKey(const std::wstring& file, const wchar_t* section, const wchar_t* key)
{
    wchar_t buf[512] = {};
    GetPrivateProfileStringW(section, key, kNone, buf, 512, file.c_str());
    return buf;
}

inline bool Pending(const std::wstring& side)
{
    return GetFileAttributesW(side.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// 書き換える前に呼ぶ。wroteAddress が nullptr なら、Address は書き換えない（ホスト）。
// 控えが残っているとき（前回の戻しがまだ）は、元の値は上書きせず、書いた値だけ更新する。
inline bool Save(const std::wstring& ini, const std::wstring& side, const wchar_t* wrotePort, const wchar_t* wroteAddress)
{
    bool ok = true;
    const bool had = Pending(side);
    auto put = [&](const wchar_t* key, const std::wstring& v) {
        if (!WritePrivateProfileStringW(kSection, key, v.c_str(), side.c_str())) { ok = false; }
    };
    auto one = [&](const wchar_t* name, const wchar_t* wrote) {
        const std::wstring has = std::wstring(L"Has") + name, wr = std::wstring(L"Wrote") + name;
        const bool known = had && ReadKey(side, kSection, wr.c_str()) != kNone;
        if (!known)
        {
            const std::wstring cur = ReadKey(ini, L"Network", name);
            put(has.c_str(), cur == kNone ? L"0" : L"1");
            put(name, cur == kNone ? L"" : cur);
        }
        put(wr.c_str(), wrote);
    };
    if (wrotePort != nullptr) { one(L"Port", wrotePort); }
    if (wroteAddress != nullptr) { one(L"Address", wroteAddress); }
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, side.c_str());   // flush
    return ok;
}

// 戻り値: 0 = 控えなし、1 = 戻した（または戻す必要がなかった）、-1 = 書けなかった（控えは残す）。
inline int Restore(const std::wstring& ini, const std::wstring& side)
{
    if (!Pending(side)) { return 0; }
    bool ok = true;
    auto one = [&](const wchar_t* name) {
        const std::wstring has = std::wstring(L"Has") + name, wr = std::wstring(L"Wrote") + name;
        const std::wstring wrote = ReadKey(side, kSection, wr.c_str());
        if (wrote == kNone) { return; }                                   // この鍵は書き換えていない
        const std::wstring cur = ReadKey(ini, L"Network", name);
        if (cur != wrote) { return; }                                     // 利用者が変えた。触らない
        const bool hadKey = ReadKey(side, kSection, has.c_str()) == L"1";
        const std::wstring orig = ReadKey(side, kSection, name);
        if (hadKey && orig == cur) { return; }
        if (!WritePrivateProfileStringW(L"Network", name, hadKey ? orig.c_str() : nullptr, ini.c_str())) { ok = false; }
    };
    one(L"Port");
    one(L"Address");
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini.c_str());
    if (!ok) { return -1; }
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, side.c_str());
    return DeleteFileW(side.c_str()) ? 1 : -1;
}
}
}
