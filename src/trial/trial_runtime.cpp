// コンボトライアルの、ゲーム側。メモリの読み取りだけで、ゲームの処理には手を入れない。
#include "netplay/core/name_prompt.h"
#include "trial/trial_runtime.h"
#include "trial/trial_launch.h"

#include "trial/combo_trial.h"
#include "netplay/core/ranked_menu.h"
#include "trial/command_list.h"
#include "netplay/core/chara_art.h"
#include "netplay/core/key_ini.h"
#include "netplay/core/i18n.h"
#include "netplay/core/lobby_client.h"
#include "netplay/core/panel_hotkey.h"
#include "netplay/core/options_keybinds.h"
#include "logger.h"
#include "mod_version.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace trial::runtime
{
namespace
{
// efz.exe（基準 0x400000）の、1P・2P の構造体へのポインタ。公開されている資料にある場所で、ランクの mod が使っている
// ゲームシステムのポインタ（0x0079010C）の、すぐ手前。
constexpr uintptr_t kAddrP1 = 0x00790104u;
constexpr uintptr_t kAddrP2 = 0x00790108u;
constexpr uintptr_t kAddrScreenIndex = 0x00790148u;   // 0 タイトル / 1 キャラクター選択 / 2 読み込み / 3 対戦 / 5 リザルト

// 構造体の中の場所。実機（Revival 1.02h、2026-12-23）で確認: 体力 +0x108（9999 から減る）、名前 +0x94（"nagamori" など）、
// 技の番号 +0x08（立ち = 0、歩き = 1、5A = 200、5B = 201、5C = 203。やられ = 52〜54）。efz_rank_mod.ini の [ComboTrial] で、上書きできる。
struct Offsets
{
    int move = 0x08;        // いまの技の番号（16ビット）
    int hp = 0x108;         // 体力（32ビット）
    int name = 0x94;        // キャラの名前（英字）
    int hitCount = -1;      // コンボ数（分からない: -1）。2P の構造体の中
    int neutralMax = 49;    // 受ける側の技の番号が、これ以下なら「動ける」（立ち・歩きなど）。それより上は、やられ中とみなす。-1 = 使わない（時間で判定）
    bool debug = false;
    // 位置・速さ（double）と、ゲージ。実機（Revival 1.02h、2026-12-24）で確認: x は +0x20（画面の左端 20 〜 右端 619）、y は +0x28（地上 = 0、上が負）、
    // 速さは +0x30 / +0x38、RF ゲージは +0x118（double、0〜1000）、SP ゲージは +0x148（16ビット）、体力は +0x108 から 3つ（どれも同じ値）。
    int x = 0x20, y = 0x28, vx = 0x30, vy = 0x38;
    int sp = 0x148, rf = 0x118;
    // 受け身が取れない残り時間（16ビット）。実機（2026-12-25）で確認: 当たると入り、ヒットストップのあと、1フレームに 3 ずつ減って 0 になる。
    // コンボが進むほど、入る値が小さくなる（茜の屈弱 96 → 89 → 屈中 83）
    int untech = 0x124;
    // 補正。実機（Revival 1.02h、2026-12-26。長森のお手本 3 本を、外から記録して確認）: 攻める側の +0x174（32ビット）が、いまのコンボのヒット数
    // （コンボが切れると 0）、+0x178（double）が、いまの補正の 100 倍（10000 = 100%。次の1発にかかる値）。当たるたびに、技ごとの率を掛けて下がり
    // （長森: 屈弱 0.94、屈中 0.93、屈強の各段 0.98）、IC で 5000 増え（9400 → 14400）、コンボが切れると 10000 に戻る。
    // 確かめかた: 同じ技の受身不能 ÷ 補正が、どの位置でも同じ（J中: 95.8 前後）。ダメージ ÷（補正 × 根性 × RF の分）も同じ（J中 400、D強 650）。
    // ただし、ダメージにかかるのは 100% まで（IC で 144% になった直後の J中 も、100% のダメージ）。受身不能には、100% を超えた分もかかる。
    int comboHits = 0x174, correction = 0x178;
    int spMax = 3000;
    bool autoReset = true;  // 成功・失敗のあと、自動で、位置とゲージを戻す
    bool refill = true;     // コンボの外では、1P のゲージと、相手の体力を、満たしておく
    bool saveDemo = false;  // 作る側の設定: 成功したときの入力を、お手本として保存する（trials\demos\<id>.demo）
    bool suspendTraining = true;   // コンボトライアルの間は、トレモ（efz_training_mode）の Mod を休ませる
    bool comboInfo = true;         // 対戦中に、コンボの情報（ダメージ・体力・ゲージの増減）を出す
};

std::mutex g_mutex;
std::atomic<bool> g_visible{false};
bool g_loaded = false;
Offsets g_off;
std::vector<Trial> g_all, g_list;   // 読み込んだ全部 / いまのキャラ向け
std::atomic<int> g_opponentCell[32];   // 自キャラの番号ごとの、相手のマス + 1（0 = 決めていない）。読み込みのときに作り、入力のフックから読む
std::string g_listChar;
size_t g_sel = 0;
Judge g_judge;
ComboStats g_stats;   // 対戦中に出す、コンボの情報
Recorder g_recorder;
bool g_inBattle = false;
std::string g_status;
int g_statusKind = 0;
unsigned g_statusFrames = 0;
std::string g_loadNote;
bool g_keyPrev[4] = {false, false, false, false};
std::atomic<bool> g_menuOpen{false};
std::atomic<ULONGLONG> g_menuClosedAt{0};
std::atomic<int> g_testKey{0};        // 試験用の台本からの押下（1 上 / 2 下 / 3 左 / 4 右 / 5 決定 / 6 キャンセル）
netplay::ranked_menu::MenuKeys g_menuPrev;
// 使いたいキー・ボタン（ini の [ComboTrial]。キーは DIK_xxx か None。パッドは LB RB LT RT X Y L3 R3 BACK か None。既定は 7 / 8 / 9 / 6 と LB / RB / BACK）
TrialKeyWish g_keyWish;
// いま使っているキー・ボタン: 使いたいものが、ゲームの入力（方向・攻撃）と重なるときは、空いている候補へ、自動で移したあとの値（RefreshKeyPlan）
std::string g_keyResetName = "DIK_9", g_keyPrevName = "DIK_7", g_keyNextName = "DIK_8", g_keyDemoName = "DIK_6";
PadKey g_padPrev = {"LB", 0x0100, 5, "L"}, g_padNext = {"RB", 0x0200, 6, "R"}, g_padReset = {"BACK", 0x0020, 7, "BACK"};
// そのボタンが、ゲームの入力（方向・攻撃）に割り当ててあるか。割り当ててあれば、ここでは使わない
// （アケコンの R に強攻撃を置いていると、コンボの途中で、次のお題に切り替わってしまう。ユーザーの報告 2026-12-25）
bool PadTaken(const PadKey& k) { return k.xinput != 0 && k.code >= 1 && k.code <= 16 && (netplay::key_ini::BoundPadButtons() & (1u << (k.code - 1))) != 0; }
// 前へ / 次へは、対で扱う: どちらかが、ゲームの入力に使われていれば、両方とも使わない（片方だけ動くと、戻れなくなる）
bool PadSwitchOn() { return !PadTaken(g_padPrev) && !PadTaken(g_padNext) && (g_padPrev.xinput != 0 || g_padNext.xinput != 0); }
// トレモ（efz_training_mode）が入っていて、休ませていない（SuspendTrainingMod=0、または、休ませる入口の無い古いトレモ）対戦画面では、
// パッドの Start は、トレモのメニュー。こちらの一覧は、Back で開く（ranked_menu）。そのとき、Back は、リセットには使わない
bool TrainingOwnsStart();
bool PadResetOn() { return g_padReset.xinput != 0 && !PadTaken(g_padReset) && !(g_padReset.xinput == 0x0020 && TrainingOwnsStart()); }
// キーボードのキーも、同じ: ゲームの入力（方向・攻撃。KEY.ini の、選んでいる設定の 1P・2P）に割り当ててあれば、対戦中は使わない
// （数字の 7〜9 に攻撃を置いていると、コンボの途中で、お題が切り替わったり、リセットされたりする）
int KeySlot(const std::string& name) { return name == "None" ? -1 : netplay::key_ini::BoundKeyboardSlot(netplay::options::keybinds::DikForBindingValue(name)); }
bool KeyTaken(const std::string& name) { return KeySlot(name) >= 0; }
bool KeySwitchOn();
bool KeyResetOn();
void LoadKeysOnce()
{
    static bool s_done = false;
    if (s_done) { return; }
    s_done = true;
    g_keyWish.keyReset = netplay::panel_hotkey::LoadTrialKey(L"KeyReset", "DIK_9");
    g_keyWish.keyPrev = netplay::panel_hotkey::LoadTrialKey(L"KeyPrev", "DIK_7");
    g_keyWish.keyNext = netplay::panel_hotkey::LoadTrialKey(L"KeyNext", "DIK_8");
    g_keyWish.keyDemo = netplay::panel_hotkey::LoadTrialKey(L"KeyDemo", "DIK_6");
    auto pad = [](const wchar_t* key, const char* fallback) { const PadKey* k = FindPadKey(netplay::panel_hotkey::LoadTrialText(key, fallback)); return std::string(k != nullptr ? k->name : fallback); };
    g_keyWish.padPrev = pad(L"PadPrev", "LB");
    g_keyWish.padNext = pad(L"PadNext", "RB");
    g_keyWish.padReset = pad(L"PadReset", "BACK");
    mod::Log("combo_trial: keys wanted: reset=%s prev=%s next=%s demo=%s / pad reset=%s prev=%s next=%s", g_keyWish.keyReset.c_str(), g_keyWish.keyPrev.c_str(), g_keyWish.keyNext.c_str(),
             g_keyWish.keyDemo.c_str(), g_keyWish.padReset.c_str(), g_keyWish.padPrev.c_str(), g_keyWish.padNext.c_str());
}
// その PC のコントローラー設定（ゲームの方向・攻撃）と重ならないように、キー・ボタンを選び直す。設定は、ゲームの途中でも変わるので、
// 毎回、割り当て（1 秒おきに読み直される）を見て、変わっていたら、選び直す
void RefreshKeyPlan()
{
    LoadKeysOnce();
    static bool s_have = false;
    static uint8_t s_bound[16] = {};
    static uint32_t s_padMask = 0;
    uint8_t bound[16] = {};
    netplay::key_ini::BoundKeyboardKeys(bound);
    const uint32_t padMask = netplay::key_ini::BoundPadButtons();
    if (s_have && padMask == s_padMask && std::memcmp(bound, s_bound, sizeof(bound)) == 0) { return; }
    s_have = true; s_padMask = padMask; std::memcpy(s_bound, bound, sizeof(bound));
    const TrialKeyPlan plan = PlanTrialKeys(g_keyWish, [](const std::string& name) { return netplay::options::keybinds::DikForBindingValue(name); }, bound, 16, padMask);
    g_keyPrevName = plan.keyPrev; g_keyNextName = plan.keyNext; g_keyResetName = plan.keyReset; g_keyDemoName = plan.keyDemo;
    g_padPrev = plan.padPrev; g_padNext = plan.padNext; g_padReset = plan.padReset;
    mod::Log("combo_trial: keys in use: reset=%s prev=%s next=%s demo=%s / pad reset=%s prev=%s next=%s (moved 0x%02X; pad buttons bound to the game 0x%04X)", g_keyResetName.c_str(), g_keyPrevName.c_str(),
             g_keyNextName.c_str(), g_keyDemoName.c_str(), g_padReset.name, g_padPrev.name, g_padNext.name, plan.moved, static_cast<unsigned>(padMask));
}
bool KeySwitchOn() { RefreshKeyPlan(); return !KeyTaken(g_keyPrevName) && !KeyTaken(g_keyNextName) && (g_keyPrevName != "None" || g_keyNextName != "None"); }
bool KeyResetOn() { RefreshKeyPlan(); return g_keyResetName != "None" && !KeyTaken(g_keyResetName); }
std::string KeyLabel(const std::string& value) { return value == "None" ? std::string("-") : netplay::panel_hotkey::Display(value); }
// 案内の文の %s に、キーの名前を入れる（3つまで）
std::string FormatKeys(const std::string& fmt, const std::string& a, const std::string& b = std::string(), const std::string& c = std::string())
{
    char buf[512] = "";
    std::snprintf(buf, sizeof(buf), fmt.c_str(), a.c_str(), b.c_str(), c.c_str());
    return buf;
}
// お題の一覧（2026-12-24 に、3行のメニューから作り替え）
struct RosterEntry { std::string key; int art = -1; };
std::vector<RosterEntry> g_chars;    // キャラの内部名（フォルダ名）と、画像の番号（名前とアイコンを出すため）
std::vector<Trial> g_browse;         // 一覧に出しているキャラのお題（対戦中のキャラとは、別のこともある）
std::string g_browseChar;
int g_tab = 0;                       // 0 = すべて、1〜3 = 難易度
std::vector<size_t> g_view;          // いまのタブに出ているお題（g_browse の添字）
int g_cursor = 0;                    // カーソル。g_view.size() = 「トライアルを終わる」
std::atomic<bool> g_goSelect{false};  // ゲームを、PRACTICE のキャラクター選択まで進めている（進める側が見る）
Trial g_probe;                        // 試験用: どの技が当たっても進まない、調べるためのお題（probe:on の手順。一覧には出ない）
bool g_probeOn = false;
std::string g_dbgStart;               // 試験用: 始める位置の上書き（g_mutex で守る）
std::atomic<int> g_testOpponent{-1};     // 試験用: 相手のマス（列 + 行 * 16）。-1 = 既定（opp: の手順）
std::string g_testSel;                // 試験用: キャラクター選択での押下の並び（g_mutex で守る）
// --- お題の相手に合わせて、キャラクター選択をやり直す（0.1.27）---
constexpr uintptr_t kAddrSelectObject = 0x00790114u;   // キャラクター選択の画面のオブジェクトへのポインタ（画面の表の 1 番目。trial_launch.cpp と同じ）
constexpr int kOffSelectP1Char = 1340, kOffSelectP1Color = 1342;   // 1P のキャラ番号・カラー
std::atomic<int> g_autoPick{-1};      // やり直している間の、選ぶ内容: 自キャラの列 | 行 << 4 | (カラー + 1) << 8 | (相手のマス + 1) << 16。-1 = していない
std::string g_reselectKey;            // 戻ってきたら選ぶお題
bool g_reselectDemo = false;          // 戻ってきたら、お手本を再生する
ULONGLONG g_reselectAt = 0;
std::string g_reselectNotice;         // 進めている間の知らせ
std::string g_oppName;                // 対戦中の、相手のキャラの内部名
// 対戦が始まってから、しばらくは、攻撃ボタンが効かない（方向は効く。実機で確認: 2026-12-25。長森で、約 4.2〜4.4 秒）。
// その間にお手本を流すと、最初の技が出ないので、対戦に入ってから kBattleIntroMs たつまで、お手本は始めない
ULONGLONG g_battleFoundAt = 0;        // 対戦画面に入ったのを見た時刻（0 = 見ていない = ずっと前から対戦画面）
constexpr ULONGLONG kBattleIntroMs = 5000;
std::atomic<bool> g_testPick{false};  // 試験用: キャラクター選択で、決定を押し続ける
bool g_awaitBattle = false;           // 対戦画面に入ったら、お題の一覧を開く
int g_bottomCol = 0;                  // 一覧のいちばん下の行で、最後にいた場所（0 = キャラクター選択へ、1 = マルチメニュー、2 = 終わる）
unsigned g_titleTicks = 0;            // 待っている間に、タイトルにいた回数（利用者が、キャラクター選択から戻った）
std::string g_notice;                // 対戦画面の外で出す、短い知らせ（進められなかった理由 など）
ULONGLONG g_noticeUntil = 0;
int g_repeatDir = 0;                 // 上下の押し続け（-1 / 0 / 1）
ULONGLONG g_repeatAt = 0;
std::set<std::string> g_cleared;     // クリアしたお題（"キャラ/id"）。combo_trial_progress.txt と同じ中身
unsigned g_statusSeq = 0;
int g_dbgMove[2] = {-1, -1}, g_dbgHp[2] = {-1, -1};
// --- 位置とゲージを戻す・お手本 ---
bool g_resetPending = false;            // 戻すのを待っている（両方が、動ける状態で、地上にいるまで）
bool g_resetDemo = false;               // 戻したら、お手本を再生する
ULONGLONG g_resetDeadline = 0;          // これを過ぎたら、待たずに戻す
int g_resetCalm = 0;
ULONGLONG g_autoResetAt = 0;            // 成功・失敗のあと、この時刻に、戻す（0 = 予定なし）
std::atomic<bool> g_blockForReset{false};   // 戻すのを待っている間は、ゲームへの入力を止める
bool g_demoPlaying = false;
uint8_t g_demoPrevBits = 0xFF;
ULONGLONG g_demoStartedAt = 0;
uint32_t g_demoReadsAt = 0;
bool g_tapeClean = false;               // 戻してから、まだ失敗していない（この入力は、お手本として保存できる）
int g_refillCalm = 0;
std::map<std::string, int> g_demoKnown; // お題の id → お手本のファイルがあるか（1 / 0）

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

bool ReadFileAll(const std::wstring& path, std::string* out, long long maxBytes = 1024 * 1024)
{
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= 0 && size.QuadPart <= maxBytes;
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

// お題のパック（お題の一覧と、お手本を、1つにまとめたもの）。DLL の中のものと、mod のフォルダーの trials\trials.pack のうち、
// 改訂番号の大きいほうを使う。自動更新は DLL だけを入れ替えるので、ばらのファイルで配ると、更新した人に届かない。
// フォルダーに置けるのは、あとから、コンボの一覧だけを更新できるようにするため。
// （trials\*.json と trials\demos\*.demo の、ばらのファイルは、パックより優先する: 作る側と、自分で足したい人のため）
constexpr int kTrialPackResource = 3300;
TrialPack g_pack;
std::once_flag g_packOnce;

bool ReadEmbeddedPack(std::string* out)
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&ModDir), &self);
    if (self == nullptr) { return false; }
    HRSRC res = FindResourceA(self, MAKEINTRESOURCEA(kTrialPackResource), MAKEINTRESOURCEA(10));
    if (res == nullptr) { return false; }
    HGLOBAL hres = LoadResource(self, res);
    const DWORD size = SizeofResource(self, res);
    const char* data = hres != nullptr ? static_cast<const char*>(LockResource(hres)) : nullptr;
    if (data == nullptr || size == 0 || size > 8u * 1024u * 1024u) { return false; }
    out->assign(data, size);
    return true;
}

const TrialPack& Pack()
{
    std::call_once(g_packOnce, [] {
        TrialPack embedded, folder;
        std::string text;
        if (ReadEmbeddedPack(&text)) { ParseTrialPack(text, &embedded); }
        text.clear();
        const std::wstring dir = ModDir();
        const bool folderFile = !dir.empty() && ReadFileAll(dir + L"trials\\trials.pack", &text, 8 * 1024 * 1024);
        if (folderFile) { ParseTrialPack(text, &folder); }
        const bool useFolder = folder.revision > embedded.revision;
        g_pack = useFolder ? folder : embedded;
        mod::Log("combo_trial: trial pack: built-in revision %lld (%d file(s)), in the mod folder %s revision %lld -> using %s",
                 embedded.revision, static_cast<int>(embedded.files.size()), folderFile ? "found," : "none,", folder.revision,
                 g_pack.revision < 0 ? "none" : useFolder ? "the one in the mod folder" : "the built-in one");
    });
    return g_pack;
}

// パックの更新: Google ドライブの公開フォルダーの一覧を見て、いま使っているものより新しい "trials-<改訂番号>.pack" があれば、
// 取ってきて、mod のフォルダーの trials\trials.pack に置く（次にゲームを起動したときから使われる）。起動ごとに1回、別のスレッドで。
// 通信できない・一覧が読めないときは、何もしない（内蔵のパックで動く）。送るのは、フォルダーとファイルの ID だけ。
constexpr const char* kTrialPackFolder = "1okMtEnMvBw90uAhxFtJYXGtvsVdSKhm-";
std::atomic<bool> g_packCheckStarted{false};

void PackUpdateWorker(long long current)
{
    const std::string listing = netplay::lobby::HttpGetViaWinInet(std::string("https://drive.google.com/embeddedfolderview?id=") + kTrialPackFolder, 10000, 20000);
    long long rev = -1;
    std::string id;
    if (listing.empty() || !FindNewestPackInListing(listing, &rev, &id))
    {
        mod::Log("combo_trial: trial pack update: no pack found in the folder listing (%d byte(s))", static_cast<int>(listing.size()));
        return;
    }
    if (rev <= current) { mod::Log("combo_trial: trial pack update: up to date (folder %lld, using %lld)", rev, current); return; }
    const std::string body = netplay::lobby::HttpGetViaWinInet("https://drive.google.com/uc?export=download&id=" + id, 10000, 60000);
    TrialPack pack;
    if (body.size() < 20 || body.size() > 8u * 1024u * 1024u || !ParseTrialPack(body, &pack) || pack.revision != rev || pack.files.empty())
    {
        mod::Log("combo_trial: trial pack update: revision %lld could not be used (%d byte(s), revision inside %lld)", rev, static_cast<int>(body.size()), pack.revision);
        return;
    }
    const std::wstring dir = ModDir();
    if (dir.empty()) { return; }
    CreateDirectoryW((dir + L"trials").c_str(), nullptr);
    const std::wstring path = dir + L"trials\\trials.pack", tmp = path + L".part";
    const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD wrote = 0;
    bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &wrote, nullptr) && wrote == body.size();
    if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); }
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) { DeleteFileW(tmp.c_str()); }
    mod::Log("combo_trial: trial pack update: revision %lld %s (%d file(s), was %lld); it is used from the next start", rev, ok ? "saved" : "could not be saved",
             static_cast<int>(pack.files.size()), current);
}

void StartPackUpdateCheck()
{
    if (g_packCheckStarted.exchange(true)) { return; }
    const long long current = Pack().revision;
    std::thread([current] { PackUpdateWorker(current); }).detach();
}

std::vector<Trial> TrialsFor(const char* character);
std::string ClearKey(const Trial& t);

void LoadOnce()
{
    if (g_loaded) { return; }
    g_loaded = true;
    const std::wstring dir = ModDir();
    if (dir.empty()) { g_loadNote = "mod folder not found"; return; }

    const std::wstring ini = dir + L"efz_rank_mod.ini";
    auto num = [&](const wchar_t* key, int fallback) { return static_cast<int>(GetPrivateProfileIntW(L"ComboTrial", key, fallback, ini.c_str())); };
    g_off.move = num(L"OffMove", g_off.move);
    g_off.hp = num(L"OffHp", g_off.hp);
    g_off.name = num(L"OffName", g_off.name);
    g_off.hitCount = num(L"OffHitCount", g_off.hitCount);
    g_off.debug = num(L"Debug", 0) != 0;
    g_off.neutralMax = num(L"NeutralMax", g_off.neutralMax);
    g_off.x = num(L"OffX", g_off.x);
    g_off.y = num(L"OffY", g_off.y);
    g_off.sp = num(L"OffSp", g_off.sp);
    g_off.rf = num(L"OffRf", g_off.rf);
    g_off.spMax = num(L"SpMax", g_off.spMax);
    g_off.untech = num(L"OffUntech", g_off.untech);
    g_off.comboHits = num(L"OffComboHits", g_off.comboHits);
    g_off.correction = num(L"OffCorrection", g_off.correction);
    g_off.autoReset = num(L"AutoReset", 1) != 0;
    g_off.refill = num(L"Refill", 1) != 0;
    g_off.saveDemo = num(L"SaveDemo", 0) != 0;
    g_off.suspendTraining = num(L"SuspendTrainingMod", 1) != 0;
    g_off.comboInfo = num(L"ComboInfo", 1) != 0;

    {
        // クリアの記録（1行に1つ、"キャラ/id"）
        std::string text;
        if (ReadFileAll(dir + L"combo_trial_progress.txt", &text))
        {
            size_t at = 0;
            while (at < text.size() && g_cleared.size() < 5000)
            {
                size_t end = text.find('\n', at);
                if (end == std::string::npos) { end = text.size(); }
                std::string line = text.substr(at, end - at);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
                if (!line.empty()) { g_cleared.insert(line); }
                at = end + 1;
            }
        }
    }

    int files = 0, bad = 0, packed = 0;
    std::set<std::string> loose;   // ばらのファイルの名前（"trials/x.json"）。同じ名前のものは、パックから読まない
    WIN32_FIND_DATAW fd = {};
    const HANDLE find = FindFirstFileW((dir + L"trials\\*.json").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE)
    {
        do
        {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) { continue; }
            std::string text, err;
            std::vector<Trial> one;
            {
                std::string name = "trials/";
                for (const wchar_t* w = fd.cFileName; *w != 0; ++w) { name += (*w >= L'A' && *w <= L'Z') ? static_cast<char>(*w - L'A' + 'a') : (*w < 128 ? static_cast<char>(*w) : '?'); }
                loose.insert(name);
            }
            if (ReadFileAll(dir + L"trials\\" + fd.cFileName, &text) && ParseTrials(text, &one, &err))
            {
                ++files;
                g_all.insert(g_all.end(), one.begin(), one.end());
            }
            else
            {
                ++bad;
                mod::Log("combo_trial: a trial file could not be read (%s)", err.empty() ? "open failed" : err.c_str());
            }
        } while (FindNextFileW(find, &fd) && files + bad < 200);
        FindClose(find);
    }
    for (const auto& f : Pack().files)
    {
        if (f.first.compare(0, 7, "trials/") != 0 || loose.count(f.first) != 0) { continue; }
        std::string err;
        std::vector<Trial> one;
        if (ParseTrials(f.second, &one, &err)) { ++packed; g_all.insert(g_all.end(), one.begin(), one.end()); }
        else { ++bad; mod::Log("combo_trial: a trial list in the pack could not be read (%s: %s)", f.first.c_str(), err.c_str()); }
    }
    {
        // キャラの画像の名前（chara_art）と、ゲームの内部名（フォルダ名）が違うもの。ほかは、同じ名前
        static const char* const kRename[][2] = {{"rumi", "nanase"}, {"nayuki_sleepy", "nayuki"}, {"doppel", "exnanase"}, {"unknown", "mizukab"}, {"nayuki_awake", "nayukib"}};
        for (int i = 0; i < netplay::chara_art::Count(); ++i)
        {
            RosterEntry e;
            e.key = netplay::chara_art::Get(i).key;
            for (const auto& r : kRename) { if (e.key == r[0]) { e.key = r[1]; } }
            e.art = i;
            g_chars.push_back(e);
        }
        for (const Trial& t : g_all)
        {
            if (t.character.empty()) { continue; }
            bool known = false;
            for (const RosterEntry& e : g_chars) { if (_stricmp(e.key.c_str(), t.character.c_str()) == 0) { known = true; break; } }
            if (!known) { RosterEntry e; e.key = t.character; g_chars.push_back(e); }
        }
    }
    for (const Trial& t : g_all)
    {
        if (!t.opponent.empty() && FindSelectCellByName(t.opponent) == nullptr)
        {
            mod::Log("combo_trial: the opponent '%s' of '%s' is not a known character - the default opponent is used", t.opponent.c_str(), ClearKey(t).c_str());
        }
    }
    for (int number = 0; number < 32; ++number)
    {
        // キャラクター選択で、最初に決める相手: そのキャラの一覧の、先頭のお題の相手。書いていなければ、既定（長森）。
        // ほかの相手のお題は、選んだときに、キャラクター選択をやり直す（BeginReselectLocked）
        const SelectCell* const me = FindSelectCellByNumber(number);
        if (me == nullptr) { continue; }
        const std::vector<Trial> list = TrialsFor(me->name);
        const SelectCell* const opp = list.empty() || list[0].opponent.empty() ? nullptr : FindSelectCellByName(list[0].opponent);
        if (opp == nullptr) { continue; }
        g_opponentCell[number] = opp->col + opp->row * 16 + 1;
        mod::Log("combo_trial: the opponent for '%s' is '%s' (col %d, row %d)", me->name, opp->name, opp->col, opp->row);
    }
    mod::Log("combo_trial: loaded %d trial(s) from %d file(s) and %d list(s) of the pack, %d bad; offsets move=0x%X hp=0x%X hitCount=%d", static_cast<int>(g_all.size()), files, packed, bad,
             g_off.move, g_off.hp, g_off.hitCount);
    if (g_all.empty()) { g_loadNote = "No trial files yet"; }
    if (Enabled() && GetPrivateProfileIntW(L"ComboTrial", L"PackUpdate", 1, ini.c_str()) != 0) { StartPackUpdateCheck(); }
}

// 構造化例外で守った読み取り（ゲームが構造体を作り替える最中でも、落ちない）
bool SafeRead(uintptr_t addr, void* dst, size_t n)
{
    __try { std::memcpy(dst, reinterpret_cast<const void*>(addr), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct Players
{
    bool ok = false; int move[2] = {-1, -1}; int hp[2] = {-1, -1}; int hitCount = -1; char name[24] = {}; char name2[24] = {}; uint32_t ptr[2] = {0, 0}; double x[2] = {0, 0}, y[2] = {0, 0};
    int sp[2] = {-1, -1}; double rf[2] = {-1.0, -1.0};   // ゲージ（読めなければ、負の値）
    int untech = -1;                                      // 2P の、受け身が取れない残り時間
    double correction = -1.0;                             // 1P の、いまの補正（%）。コンボの外・読めないときは、負の値
};

bool SafeWrite(uintptr_t addr, const void* src, size_t n)
{
    __try { std::memcpy(reinterpret_cast<void*>(addr), src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

Players ReadPlayers()
{
    Players r;
    // 対戦画面（画面の番号 3）のときだけ。キャラクター選択でも、キャラを決めた時点で、1P・2P の構造体ができるので、番号で見分ける（実機で確認: 2026-12-24）
    uint8_t screen = 255;
    if (!SafeRead(kAddrScreenIndex, &screen, 1) || screen != 3) { return r; }
    uint32_t p[2] = {0, 0};
    if (!SafeRead(kAddrP1, &p[0], 4) || !SafeRead(kAddrP2, &p[1], 4)) { return r; }
    if (p[0] < 0x10000u || p[1] < 0x10000u) { return r; }
    for (int k = 0; k < 2; ++k)
    {
        uint16_t mv = 0;
        int32_t hp = 0;
        if (!SafeRead(p[k] + static_cast<uint32_t>(g_off.move), &mv, 2) || !SafeRead(p[k] + static_cast<uint32_t>(g_off.hp), &hp, 4)) { return r; }
        r.move[k] = mv;
        r.hp[k] = hp;
        r.ptr[k] = p[k];
        SafeRead(p[k] + static_cast<uint32_t>(g_off.x), &r.x[k], 8);
        SafeRead(p[k] + static_cast<uint32_t>(g_off.y), &r.y[k], 8);
        uint16_t sp = 0;
        double rf = 0.0;
        if (g_off.sp >= 0 && SafeRead(p[k] + static_cast<uint32_t>(g_off.sp), &sp, 2)) { r.sp[k] = sp; }
        if (g_off.rf >= 0 && SafeRead(p[k] + static_cast<uint32_t>(g_off.rf), &rf, 8) && rf >= 0.0 && rf <= 100000.0) { r.rf[k] = rf; }
    }
    if (g_off.untech >= 0)
    {
        uint16_t ut = 0;
        if (SafeRead(p[1] + static_cast<uint32_t>(g_off.untech), &ut, 2) && ut < 2000) { r.untech = ut; }
    }
    if (g_off.correction >= 0 && g_off.comboHits >= 0)
    {
        // ゲームが数えている、1P のコンボの間だけ（切れると、ゲームが 100% に戻すので、その値は使わない）
        int32_t hits = 0;
        double c100 = 0.0;
        if (SafeRead(p[0] + static_cast<uint32_t>(g_off.comboHits), &hits, 4) && hits > 0 && hits < 1000 &&
            SafeRead(p[0] + static_cast<uint32_t>(g_off.correction), &c100, 8) && c100 > 0.0 && c100 <= 100000.0) { r.correction = c100 / 100.0; }
    }
    if (g_off.hitCount >= 0)
    {
        int32_t hc = 0;
        if (SafeRead(p[1] + static_cast<uint32_t>(g_off.hitCount), &hc, 4) && hc >= 0 && hc < 1000) { r.hitCount = hc; }
    }
    for (int k = 0; k < 2; ++k)
    {
        // キャラの内部名（1P = name、2P = name2）
        char raw[24] = {};
        char* const dst = k == 0 ? r.name : r.name2;
        if (g_off.name < 0 || !SafeRead(p[k] + static_cast<uint32_t>(g_off.name), raw, sizeof(raw) - 1)) { continue; }
        size_t i = 0;
        for (; i + 1 < sizeof(r.name); ++i)
        {
            const unsigned char c = static_cast<unsigned char>(raw[i]);
            if (c < 0x20 || c > 0x7E) { break; }
            dst[i] = static_cast<char>(c);
        }
        dst[i] = 0;
    }
    r.ok = true;
    return r;
}

int StunState(int move)
{
    if (g_off.neutralMax < 0) { return -1; }
    return move > g_off.neutralMax ? 1 : 0;
}

bool SameCharacter(const std::string& a, const char* b)
{
    return a.empty() || b[0] == 0 || _stricmp(a.c_str(), b) == 0;
}

std::string ClearKey(const Trial& t)
{
    return t.character + "/" + (t.id.empty() ? t.title : t.id);
}

bool IsClearedLocked(const Trial& t)
{
    return g_cleared.count(ClearKey(t)) != 0;
}

// はじめてクリアしたときだけ、ファイルに1行足す
void MarkClearedLocked(const Trial& t)
{
    const std::string key = ClearKey(t);
    if (!g_cleared.insert(key).second) { return; }
    const std::wstring dir = ModDir();
    if (dir.empty()) { return; }
    const HANDLE h = CreateFileW((dir + L"combo_trial_progress.txt").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { mod::Log("combo_trial: the progress file could not be opened"); return; }
    const std::string line = key + "\r\n";
    DWORD wrote = 0;
    WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &wrote, nullptr);
    CloseHandle(h);
    mod::Log("combo_trial: first clear recorded (%s)", key.c_str());
}

const char* LevelName(int level)
{
    return netplay::i18n::Tr(level >= 3 ? "Advanced" : level == 2 ? "Intermediate" : "Basic");
}

// 札の文字（例: "初級 2"）。番号は、同じ難易度の中での順番
std::string TagIn(const std::vector<Trial>& list, size_t index)
{
    if (index >= list.size()) { return std::string(); }
    const int level = list[index].level;
    int n = 0;
    for (size_t i = 0; i <= index; ++i) { if (list[i].level == level) { ++n; } }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %d", LevelName(level), n);
    return buf;
}

// そのキャラ向けのお題を、難易度の順（初級 → 上級）に並べる。同じ難易度の中は、ファイルに書いた順のまま
std::vector<Trial> TrialsFor(const char* character)
{
    std::vector<Trial> list;
    for (const Trial& t : g_all) { if (SameCharacter(t.character, character)) { list.push_back(t); } }
    std::stable_sort(list.begin(), list.end(), [](const Trial& a, const Trial& b) { return a.level < b.level; });
    return list;
}

void RebuildViewLocked()
{
    g_view.clear();
    for (size_t i = 0; i < g_browse.size(); ++i) { if (g_tab == 0 || g_browse[i].level == g_tab) { g_view.push_back(i); } }
    if (g_cursor < 0 || g_cursor > static_cast<int>(g_view.size())) { g_cursor = 0; }
}

void SelectLocked(size_t index)
{
    g_sel = g_list.empty() ? 0 : index % g_list.size();
    g_judge.Reset(g_list.empty() ? nullptr : &g_list[g_sel]);
    g_stats.Reset();
    g_status.clear();
    g_statusKind = 0;
}

void RebuildListLocked(const char* character)
{
    g_listChar = character;
    g_list = TrialsFor(character);
    SelectLocked(0);
}

void OpenListLocked(const std::string& character);
void CloseMenuLocked();
bool BeginReselectLocked(const Trial& t, bool demo, const Players& p);
void CancelReselectLocked(const char* why);
std::string DisplayName(const std::string& key);
uint8_t ScreenIndex();

void SetStatusLocked(const std::string& text, int kind, unsigned frames)
{
    g_status = text;
    g_statusKind = kind;
    g_statusFrames = frames;
    ++g_statusSeq;
}

void SaveRecordingLocked(Trial t, const char* character)
{
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char id[64];
    std::snprintf(id, sizeof(id), "recorded_%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    t.id = id;
    t.title = id;
    t.character = character;
    const std::wstring dir = ModDir();
    bool ok = false;
    if (!dir.empty())
    {
        CreateDirectoryW((dir + L"trials").c_str(), nullptr);
        std::wstring path = dir + L"trials\\";
        for (const char* c = id; *c != 0; ++c) { path += static_cast<wchar_t>(*c); }
        path += L".json";
        const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            const std::string text = SerializeTrialFile(t);
            DWORD wrote = 0;
            ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr) && wrote == text.size();
            CloseHandle(h);
        }
    }
    mod::Log("combo_trial: recorded a combo (%d step(s)) saved=%d", static_cast<int>(t.steps.size()), ok ? 1 : 0);
    if (ok)
    {
        g_all.push_back(t);
        g_list.push_back(t);
        SelectLocked(g_list.size() - 1);
        SetStatusLocked(std::string("Saved: ") + id + ".json", 1, 300);
    }
    else
    {
        SetStatusLocked("Could not save the recording", 2, 300);
    }
}

// ---------------- 位置とゲージを戻す・お手本 ----------------
std::string DemoName(const std::string& id)
{
    std::string name;
    for (const char ch : id)
    {
        const bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        name += safe ? ch : '_';
    }
    return name + ".demo";
}

std::wstring DemoPath(const std::string& id)
{
    std::wstring path = ModDir();
    if (path.empty()) { return path; }
    path += L"trials\\demos\\";
    for (const char ch : DemoName(id)) { path += static_cast<wchar_t>(ch); }
    return path;
}

// お手本の中身: ばらのファイル（trials\demos\<id>.demo）があれば、それ。無ければ、パックの中
bool ReadDemoText(const std::string& id, std::string* text)
{
    const std::wstring path = DemoPath(id);
    if (!path.empty() && ReadFileAll(path, text)) { return true; }
    const std::string* packed = Pack().Find("demos/" + DemoName(id));
    if (packed == nullptr) { return false; }
    *text = *packed;
    return true;
}

bool HasDemoLocked(const Trial& t)
{
    const auto it = g_demoKnown.find(t.id);
    if (it != g_demoKnown.end() && !g_off.debug) { return it->second != 0; }   // 作る側（Debug=1）は、毎回ファイルを見る
    const std::wstring path = DemoPath(t.id);
    const DWORD attr = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
    const bool has = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) || Pack().Find("demos/" + DemoName(t.id)) != nullptr;
    g_demoKnown[t.id] = has ? 1 : 0;
    return has;
}

// お手本のファイル: 1行目 "efz-trial-demo 1"、あとは "HH*N"（16進2桁の入力のビット × 続くコマ数）を、空白で区切って並べる
// お手本の1コマ: "HH*N"（1P の入力 HH を N 回）または "HH/GG*N"（GG = 相手（2P）の入力）
bool LoadDemo(const std::string& id, std::vector<uint8_t>* out, std::vector<uint8_t>* outP2 = nullptr)
{
    std::string text;
    if (!ReadDemoText(id, &text) || text.compare(0, 14, "efz-trial-demo") != 0) { return false; }
    size_t at = text.find('\n');
    if (at == std::string::npos) { return false; }
    std::vector<uint8_t> frames, frames2;
    bool anyP2 = false;
    while (at < text.size())
    {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\n' || text[at] == '\r' || text[at] == '\t')) { ++at; }
        if (at >= text.size()) { break; }
        char* end = nullptr;
        const unsigned long bits = std::strtoul(text.c_str() + at, &end, 16);
        if (end == text.c_str() + at || bits > 0xFF) { return false; }
        unsigned long bits2 = 0;
        if (*end == '/')
        {
            const char* at2 = end + 1;
            bits2 = std::strtoul(at2, &end, 16);
            if (end == at2 || bits2 > 0xFF) { return false; }
            if (bits2 != 0) { anyP2 = true; }
        }
        if (*end != '*') { return false; }
        const char* numAt = end + 1;
        const unsigned long count = std::strtoul(numAt, &end, 10);
        if (end == numAt || count == 0 || count > 12800 || frames.size() + count > 12800) { return false; }   // 40 秒（1フレームに5回の読み取り）
        frames.insert(frames.end(), count, static_cast<uint8_t>(bits));
        frames2.insert(frames2.end(), count, static_cast<uint8_t>(bits2));
        at = static_cast<size_t>(end - text.c_str());
    }
    if (frames.empty()) { return false; }
    *out = frames;
    if (outP2 != nullptr) { if (anyP2) { *outP2 = frames2; } else { outP2->clear(); } }
    return true;
}

bool SaveDemo(const std::string& id, const std::vector<uint8_t>& frames)
{
    const std::wstring dir = ModDir();
    if (dir.empty() || frames.empty()) { return false; }
    CreateDirectoryW((dir + L"trials").c_str(), nullptr);
    CreateDirectoryW((dir + L"trials\\demos").c_str(), nullptr);
    std::string text = "efz-trial-demo 1\n";
    size_t i = 0;
    int onLine = 0;
    while (i < frames.size())
    {
        size_t n = 1;
        while (i + n < frames.size() && frames[i + n] == frames[i]) { ++n; }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%02X*%u", frames[i], static_cast<unsigned>(n));
        text += buf;
        text += (++onLine % 12 == 0) ? "\n" : " ";
        i += n;
    }
    text += "\n";
    const HANDLE h = CreateFileW(DemoPath(id).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD wrote = 0;
    const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr) && wrote == text.size();
    CloseHandle(h);
    return ok;
}

// 1P のゲージを満たし、相手の体力を戻す（both = 1P の体力も）
void RefillLocked(const Players& p, bool both)
{
    if (!p.ok) { return; }
    const uint16_t sp = static_cast<uint16_t>((std::max)(0, (std::min)(g_off.spMax, 30000)));
    const double rf = 1000.0;
    const int32_t hp[3] = {9999, 9999, 9999};
    if (g_off.sp >= 0) { SafeWrite(p.ptr[0] + static_cast<uint32_t>(g_off.sp), &sp, 2); }
    if (g_off.rf >= 0) { SafeWrite(p.ptr[0] + static_cast<uint32_t>(g_off.rf), &rf, 8); }
    if (g_off.hp >= 0)
    {
        SafeWrite(p.ptr[1] + static_cast<uint32_t>(g_off.hp), hp, sizeof(hp));
        if (both) { SafeWrite(p.ptr[0] + static_cast<uint32_t>(g_off.hp), hp, sizeof(hp)); }
    }
}

void StopDemoLocked()
{
    if (!g_demoPlaying) { return; }
    netplay::key_ini::TapeStop();
    g_demoPlaying = false;
    if (g_statusKind == 3) { g_status.clear(); g_statusKind = 0; }
}

// 位置とゲージを、戻したい（demo = 戻したあと、お手本を再生する）。実際に戻すのは、両方が、動ける状態で、地上にいるとき
void RequestResetLocked(bool demo)
{
    if (!g_inBattle) { return; }
    StopDemoLocked();
    netplay::key_ini::TapeRecordStop();
    g_resetPending = true;
    g_resetDemo = demo;
    g_resetDeadline = GetTickCount64() + 4000;
    g_resetCalm = 0;
    g_autoResetAt = 0;
    g_blockForReset = true;
    if (demo && g_battleFoundAt != 0 && GetTickCount64() < g_battleFoundAt + kBattleIntroMs)
    {
        // 対戦が始まったばかり: 攻撃ボタンが効くようになるまで、待ってから流す
        g_resetDeadline = g_battleFoundAt + kBattleIntroMs + 4000;
        SetStatusLocked(netplay::i18n::Tr("The demo starts in a moment..."), 3, 0);
    }
}

void ApplyResetLocked(const Players& p, bool forced)
{
    g_resetPending = false;
    g_blockForReset = false;
    const Trial* t = g_sel < g_list.size() ? &g_list[g_sel] : nullptr;
    if (g_probeOn) { t = &g_probe; }
    // 始める位置。近い距離 = 36（押し合う距離が 約28。その少し外）
    double x1 = 302.0, x2 = 338.0;
    Trial dbg;
    const Trial* const chosen = t;
    if (!g_dbgStart.empty()) { dbg.start = g_dbgStart; t = &dbg; }   // 試験用: 始める位置を、外から変える（start: の手順）
    if (t != nullptr && t->start == "corner") { x2 = 619.0; x1 = x2 - 36.0; }
    else if (t != nullptr && t->start == "far") { x1 = 240.0; x2 = 400.0; }
    else if (t != nullptr && t->start == "left") { x1 = 110.0; x2 = x1 + 36.0; }   // 画面の左寄りから（右へ長く運ぶコンボ用）
    else if (t != nullptr && t->start.compare(0, 2, "x:") == 0)
    {
        // "x:150" = 1P の位置を数字で。相手は、その 36 先
        // "x:150,400" = 相手の位置も数字で
        const double v = std::atof(t->start.c_str() + 2);
        const size_t comma = t->start.find(',');
        const double w = comma != std::string::npos ? std::atof(t->start.c_str() + comma + 1) : v + 36.0;
        if (v >= 20.0 && v <= 619.0 && w >= 20.0 && w <= 619.0) { x1 = v; x2 = w; }
    }
    const double zero = 0.0;
    const double xs[2] = {x1, x2};
    for (int k = 0; k < 2; ++k)
    {
        SafeWrite(p.ptr[k] + static_cast<uint32_t>(g_off.x), &xs[k], 8);
        SafeWrite(p.ptr[k] + static_cast<uint32_t>(g_off.y), &zero, 8);
        SafeWrite(p.ptr[k] + static_cast<uint32_t>(g_off.vx), &zero, 8);
        SafeWrite(p.ptr[k] + static_cast<uint32_t>(g_off.vy), &zero, 8);
    }
    t = chosen;
    RefillLocked(p, true);
    g_judge.Reset(t);
    g_stats.Break();   // 戻した体力・ゲージを、コンボの増減に数えない（最大は、残す）
    g_refillCalm = 0;
    const bool demo = g_resetDemo;
    g_resetDemo = false;
    bool playing = false;
    if (demo && t != nullptr)
    {
        std::vector<uint8_t> frames, frames2;
        if (LoadDemo(t->id, &frames, &frames2) && netplay::key_ini::TapePlay(frames, frames2))
        {
            if (!frames2.empty() && !netplay::key_ini::TapeCanPlayP2()) { mod::Log("combo_trial: this demo moves the opponent too, but player 2 has no keyboard keys - the opponent will not move"); }
            if (const uint32_t patched = netplay::key_ini::TapePatchedSlots()) { mod::Log("combo_trial: demo keys: slots without a keyboard key are bound to reserved keys while it plays (mask 0x%04X)", static_cast<unsigned>(patched)); }
            playing = true;
            g_demoPlaying = true;
            g_demoPrevBits = 0xFF;
            g_demoStartedAt = GetTickCount64();
            g_demoReadsAt = netplay::key_ini::KeyboardReads();
            SetStatusLocked(netplay::i18n::Tr("Demo playing"), 3, 0);
            mod::Log("combo_trial: demo started (%s, %d frame(s))", t->id.c_str(), static_cast<int>(frames.size()));
        }
        else
        {
            SetStatusLocked(netplay::i18n::Tr(netplay::key_ini::TapeCanPlay() ? "No demo for this trial yet" : "The demo cannot be played with these key bindings"), 2, 200);
            mod::Log("combo_trial: demo could not start (%s, keys assigned=%d)", t->id.c_str(), netplay::key_ini::TapeCanPlay() ? 1 : 0);
        }
    }
    if (!playing)
    {
        if (!demo) { g_status.clear(); g_statusKind = 0; }
        netplay::key_ini::TapeRecordStart();
        g_tapeClean = true;
    }
    mod::Log("combo_trial: reset (P1 x %.0f -> %.0f, P2 x %.0f -> %.0f%s%s)", p.x[0], x1, p.x[1], x2, forced ? ", forced" : "", playing ? ", demo" : "");
}

bool ForegroundIsThisProcess()
{
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr) { return false; }
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId() && !netplay::name_prompt::Typing();
}
}

namespace { void FrameTick(); void MenuTick(); void TestScriptTick(); }

namespace
{
// --- トレモ（efz_training_mode.dll = EfzExtendedPractice）を、コンボトライアルの間だけ休ませる ---
// トレモが入っていると、ボタン（BACK・L・Y など）が重なり、ゲームがキーボードを読む回数も変わって、お手本の再生がずれる
// （実機で確認: 2026-12-25）。トレモは、通信対戦に場所を空けるための入口を、公開している:
//   EFZ_TM_PrepareNetplayV1()        … 機能を全部止めて、休止に入る（戻り値 1 = 成功）。呼んだ回数だけ、休止を保つ
//   EFZ_TM_FinishNetplayPrepareV1()  … 保っていた分を、1つ返す。0 になると、トレモは、自分で元に戻る
// 通信対戦の側（training_handoff.inl）も同じ入口を使うが、回数で数えているので、重なってもよい。
// 呼ぶのは、別のスレッドから（トレモの中で、フックの片付けを待つことがあるので、描画を止めない）。
std::atomic<int> g_tmState{0};            // 0 = 休ませていない、1 = 切り替えの途中、2 = 休ませている
std::atomic<ULONGLONG> g_tmRetryAt{0};    // 失敗したあと、次に試してよい時刻
std::atomic<bool> g_tmNoExport{false};    // 入口の無い（古い）トレモ。もう試さない

// 入口を探す。plain = 飾りなしの名前、decorated = 先頭に「_」の付いた名前（MSVC の x86 の既定）
FARPROC TrainingExport(const char* plain, const char* decorated)
{
    const HMODULE module = GetModuleHandleW(L"efz_training_mode.dll");
    if (module == nullptr) { return nullptr; }
    const FARPROC fn = GetProcAddress(module, plain);
    return fn != nullptr ? fn : GetProcAddress(module, decorated);
}
// 呼ぶ（相手の中で例外が出ても、ゲームを落とさない）。戻り値: 1 = 成功、0 = 相手が断った、4 = 例外
unsigned CallTrainingU32(FARPROC fn)
{
    __try { return reinterpret_cast<uint32_t (__cdecl*)()>(fn)() != 0 ? 1u : 0u; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 4; }
}
bool CallTrainingVoid(FARPROC fn)
{
    __try { reinterpret_cast<void (__cdecl*)()>(fn)(); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool TrainingOwnsStart() { return g_tmState.load() != 2 && GetModuleHandleW(L"efz_training_mode.dll") != nullptr; }

void TrainingModTick(bool want)
{
    const int state = g_tmState.load();
    if (state == 1 || (want && state == 2) || (!want && state == 0)) { return; }
    if (want)
    {
        if (g_tmNoExport.load() || GetTickCount64() < g_tmRetryAt.load()) { return; }
        if (GetModuleHandleW(L"efz_training_mode.dll") == nullptr) { return; }   // トレモが入っていない
    }
    int expected = state;
    if (!g_tmState.compare_exchange_strong(expected, 1)) { return; }
    std::thread([want]()
    {
        if (want)
        {
            // 返す側の入口も無いと、休ませたままになるので、両方あるときだけ呼ぶ
            const FARPROC prepare = TrainingExport("EFZ_TM_PrepareNetplayV1", "_EFZ_TM_PrepareNetplayV1");
            const FARPROC finish = TrainingExport("EFZ_TM_FinishNetplayPrepareV1", "_EFZ_TM_FinishNetplayPrepareV1");
            const bool present = GetModuleHandleW(L"efz_training_mode.dll") != nullptr;
            const unsigned r = !present ? 2u : (prepare == nullptr || finish == nullptr) ? 3u : CallTrainingU32(prepare);
            if (r == 3) { g_tmNoExport = true; }
            if (r != 1) { g_tmRetryAt = GetTickCount64() + 5000; }
            mod::Log("combo_trial: training mod %s (result %u)", r == 1 ? "suspended for the trial" : "could not be suspended", r);
            g_tmState = r == 1 ? 2 : 0;
        }
        else
        {
            // 休ませるときに、こちらが返すはずの 1 回分を、トレモは、数で持っている。void を返す関数なので、戻り値は見ない
            const FARPROC finish = TrainingExport("EFZ_TM_FinishNetplayPrepareV1", "_EFZ_TM_FinishNetplayPrepareV1");
            const bool ok = finish != nullptr && CallTrainingVoid(finish);
            mod::Log("combo_trial: training mod released (%s)", ok ? "ok" : "the call was not made");
            g_tmState = 0;
        }
    }).detach();
}
}

bool TrainingSuspended() { return g_tmState.load() == 2; }

// 描画のたびに呼ばれる。キーを見て、表示が入のときは、1P・2P の状態を読んで判定する。
// （ゲームの入力の更新へのフックは、対戦画面では呼ばれないので、描画に合わせて読む。実機で確認: 2026-12-23）
void RenderTick()
{
    // 通信対戦の間は、動かさない（一覧を開くと、対戦を止めてしまうため）。約4回/秒だけ確かめる
    {
        static ULONGLONG s_checkedAt = 0;
        static bool s_allowed = true;
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs - s_checkedAt >= 250) { s_checkedAt = nowMs; s_allowed = netplay::ranked_menu::TrialAllowed(); }
        // コンボトライアルの間（キャラクター選択へ進めているとき・対戦画面を待っているとき・表示が入のとき・一覧が開いているとき）は、トレモを休ませる
        TrainingModTick(s_allowed && g_off.suspendTraining && (g_visible.load() || g_menuOpen.load() || g_goSelect.load() || g_awaitBattle));
        if (!s_allowed)
        {
            if (g_visible.load() || g_menuOpen.load() || g_awaitBattle || g_goSelect.load() || g_autoPick.load() >= 0)   // 待ち印だけが残っているときも、消す（0.1.17）
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_visible = false;
                g_menuOpen = false;
                g_goSelect = false;
                g_testPick = false;
                g_awaitBattle = false;
                g_autoPick = -1;
                g_reselectKey.clear();
                g_recorder.Stop();
                StopDemoLocked();
                g_resetPending = false;
                g_blockForReset = false;
                g_autoResetAt = 0;
                netplay::key_ini::TapeRecordStop();
                mod::Log("combo_trial: off (an online session started)");
            }
            if (commands::MenuOpen()) { commands::CloseMenu(); }
            netplay::key_ini::MaskTrialInput(false);
            return;
        }
    }
    // 一覧が開いている間（と、閉じてから少しの間）は、ゲームが読むキーボード・パッドを、空にする。
    // 対戦画面では、入力の更新へのフックが呼ばれず、そこでは消せないので、機器の読み取りの段で止める（一覧の操作は、別に読んでいるので、効く）
    netplay::key_ini::MaskTrialInput(BlocksGameInput() || commands::BlocksGameInput());
    TestScriptTick();
    launch::RenderTick();
    // キーボード: リセット・前へ・次へ（ini の [ComboTrial] KeyReset / KeyPrev / KeyNext で変えられる。None = 使わない）。
    // 既定は 9 / 7 / 8（お手本は、一覧で 6）。F キーは、使わない: F4〜F8 あたりは、ゲーム本体の練習モード（F5 = ゲージ、F6 = 立ち・しゃがみ など）、
    // F9 はこの MOD のメニュー、F11 は DisplayManager の全画面、F12 は Revival の BGM。数字の 0〜5 は Revival の記録、1・2 はトレモ（efz_training_mode）。
    // 表示を消すキー（F6）と、対戦中のお手本のキー（F7）は、やめた（お手本は、一覧から。ユーザーの指定 2026-12-24）。
    // pressed: [0] = 前へ、[1] = 次へ、[2] = リセット、[3] = お手本（試験用の台本だけ）
    RefreshKeyPlan();
    bool pressed[4] = {false, false, false, false};
    const bool fg = ForegroundIsThisProcess();
    {
        const std::string* const keys[3] = {&g_keyPrevName, &g_keyNextName, &g_keyResetName};
        const bool keySwitchOn = KeySwitchOn(), keyResetOn = KeyResetOn();
        {
            static int s_keyLogged = -1;
            const int state = (keySwitchOn ? 1 : 0) | (keyResetOn ? 2 : 0);
            if (state != s_keyLogged)
            {
                s_keyLogged = state;
                mod::Log("combo_trial: keyboard keys in battle: prev/next %s, reset %s (bound to the game: prev %d next %d reset %d)", keySwitchOn ? "on" : "off", keyResetOn ? "on" : "off",
                         KeySlot(g_keyPrevName), KeySlot(g_keyNextName), KeySlot(g_keyResetName));
            }
        }
        for (int i = 0; i < 3; ++i)
        {
            const bool down = fg && (i == 2 ? keyResetOn : keySwitchOn) && *keys[i] != "None" && netplay::options::keybinds::IsBindingValueDown(*keys[i]);
            pressed[i] = down && !g_keyPrev[i];
            g_keyPrev[i] = down;
        }
    }
    if (!Enabled())
    {
        // コンボトライアルを入れていないビルド: コマンドリストだけを動かす（F6 などのキーは、読まない）
        if (commands::MenuOpen()) { commands::MenuTick(); }
        return;
    }
    // メニューが開いている間も、読み取りは続ける（対戦は止まっているので、判定は進まない。対戦に入ったことと、キャラのお題の絞り込みは、ここで決まる）
    if (commands::MenuOpen())
    {
        // コマンドリストが開いている間: キーは、そちらで読む（F6 / F11 は、効かせない）
        if (g_visible.load()) { FrameTick(); }
        commands::MenuTick();
        return;
    }
    if (g_menuOpen.load()) { FrameTick(); MenuTick(); return; }
    if (g_visible.load())
    {
        // パッド: BACK（SELECT）= リセット、L / R = 前へ / 次へ（ini の [ComboTrial] PadReset / PadPrev / PadNext で変えられる）。
        // ゲームの入力に割り当ててあるボタンは、使わない（PadTaken）
        static bool s_backPrev = false, s_lbPrev = false, s_rbPrev = false;
        static int s_logged = -1;
        const netplay::ranked_menu::MenuKeys mk = netplay::ranked_menu::ReadMenuKeys();
        const bool switchOn = PadSwitchOn(), resetOn = PadResetOn();
        const int state = (switchOn ? 1 : 0) | (resetOn ? 2 : 0);
        if (state != s_logged)
        {
            s_logged = state;
            mod::Log("combo_trial: pad buttons in battle: prev/next %s, reset %s (bound to the game = 0x%04X)", switchOn ? "on" : "off", resetOn ? "on" : "off", static_cast<unsigned>(netplay::key_ini::BoundPadButtons()));
        }
        const bool back = resetOn && (mk.pad & g_padReset.xinput) != 0;
        const bool lb = switchOn && (mk.pad & g_padPrev.xinput) != 0;
        const bool rb = switchOn && (mk.pad & g_padNext.xinput) != 0;
        if (back && !s_backPrev) { pressed[2] = true; }
        if (lb && !s_lbPrev) { pressed[0] = true; }
        if (rb && !s_rbPrev) { pressed[1] = true; }
        s_backPrev = back; s_lbPrev = lb; s_rbPrev = rb;
    }
    {
        // 試験用の台本（reset / demo）
        const int key = g_testKey.load();
        if (key == 20 || key == 21) { g_testKey = 0; pressed[key == 20 ? 2 : 3] = true; }
        else if ((key == 22 || key == 23) && !g_menuOpen.load()) { g_testKey = 0; pressed[key - 22] = true; }   // prev / next
    }
    if (!g_visible.load()) { return; }
    if (!pressed[0] && !pressed[1] && !pressed[2] && !pressed[3]) { FrameTick(); return; }

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_recorder.Recording())
    {
        if (pressed[3]) { g_recorder.Stop(); SetStatusLocked("Recording stopped", 0, 180); }
        return;
    }
    if ((pressed[0] || pressed[1]) && !g_list.empty())
    {
        // 前へ / 次へ（端では、反対の端へ回る）
        const size_t n = g_list.size();
        const size_t next = pressed[1] ? (g_sel + 1) % n : (g_sel + n - 1) % n;
        if (BeginReselectLocked(g_list[next], false, ReadPlayers())) { return; }   // 相手が違うお題: キャラクター選択をやり直してから、始める
        SelectLocked(next);
        RequestResetLocked(false);
    }
    if (pressed[2]) { RequestResetLocked(false); }
    if (pressed[3] && g_probeOn)
    {
        // 試験用の、調べるためのお題: お題の無いキャラでも、probe.demo を流せる
        if (g_demoPlaying) { StopDemoLocked(); RequestResetLocked(false); }
        else { RequestResetLocked(true); }
    }
    else if (pressed[3] && !g_list.empty())
    {
        if (g_demoPlaying) { StopDemoLocked(); RequestResetLocked(false); }
        else if (HasDemoLocked(g_list[g_sel])) { RequestResetLocked(true); }
        else { SetStatusLocked(netplay::i18n::Tr("No demo for this trial yet"), 2, 200); }
    }
}

namespace
{
void FrameTick()
{
    if (!g_visible.load() && !g_menuOpen.load()) { return; }
    // 描画は、ゲームの1フレームより細かく呼ばれることがある（実機で確認）。判定のフレーム数が狂わないよう、約1フレーム（15ms）に1回だけ読む。
    // 間に当たった攻撃は、次に読んだときの体力の差で、拾える。
    static ULONGLONG s_lastTick = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastTick < 15) { return; }
    s_lastTick = now;
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) { return; }
    const Players p = ReadPlayers();
    if (p.ok != g_inBattle)
    {
        g_inBattle = p.ok;
        mod::Log("combo_trial: battle %s (P1 '%s')", p.ok ? "found" : "gone", p.ok ? p.name : "");
        g_battleFoundAt = p.ok ? now : 0;
        if (p.ok)
        {
            RebuildListLocked(p.name);
            g_goSelect = false;
            g_testPick = false;
            g_oppName = p.name2;
            const int autoPick = g_autoPick.exchange(-1);
            if (g_awaitBattle && autoPick >= 0 && !g_reselectKey.empty())
            {
                // 相手を替えて、戻ってきた: 一覧は開かずに、選んでいたお題を、そのまま始める
                g_awaitBattle = false;
                size_t found = g_list.size();
                for (size_t i = 0; i < g_list.size(); ++i) { if (ClearKey(g_list[i]) == g_reselectKey) { found = i; break; } }
                mod::Log("combo_trial: back on the battle screen after changing the opponent (P2 '%s', trial %s%s, %d ms)", p.name2, g_reselectKey.c_str(), found < g_list.size() ? "" : " - not found",
                         static_cast<int>(now - g_reselectAt));
                if (found < g_list.size())
                {
                    SelectLocked(found);
                    g_visible = true;
                    g_notice.clear();
                    const SelectCell* const have = FindSelectCellByName(p.name2);
                    if (have != nullptr && have != OpponentOf(g_list[found])) { SetStatusLocked(netplay::i18n::Tr("Could not change the opponent"), 2, 300); }
                    else { RequestResetLocked(g_reselectDemo && HasDemoLocked(g_list[found])); }
                }
                g_reselectKey.clear();
            }
            else if (g_awaitBattle)
            {
                // 「コンボトライアル」から来た: 対戦画面に入ったところで、そのキャラのお題の一覧を出す
                g_awaitBattle = false;
                OpenListLocked(g_listChar);
                g_menuPrev.up = g_menuPrev.down = g_menuPrev.left = g_menuPrev.right = g_menuPrev.ok = g_menuPrev.no = true;   // キャラ選択で押していた決定は、読み飛ばす
                g_repeatDir = 0;
                g_menuOpen = true;
                mod::Log("combo_trial: list opened on the battle screen ('%s', %d trial(s))", g_listChar.c_str(), static_cast<int>(g_browse.size()));
            }
        }
        else
        {
            if (g_menuOpen.load()) { CloseMenuLocked(); }   // 一覧を開いたまま、対戦画面を出た
            StopDemoLocked();
            g_resetPending = false;
            g_blockForReset = false;
            g_autoResetAt = 0;
            netplay::key_ini::TapeRecordStop();
        }
    }
    if (!p.ok)
    {
        // 待っている間に、利用者がタイトルへ戻った（キャラクター選択でキャンセル）: 待ちをやめる
        if (g_awaitBattle && !g_goSelect.load())
        {
            if (ScreenIndex() == 0) { if (++g_titleTicks > 20) { g_awaitBattle = false; g_testPick = false; CancelReselectLocked("back on the title"); mod::Log("combo_trial: back on the title, no longer waiting for a battle"); } }
            else { g_titleTicks = 0; }
        }
        // 相手を替えるための、キャラクター選択のやり直しが、長くかかっている: こちらで選ぶのをやめて、利用者に任せる
        if (g_autoPick.load() >= 0 && now - g_reselectAt > 45000) { CancelReselectLocked("took too long"); }
        return;
    }
    if (g_listChar != p.name) { RebuildListLocked(p.name); }
    if (g_oppName != p.name2) { g_oppName = p.name2; }

    if (g_off.debug && (p.move[0] != g_dbgMove[0] || p.move[1] != g_dbgMove[1] || p.hp[0] != g_dbgHp[0] || p.hp[1] != g_dbgHp[1]))
    {
        // f = キーボードの読み取りの回数 / 5（= ゲームのフレーム）。お手本の再生中は、t = お手本の先頭からのフレーム
        const uint32_t reads = netplay::key_ini::KeyboardReads();
        mod::Log("combo_trial: state f=%u t=%d P1 mv=%d x=%.2f y=%.0f hp=%d | P2 mv=%d x=%.2f y=%.0f hp=%d hits=%d", reads / 5u,
                 g_demoPlaying ? static_cast<int>((reads - g_demoReadsAt) / 5u) : -1, p.move[0], p.x[0], p.y[0], p.hp[0], p.move[1], p.x[1], p.y[1], p.hp[1], p.hitCount);
        g_dbgMove[0] = p.move[0]; g_dbgMove[1] = p.move[1]; g_dbgHp[0] = p.hp[0]; g_dbgHp[1] = p.hp[1];
    }

    const int neutralMax = g_off.neutralMax >= 0 ? g_off.neutralMax : 49;
    if (g_resetPending)
    {
        // 両方が、動ける状態（立ち・歩き・しゃがみ）で、地上にいるのが、少し続いたら、戻す。入力は止めてあるので、1P は、すぐ立ちに戻る
        const bool calm = p.move[0] <= neutralMax && p.move[1] <= neutralMax && p.y[0] == 0.0 && p.y[1] == 0.0;
        g_resetCalm = calm ? g_resetCalm + 1 : 0;
        if (g_resetDemo && g_battleFoundAt != 0 && now < g_battleFoundAt + kBattleIntroMs) { return; }   // お手本: 対戦が始まったばかりの間は、待つ
        const bool late = now >= g_resetDeadline;
        if (g_resetCalm < 4 && !late) { return; }
        ApplyResetLocked(p, late && g_resetCalm < 4);
        return;
    }
    if (g_autoResetAt != 0 && now >= g_autoResetAt && !g_menuOpen.load()) { RequestResetLocked(false); return; }
    if (g_demoPlaying)
    {
        const uint8_t bits = netplay::key_ini::TapeRealBits();
        const bool pressedNow = (bits & 0xF0 & ~g_demoPrevBits) != 0;   // 攻撃ボタンを、押した瞬間
        g_demoPrevBits = bits;
        if (!netplay::key_ini::TapePlaying() || pressedNow)
        {
            mod::Log("combo_trial: demo %s (%u keyboard read(s) in %llu ms)", pressedNow ? "stopped by a button" : "ended",
                     netplay::key_ini::KeyboardReads() - g_demoReadsAt, static_cast<unsigned long long>(now - g_demoStartedAt));
            StopDemoLocked();
            g_autoResetAt = now + (pressedNow ? 200 : 1300);
        }
    }

    Frame f;
    f.atkMove = p.move[0];
    f.defHp = p.hp[1];
    f.hitCount = p.hitCount;
    f.defStunned = StunState(p.move[1]);

    if (g_off.refill)
    {
        // コンボの外（相手が動ける状態が、少し続いた）では、1P のゲージと、相手の体力を、満たしておく
        const bool calm = f.defStunned != 1 && !g_judge.InCombo() && p.move[1] <= neutralMax;
        g_refillCalm = calm ? g_refillCalm + 1 : 0;
        if (g_refillCalm >= 20 && g_refillCalm % 8 == 4) { RefillLocked(p, false); }
    }

    {
        StatsFrame sf;
        sf.defHp = p.hp[1];
        sf.defStunned = f.defStunned;
        for (int k = 0; k < 2; ++k) { sf.sp[k] = p.sp[k]; sf.rf[k] = p.rf[k]; }
        sf.untech = p.untech;
        sf.correction = p.correction;
        g_stats.Feed(sf);
    }

    if (g_statusFrames > 0 && --g_statusFrames == 0 && g_statusKind != 3) { g_status.clear(); g_statusKind = 0; }

    if (g_recorder.Recording())
    {
        if (g_recorder.Feed(f)) { g_recorder.Stop(); SaveRecordingLocked(g_recorder.Result(), p.name); }
        return;
    }
    const int stepBefore = g_judge.StepIndex();
    switch (g_judge.Feed(f))
    {
    case Event::Success:
        mod::Log("combo_trial: SUCCESS (%s, %d hit(s), damage %d%s)", g_sel < g_list.size() ? g_list[g_sel].id.c_str() : "?", g_judge.ComboHits(), g_judge.ComboDamage(), g_demoPlaying ? ", demo" : "");
        if (g_demoPlaying) { break; }   // お手本の再生は、クリアに数えない
        if (g_sel < g_list.size())
        {
            MarkClearedLocked(g_list[g_sel]);
            if (g_off.saveDemo && g_tapeClean && !netplay::key_ini::TapeRecordOverflowed())
            {
                // 作る側の設定: 戻してから成功までの入力を、お手本として残す（あとに、何も押さないコマを少し足す）
                std::vector<uint8_t> frames = netplay::key_ini::TapeRecorded();
                // 冒頭の、何も押していない時間は、短く詰める（戻した直後は、両者とも立ち止まっているので、詰めても結果は同じ）。
                // 数は、キーボードの読み取りの回数（1フレームに5回）
                const size_t kLead = 5 * 30;
                size_t lead = 0;
                while (lead < frames.size() && frames[lead] == 0) { ++lead; }
                if (lead > kLead) { frames.erase(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(lead - kLead)); }
                if (!frames.empty() && frames.size() <= 5 * 64 * 30)
                {
                    frames.insert(frames.end(), 5 * 40, static_cast<uint8_t>(0));
                    const bool ok = SaveDemo(g_list[g_sel].id, frames);
                    if (ok) { g_demoKnown[g_list[g_sel].id] = 1; }
                    mod::Log("combo_trial: demo saved=%d (%s, %d frame(s))", ok ? 1 : 0, g_list[g_sel].id.c_str(), static_cast<int>(frames.size()));
                }
            }
        }
        SetStatusLocked(netplay::i18n::Tr("SUCCESS!"), 1, 240);
        if (g_off.autoReset) { g_autoResetAt = now + 1900; }
        break;
    case Event::Failed:
    {
        const std::string why = g_judge.FailReason();
        // あとで原因を追えるように: どの段で、どの技のときに、なぜ失敗したか
        mod::Log("combo_trial: failed (%s, reason %s, at step %d, attacker move %d%s)", g_sel < g_list.size() ? g_list[g_sel].id.c_str() : "?", why.c_str(), stepBefore + 1, f.atkMove, g_demoPlaying ? ", demo" : "");
        g_tapeClean = false;
        if (g_demoPlaying) { break; }
        if (g_off.autoReset) { g_autoResetAt = now + 1000; }
        SetStatusLocked(netplay::i18n::Tr(why == "wrong_move" ? "Wrong move - try again" : why == "damage" ? "Not enough damage - try again" : "Combo dropped - try again"), 2, 150);
        break;
    }
    default:
        break;
    }
}

}

namespace
{
void CloseMenuLocked()
{
    g_menuOpen = false;
    g_menuClosedAt = GetTickCount64();
}

// そのキャラのお題の一覧を、用意する（開くのは、呼ぶ側）
void OpenListLocked(const std::string& character)
{
    g_browseChar = character;
    g_browse = TrialsFor(character.c_str());
    g_tab = 0;
    g_cursor = 0;
    RebuildViewLocked();
    // 対戦中のキャラと同じなら、カーソルは、いまのお題に置く
    if (g_inBattle && _stricmp(g_listChar.c_str(), character.c_str()) == 0 && g_sel < g_list.size())
    {
        const std::string key = ClearKey(g_list[g_sel]);
        for (size_t i = 0; i < g_view.size(); ++i) { if (ClearKey(g_browse[g_view[i]]) == key) { g_cursor = static_cast<int>(i); break; } }
    }
}

uint8_t ScreenIndex()
{
    uint8_t screen = 255;
    SafeRead(kAddrScreenIndex, &screen, 1);
    return screen;
}

// ゲームを、PRACTICE のキャラクター選択へ進める（もうキャラクター選択・読み込み中なら、対戦画面を待つだけ）
void GoToSelectLocked()
{
    const uint8_t screen = ScreenIndex();
    g_visible = true;
    g_awaitBattle = true;
    g_titleTicks = 0;
    g_notice.clear();
    g_goSelect = !(screen == 1 || screen == 2) || g_inBattle;
    mod::Log("combo_trial: waiting for a battle (screen %d, going to the character select=%d)", static_cast<int>(screen), g_goSelect.load() ? 1 : 0);
}

void CancelReselectLocked(const char* why)
{
    const bool was = g_autoPick.exchange(-1) >= 0;
    if (was || !g_reselectKey.empty()) { mod::Log("combo_trial: no longer changing the opponent (%s)", why != nullptr ? why : ""); }
    g_reselectKey.clear();
}

// お題の相手が、いまの相手と違うとき: キャラクター選択をやり直して、相手を替える（0.1.27）。始めたら true（お題は、戻ってきてから選ぶ）。
// 自キャラとカラーは、こちらで、いまと同じものを選ぶ（launch の SteerOpponent）。相手が読めないとき・試験用の指定があるときは、替えない
bool BeginReselectLocked(const Trial& t, bool demo, const Players& p)
{
    if (!p.ok || g_probeOn || g_testOpponent.load() >= 0) { return false; }
    const SelectCell* const have = FindSelectCellByName(p.name2);
    const SelectCell* const want = OpponentOf(t);
    const SelectCell* const me = FindSelectCellByName(p.name);
    if (have == nullptr || want == nullptr || me == nullptr || have == want) { return false; }
    // いまのカラー: キャラクター選択の画面のオブジェクト（対戦中も残っている。実機で確認: 2026-12-25）から読む。
    // そこに残っているキャラ番号が、いまの自キャラと違うとき・読めないときは、-1（カラーは、そのまま決定する）
    int color = -1;
    {
        uint32_t obj = 0;
        uint8_t number = 255, value = 255;
        if (SafeRead(kAddrSelectObject, &obj, 4) && obj >= 0x10000u && SafeRead(obj + kOffSelectP1Char, &number, 1) && SafeRead(obj + kOffSelectP1Color, &value, 1)
            && static_cast<int>(number) == me->number && value < 64) { color = value; }
    }
    g_reselectKey = ClearKey(t);
    g_reselectDemo = demo;
    g_reselectAt = GetTickCount64();
    g_recorder.Stop();
    StopDemoLocked();
    g_resetPending = false;
    g_blockForReset = false;
    g_autoResetAt = 0;
    if (g_menuOpen.load()) { CloseMenuLocked(); }
    GoToSelectLocked();
    g_autoPick = me->col | (me->row << 4) | ((color >= 0 && color < 255 ? color + 1 : 0) << 8) | ((want->col + want->row * 16 + 1) << 16);
    g_reselectNotice = FormatKeys(netplay::i18n::Tr("Changing the opponent to %s..."), DisplayName(want->name));
    SetStatusLocked(g_reselectNotice, 0, 600);
    mod::Log("combo_trial: the trial %s needs the opponent '%s' (now '%s') - redoing the character select (own '%s' col %d row %d, colour %d, demo=%d)", g_reselectKey.c_str(), want->name, have->name,
             me->name, me->col, me->row, color, demo ? 1 : 0);
    return true;
}

// 操作（描画のたびに呼ばれる）。押した瞬間だけ、動かす。上下左右は、押し続けると、送り続ける
void MenuTick()
{
    netplay::ranked_menu::MenuKeys k = netplay::ranked_menu::ReadMenuKeys();
    {
        // お手本のキー（既定 6）が、ゲームの方向・決定（A）にも割り当ててあるとき: 一覧では、お手本のキーとして扱う（方向・決定としては、効かせない）。
        // 一覧の間、ゲームには入力が届かないので、お手本のキーは、そのまま使える
        RefreshKeyPlan();
        const int slot = KeySlot(g_keyDemoName);
        auto mute = [&](int sl) { switch (sl % 8) { case 0: k.up = false; break; case 1: k.down = false; break; case 2: k.left = false; break; case 3: k.right = false; break; case 4: k.ok = false; break; default: break; } };
        if (slot >= 0 && ForegroundIsThisProcess() && netplay::options::keybinds::IsBindingValueDown(g_keyDemoName)) { mute(slot); }
        // パッドも同じ: 一覧のボタン（Y = お手本、L / R = 難易度）が、ゲームの方向・決定にも割り当ててあるときは、一覧のボタンとして扱う（ボタン番号 4 / 5 / 6）
        if (k.y) { const int sl = netplay::key_ini::BoundPadSlot(4); if (sl >= 0) { mute(sl); } }
        if (k.lb) { const int sl = netplay::key_ini::BoundPadSlot(5); if (sl >= 0) { mute(sl); } }
        if (k.rb) { const int sl = netplay::key_ini::BoundPadSlot(6); if (sl >= 0) { mute(sl); } }
    }
    const netplay::ranked_menu::MenuKeys p = g_menuPrev;
    g_menuPrev = k;
    bool eUp = k.up && !p.up, eDown = k.down && !p.down, eLeft = k.left && !p.left, eRight = k.right && !p.right;
    bool eOk = k.ok && !p.ok, eNo = k.no && !p.no, eLb = k.lb && !p.lb, eRb = k.rb && !p.rb;
    bool eDemo = k.y && !p.y;
    {
        // お手本: パッドの Y、またはキーボード（既定 6。ini の [ComboTrial] KeyDemo）
        static bool s_f7Prev = false;
        RefreshKeyPlan();
        const bool f7 = ForegroundIsThisProcess() && g_keyDemoName != "None" && netplay::options::keybinds::IsBindingValueDown(g_keyDemoName);
        if (f7 && !s_f7Prev) { eDemo = true; }
        s_f7Prev = f7;
    }
    {
        // 試験用の台本（EFZ_TRIAL_TEST）からの、1回分の押下
        const int key = g_testKey.exchange(0);
        if (key == 1) { eUp = true; } else if (key == 2) { eDown = true; } else if (key == 3) { eLeft = true; } else if (key == 4) { eRight = true; }
        else if (key == 5) { eOk = true; } else if (key == 6) { eNo = true; } else if (key == 7) { eLb = true; } else if (key == 8) { eRb = true; }
        else if (key == 21) { eDemo = true; }
    }
    const ULONGLONG now = GetTickCount64();
    const int held = (k.up ? 1 : 0) + (k.down ? 1 : 0) + (k.left ? 1 : 0) + (k.right ? 1 : 0);
    const int dir = held != 1 ? 0 : k.up ? 1 : k.down ? 2 : k.left ? 3 : 4;
    if (dir == 0 || dir != g_repeatDir) { g_repeatDir = dir; g_repeatAt = now + 380; }
    else if (now >= g_repeatAt)
    {
        g_repeatAt = now + 95;
        if (dir == 1) { eUp = true; } else if (dir == 2) { eDown = true; }   // 難易度のタブ（左右）は、押し続けても、送らない
    }
    if (!eUp && !eDown && !eLeft && !eRight && !eOk && !eNo && !eLb && !eRb && !eDemo) { return; }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (eNo) { CloseMenuLocked(); return; }
    if (eDemo)
    {
        // カーソルのお題の、お手本を再生する（対戦中のキャラのお題で、お手本のファイルがあるときだけ）
        if (g_cursor < 0 || g_cursor >= static_cast<int>(g_view.size())) { return; }
        const Trial& want = g_browse[g_view[static_cast<size_t>(g_cursor)]];
        if (!HasDemoLocked(want)) { return; }
        const std::string wantKey = ClearKey(want);
        for (size_t i = 0; i < g_list.size(); ++i)
        {
            if (ClearKey(g_list[i]) != wantKey) { continue; }
            if (BeginReselectLocked(g_list[i], true, ReadPlayers())) { mod::Log("combo_trial: demo chosen (%s) - changing the opponent first", wantKey.c_str()); return; }
            SelectLocked(i);
            g_visible = true;
            g_notice.clear();
            CloseMenuLocked();
            RequestResetLocked(true);
            mod::Log("combo_trial: demo chosen (%s)", wantKey.c_str());
            break;
        }
        return;
    }
    // カーソル: 0 〜 n-1 = お題、n = 「キャラクター選択へ」、n+1 = 「マルチメニュー」、n+2 = 「トライアルを終わる」。下の3つは、横に並んだ1行（左右で移る）
    const int n = static_cast<int>(g_view.size());
    if (g_cursor < 0 || g_cursor > n + 2) { g_cursor = 0; }
    if (g_cursor >= n) { g_bottomCol = g_cursor - n; }
    if (eLb || eRb || ((eLeft || eRight) && g_cursor < n))
    {
        // 難易度のタブ: パッドの L / R。お題の行にいるときは、左右でも替えられる（キーボード用）
        const bool back = eLb || (!eRb && eLeft);
        g_tab = (g_tab + (back ? 3 : 1)) % 4;
        g_cursor = 0;
        RebuildViewLocked();
        return;
    }
    if (eLeft || eRight) { g_bottomCol = (std::max)(0, (std::min)(2, g_bottomCol + (eRight ? 1 : -1))); g_cursor = n + g_bottomCol; return; }
    if (eUp)
    {
        if (g_cursor >= n) { if (n > 0) { g_cursor = n - 1; } }
        else if (g_cursor > 0) { --g_cursor; }
        else { g_cursor = n + g_bottomCol; }
        return;
    }
    if (eDown)
    {
        if (g_cursor >= n) { if (n > 0) { g_cursor = 0; } }
        else if (g_cursor < n - 1) { ++g_cursor; }
        else { g_cursor = n + g_bottomCol; }
        return;
    }
    if (!eOk) { return; }
    if (g_cursor == static_cast<int>(g_view.size()))
    {
        // キャラクターを選び直す: タイトルへ戻って、PRACTICE のキャラクター選択へ
        g_recorder.Stop();
        CancelReselectLocked("character select chosen in the list");
        CloseMenuLocked();
        GoToSelectLocked();
        return;
    }
    if (g_cursor == static_cast<int>(g_view.size()) + 1)
    {
        // マルチメニュー: 一覧を閉じて、マルチメニューを開く（トライアルの表示は、そのまま）
        CloseMenuLocked();
        netplay::ranked_menu::RequestMultiMenu();
        mod::Log("combo_trial: list closed, opening the multi menu");
        return;
    }
    if (g_cursor > static_cast<int>(g_view.size()))
    {
        g_recorder.Stop();
        g_visible = false;
        CloseMenuLocked();
        mod::Log("combo_trial: off (list)");
        return;
    }
    const std::string key = ClearKey(g_browse[g_view[static_cast<size_t>(g_cursor)]]);
    g_visible = true;
    g_notice.clear();
    for (size_t i = 0; i < g_list.size(); ++i)
    {
        if (ClearKey(g_list[i]) != key) { continue; }
        if (BeginReselectLocked(g_list[i], false, ReadPlayers())) { mod::Log("combo_trial: trial chosen (%s) - changing the opponent first", key.c_str()); return; }
        SelectLocked(i);
        break;
    }
    mod::Log("combo_trial: trial chosen (%s)", key.c_str());
    CloseMenuLocked();
    RequestResetLocked(false);
}

std::string UpperAscii(std::string s)
{
    for (char& ch : s) { if (ch >= 'a' && ch <= 'z') { ch = static_cast<char>(ch - 'a' + 'A'); } }
    return s;
}

// 画面に出すキャラの名前（設定画面の「キャラクター」と同じ名前）。一覧に無いキャラは、内部名を大文字にしたもの
std::string DisplayName(const std::string& key)
{
    std::string lower = key;
    for (char& ch : lower) { if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch - 'A' + 'a'); } }
    for (const RosterEntry& e : g_chars)
    {
        if (e.art >= 0 && _stricmp(e.key.c_str(), lower.c_str()) == 0) { return netplay::i18n::Tr(std::string(netplay::chara_art::Get(e.art).name)); }
    }
    return UpperAscii(key);
}

std::vector<Hud::Row> RowsOf(const Trial& t, int doneUpTo)
{
    std::vector<Hud::Row> rows;
    for (size_t i = 0; i < t.steps.size(); ++i)
    {
        Hud::Row row;
        row.label = t.steps[i].label;
        row.hits = t.steps[i].hits;
        row.state = static_cast<int>(i) < doneUpTo ? 2 : static_cast<int>(i) == doneUpTo ? 1 : 0;
        rows.push_back(row);
    }
    return rows;
}
}

namespace
{
// 試験用: 環境変数 EFZ_TRIAL_TEST に、台本があれば、そのとおりに動かす（窓にキーを送らずに、画面の流れを確かめるため）。
// 形: "wait:6000;open;wait:1500;ok;down;wait:800;ok"。ふつうの起動（環境変数なし）では、何もしない。
void TestScriptTick()
{
    static bool s_init = false;
    static std::vector<std::string> s_steps;
    static size_t s_at = 0;
    static ULONGLONG s_waitUntil = 0;
    if (!s_init)
    {
        s_init = true;
        if (Enabled()) { std::lock_guard<std::mutex> lock(g_mutex); LoadOnce(); }   // 設定（Debug など）を、先に読む
        char buf[1024] = {};
        // 台本は、試験版か、作る側の設定（[ComboTrial] Debug=1）のときだけ。公開版を、環境変数だけでは動かせない
        const bool scriptAllowed = netplay::build_info::IsTestBuild() || g_off.debug;
        const DWORD n = scriptAllowed ? GetEnvironmentVariableA("EFZ_TRIAL_TEST", buf, sizeof(buf)) : 0;
        if (n > 0 && n < sizeof(buf))
        {
            std::string all(buf), one;
            for (char ch : all) { if (ch == ';') { if (!one.empty()) { s_steps.push_back(one); } one.clear(); } else if (ch != ' ') { one += ch; } }
            if (!one.empty()) { s_steps.push_back(one); }
            mod::Log("combo_trial: TEST SCRIPT with %d step(s)", static_cast<int>(s_steps.size()));
        }
    }
    if (g_off.debug)
    {
        // 作る側（Debug=1）: mod のフォルダの trial_cmd.txt に書いた手順を、台本の後ろに足す（読んだら、ファイルは消す）。窓にキーを送らずに、動かせる
        static ULONGLONG s_polledAt = 0;
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs - s_polledAt >= 200)
        {
            s_polledAt = nowMs;
            const std::wstring path = ModDir() + L"trial_cmd.txt";
            std::string text;
            if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES && ReadFileAll(path, &text) && DeleteFileW(path.c_str()))
            {
                if (s_at >= s_steps.size()) { s_steps.clear(); s_at = 0; }
                std::string one;
                for (char ch : text)
                {
                    if (ch == ';' || ch == '\n' || ch == '\r') { if (!one.empty()) { s_steps.push_back(one); } one.clear(); }
                    else if (ch != ' ') { one += ch; }
                }
                if (!one.empty()) { s_steps.push_back(one); }
                mod::Log("combo_trial: TEST command file (%d step(s) waiting)", static_cast<int>(s_steps.size() - s_at));
            }
        }
    }
    if (s_at >= s_steps.size()) { return; }
    const ULONGLONG now = GetTickCount64();
    if (now < s_waitUntil || g_testKey.load() != 0) { return; }
    const std::string step = s_steps[s_at++];
    s_waitUntil = now + 350;   // どの手順のあとも、少し待つ
    if (step.compare(0, 5, "wait:") == 0) { s_waitUntil = now + static_cast<ULONGLONG>(std::atoi(step.c_str() + 5)); return; }
    mod::Log("combo_trial: TEST step '%s' (menu %d, cursor %d, tab %d, in battle=%d, waiting=%d)", step.c_str(), g_menuOpen.load() ? 1 : 0, g_cursor, g_tab, g_inBattle ? 1 : 0, g_awaitBattle ? 1 : 0);
    if (step == "open") { OpenMenu(); return; }
    if (step == "cmd") { commands::Open(); return; }
    if (commands::MenuOpen())
    {
        commands::TestKey(step == "up" ? 1 : step == "down" ? 2 : step == "left" ? 3 : step == "right" ? 4 : step == "ok" ? 5 : step == "no" ? 6 : step == "lb" ? 7 : step == "rb" ? 8 : 0);
        return;
    }
    if (!Enabled()) { return; }   // コンボトライアルを入れていないビルド: 台本は、コマンドリストの分だけ
    if (step == "pick") { g_testPick = true; return; }
    if (step == "probe:on" || step == "probe:off")
    {
        // 調べるためのお題に切り替える（リプレイを流して、当たった技の並びを読むとき）。お手本は trials\demos\probe.demo
        std::lock_guard<std::mutex> lock(g_mutex);
        g_probeOn = step == "probe:on";
        if (g_probeOn)
        {
            g_probe = Trial();
            g_probe.id = "probe";
            g_probe.start = "far";
            Step any;
            any.hits = 9999;
            any.label = "any";
            g_probe.steps.push_back(any);
            if (g_menuOpen.load()) { CloseMenuLocked(); }   // お題の無いキャラは、一覧が開いたままになる。閉じて、表示を入にする
            g_visible = true;
        }
        return;
    }
    if (step.compare(0, 6, "start:") == 0)
    {
        // 始める位置を変える（例: "start:x:240,333"。"start:" だけで、お題の指定に戻す）
        std::lock_guard<std::mutex> lock(g_mutex);
        g_dbgStart = step.substr(6);
        return;
    }
    if (step.compare(0, 4, "opp:") == 0)
    {
        // 相手のマスを変える（例: "opp:2,5" = 列 2・行 5。"opp:" だけで、既定に戻す）。自キャラを決めたあとの、相手のカーソルの動きを確かめる
        int col = -1, row = -1;
        g_testOpponent = std::sscanf(step.c_str() + 4, "%d,%d", &col, &row) == 2 && col >= 0 && col <= 2 && row >= 0 && row <= 7 ? col + row * 16 : -1;
        return;
    }
    if (step.compare(0, 4, "sel:") == 0)
    {
        // キャラクター選択での押下を、順に（o = 決定、l r u d = 方向）。例: "sel:ollo" = 1P を決定、左へ2つ、2P を決定
        std::lock_guard<std::mutex> lock(g_mutex);
        g_testSel = step.substr(4);
        return;
    }
    if (step == "success" || step == "fail")
    {
        // 表示だけを確かめる（判定は通さない）。success は、クリアの記録も付ける
        std::lock_guard<std::mutex> lock(g_mutex);
        if (step == "success") { if (g_sel < g_list.size()) { MarkClearedLocked(g_list[g_sel]); } SetStatusLocked(netplay::i18n::Tr("SUCCESS!"), 1, 240); }
        else { SetStatusLocked(netplay::i18n::Tr("Combo dropped - try again"), 2, 150); }
        return;
    }
    if (step == "reset") { g_testKey = 20; return; }
    if (step == "demo") { g_testKey = 21; return; }
    if (step == "prev" || step == "next") { g_testKey = step == "prev" ? 22 : 23; return; }   // 対戦中の、前へ / 次へ
    g_testKey = step == "up" ? 1 : step == "down" ? 2 : step == "left" ? 3 : step == "right" ? 4 : step == "ok" ? 5 : step == "no" ? 6 : step == "lb" ? 7 : step == "rb" ? 8 : 0;
}
}

bool Enabled()
{
#if defined(EFZ_COMBO_TRIAL)
    return true;
#else
    return false;
#endif
}

void OpenMenu()
{
    if (!Enabled()) { return; }
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadOnce();
    {
        // 表示が切のあいだは、対戦画面かどうかを見ていないので、ここで確かめ直す
        const Players p = ReadPlayers();
        if (p.ok != g_inBattle || (p.ok && g_listChar != p.name))
        {
            g_inBattle = p.ok;
            if (p.ok) { RebuildListLocked(p.name); }
        }
    }
    if (!g_inBattle)
    {
        // 対戦画面の外: ゲームのキャラクター選択へ。お題の一覧は、対戦画面に入ってから出す
        GoToSelectLocked();
        return;
    }
    OpenListLocked(g_listChar);
    // 開いたときに押していたボタン（タイルの決定）は、読み飛ばす
    g_menuPrev.up = g_menuPrev.down = g_menuPrev.left = g_menuPrev.right = g_menuPrev.ok = g_menuPrev.no = true;
    g_repeatDir = 0;
    g_menuOpen = true;
    mod::Log("combo_trial: list opened ('%s', %d trial(s))", g_listChar.c_str(), static_cast<int>(g_browse.size()));
}

void PressBack() { g_testKey = 6; }   // 一覧の「戻る」を、1 回押したことにする

bool MenuOpen()
{
    return g_menuOpen.load();
}

void CloseMenu()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_menuOpen.load()) { CloseMenuLocked(); mod::Log("combo_trial: list closed (menu key)"); }
}

bool ActiveInBattle()
{
    if (!g_visible.load()) { return false; }
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_inBattle;
}

std::string BattleCharacter()
{
    const Players p = ReadPlayers();
    if (!p.ok) { return ""; }
    return std::string(p.name, strnlen(p.name, sizeof(p.name)));
}

bool HudVisible()
{
    return g_visible.load() || g_menuOpen.load();
}

bool BlocksGameInput()
{
    if (g_menuOpen.load() || g_blockForReset.load()) { return true; }
    const ULONGLONG closed = g_menuClosedAt.load();
    return closed != 0 && GetTickCount64() - closed < 400;
}

bool SelectPending()
{
    return g_goSelect.load() && !g_menuOpen.load();
}

bool AwaitingBattle()
{
    return g_awaitBattle && !g_goSelect.load();
}

void SelectArrived()
{
    if (g_goSelect.exchange(false)) { mod::Log("combo_trial: on the character select; the list opens on the battle screen"); }
}

void SelectFailed(const char* why)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_goSelect.exchange(false)) { return; }
    mod::Log("combo_trial: could not go to the character select (%s)", why != nullptr ? why : "");
    CancelReselectLocked("could not go to the character select");
    g_awaitBattle = false;
    g_testPick = false;
    g_notice = netplay::i18n::Tr(why != nullptr ? why : "");
    g_noticeUntil = GetTickCount64() + 5000;
}

int TestOpponentCell()
{
    return g_testOpponent.load();
}

int OpponentCellForNumber(int number)
{
    return number >= 0 && number < 32 ? g_opponentCell[number].load() - 1 : -1;
}

AutoPick GetAutoPick()
{
    AutoPick r;
    const int v = g_autoPick.load();
    if (v < 0) { return r; }
    r.active = true;
    r.col = v & 0xF;
    r.row = (v >> 4) & 0xF;
    r.color = ((v >> 8) & 0xFF) - 1;
    r.opponentCell = ((v >> 16) & 0xFFF) - 1;
    return r;
}

bool TestPickPending()
{
    return g_testPick.load();
}

char TestSelectNext()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_testSel.empty()) { return 0; }
    const char ch = g_testSel[0];
    g_testSel.erase(0, 1);
    return ch;
}

std::string GlyphText()
{
    std::string all = commands::AllText();
    const std::wstring dir = ModDir();
    if (!Enabled()) { return all; }
    for (const auto& f : Pack().files) { if (f.first.compare(0, 7, "trials/") == 0 && all.size() + f.second.size() < 2u * 1024u * 1024u) { all += f.second; all += '\n'; } }
    if (dir.empty()) { return all; }
    for (const wchar_t* sub : {L"trials\\"})
    {
        WIN32_FIND_DATAW fd = {};
        const HANDLE find = FindFirstFileW((dir + sub + L"*.json").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) { continue; }
        int files = 0;
        do
        {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) { continue; }
            std::string text;
            if (ReadFileAll(dir + sub + fd.cFileName, &text) && all.size() + text.size() < 2u * 1024u * 1024u) { all += text; all += '\n'; }
        } while (FindNextFileW(find, &fd) && ++files < 300);
        FindClose(find);
    }
    return all;
}

bool GetHud(Hud* out)
{
    if (out == nullptr || !(g_visible.load() || g_menuOpen.load())) { return false; }
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) { return false; }
    Hud h;
    h.visible = true;
    char buf[200];
    if (g_menuOpen.load())
    {
        h.listOpen = true;
        h.listTitle = netplay::i18n::Tr("Combo Trial");
        h.tabs = {netplay::i18n::Tr("All"), LevelName(1), LevelName(2), LevelName(3)};
        h.tab = g_tab;
        h.reselectLabel = netplay::i18n::Tr("Character select");
        h.multiLabel = netplay::i18n::Tr("Multi Menu");
        h.endLabel = netplay::i18n::Tr("End the trial");
        h.stepsLabel = netplay::i18n::Tr("Steps");
        h.clearedLabel = netplay::i18n::Tr("Cleared");
        h.guide = FormatKeys(netplay::i18n::Tr("Arrows: select   L / R: difficulty   OK: start   Y / %s: demo   Cancel / Start: close"), KeyLabel(g_keyDemoName));
        h.character = DisplayName(g_browseChar);
        for (const RosterEntry& e : g_chars) { if (_stricmp(e.key.c_str(), g_browseChar.c_str()) == 0) { h.characterArt = e.art; break; } }
        int cleared = 0;
        for (const Trial& t : g_browse) { if (IsClearedLocked(t)) { ++cleared; } }
        if (!g_browse.empty())
        {
            std::snprintf(buf, sizeof(buf), netplay::i18n::Tr("Cleared %d / %d"), cleared, static_cast<int>(g_browse.size()));
            h.progress = buf;
        }
        if (g_browse.empty()) { h.emptyText = netplay::i18n::Tr("No trial for this character"); }
        else if (g_view.empty()) { h.emptyText = netplay::i18n::Tr("No trial in this difficulty yet"); }
        const bool sameChar = g_inBattle && _stricmp(g_listChar.c_str(), g_browseChar.c_str()) == 0;
        const std::string activeKey = (sameChar && g_sel < g_list.size()) ? ClearKey(g_list[g_sel]) : std::string();
        for (size_t i = 0; i < g_view.size(); ++i)
        {
            const size_t index = g_view[i];
            const Trial& t = g_browse[index];
            Hud::Item item;
            item.tag = TagIn(g_browse, index);
            item.level = t.level;
            item.title = t.title;
            item.cleared = IsClearedLocked(t);
            item.active = !activeKey.empty() && ClearKey(t) == activeKey;
            h.items.push_back(item);
        }
        h.listSel = (g_cursor < 0 || g_cursor > static_cast<int>(g_view.size()) + 2) ? 0 : g_cursor;
        if (h.listSel < static_cast<int>(g_view.size()))
        {
            const size_t index = g_view[static_cast<size_t>(h.listSel)];
            const Trial& t = g_browse[index];
            h.detailTag = TagIn(g_browse, index);
            h.detailLevel = t.level;
            h.detailTitle = t.title;
            h.detailNote = t.note;
            if (sameChar && !g_probeOn && g_testOpponent.load() < 0)
            {
                // いまの相手と違う相手のお題: 選ぶと、キャラクター選択をやり直すことを、先に知らせる
                const SelectCell* const have = FindSelectCellByName(g_oppName);
                const SelectCell* const want = OpponentOf(t);
                if (have != nullptr && want != nullptr && have != want)
                {
                    if (!h.detailNote.empty()) { h.detailNote += "\n"; }
                    h.detailNote += FormatKeys(netplay::i18n::Tr("Opponent: %s (OK redoes the character select to change the opponent)"), DisplayName(want->name));
                }
            }
            h.detailCleared = IsClearedLocked(t);
            h.detailSteps = RowsOf(t, -1);
            h.detailDemo = HasDemoLocked(t);
            h.demoLabel = h.detailDemo ? FormatKeys(netplay::i18n::Tr("Demo available (Y / %s)"), KeyLabel(g_keyDemoName)) : netplay::i18n::Tr("No demo yet");
        }
        *out = h;
        return true;
    }
    if (!g_inBattle)
    {
        // 対戦画面の外では、ふだんは何も出さない（タイトルやキャラ選択に、帯が残らないように）。対戦画面へ進めている間と、進められなかったときだけ、1行
        h.notice = true;
        if (g_autoPick.load() >= 0 && !g_reselectNotice.empty()) { h.title = g_reselectNotice; *out = h; return true; }   // 相手を替えるための、やり直しの間
        if (g_goSelect.load()) { h.title = netplay::i18n::Tr("Going to the character select..."); *out = h; return true; }
        if (g_awaitBattle && ScreenIndex() == 1) { h.title = netplay::i18n::Tr("Combo Trial: choose your character"); *out = h; return true; }
        if (!g_notice.empty() && GetTickCount64() < g_noticeUntil) { h.title = g_notice; *out = h; return true; }
        return false;
    }
    {
        // キーの案内: パッドのボタンは、いま効くものだけを出す（ゲームの入力に割り当ててあって、使わないボタンは、出さない）
        RefreshKeyPlan();
        // キーボードのキーも、同じ（ゲームの入力に割り当ててあるキーは、出さない。どちらも無い操作は、案内ごと出さない）
        const bool keySwitchOn = KeySwitchOn(), keyResetOn = KeyResetOn();
        std::string reset = keyResetOn ? KeyLabel(g_keyResetName) : std::string();
        if (PadResetOn()) { reset = reset.empty() ? std::string(g_padReset.label) : std::string(g_padReset.label) + " / " + reset; }
        std::string sw;
        if (PadSwitchOn())
        {
            std::string padLabel = g_padPrev.label;
            if (g_padNext.xinput != 0) { if (!padLabel.empty()) { padLabel += " / "; } padLabel += g_padNext.label; }
            if (keySwitchOn) { sw = FormatKeys(netplay::i18n::Tr("%s (%s / %s): previous / next"), padLabel, KeyLabel(g_keyPrevName), KeyLabel(g_keyNextName)); }
            else { sw = FormatKeys(netplay::i18n::Tr("%s: previous / next"), padLabel); }
        }
        else if (keySwitchOn) { sw = FormatKeys(netplay::i18n::Tr("%s / %s: previous / next"), KeyLabel(g_keyPrevName), KeyLabel(g_keyNextName)); }
        h.hint = TrainingOwnsStart() ? netplay::i18n::Tr("Back / F9: trial list") : netplay::i18n::Tr("Start / F9: trial list");
        if (!reset.empty()) { h.hint += "   " + FormatKeys(netplay::i18n::Tr("%s: reset"), reset); }
        if (!sw.empty()) { h.hint += "   " + sw; }
    }
    if (g_off.comboInfo)
    {
        // コンボの情報: 直前の1発・コンボの合計・これまでの最大 / 体力の前後 / 両者のゲージの増減（コンボの始まりから）
        const ComboInfo& ci = g_stats.Info();
        auto num = [&](const char* fmt, int v) { std::snprintf(buf, sizeof(buf), fmt, v); return std::string(buf); };
        auto rfs = [&](double v) { std::snprintf(buf, sizeof(buf), "%+.1f", v); return std::string(buf); };
        h.infoLive = ci.live;
        h.info.push_back({{netplay::i18n::Tr("Last hit"), num("%d", ci.lastDamage)}, {netplay::i18n::Tr("Combo"), num("%d", ci.damage)}, {netplay::i18n::Tr("Max"), num("%d", ci.maxDamage)}});
        if (ci.hpBefore >= 0)
        {
            std::snprintf(buf, sizeof(buf), "%d > %d", ci.hpBefore, ci.hpAfter);
            h.info.push_back({{"HP", buf}});   // ヒット数は、ゲームの表示（左上）にあるので、出さない
            if (ci.untech >= 0) { h.info.back().push_back({netplay::i18n::Tr("Untechable"), num("%d", ci.untech)}); }
            if (ci.correction >= 0.0) { std::snprintf(buf, sizeof(buf), "%.1f%%", ci.correction); h.info.back().push_back({netplay::i18n::Tr("Scaling"), buf}); }
        }
        if (ci.gauges)
        {
            h.info.push_back({{netplay::i18n::Tr("You"), ""}, {"SP", num("%+d", ci.sp[0])}, {"RF", rfs(ci.rf[0])}});
            h.info.push_back({{netplay::i18n::Tr("Opponent"), ""}, {"SP", num("%+d", ci.sp[1])}, {"RF", rfs(ci.rf[1])}});
        }
    }
    h.statusSeq = g_statusSeq;
    if (g_recorder.Recording())
    {
        h.title = "RECORDING";
        std::snprintf(buf, sizeof(buf), "Do a combo (%d hit(s))", g_recorder.HitsSoFar());
        h.status = buf;
        h.statusKind = 3;
        *out = h;
        return true;
    }
    if (g_list.empty())
    {
        h.title = netplay::i18n::Tr(!g_loadNote.empty() ? g_loadNote : std::string("No trial for this character"));
        *out = h;
        return true;
    }
    const Trial& t = g_list[g_sel];
    h.tag = TagIn(g_list, g_sel);
    h.level = t.level;
    h.title = t.title;
    h.cleared = IsClearedLocked(t);
    h.rows = RowsOf(t, g_judge.Succeeded() ? static_cast<int>(t.steps.size()) : g_judge.StepIndex());
    if (!g_status.empty()) { h.status = g_status; h.statusKind = g_statusKind; }
    else if (t.minDamage > 0) { std::snprintf(buf, sizeof(buf), netplay::i18n::Tr("Damage %d / %d"), g_judge.ComboDamage(), t.minDamage); h.status = buf; }
    *out = h;
    return true;
}
}
