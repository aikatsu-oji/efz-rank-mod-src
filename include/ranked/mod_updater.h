#pragma once
// mod（この DLL）の自動更新。配布先は、公開リポジトリのリリース（GitHub Releases）。ランチャーと同じ方式。
// リリースに、次の2つを載せる（タグは「mod-v0.1.1」の形）:
//     efz_rank_mod.dll          … mod 本体
//     efz_rank_mod.dll.sha256   … その SHA-256（先頭の64文字の16進数）
// 最新の版が、動いているものより新しければ、DLL を取り、ハッシュを確かめてから、動いている DLL を「.old」に
// 改名して、新しいものを元の名前に置く（Windows は、読み込み中の DLL でも、改名はできる）。
// 入れ替わった DLL は、次にゲームを起動したときから使われる。通信は、呼び出し側が渡す関数で行う（作業用スレッドから呼ぶこと）。
#include <functional>
#include <string>

namespace ranked
{
namespace modupdate
{
struct Release
{
    std::string tag;       // mod-v0.1.1
    std::string version;   // 0.1.1
    std::string dllUrl;
    std::string shaUrl;
};

// URL を取って、中身（バイナリ可）を返す。失敗なら false。リダイレクトは、関数の側でたどる。
using Fetcher = std::function<bool(const std::string& url, std::string* body)>;

constexpr const char* kRepo = "aikatsu-oji/efz-rank-alpha";
constexpr const char* kTagPrefix = "mod-v";
constexpr const char* kDllAsset = "efz_rank_mod.dll";
constexpr const char* kShaAsset = "efz_rank_mod.dll.sha256";

// 開発用サーバー向けの試験では、配布先を手元に差し替えられる（環境変数 EFZ_RANK_UPDATE_BASE。開発用の設定のときだけ）。
std::string ReleasesUrl(const std::string& overrideBase);
std::string AllowedPrefix(const std::string& overrideBase);

// 解析・比較・ハッシュ・入れ替え（通信なし。試験用に公開）
int CompareVersions(const std::string& a, const std::string& b);        // 数字を「.」で区切って比べる。a が新しければ正
bool FindUpdate(const std::string& releasesJson, const std::string& currentVersion, const std::string& allowedPrefix, Release* out);
bool ParseSha256(const std::string& text, std::string* hex);
std::string Sha256Hex(const std::string& data);
// dllPath の DLL を「.old」に退避して、newBytes を dllPath に書く。失敗したら元に戻す。
bool SwapFiles(const std::wstring& dllPath, const std::string& newBytes, std::string* error);
// 前回の更新で残った「.old」「.new」を消す（起動のたびに）。
void CleanupLeftovers(const std::wstring& dllPath);

// 最新を見る。newer=true なら、*release に、新しいほうの情報が入る。通信の失敗は false。
bool Check(const Fetcher& fetch, const std::string& currentVersion, const std::string& overrideBase, bool* newer, Release* release, std::string* error);
// ダウンロード → ハッシュと「MZ」の確認 → 入れ替え。true なら、次回の起動から新しい DLL。
bool Install(const Fetcher& fetch, const Release& release, const std::wstring& dllPath, std::string* error);
}
}
