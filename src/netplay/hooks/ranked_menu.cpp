#include "netplay/core/name_prompt.h"
#include "netplay/core/ranked_menu.h"
#include "trial/trial_runtime.h"
#include "trial/command_list.h"
#include "trial/trial_launch.h"
#include "netplay/core/chara_art.h"
#include "netplay/core/update_check.h"

#include "logger.h"
#include "netplay/core/constants.h"
#include "netplay/core/battle_log_menu.h"
#include "netplay/core/i18n.h"
#include "netplay/hooks/debug_overlay.h"
#include "netplay/hooks/internal/shared.h"
#include "netplay/core/ranked_match.h"
#include "netplay/core/key_ini.h"
#include "netplay/core/input_utils.h"
#include "netplay/core/options_keybinds.h"
#include "netplay/core/panel_hotkey.h"
#include "netplay/bridge/async_hosting.h"
#include "netplay/bridge/frontend_return.h"
#include "netplay/bridge/gameplay_exit_recovery.h"
#include "netplay/bridge/takeover_internal.h"
#include "netplay/hooks/menu_query.h"
#include "netplay/core/video_player.h"
#include "netplay/core/title_plate.h"
#include "ranked/auto_restart.h"
#include "mod_version.h"
#include "ranked/chat_phrases.h"
#include "ranked/between_sync.h"
#include "ranked/news.h"
#include "netplay/core/lobby_client.h"
#if EFZ_LOBBY_DEMO
#include "netplay/core/lobby_client.h"
#include "netplay/core/lobby_demo.h"
#endif
#include "ranked/exit_safe_thread.h"
#include "ranked/rank_api.h"
#include "ranked/rank_config.h"
#include "ranked/ranked_guard.h"
#include "ranked/netplay_hold.h"
#include "ranked/ranked_session.h"
#include "ranked/titles.h"
#include "ranked/udp_bridge.h"
#include "ranked/ws_client.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <urlmon.h>
#pragma comment(lib, "urlmon.lib")
#include <MinHook.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <chrono>
#include <cstdio>
#include <memory>
#include <map>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <thread>
#include "ranked/custom_invite.h"
#include "ranked/friends.h"
#include "ranked/origin_return.h"
#include "netplay/hooks/origin_return.h"
#include <vector>

namespace netplay::ranked_menu
{
using netplay::menu::NetplayMenuAction;
using netplay::menu::NetplayMenuEntry;
using netplay::menu::NetplayMenuId;
using netplay::menu::NetplayMenuSpec;
using netplay::menu::NetplayObRow;
using netplay::menu::RowToIndex;

namespace
{
constexpr std::array<NetplayMenuEntry, 5> kEntries = {{
    {NetplayMenuAction::RankedInfo0,        RowToIndex(NetplayObRow::Blank), "RANKED_YOU"},
    {NetplayMenuAction::RankedInfo1,        RowToIndex(NetplayObRow::Blank), "RANKED_STATUS"},
    {NetplayMenuAction::RankedSearchRanked, RowToIndex(NetplayObRow::Blank), "RANKED_SEARCH_RANKED"},
    {NetplayMenuAction::RankedSearchFree,   RowToIndex(NetplayObRow::Blank), "RANKED_SEARCH_FREE"},
    {NetplayMenuAction::BackToMain,         RowToIndex(NetplayObRow::Blank), "BACK"},
}};

const NetplayMenuSpec kSpec = {
    NetplayMenuId::Ranked, I18N_KEY("RANKED"), kEntries.data(), static_cast<int>(kEntries.size()), 0};

enum class Phase { Idle, Loading, Ready, Failed };

struct Snapshot
{
    Phase phase = Phase::Idle;
    bool registered = false;
    bool haveMe = false;
    ranked::ServerStats stats;
    std::vector<ranked::LeaderRow> top;
    ranked::Profile me;
    ranked::ProfileDetail detail;   // 戦績・直近の対戦（プロフィールのタブ）
    bool haveDetail = false;
    std::vector<ranked::LeaderRow> leaders;   // ランキング（上位50）
    bool haveLeaders = false;
    std::vector<ranked::LeaderRow> players;   // 登録済みの全プレイヤー（オンラインが先、上位50）
    bool havePlayers = false;
    std::vector<ranked::ReplayRow> replays;   // 自分のリプレイがある対戦
    bool haveReplays = false;
    std::string error;
};

std::mutex g_mutex;
Snapshot g_snap;
std::atomic<unsigned> g_generation{0};   // 古い取得の結果を、捨てるための番号

// ---- 探す・承諾する（段階3）。つなぐのは、「探す」を押したときだけ。ページを開いただけでは、つながない
// （同じアカウントで Concerto 版が動いていると、後から来た方が、前の接続を追い出すため）。
// 段階3 は、本番では、まだ探せない（成立しても、接続・対戦を、まだ作っていないため）。開発サーバー（EFZ_RANK_ENV=dev）だけ。
ranked::RankClient* g_client = nullptr;     // 終了時に、スレッドの後始末で固まらないよう、あえて解放しない
ranked::Session g_session;
bool g_wantRanked = false;                  // スイッチの設定。探し始めるのは、画面を出たとき
bool g_wantFree = false;
bool g_autoAccept = true;                   // 成立したら、確認せずに承諾する（既定は、承諾する。設定画面の「対戦相手確認」で、確認するように変えられる）
bool g_uploadReplays = false;               // リプレイの送信に同意する（探すたびに、サーバーへ申告する。両者が同意した試合だけ、サーバーに残る）
bool g_returnTraining = true;                // トレーニング中に対戦が決まったら、終わったあと、元のトレーニングへ戻す
bool g_searchConsent = false;               // いま探している（queue.join した）ときに申告した同意
bool g_settingsLoaded = false;
std::atomic<bool> g_exitRecoveryPending{false};   // 試合が終わった: 画面を戻す復帰を、ゲームの更新が終わった直後に始める
int g_exitRecoveryTries = 0;
uint64_t g_nextResearchMs = 0;              // 探し直す、いちばん早い時刻（拒否や中断が続いても、サーバーに連打しない）
bool g_cameFromNetplayMenu = false;         // 成立したとき、NETPLAY メニューにいた（試合のあと、そこへ戻る）。そうでなければ、タイトル
std::atomic<bool> g_leaveRequested{false};
std::atomic<bool> g_frozenPump{false};       // ゲームの更新を止めている間の、mod 自身による入力の読み取り中            // リザルト画面で、「対戦をやめる」を、自分で押した（押すまでは、対戦が終わっても、画面を残す）
uint64_t g_offerFoundMs = 0;                // いまの成立が届いた時刻（自動承諾の知らせを、短すぎないように出す）
std::string g_autoAcceptedMatch;            // 自動承諾を送った成立（同じ成立に、2回送らない）

std::string g_charKey;                       // 「キャラクター」タブで選んだキャラ（chara_art の key。空 = 選んでいない）
int g_charCursor = 0;                       // そのタブの、カーソルの位置（アイコンの番号）
bool g_charCleared = false;                 // 自分で「選ばない」にした（保存は "none"）。初期値を、もう入れない
bool g_charDefaultDone = false;             // 使用率が一番高いキャラを、初期値に入れる判断は、1回だけ

// サーバーの戦績のキャラ名（Akane / NayukiA / NayukiS など）→ chara_art の key。分からなければ空
std::string CharKeyFromServerName(const std::string& n)
{
    auto low = [](std::string t) { for (char& ch : t) { if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch - 'A' + 'a'); } } return t; };
    const std::string l = low(n);
    if (l == "nayukia") { return "nayuki_awake"; }
    if (l == "nayukis") { return "nayuki_sleepy"; }
    for (int i = 0; i < netplay::chara_art::Count(); ++i)
    {
        const netplay::chara_art::Entry& e = netplay::chara_art::Get(i);
        if (l == low(e.key) || l == low(e.name)) { return e.key; }
    }
    return std::string();
}

void SaveSettings()
{
    if (!ranked::SaveModSettings(g_autoAccept, g_uploadReplays, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv(), (g_charKey.empty() && g_charCleared) ? std::string("none") : g_charKey, g_returnTraining))
    {
        mod::Log("ranked_menu: could not save the settings");
    }
}

std::string WantMode()
{
    return (g_wantRanked && g_wantFree) ? "both" : g_wantRanked ? "ranked" : g_wantFree ? "free" : std::string();
}

void SetWantFromMode(const std::string& m)
{
    g_wantRanked = (m == "ranked" || m == "both");
    g_wantFree = (m == "free" || m == "both");
}

// リザルトに「探索もやめる」を出すか: 対戦のあと、探し直すことになっている（スイッチが ON）とき
bool CanStopSearchLocked() { return std::getenv("EFZ_PREVIEW_BETWEEN") != nullptr || !WantMode().empty(); }
std::string g_pendingMode;                  // つながったら、すぐ探す（"ranked" / "free"）
std::string g_serverUrl;
std::string g_onlineText;               // g_mutex で守る。空 = 不明
std::string g_token;                        // 取り扱い注意（表示・記録しない）
bool g_queueAllowed = false;
bool g_configChecked = false;
std::string g_sessionMessage;               // 画面に出す、案内（探せない理由など）
std::string g_playerName;
std::atomic<bool> g_registerBusy{false};   // the name window is open, or the registration is running
// 未登録のときの表示: 窓を出して登録中なら「登録中」、取り消したあとなら「名前を入れてください」
inline const char* RegisterHint() { return g_registerBusy.load() ? "REGISTERING..." : "ENTER YOUR NAME TO REGISTER"; }
std::string g_udpHost;
int g_udpPort = 0;
ranked::UdpBridge* g_bridge = nullptr;      // 探し始めてから、対戦が終わるまで。観測したアドレスと、中継を、同じソケットで使う
std::atomic<int> g_endpointState{0};        // 0: なし / 1: 取得中 / 2: 取得できた / 3: 取得できなかった
ranked::ExitSafeThread g_bridgeThread;                 // アドレスの取得（破棄の前に、必ず、待つ）
bool g_pageOpen = false;
// どの画面からでも開ける設定パネル（F4）。ページ（NETPLAY の RANKED）とは別に、画面の上に重ねて出す。
bool g_panelOpen = false;
// 同じアカウントは、サーバーに、1本の接続しか持てない（後からつないだ方が勝ち。古い方は、4001 で切られる）。
// ランチャー（Concerto）と、同時に使っても、お互いの探索を壊さないための印: 4001 で切られたら、自分から、つなぎ直さない
std::atomic<bool> g_yielded{false};
std::atomic<bool> g_yieldedBadToken{false};   // g_yielded の理由が、トークンの無効（4003 / 4004 / 401）のとき。config.json のトークンが替わったら、つなぎ直す

// ランチャー（ConcertoRank）から起動したゲームか。ランチャーは、起動する EFZ に、環境変数 EFZ_RANK_LAUNCHER=1 を渡す。
// その場合、通信（探索・サーバー接続・チャット）の主は、ランチャー。mod は、自分では、つながない（ゲームを単体で起動したときだけ、mod が主）。
bool LauncherOwned()
{
    static const bool s_owned = []() {
        char buf[8] = {};
        const DWORD n = GetEnvironmentVariableA("EFZ_RANK_LAUNCHER", buf, static_cast<DWORD>(sizeof(buf)));
        return n > 0 && n < sizeof(buf) && buf[0] != '0';
    }();
    return s_owned;
}
std::atomic<bool> g_registerPromptPending{false};   // RANKED / FREE MATCH を押した。設定が読めたとき、未登録なら、名前の入力窓を出す
int g_panelSel = 0;                         // 0: Ranked Match / 1: Free Match / 2: Auto Accept / 3: Upload Replays / 4: Return to Training
std::string g_panelHotkey = netplay::panel_hotkey::kDefault;   // 設定パネルを開くキー（efz_rank_mod.ini の [RankedPanel] Hotkey）
ULONGLONG g_nextHotkeyLoadMs = 0;
// コントローラーのタブ（KEY.ini の編集）
netplay::key_ini::KeyConfig g_keyCfg;                          // いまの KEY.ini
netplay::key_ini::PadMap g_padMap, g_padMapOpened;               // パッドの割り当て（キーボード = KEY.ini と、同時に使える、2つ目の層）
netplay::key_ini::KeyConfig g_keyCfgOpened;                    // 画面を開いたときの KEY.ini（「元に戻す」用）
bool g_keyCfgLoaded = false, g_keyCfgOk = false;
int g_ctrlPlayer = 0;                                          // 0: 1P / 1: 2P
int g_ctrlMenuSel = 0;                                         // 左のメニュー: 0 プレイヤー / 1 設定変更 / 2 元に戻す
bool g_chatPicker = false;                                     // チャットの画面: 定型文の箱を開いている（閉じていると、メッセージ一覧だけ）
bool g_chatOnly = false;                                       // チャットの画面（F8）。設定のタブではなく、チャットだけの画面
std::string g_chatHotkey = "DIK_F8";
std::string g_multiHotkey = "DIK_F7";
bool g_dumpInput = false;       // [Debug] DumpInput=1
bool g_previewOffer = false;   // [Debug] PreviewOffer=1: 見本の「対戦相手が見つかりました」を出す（画面の確認用。対戦は成立しない）
bool g_pMulti = false;
std::atomic<int> g_trialWantsTile{-1};        // そのとき、カーソルを置くタイル（-1 = 先頭）
std::atomic<bool> g_trialWantsMulti{false};   // コンボトライアルの一覧から、マルチメニューを開く依頼
int g_multi = 0;       // 0: 設定パネル / 1: マルチメニュー（タイル） / 2: プロフィール（右に重ねる） / 3: EFZ Network（カード） / 4: ランキング・リプレイ（全画面）
int g_multiSel = 0;
// お知らせ（マルチメニューの最後のタイル）。取得と既読の扱いは、PumpNewsLocked のところに
constexpr const char* kNewsDocId = "1TadDo1r07esPq78uovZS-tq_rz2gY6EQBAUml8m-XG0";
ranked::NewsDoc g_news;                 // いま出せる内容（g_mutex で守る）
uint64_t g_newsReadHash = 0;            // 最後に開いたときの指紋
bool g_newsLocalLoaded = false;         // 写しと既読の記録を、読み込んだか（起動ごとに1回）
bool g_newsFetchOn = true;
bool g_newsFailed = false;              // 最後の取得が失敗した（写しも無いときに、その旨を出す）
std::atomic<bool> g_newsBusy{false};
uint64_t g_newsAtMs = 0;
int g_newsScroll = 0;
std::atomic<int> g_newsScrollMax{0};
int NewsTileIndex() { return trial::runtime::Enabled() ? 6 : 5; }   // お知らせは、いつも最後のタイル
// 自分に付いた称号のお知らせ（対戦の結果で届く。news\\titles.txt に、1行ずつ「時刻<TAB>称号のid」で残す）。新しい順に出す
struct TitleNewsEntry { long long ts = 0; std::string id; };
std::vector<TitleNewsEntry> g_titleNews;
long long g_titleNewsReadTs = 0;                    // ここまでの時刻のものは、読んだ（news\\titles_read.txt）
constexpr size_t kTitleNewsMax = 30;
bool TitleNewsUnreadLocked() { for (const TitleNewsEntry& e : g_titleNews) { if (e.ts > g_titleNewsReadTs) { return true; } } return false; }
bool NewsUnreadLocked() { return (g_news.hash != 0 && g_news.hash != g_newsReadHash) || TitleNewsUnreadLocked(); }
// お知らせに出す、称号の名前。〇〇や年数が付く称号は、中身が分からないので、「〇〇」のまま出す
std::string TitleNewsName(const std::string& id)
{
    const bool jp = netplay::i18n::IsTranslationActive();
    if (const auto cat = ranked::GetTitleCatalog())
    {
        const auto it = cat->titles.find(id);
        if (it != cat->titles.end())
        {
            const ranked::TitleName& t = it->second;
            const char* jaPh = t.param == "years" ? "\xE3\x80\x87" : "\xE3\x80\x87\xE3\x80\x87";   // 〇 / 〇〇
            const char* enPh = t.param == "years" ? "N" : "(character)";
            const std::string en = ranked::FillParam(t.en.empty() ? t.ja : t.en, enPh);
            if (jp && !t.ja.empty())
            {
                const std::string ja = ranked::FillParam(t.ja, jaPh);
                if (netplay::debug_overlay::SettingsFontHasText(ja)) { return ja; }
            }
            return en;
        }
    }
    std::string en = ranked::TitleEnglish(id);
    if (en.empty()) { return id; }
    const size_t at = en.find("%s");
    if (at != std::string::npos) { en.replace(at, 2, "(character)"); }
    const size_t atD = en.find("%d");
    if (atD != std::string::npos) { en.replace(atD, 2, "N"); }
    return en;
}
std::string TitleNewsTime(long long ts)
{
    const time_t t = static_cast<time_t>(ts);
    tm lt = {};
    if (localtime_s(&lt, &t) != 0) { return std::string(); }
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%02d/%02d %02d:%02d", lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
    return buf;
}
int g_titleBackIdx = 0, g_titleBackParam = 0;
bool g_titleEditing = false, g_titleSkipOk = false;   // 称号は、決定で「変更モード」に入ってから、左右で選ぶ（誤操作で、称号が動かないように）
int g_titleRow = 0, g_titleIdx = 0, g_titleParam = 0;   // プロフィール画面の称号の切り替え: 行 / 選んだ称号 / その〇〇（キャラ・年数）
bool g_titleInit = false;
std::string g_titleNote;
uint64_t g_titleNoteUntilMs = 0;
std::atomic<bool> g_titleBusy{false};
std::atomic<uint64_t> g_lastFetchMs{0};
int g_subSel = 0;      // ランキング・リプレイの全画面: 選んでいる行
constexpr size_t kListMax = 500;   // ランキング・プレイヤー一覧で、出す人数の上限
int g_subCount = 0;    // その行の数（画面を作るときに更新する）
bool g_fromMulti = false;   // チャット・バトル設定を、マルチメニューのタイルから開いた: 戻るで、マルチメニューへ戻る（閉じない）
int g_netSel = 0;      // EFZ Network の中で選んだカード（0: ランキング / 1: リプレイ / 2: プレイヤー / 3: フレンド）
bool g_pChat = false;
int g_chatCat = 0;                                             // チャットのタブ: 左で選んでいる分類
int g_chatItem = -1;                                           // 右の定型文の一覧にいるとき（0〜）。分類にいるときは -1
bool g_chatHistoryAsked = false;                               // このパネルを開いてから、履歴を頼んだか
std::string g_chatNote;                                        // 「送りました」「つながっていません」
uint64_t g_chatNoteUntilMs = 0;
uint64_t g_chatLastSendMs = 0;
int64_t g_chatLastShownId = 0;                                 // 左上に出した、いちばん新しい受信（同じものを二度出さない）
int g_ctrlListSel = -1;                                        // 右の一覧（0-7）にいるとき。メニューにいるときは -1
bool g_pBackPad = false, g_pStartPad = false;               // 割り当て待ちの間の、パッドの Back・Start の、前のフレーム（押した瞬間だけ拾う）
uint64_t g_ctrlIgnoreUntilMs = 0;                              // 「設定変更」: 1つ割り当てたあと、しばらくは、次の入力を受けない（押しっぱなし・連打を、次の項目に入れない）
netplay::key_ini::Binding g_ctrlLastBind;                      // 直前に割り当てたもの（同じものが続けて来ても、次の項目には入れない）
bool g_ctrlAuto = false;                                       // 「設定変更」: 上・下・左・右・弱・中・強・SP を、順に、続けて割り当てている（SF6 と同じ）
bool g_ctrlCapturing = false;                                  // 一覧の1行に、次に押したものを割り当てる待ち
netplay::key_ini::CaptureState g_ctrlCap;
std::string g_ctrlNote;
uint64_t g_ctrlNoteUntilMs = 0;
bool g_pBackspace = false;
int g_panelTab = 0;                         // 0: Matchmaking / 1: Controller / 2: Player Profile / 3: Ranking / 4: Replays
bool g_panelFocusBack = false;              // 「戻る」にカーソルがある（決定で閉じる。キャンセルでも閉じる）
bool g_panelFocusTabs = false;              // タブの行にカーソルがある（コントローラーでも、タブを切り替えられるように）
bool g_pTab = false, g_pPgUp = false, g_pPgDn = false;
std::atomic<bool> g_dialogUp{false};     // 成立の帯・確認のダイアログが出ている（Esc でゲームが終わらないように、Esc を受け止める）
std::atomic<bool> g_escDialog{false};   // そのダイアログに、Esc が押された（キャンセルとして扱う）
std::atomic<bool> g_escRequested{false};   // 設定パネルで Esc が押された（窓のメッセージから、控える。閉じるのは、次の BackgroundTick）
bool g_pF4 = false, g_pUp = false, g_pDown = false, g_pLeft = false, g_pRight = false, g_pOk = false, g_pNo = false, g_pMove = false;
std::string g_localNotice;                  // 探せなかった理由などを、画面の上に、少しの間だけ出す
uint64_t g_localNoticeUntilMs = 0;
ranked::PauseNotice g_pauseNotice;          // サーバーが探索を休ませた知らせ（queue.paused）
ranked::UdpAddr g_endpoint;
uint64_t g_lastKeepaliveMs = 0;
std::atomic<bool> g_hasDialog{false};
std::atomic<bool> g_inputBlocked{false};
std::atomic<uint64_t> g_blockHoldUntilMs{0};   // ダイアログが閉じたあとも、少しの間、キーを止める（押しっぱなしが、下の画面に届かないように）
DialogInfo g_dialog;
std::string g_lastNotice;
uint64_t g_noticeUntilMs = 0;
bool g_f2Down = false;
bool g_tabDownDlg = false;
ranked::OfferGate g_offerGate;  // 成立を知らせる細い帯 → 確認のダイアログ → 参加する／やめる（成立ごとに、帯に戻す）
ranked::WaitGate g_waitGate;    // 承諾したあと、相手を待つ間の取り消し（自動承諾は、Esc だけ）
ranked::EscGuard g_escGuard;    // 帯・窓が消えた直後の Esc も、ゲームに渡さない（窓のメッセージの側）
ranked::SpectatorEsc g_spectatorEsc;   // 観戦をやめる Esc の見張り（別のスレッドから読む）
ranked::NetplayEsc g_netplayEsc;   // 同じ（NETPLAY の画面が、自分で読む側）
ranked::EscKey g_escKey;        // 同じ（ゲームのキーボードの読み取りの側。ゲームを終了させるのは、こちら）
void FilterGameEsc(uint8_t* keys);
uint64_t NowMs();
bool FilterNetplayEsc(bool physical);
void EscSeen() { const uint64_t now = NowMs(); g_escGuard.Seen(now); g_escKey.Seen(now); g_netplayEsc.Seen(now); }
bool g_waitIgnoredLogged = false;
bool g_previewOpened = false;   // 見本（PreviewOffer）の、同じ状態
ranked::ToggleKey g_dialogToggle;
ranked::LeaveBox g_leaveBox;             // 相手がランチャーのカスタムマッチ: キャラ選択の画面の「対戦をやめる」
bool g_leaveBoxAvailable = false;
uint64_t g_leaveQuitMs = 0;              // 「やめる」を選んだ時刻（0 = 選んでいない）
const bool g_previewLeave = std::getenv("EFZ_PREVIEW_LEAVE") != nullptr;   // 見本: 対戦していなくても、キャラ選択の画面に出す
uint8_t ReadScreenIndex();
int g_dialogSel = 0;
// [Debug] 見本のリザルト画面（画面の確認用。対戦は無い）。値: 1 = 2人とも選択中、2 = 相手は「続ける」、3 = 相手は「やめる」、4 = 自分が「続ける」を選んで、待っている
const bool g_previewTopRanks = std::getenv("EFZ_PREVIEW_TOP_RANKS") != nullptr;   // 見本の段位を、上位の段位にする（画像の確認用。続ける／やめるの見本は、リザルト画面でなくても出す）
const int g_previewBetween = std::getenv("EFZ_PREVIEW_BETWEEN") != nullptr ? std::atoi(std::getenv("EFZ_PREVIEW_BETWEEN")) : 0;
// 試験用: 見本のカードが出て 1.5 秒たったら、ゲームの更新を止める（相手が居なくなって画面を残している状態の、入力と描画を、1台で確かめる）。
const int g_previewFreeze = std::getenv("EFZ_PREVIEW_FREEZE") != nullptr ? std::atoi(std::getenv("EFZ_PREVIEW_FREEZE")) : 0;
int g_betweenSel = 0;            // リザルトの選択: 0 = 続ける、1 = 対戦をやめる、2 = 対戦をやめて、探索もやめる（「やめる」だけのカードでは、0 も 1 と同じ）
bool g_stopSearchPressed = false; // 「探索もやめる」を押した（対戦の後始末が済むまで）
std::string g_betweenMe;         // 自分の表示名（画面を出している間だけ持つ。毎フレーム、設定を読まない）
uint64_t g_betweenShownMs = 0;   // この画面が出た時刻（出た直後の押しっぱなしで、答えてしまわない）
std::string g_dialogMatchId;

uint64_t NowMs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void EnsureBridgeLocked();
bool InviteBusyLocked();   // 後ろで定義

// アドレスの取得が終わったら（または、取れないと分かったら）、保留していた「探す」を出す。g_mutex を持って呼ぶこと。
std::atomic<bool> g_restartHold{false};     // 新しい版の取り込みが済んでいて、いま再起動できる: 古い版のまま探し始めない（MaybeRestartForUpdate が決める）

std::vector<std::string> PauseTextLocked(ranked::PauseText kind)
{
    return ranked::PauseLines(g_session.Pause(), NowMs(), kind, [](const char* t) { return std::string(netplay::i18n::Tr(t)); });
}

// 探索のスイッチを、両方 OFF にして、保留している探し直しも、やめる
void TurnSearchOffLocked()
{
    g_wantRanked = false;
    g_wantFree = false;
    g_pendingMode.clear();
}

// サーバーが探索を休ませている間に、探そうとした: OFF に戻して、残り時間を知らせる。休止中でなければ false
bool RefuseWhilePausedLocked(const char* from)
{
    if (!g_session.Pause().Active(NowMs())) { return false; }
    TurnSearchOffLocked();
    if (!g_panelOpen) { g_pauseNotice.Show(ranked::PauseText::Still); }   // 対戦設定の画面では、画面の中の行で知らせる
    mod::Log("ranked_menu: search is paused by the server (%d min left) - not searching (%s)", g_session.Pause().MinutesLeft(NowMs()), from);
    return true;
}

ranked::NetplayHold g_netplayHold;   // NETPLAY 側の対戦（ロビー・HOST / JOIN・観戦など）の間は、探索を休む

void TrySearchLocked()
{
    if (g_netplayHold.Holding()) { return; }   // 終わったら、保留しているモード（g_pendingMode）で探し直す
    if (g_pendingMode.empty() || g_session.View(NowMs()).phase != ranked::SessionPhase::Connected) { return; }
    if (g_restartHold.load()) { return; }   // 再起動のあとに、新しい版で探す
    if (InviteBusyLocked()) { return; }     // 招待の返事を待っている・返事をするところ: 終わったら、保留しているモードで探し直す
    // 設定（6）・リプレイ選択（8）の画面では、探さない（成立しても、この2つの画面からは NETPLAY メニューへ戻れず、相手を待たせて中断になる）。
    // 画面を出ると、保留しているモード（g_pendingMode）で、探し直す。
    if (ranked::LeaveScreenStuck(static_cast<int>(netplay::bridge::frontend_return::CaptureFrontendContext().rawScreen))) { return; }
    // どの経路から来ても、橋（UDP）が無いまま探索を出さない。橋が無いまま探すと、成立したとき、橋が無くて中断される（no_bridge_or_endpoint）。
    // 試合の終了・中断のあと橋は壊してあるので、窓の開け閉めなど、BackgroundTick 以外の経路で探し直すと、ここに来る。
    if (g_bridge == nullptr)
    {
        mod::Log("ranked_menu: search requested without a bridge - creating one first");
        EnsureBridgeLocked();
    }
    const int es = g_endpointState.load();
    if (es == 1) { return; }   // 取得中
    if (es == 2) { g_session.SetEndpoint(g_endpoint.host, g_endpoint.port); }
    else { g_session.SetEndpoint(std::string(), 0); }
    g_nextResearchMs = NowMs() + 3000;
    g_session.SetReplayConsent(g_uploadReplays);
    g_searchConsent = g_uploadReplays;
    g_session.Search(g_pendingMode, NowMs());
    g_pendingMode.clear();
}

void DestroyBridgeLocked()
{
    if (g_bridge != nullptr) { g_bridge->Cancel(); }
    if (g_bridgeThread.joinable()) { g_bridgeThread.join(); }
    if (g_bridge != nullptr)
    {
        g_bridge->Close();
        delete g_bridge;
        g_bridge = nullptr;
    }
    g_endpointState = 0;
}

void EnsureBridgeLocked()
{
    if (g_bridge != nullptr) { return; }
    g_bridge = new ranked::UdpBridge();
    g_endpointState = 1;
    g_lastKeepaliveMs = NowMs();
    ranked::UdpBridge* b = g_bridge;
    const ranked::UdpAddr server{g_udpHost, static_cast<uint16_t>(g_udpPort)};
    g_bridgeThread = std::thread([b, server]()
    {
        std::string err;
        ranked::UdpAddr ep;
        const bool ok = b->StartRemote(&err) && b->Discover(server, 4000, &ep);
        if (ok) { g_endpoint = ep; }
        g_endpointState = ok ? 2 : 3;
        mod::Log("ranked_menu: endpoint discovery %s%s%s", ok ? "ok" : "failed", ok ? "" : " - ", ok ? "" : b->DescribeStats().c_str());
    });
}

// 成立 → 接続 → 対戦の進行。g_mutex を持って呼ぶこと。
// 診断: ゲームシステムのブロック（0x0079010C が指す先）の、起動直後との差分を記録する。トレーニングなどから戻ったあとに、
// 対戦の画面の動きがおかしい原因（トレーニング用の状態が残る箇所）を探すため。
constexpr size_t kGsDumpSize = 6144;
uint8_t g_gsBoot[kGsDumpSize] = {};
bool g_gsBootValid = false;

bool CaptureGameSystem(uint8_t* out)
{
    __try
    {
        const uintptr_t gs = *reinterpret_cast<const volatile uintptr_t*>(0x0079010C);
        if (gs == 0) { return false; }
        const volatile uint8_t* const src = reinterpret_cast<const volatile uint8_t*>(gs);
        for (size_t i = 0; i < kGsDumpSize; ++i) { out[i] = src[i]; }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void SnapshotGameSystemBootOnce()
{
    if (g_gsBootValid) { return; }
    if (CaptureGameSystem(g_gsBoot)) { g_gsBootValid = true; mod::Log("ranked_menu: gamesystem boot snapshot taken"); }
}

void LogGameSystemDiff(const char* tag)
{
    if (!g_gsBootValid) { mod::Log("ranked_menu: gamesystem diff (%s): no boot snapshot", tag); return; }
    static uint8_t now[kGsDumpSize];
    if (!CaptureGameSystem(now)) { mod::Log("ranked_menu: gamesystem diff (%s): read failed", tag); return; }
    int n = 0, total = 0;
    for (size_t i = 0; i < kGsDumpSize; ++i)
    {
        if (now[i] == g_gsBoot[i]) { continue; }
        ++total;
        if (n < 150)
        {
            ++n;
            mod::Log("ranked_menu: gamesystem diff (%s) +0x%04X %02X -> %02X", tag, static_cast<unsigned>(i), static_cast<unsigned>(g_gsBoot[i]), static_cast<unsigned>(now[i]));
        }
    }
    mod::Log("ranked_menu: gamesystem diff (%s): %d bytes differ from boot (%d shown)", tag, total, n);
}

// 成立したのが、タイトル・NETPLAY メニュー以外（トレーニングの最中など）のとき:
// 握手（遅延設定の画面）は NETPLAY メニューの中にしか無いので、まず、そこまで画面を戻してから始める。
bool g_haveDeferredBegin = false;
bool g_matchBegun = false;   // ranked_match::Begin を呼んだ（終わりの処理で下ろす）。中断のとき、Active() は、すでに偽なので、これで、ゲームが対戦の画面にいるかを見る
netplay::ranked_match::Params g_deferredParams;
DWORD g_deferredSinceMs = 0;
unsigned g_deferredStartRaw = 255;   // 後回しにしたときの、ゲームの画面番号（放棄したときのログ用）
DWORD g_deferredLastLogMs = 0;
// 試合が見つかってから、握手が始まるまで（承諾待ち・開始・ゲーム画面から戻る間）は、コンボトライアルを動かさない。
// 動かすと、戻り（タイトルへ）と競合して、NETPLAY メニューにもタイトルにも着けないことがある（leave_game_screen_timeout）。
std::atomic<bool> g_matchBusy{false};
DWORD g_startWaitSinceMs = 0;   // 成立を受けたとき、自分の宛先を取得中だったので待ち始めた時刻（0: 待っていない）

ranked::NetplaySession NetplaySessionNow()
{
    namespace br = netplay::bridge;
    const br::NetbridgeStatus st = br::GetStatus();
    ranked::NetplaySession s;
    s.phase = st.phase;
    s.hostRole = st.role == static_cast<int>(br::NetbridgeRole::Host);
    s.hostWaiting = br::async_host::GetState() == br::async_host::State::Hosting;
    s.lobbyChallenge = br::async_host::Origin() == br::async_host::HostOrigin::LobbyChallenge;
    s.ranked = br::IsRankedSession();
    return s;
}

// ---- カスタムマッチの招待（プロフィールから申し込む・申し込まれる） ----
struct InviteAsk { bool on = false; std::string id, name; uint64_t sinceMs = 0; };   // 申し込みを押した。接続と自分の宛先の取得を待って送る
InviteAsk g_inviteAsk;
std::string g_inviteMsg;              // 始まらなかった理由（閉じるまで出す。自動で消える）
uint64_t g_inviteMsgUntilMs = 0;
std::string g_inviteToast;            // 相手が取り消した: 下の帯で知らせるだけ
uint64_t g_inviteToastUntilMs = 0;
int g_inviteSel = 1;                  // 届いた申し込み: 0 = 受ける、1 = 断る
bool g_inviteAcceptWait = false;      // 受けた。自分の宛先の取得が終わったら返事を送る
ranked::OfferGate g_inviteGate;
ranked::InviteScreening g_inviteScreening;   // 届いた申し込みを、フレンドの一覧で確かめている（決まるまで、何も出さない）
bool g_inviteShown = false;            // 届いた申し込みを、画面に出した

std::string InviteText(const char* key, const std::string& name)
{
    std::string t = netplay::i18n::Tr(key);
    const size_t at = t.find("%s");
    return at == std::string::npos ? t : t.replace(at, 2, name);
}

// 招待のやり取りの途中（接続を閉じない・探索を出さない・再起動しない）
bool InviteBusyLocked()
{
    return g_inviteAsk.on || g_session.View(NowMs()).invite.state != ranked::InviteState::None;
}

// 画面から見た、招待の状態。届いた申し込みは、出すと決まるまで、無いものとして扱う
ranked::InviteView InviteShownLocked()
{
    ranked::InviteView iv = g_session.View(NowMs()).invite;
    return iv.state == ranked::InviteState::Incoming && !g_inviteShown ? ranked::InviteView() : iv;
}

// 招待の窓（返事待ち・届いた申し込み・結果）を出すか。ランク・フリーの成立や対戦が先
bool InviteUiLocked()
{
    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    if (ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing
        || netplay::ranked_match::Active()) { return false; }
    return g_inviteAsk.on || InviteShownLocked().state != ranked::InviteState::None || !g_inviteMsg.empty();
}

void ShowInviteMessageLocked(const std::string& text)
{
    g_inviteMsg = text;
    g_inviteMsgUntilMs = NowMs() + 8000;
    g_inviteGate.Reset(NowMs());
    g_inviteGate.OpenNow(NowMs());
}

// NETPLAY 側の対戦が始まったら、探索をやめる。終わって落ち着いたら、同じモードで探し直す。スイッチ（g_want*）は変えない。
// 自動承諾・確認の表示・開始より前（届いた知らせを読んだ直後）に呼ぶこと。
void UpdateNetplayHoldLocked()
{
    namespace br = netplay::bridge;
    using Act = ranked::NetplayHold::Act;
    const br::NetbridgeStatus st = br::GetStatus();
    const ranked::NetplaySession s = NetplaySessionNow();
    const bool returning = g_exitRecoveryPending.load() || br::recovery::IsGameplayExitRecoveryInProgress()
        || br::recovery::HasPendingGameplayExitMenuEntry() || br::frontend_return::IsReturningToFrontend();
    const ranked::SessionView v = g_session.View(NowMs());
    const Act act = g_netplayHold.Update(NowMs(), s, v.phase, g_haveDeferredBegin || netplay::ranked_match::Active(), returning);
    switch (act)
    {
    case Act::None:
        return;
    case Act::LeaveQueue:
        g_pendingMode = v.phase == ranked::SessionPhase::Queued ? v.searchMode : WantMode();
        g_session.LeaveQueue();
        mod::Log("ranked_menu: a NETPLAY session is on (phase=%d role=%d challenge=%d) - pausing the search (%s)", st.phase, st.role,
                 s.hostWaiting && s.lobbyChallenge ? 1 : 0, g_pendingMode.empty() ? "off" : g_pendingMode.c_str());
        return;
    case Act::Decline:
    case Act::Abort:
        // NETPLAY 側が先に始まっている: ランクマのほうを、すぐ断る。相手の辞退などと行き違うと、サーバーがこちらを列へ戻すので、列からも抜ける
        if (act == Act::Decline) { g_session.Decline(); }
        else { g_session.MatchAbort("quit", "netplay_session"); }
        g_session.LeaveQueue();
        (void)g_session.TakeAlert();   // 成立の音は鳴らさない
        g_pendingMode = WantMode();
        mod::Log("ranked_menu: a match offer arrived during a NETPLAY session (phase=%d) - %s it", st.phase, act == Act::Decline ? "declining" : "leaving");
        return;
    case Act::Resume:
        // 休んでいる間は、NAT の対応を保っていない: 橋を作り直して、自分の宛先を調べ直す
        if (v.phase == ranked::SessionPhase::Connected) { DestroyBridgeLocked(); }
        if (g_pageOpen || g_panelOpen) { g_pendingMode.clear(); }   // 設定を開いている間は、探さない（閉じるときに、設定どおり探す）
        mod::Log("ranked_menu: the NETPLAY session is over - the search may resume (switch %s)", WantMode().empty() ? "off" : WantMode().c_str());
        return;
    }
}

void DriveMatchLocked()
{
    namespace fr = netplay::bridge::frontend_return;
    {
        const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
        g_matchBusy = g_haveDeferredBegin || ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted || ph == ranked::SessionPhase::Starting;
        const ranked::InviteState inv = g_session.View(NowMs()).invite.state;
        const bool inviting = g_inviteAsk.on || inv == ranked::InviteState::Waiting || inv == ranked::InviteState::Answered;
        netplay::bridge::SetRankedMatchBusy(g_matchBusy.load() || netplay::ranked_match::Active() || inviting);   // the NETPLAY menu may not start its own session meanwhile (refreshed every tick; expires by itself)
    }
    {
        // 探している最中に、設定・リプレイ選択の画面へ移ったら、探すのをいったんやめる（出ると、TrySearchLocked が、同じモードで探し直す）。
        const ranked::SessionView pv = g_session.View(NowMs());
        if (pv.phase == ranked::SessionPhase::Queued && !g_haveDeferredBegin
            && ranked::LeaveScreenStuck(static_cast<int>(fr::CaptureFrontendContext().rawScreen)))
        {
            mod::Log("ranked_menu: the game is on a settings / replay select screen - pausing the search (it resumes when you leave)");
            g_pendingMode = pv.searchMode;
            g_session.Cancel();
        }
    }
    ranked::MatchStart ms;
    bool startNow = false;
    if (g_session.StartPending())
    {
        // 橋が無い（探索を出したあとで壊れた）・自分の宛先を取得中: 中断せずに、橋を作り、取得が終わるのを待つ（最長 6 秒。取得の上限は 4 秒）。
        // 以前は、ここで no_bridge_or_endpoint として中断していた。
        if (g_bridge == nullptr)
        {
            mod::Log("ranked_menu: match found but there is no bridge - creating one (relay will be used)");
            EnsureBridgeLocked();
            g_startWaitSinceMs = 0;
        }
        if (g_endpointState.load() == 1 && (g_startWaitSinceMs == 0 || GetTickCount() - g_startWaitSinceMs < 6000u))
        {
            if (g_startWaitSinceMs == 0)
            {
                g_startWaitSinceMs = GetTickCount() | 1u;
                mod::Log("ranked_menu: match found while the endpoint is still being discovered - waiting for it (up to 6 s)");
            }
        }
        else
        {
            startNow = true;
            g_startWaitSinceMs = 0;
        }
    }
    if (startNow && g_session.TakeStart(&ms))
    {
        g_cameFromNetplayMenu = netplay::hooks::IsNetplayMenuActive();
        const fr::FrontendContext ctx = fr::CaptureFrontendContext();
        const bool onTitleFamily = ctx.screen == fr::ScreenId::Title;
        mod::Log("ranked_menu: match start - screen before the match: %s (screen=%d)",
                 g_cameFromNetplayMenu ? "netplay menu" : (onTitleFamily ? "title" : "game"), static_cast<int>(ctx.screen));
        netplay::origin_return::OnMatchStart(!g_cameFromNetplayMenu && !onTitleFamily);   // トレーニングで探していたなら、戻るために控える
        if (g_bridge == nullptr)
        {
            g_session.MatchAbort("self", "no_bridge");
        }
        else
        {
            netplay::ranked_match::Params p;
            // サーバーに自分の宛先を伝えないまま探した・取れなかったときは、相手は自分に直接つなげない。直接を待たずに、中継へ回る。
            p.forceRelay = g_endpointState.load() != 2;
            if (p.forceRelay) { mod::Log("ranked_menu: no endpoint known to the server (state=%d) - relay only for this match", g_endpointState.load()); }
            p.matchId = ms.matchId;
            p.role = ms.role;
            p.peerHost = ms.peerHost;
            p.peerPort = ms.peerPort;
            p.relayKey = ms.relayKey;
            p.custom = ms.custom;
            p.nickname = g_playerName;
            p.serverUrl = g_serverUrl;
            p.token = g_token;
            p.udpHost = g_udpHost;
            p.udpPort = g_udpPort;
            if (g_cameFromNetplayMenu || onTitleFamily)
            {
                LogGameSystemDiff("before handshake (menu/title)");
                g_matchBegun = true;
                netplay::ranked_match::Begin(g_bridge, p);
            }
            else if (ranked::LeaveScreenStuck(static_cast<int>(ctx.rawScreen)))
            {
                // 設定・リプレイ選択の画面: 戻りを頼んでも、メニューへ入る続きが回らず、着けない。待たせずに、すぐ中断する（相手は、数秒で次の探索に戻れる）。
                // 戻りも頼まない（頼むと、続きが残って、利用者がその画面を出たとき、勝手にメニューが開く）。
                mod::Log("ranked_menu: the game is on screen %u (settings / replay select) - it cannot be led back, giving up this match at once", static_cast<unsigned>(ctx.rawScreen));
                g_session.MatchAbort("self", "leave_screen_" + std::to_string(static_cast<unsigned>(ctx.rawScreen)));
            }
            else
            {
                fr::ReturnRequest req;
                req.target = fr::ReturnTarget::NetplayMenu;
                req.owner = fr::ReturnOwner::UserMenuExit;
                req.reason = "ranked_match_found_in_game";
                req.preserveHelper = true;
                req.enterNetplayMenuAfterTitle = true;
                req.allowNativeBattleExit = true;
                req.allowNativeResultExit = true;
                req.allowForcedFallback = true;
                const fr::ReturnResult r = fr::BeginReturnToFrontend(req);
                mod::Log("ranked_menu: leaving the game screen before the handshake accepted=%d pending=%d", r.accepted ? 1 : 0, r.pending ? 1 : 0);
                if (r.accepted || r.pending || r.completed)
                {
                    g_haveDeferredBegin = true;
                    g_deferredParams = p;
                    g_deferredSinceMs = GetTickCount();
                    g_deferredStartRaw = static_cast<unsigned>(ctx.rawScreen);
                    g_deferredLastLogMs = g_deferredSinceMs;
                    g_matchBusy = true;
                }
                else
                {
                    g_session.MatchAbort("self", "deferred_begin_unavailable");
                }
            }
        }
    }
    if (g_haveDeferredBegin)
    {
        namespace fr2 = netplay::bridge::frontend_return;
        if (GetTickCount() - g_deferredLastLogMs >= 4000u)
        {
            g_deferredLastLogMs = GetTickCount();
            const fr2::FrontendContext now = fr2::CaptureFrontendContext();
            mod::Log("ranked_menu: still leaving the game screen: started on screen %u, now screen %u; return state=%s returning=%d; netplay menu=%d; %lu ms",
                     g_deferredStartRaw, static_cast<unsigned>(now.rawScreen), fr2::CurrentStateName(), fr2::IsReturningToFrontend() ? 1 : 0,
                     netplay::hooks::IsNetplayMenuActive() ? 1 : 0, static_cast<unsigned long>(GetTickCount() - g_deferredSinceMs));
        }
        const bool arrived = netplay::hooks::IsNetplayMenuActive()
            || (!fr2::IsReturningToFrontend() && fr2::CaptureFrontendContext().screen == fr2::ScreenId::Title);
        if (arrived && g_bridge != nullptr)
        {
            g_haveDeferredBegin = false;
            g_cameFromNetplayMenu = false;
            mod::Log("ranked_menu: reached the menu - starting the handshake now");
            LogGameSystemDiff("before handshake (after leaving the game screen)");
            g_matchBegun = true;
            netplay::ranked_match::Begin(g_bridge, g_deferredParams);
        }
        else if (!arrived && g_bridge != nullptr && GetTickCount() - g_deferredSinceMs >= 3000u
                 && fr2::HasNetplayMenuContinuationPending() && fr2::CaptureFrontendContext().screen != fr2::ScreenId::Title)
        {
            // 戻りは「タイトルに着いた」と扱われたのに、3 秒たっても、タイトルにも NETPLAY メニューにも着かない（続きが回らない画面）。20 秒待たずに中断する。
            g_haveDeferredBegin = false;
            const fr2::FrontendContext now = fr2::CaptureFrontendContext();
            mod::Log("ranked_menu: the return to the menu is stuck on screen %u (started on %u) - giving up this match at once; return state=%s",
                     static_cast<unsigned>(now.rawScreen), g_deferredStartRaw, fr2::CurrentStateName());
            g_session.MatchAbort("self", "leave_screen_stuck_" + std::to_string(static_cast<unsigned>(now.rawScreen)));
        }
        else if (GetTickCount() - g_deferredSinceMs > 20000 || g_bridge == nullptr)
        {
            g_haveDeferredBegin = false;
            const fr2::FrontendContext now = fr2::CaptureFrontendContext();
            mod::Log("ranked_menu: could not leave the game screen in time - giving up this match: %s; started on screen %u, now screen %u (frontend=%d); return state=%s returning=%d pending=%d; netplay menu=%d; trial select-pending=%d awaiting-battle=%d; elapsed=%lu ms",
                     g_bridge == nullptr ? "the bridge is gone" : "timeout", g_deferredStartRaw, static_cast<unsigned>(now.rawScreen), static_cast<int>(now.screen),
                     fr2::CurrentStateName(), fr2::IsReturningToFrontend() ? 1 : 0, fr2::HasPendingReturn() ? 1 : 0,
                     netplay::hooks::IsNetplayMenuActive() ? 1 : 0, trial::runtime::SelectPending() ? 1 : 0, trial::runtime::AwaitingBattle() ? 1 : 0,
                     static_cast<unsigned long>(GetTickCount() - g_deferredSinceMs));
            g_session.MatchAbort("self", g_bridge == nullptr ? std::string("leave_bridge_gone")
                : ranked::LeaveTimeoutDetail(g_deferredStartRaw, static_cast<unsigned>(now.rawScreen), fr2::CurrentStateNumber(), fr2::IsReturningToFrontend(), fr2::HasPendingReturn(),
                                             netplay::hooks::IsNetplayMenuActive(), trial::runtime::SelectPending() || trial::runtime::AwaitingBattle()));
        }
    }
    netplay::ranked_match::Tick();
    std::string reason;
    std::string reasonDetail;
    switch (netplay::ranked_match::Poll(&reason, &reasonDetail))
    {
    case netplay::ranked_match::Event::Connected: LogGameSystemDiff("connected"); g_session.MatchConnected(); break;
    case netplay::ranked_match::Event::Abort: g_session.MatchAbort(reason, reasonDetail); break;
    default: break;
    }
    if (g_leaveRequested.load() && netplay::ranked_match::FinalOpen()) { netplay::ranked_match::FinalLeave(); }   // 「対戦をやめる」を押したあとで、最後のカードの状態になった: 押し直させない
    if (g_session.EndedByResult() != 0 && !g_leaveRequested) { netplay::ranked_match::ServerEnded(); }   // 対戦が終わった（決着・どちらかが退出）: 「対戦をやめる」を押すまで、リザルト画面を残す
    if (!netplay::ranked_match::FinalOpen() && g_session.TakeMatchEnded())   // 決着後のリザルト画面を見ている間は、まだ戻らない
    {
        // 中断（結果が来ない・相手の退出など）では、Active() は、すでに偽。対戦の画面（キャラクター選択・戦闘など）に、ゲームが残っているときも、
        // 正常終了と同じ復帰（NETPLAY メニューへ戻す）を通す。タイトル・メニューにいるときは、戻す先が無いので、要らない。
        bool inMatchScreen = false;
        if (g_matchBegun)
        {
            namespace fr = netplay::bridge::frontend_return;
            const fr::ScreenId sc = fr::CaptureFrontendContext().screen;
            inMatchScreen = !netplay::hooks::IsNetplayMenuActive()
                && (sc == fr::ScreenId::CharacterSelect || sc == fr::ScreenId::Loading || sc == fr::ScreenId::Battle || sc == fr::ScreenId::Result);
        }
        g_matchBegun = false;
        g_leaveRequested = false;   // 次の対戦のために、戻す
        netplay::origin_return::RequestRestore("match ended");   // 控えがあれば、元のトレーニングへ
        if (g_stopSearchPressed)
        {
            g_stopSearchPressed = false;
            g_localNotice = netplay::i18n::Tr("Search stopped");
            g_localNoticeUntilMs = NowMs() + 8000;
        }
        const bool hadGame = netplay::ranked_match::Active() || inMatchScreen;
        bool recoveryStarted = false;
        if (hadGame)
        {
            g_exitRecoveryPending = true;     // 復帰は、ゲームの更新が終わった直後（PostFrameTick）に始める（更新の中では、断られる）
            g_exitRecoveryTries = 0;
            recoveryStarted = true;
            mod::Log("ranked_menu: match over - the return to the menu is requested (screen before the match: %s)", g_cameFromNetplayMenu ? "netplay menu" : "title");
        }
        netplay::ranked_match::End("match_ended", !recoveryStarted);   // 復帰が始まったなら、接続の後始末は、復帰に任せる
        DestroyBridgeLocked();   // 次に探すときは、作り直す（アドレスが変わっていることがある）
        if (!g_pageOpen && g_client != nullptr && WantMode().empty())
        {
            // ページを開いていなくて、スイッチも OFF: 接続も閉じる（スイッチが ON の間は、つなぎ続けて、探索を続ける）
            // 先に、たまっている知らせ（match.leave・match.abort）を渡す。渡さずに閉じると、サーバーには「切断」に見え、途中で切れた 1 本が記録に残る
            for (const std::string& out : g_session.TakeOutbox()) { g_client->Send(out); }
            g_client->Stop();
            g_session.Reset();
        }
    }
    else if (g_bridge != nullptr && g_endpointState.load() == 2 && (g_session.View(NowMs()).phase == ranked::SessionPhase::Queued || InviteBusyLocked())
        && NowMs() - g_lastKeepaliveMs >= 10000)
    {
        g_lastKeepaliveMs = NowMs();
        g_bridge->SendKeepalive(ranked::UdpAddr{g_udpHost, static_cast<uint16_t>(g_udpPort)});   // 探している間、NAT の対応を保つ
    }
}

// ゲームの入力の更新（0x00406590）にフックをかけ、更新の直後に、(1) 0にする前の値を控え、(2) ダイアログが出ている間は、メニュー用の入力バイトを0にする。
// ゲームは、自分の更新の中で入力を読み直すので、更新の「前」に0にしても、意味がない。
std::atomic<uint64_t> g_lastBackgroundTickMs{0};   // BackgroundTick が最後に動いた時刻（ゲームの入力フックが、止まっていないか見る）
using ProcessInputFn = void(__thiscall*)(int*);
ProcessInputFn g_origProcessInput = nullptr;
void* g_processInputTarget = nullptr;
std::atomic<bool> g_hookInstalled{false};
std::atomic<bool> g_rawMove{false}, g_rawOk{false}, g_rawNo{false};
std::atomic<int> g_rawH{0}, g_rawV{0};   // 横（+1 = 右）・縦（+1 = 下）の向き。0にする前の値
std::atomic<uint64_t> g_rawAtMs{0};       // 上の値を、最後に控えた時刻。対戦画面では、このフックが呼ばれず、値が古いまま残る（決定が「押しっぱなし」に見える）ので、古い値は使わない

bool HandlePanelKeysLocked();
void HandleDialogKeysLocked();
bool ForegroundIsThisProcess();
void StartFetch();
void StartFetchLocked();   // g_mutex を持っているとき用（StartFetch は、自分で g_mutex を取るので、ロック中に呼ぶと、同じスレッドで二重に取って、例外になる）
void BeginRegistration();
void BeginRename();
void BeginClaim();
std::atomic<bool> g_claimBusy{false};
bool g_applyAfterFetch = false;   // 設定を読み終えたら、探し始める（主メニューのスイッチ用）

// ゲームの毎フレームから呼ぶ。全体の進行は 100ms ごと。その間も、パネルのキーだけは、毎フレーム見る（短く押したキーを、取りこぼさない）
void TickFromGameLoop()
{
    if (NowMs() - g_lastBackgroundTickMs.load() >= 100)
    {
        if (g_mutex.try_lock()) { g_mutex.unlock(); BackgroundTick(); }   // 別のスレッドが持っているときは、次のフレームで
        return;
    }
    bool startFetch = false;
    {
        if (!g_mutex.try_lock()) { return; }
        startFetch = HandlePanelKeysLocked();
        if (netplay::ranked_match::ResultHeld() || (!g_autoAccept && g_session.View(NowMs()).phase == ranked::SessionPhase::Found)
            || InviteUiLocked() || g_leaveBoxAvailable || g_leaveBox.Masks() || (!g_waitGate.Automatic() && g_session.View(NowMs()).phase == ranked::SessionPhase::Accepted)) { HandleDialogKeysLocked(); }   // 「続ける／やめる」・成立の確認: 短く押したキーを、取りこぼさない
        g_mutex.unlock();
    }
    if (startFetch) { StartFetch(); }
}

void __fastcall HookedProcessInput(int* gameSystem, void* /*edx*/)
{
    g_origProcessInput(gameSystem);
    if (gameSystem == nullptr) { return; }
    {
        // キーボード（KEY.ini）とパッド（mod の層）を、同時に使えるように、パッドの入力を、ゲームの入力に足し合わせる
        static bool s_padMapLoaded = false;
        if (!s_padMapLoaded)
        {
            s_padMapLoaded = true;
            netplay::key_ini::PadMap m;
            netplay::key_ini::LoadPadMap(&m);
            netplay::key_ini::SetActivePadMap(m);
        }
        // ゲームの DirectInput のキーボード読み取りに、パッドの押下を、キーの押下として足す（対戦画面でも効く）。入力マネージャーは gameSystem+4 の先
        static bool s_synthTried = false;
        if (!s_synthTried)
        {
            uintptr_t im = 0;
            __try { im = *reinterpret_cast<const volatile uintptr_t*>(reinterpret_cast<const volatile uint8_t*>(gameSystem) + 4); }
            __except (EXCEPTION_EXECUTE_HANDLER) { im = 0; }
            if (im != 0)
            {
                // ゲームのキーボード機器が、まだ作られていない起動直後は、取り付けに失敗する。成功するまで、毎フレーム試す（失敗のログは、1回だけ）
                static bool s_loggerSet = false, s_failLogged = false;
                if (!s_loggerSet)
                {
                    s_loggerSet = true;
                    mod::Log("ranked_menu: pad-to-key synthesis: trying (first input frame, inputManager=0x%08X)", static_cast<unsigned>(im));
                    netplay::key_ini::SetSynthLogger([](int p, int s, int dik, bool down) { SYSTEMTIME st = {}; GetLocalTime(&st); mod::Log("ranked_menu: pad-to-key P%d slot=%d dik=0x%02X %s at %02d:%02d:%02d.%03d", p + 1, s, dik, down ? "down" : "up", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds); });
                }
                netplay::key_ini::SetEscHandler(&FilterGameEsc, &InputBlocked);
                netplay::input::SetEscapeFilter(&FilterNetplayEsc);
                const bool ok = netplay::key_ini::InstallKeyboardSynth(im);
                if (ok) { s_synthTried = true; mod::Log("ranked_menu: pad-to-key synthesis installed"); }
                else if (!s_failLogged) { s_failLogged = true; mod::Log("ranked_menu: pad-to-key synthesis not installed yet (keyboard device missing) - retrying every frame"); }
            }
        }
    }
    {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true)) { mod::Log("ranked_menu: input hook is running"); }
        SnapshotGameSystemBootOnce();
    }
    if (g_dumpInput)
    {
        // 診断: ゲームシステム（+0x00〜0x400）と、入力マネージャー（gameSystem+4 が指す先、0x00〜0x400）のうち、変わったところだけを、時刻つきでログに出す
        // （入力の置き場所を調べる。ノイズ=タイマーなどは、あとで、何度も変わる場所として、除く）
        struct Region { uint8_t prev[0x400]; int lines; };
        static Region s_gs = {}, s_im = {};
        auto dump = [](const char* tag, const volatile uint8_t* base, Region& r)
        {
            __try
            {
                static char buf[0x400 * 7 + 64];
                int n = 0;
                for (int i = 0; i < 0x400; ++i)
                {
                    const uint8_t v = base[i];
                    if (v != r.prev[i]) { n += std::snprintf(buf + n, sizeof(buf) - n, " [%03X]%02X>%02X", i, r.prev[i], v); r.prev[i] = v; }
                }
                if (n > 0 && r.lines < 6000) { ++r.lines; mod::Log("input-dump %s t=%lu:%s", tag, static_cast<unsigned long>(GetTickCount()), buf); }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        };
        dump("gs", reinterpret_cast<const volatile uint8_t*>(gameSystem), s_gs);
        __try
        {
            const uintptr_t im = *reinterpret_cast<const volatile uintptr_t*>(reinterpret_cast<const volatile uint8_t*>(gameSystem) + 4);
            if (im != 0) { dump("im", reinterpret_cast<const volatile uint8_t*>(im), s_im); }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    {
        // 対戦後のリザルト画面を、「続ける／やめる」の間、残す。2台が同じフレームで同じことをするので、ここでボタンを消しても、同期は崩れない
        uint8_t screen = 0xFF;
        __try { screen = *reinterpret_cast<const volatile uint8_t*>(0x00790148); } __except (EXCEPTION_EXECUTE_HANDLER) { screen = 0xFF; }
        const bool clearButtons = netplay::ranked_match::ResultFrame(screen, g_previewBetween != 0, !g_frozenPump.load());
        if (screen == 5)
        {
            // 診断: リザルト画面で、ゲームに届いたボタン（どちらの入力で閉じたか）。1画面につき、40行まで
            static uint64_t s_lastMs = 0;
            static int s_lines = 0;
            const uint64_t nowMs = NowMs();
            if (nowMs - s_lastMs > 1000) { s_lines = 0; }
            s_lastMs = nowMs;
            uint8_t v[8] = {};
            __try { const volatile uint8_t* const gb = reinterpret_cast<const volatile uint8_t*>(gameSystem); for (int i = 0; i < 8; ++i) { v[i] = gb[16 + i]; } } __except (EXCEPTION_EXECUTE_HANDLER) {}
            const bool any = (v[0] | v[1] | v[2] | v[3] | v[4] | v[5] | v[6] | v[7]) != 0;
            if ((any || s_lines == 0) && s_lines < 40)
            {
                ++s_lines;
                mod::Log("ranked_menu: result screen buttons A=%d,%d B=%d,%d C=%d,%d D=%d,%d cleared=%d held=%d", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
                         clearButtons ? 1 : 0, netplay::ranked_match::ResultHeld() ? 1 : 0);
            }
        }
        if (clearButtons)
        {
            __try { volatile uint8_t* const gb = reinterpret_cast<volatile uint8_t*>(gameSystem); for (int i = 16; i <= 23; ++i) { gb[i] = 0; } }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    __try
    {
        volatile uint8_t* const b = reinterpret_cast<volatile uint8_t*>(gameSystem);
        // 横=12(1P)/13(2P)、縦=14/15、決定=16/17、キャンセル=18/19。キーボードの矢印が2P側に割り当たっていることもあるので、両方を見る
        g_rawMove = (b[12] != 0 || b[13] != 0 || b[14] != 0 || b[15] != 0);
        { const int8_t h = static_cast<int8_t>(b[12] != 0 ? b[12] : b[13]), v = static_cast<int8_t>(b[14] != 0 ? b[14] : b[15]); g_rawH = h > 0 ? 1 : (h < 0 ? -1 : 0); g_rawV = v > 0 ? 1 : (v < 0 ? -1 : 0); }
        g_rawOk = (b[16] != 0 || b[17] != 0);
        g_rawNo = (b[18] != 0 || b[19] != 0);
        g_rawAtMs = NowMs();
        if (netplay::ranked_match::Active())
        {
            // 診断: 対戦中（キャラクター選択など）に、決定が効かない問題の調査。キーが動いたとき（250ms に1回まで）と、2秒に1回、入力バイトと遮断の状態を残す。
            static uint64_t s_lastDiagMs = 0, s_lastBeatMs = 0;
            const uint64_t now = NowMs();
            const bool any = g_rawMove.load() || g_rawOk.load() || g_rawNo.load();
            if ((any && now - s_lastDiagMs >= 250) || now - s_lastBeatMs >= 2000)
            {
                s_lastDiagMs = now;
                if (!any) { s_lastBeatMs = now; }
                mod::Log("ranked_menu: input diag raw h=%d,%d v=%d,%d ok=%d,%d no=%d,%d | blocked=%d hold=%d panel=%d dialog=%d",
                         static_cast<int>(b[12]), static_cast<int>(b[13]), static_cast<int>(b[14]), static_cast<int>(b[15]),
                         static_cast<int>(b[16]), static_cast<int>(b[17]), static_cast<int>(b[18]), static_cast<int>(b[19]),
                         g_inputBlocked.load() ? 1 : 0, NowMs() < g_blockHoldUntilMs.load() ? 1 : 0,
                         g_panelOpen ? 1 : 0, g_hasDialog.load() ? 1 : 0);
            }
        }
        if (g_inputBlocked.load() || NowMs() < g_blockHoldUntilMs.load() || trial::runtime::BlocksGameInput()
            || (!netplay::ranked_match::Active() && !netplay::hooks::IsOnlineSimulationUiSuspended() && netplay::name_prompt::Typing()))   // 対戦中は消さない: この欄には相手の入力も入っていて、片方の PC だけで消すと、同期が崩れる
            // 毎回、その場で判定（閉じたら、0.4秒で必ず解除される）
        {
            for (int i = 12; i <= 23; ++i) { b[i] = 0; }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    // 対戦の進行（結果の報告など）は、BackgroundTick が動かす。ところが、BackgroundTick を呼ぶのは、タイトル画面とメニューだけ。
    // キャラクター選択や対戦に入ると、止まってしまい、試合の結果が、サーバーに届かない。ゲームの入力の更新は、
    // どの画面でも毎フレーム動くので、対戦中で、BackgroundTick が止まっているときだけ、ここから動かす。
    // 対戦中だけでなく、トレーニングなど、ほかの画面でも動かす（F4 で、どの画面からでも設定パネルを開くため）。
    netplay::origin_return::InputTick(gameSystem);   // 対戦のあと、元のトレーニングへ戻す（試作）
    trial::launch::InputTick(gameSystem);   // コンボトライアル: お題を決めたあと、対戦画面まで進める（入力の差し替え）
    TickFromGameLoop();
}

void EnsureInputHook()
{
    if (g_hookInstalled.load()) { return; }
    const uintptr_t addr = netplay::hooks::internal::RuntimeAddress(netplay::constants::kVaProcessPlayerInput);
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED)
    {
        mod::Log("ranked_menu: input hook: MH_Initialize failed (%d)", static_cast<int>(init));
        g_hookInstalled = true;   // 何度も試さない
        return;
    }
    g_processInputTarget = reinterpret_cast<void*>(addr);
    const MH_STATUS c = MH_CreateHook(g_processInputTarget, reinterpret_cast<LPVOID>(&HookedProcessInput), reinterpret_cast<LPVOID*>(&g_origProcessInput));
    const MH_STATUS e = (c == MH_OK) ? MH_EnableHook(g_processInputTarget) : c;
    mod::Log("ranked_menu: input hook create=%d enable=%d", static_cast<int>(c), static_cast<int>(e));
    if (e != MH_OK) { g_origProcessInput = nullptr; }
    g_hookInstalled = true;
    // 描画のフックも、先に入れておく。トレーニングなどの対戦画面では、入力のフックが動かないことがある。描画は毎フレーム動くので、
    // RenderTick から、パネルのキーと探索の進行を動かす（F9 / Tab でパネルを開く、成立のダイアログを出す）。
    (void)netplay::battle_log::EnsureGameplayOverlayHook();
}

// ゲーム自身の入力（キーボード・パッドの設定どおり）。上下左右・決定・キャンセル（1P）。
struct GameMenuInput { bool move = false; bool ok = false; bool no = false; bool up = false, down = false, left = false, right = false; };
GameMenuInput ReadGameMenuInput()
{
    GameMenuInput r;
    if (g_origProcessInput != nullptr)
    {
        if (NowMs() - g_rawAtMs.load() > 200) { return r; }   // 古い値（フックが、しばらく呼ばれていない）は、押していない扱い
        r.move = g_rawMove.load();   // フックが控えた、0にする前の値
        r.ok = g_rawOk.load();
        r.no = g_rawNo.load();
        const int h = g_rawH.load(), v = g_rawV.load();
        r.left = h < 0; r.right = h > 0; r.up = v < 0; r.down = v > 0;
        return r;
    }
    constexpr uintptr_t kGameSystemPtr = 0x0079010C;
    __try
    {
        const uintptr_t gs = *reinterpret_cast<const volatile uintptr_t*>(kGameSystemPtr);
        if (gs == 0) { return r; }
        const volatile uint8_t* const b = reinterpret_cast<const volatile uint8_t*>(gs);
        r.move = b[12] != 0 || b[13] != 0 || b[14] != 0 || b[15] != 0;   // 1P・2P の横・縦
        { const int8_t h = static_cast<int8_t>(b[12] != 0 ? b[12] : b[13]), v = static_cast<int8_t>(b[14] != 0 ? b[14] : b[15]); r.left = h < 0; r.right = h > 0; r.up = v < 0; r.down = v > 0; }
        r.ok = b[16] != 0 || b[17] != 0;
        r.no = b[18] != 0 || b[19] != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return r;
}

// ダイアログが出ている間、ゲームに、メニューのキーを渡さない（ゲームシステムの入力バイト 12〜23 を 0 にする）。
void ZeroGameMenuInputs()
{
    constexpr uintptr_t kGameSystemPtr = 0x0079010C;
    __try
    {
        const uintptr_t gs = *reinterpret_cast<const volatile uintptr_t*>(kGameSystemPtr);
        if (gs == 0) { return; }
        volatile uint8_t* const bytes = reinterpret_cast<volatile uint8_t*>(gs);
        for (int i = 12; i <= 23; ++i) { bytes[i] = 0; }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

bool ForegroundIsThisProcess()
{
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr) { return false; }
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId() && !netplay::name_prompt::Typing();   // 名前の入力窓に打っている文字は、操作として読まない（パッドも）
}

// XInput のコントローラー（Xbox 系）。つながっていなければ、何も起きない。DirectInput のパッド・アケコンは、
// ゲーム自身の入力（ゲームのキー設定どおり）で動く。XInput は、それに足す形で、読む。
struct PadState { bool up = false, down = false, left = false, right = false, a = false, b = false, lb = false, rb = false, back = false, start = false, y = false, x = false; unsigned raw = 0; };
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);
XInputGetStateFn g_xinputGetState = nullptr;
bool g_xinputTried = false;

struct XiGamepad { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; };
struct XiState { DWORD dwPacketNumber; XiGamepad Gamepad; };

PadState ReadPad()
{
    PadState r;
    if (!g_xinputTried)
    {
        g_xinputTried = true;
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (m == nullptr) { m = LoadLibraryA("xinput9_1_0.dll"); }
        if (m != nullptr) { g_xinputGetState = reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState")); }
        mod::Log("ranked_menu: xinput %s", g_xinputGetState != nullptr ? "available" : "not available");
    }
    if (g_xinputGetState == nullptr) { return r; }
    for (DWORD i = 0; i < 4; ++i)
    {
        XiState st = {};
        if (g_xinputGetState(i, &st) != ERROR_SUCCESS) { continue; }
        const WORD w = st.Gamepad.wButtons;
        {
            // 診断: ボタンの状態が変わったら、値をログに出す（取り消しが、どのボタンか調べる）。最大 200 行
            static WORD s_lastW[4] = {};
            static int s_lines = 0;
            if (w != s_lastW[i] && s_lines < 200) { ++s_lines; mod::Log("ranked_menu: xinput pad%u buttons=0x%04X", static_cast<unsigned>(i), static_cast<unsigned>(w)); }
            s_lastW[i] = w;
        }
        const int lx = st.Gamepad.sThumbLX, ly = st.Gamepad.sThumbLY;
        constexpr int kDead = 16000;
        r.up |= (w & 0x0001) != 0 || ly > kDead;
        r.down |= (w & 0x0002) != 0 || ly < -kDead;
        r.left |= (w & 0x0004) != 0 || lx < -kDead;
        r.right |= (w & 0x0008) != 0 || lx > kDead;
        r.raw |= w;                      // 全部のパッドの、ボタンのビットの和（コンボトライアルの、ボタンの割り当て用）
        if (st.Gamepad.bLeftTrigger > 128) { r.raw |= 0x10000u; }    // LT / RT（トリガー）。wButtons に無いので、上のビットを当てる（trial::PadKey と同じ値）
        if (st.Gamepad.bRightTrigger > 128) { r.raw |= 0x20000u; }
        r.back |= (w & 0x0020) != 0;     // Back / Select
        r.start |= (w & 0x0010) != 0;    // Start
        r.lb |= (w & 0x0100) != 0;
        r.rb |= (w & 0x0200) != 0;
        r.a |= (w & 0x1000) != 0;
        r.b |= (w & 0x2000) != 0;
        r.y |= (w & 0x8000) != 0;
        r.x |= (w & 0x4000) != 0;
    }
    return r;
}

// 成立の知らせが来たとき、ゲームの窓が前面に無い（別の窓を見ている）、または「確認する」設定なら、気づけるように、音を鳴らす。
// （確認の設定で、ゲームの窓が裏にあると、Tab も押せず、20 秒で時間切れになるため。タスクバーの点滅は、しない）
void NotifyOfferArrived()
{
    HMODULE self = nullptr;
    char path[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&NotifyOfferArrived), &self)
        && GetModuleFileNameA(self, path, MAX_PATH) > 0)
    {
        std::string dir(path);
        const size_t slash = dir.find_last_of("\\/");
        if (slash != std::string::npos)
        {
            dir.resize(slash + 1);
            const std::string wav = dir + "res_alert.wav";
            if (GetFileAttributesA(wav.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                (void)PlaySoundA(wav.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
            }
        }
    }
}

// F2 = 承諾、F3 = 探すのをやめる／辞退。ゲームの窓が前面にあるときだけ。g_mutex を持って呼ぶこと。
// ゲームのメニュー用の入力が動いている画面か。対戦画面（トレーニングなど）では来ない = ボタンは、ゲームの操作に使われている
bool WaitButtonsUsable()
{
    return g_origProcessInput != nullptr && NowMs() - g_rawAtMs.load() <= 200;
}

void HandleDialogKeysLocked()
{
    const bool fg = ForegroundIsThisProcess();
    auto key = [&](int vk) { return fg && (GetAsyncKeyState(vk) & 0x8000) != 0; };
    const bool f2 = false, up = key(VK_UP), down = key(VK_DOWN);   // F2 は使わない（ほかの mod のショートカットと重ねない）。承諾は、Tab で確認 → Enter / Z / A
    const GameMenuInput gi = fg ? ReadGameMenuInput() : GameMenuInput();
    const PadState pad = fg ? ReadPad() : PadState();
    const bool ok = key(VK_RETURN) || key('Z') || gi.ok || pad.a;
    const bool no = key('X') || pad.b;   // 取り消し: キーボードの X、パッドの B。ゲームのキー設定の「中」には従わない（割り当てによっては、パッドの X になってしまうため）
    // 2つのボタンの切り替えは、どの向きでも。同じキーが、矢印とゲームの入力の両方で届くので、まとめて 1 つに数える
    const bool toggle = g_dialogToggle.Update(NowMs(), up || down || key(VK_LEFT) || key(VK_RIGHT) || gi.move || gi.up || gi.down || pad.up || pad.down || pad.left || pad.right);
    const bool eF2 = f2 && !g_f2Down;
    const bool tabNow = key(VK_TAB) || pad.rb;
    const bool eTab = tabNow && !g_tabDownDlg;
    g_tabDownDlg = tabNow;
    if (g_previewOffer && eTab) { g_previewOpened = !g_previewOpened; }
    const bool escDlg = g_escDialog.exchange(false);   // Esc は、ダイアログの「キャンセル」と同じ
    g_f2Down = f2;
    const bool previewBetween = g_previewBetween != 0 && !netplay::ranked_match::PreviewReleased() && (netplay::ranked_match::ResultHeld() || (g_previewTopRanks && !g_panelOpen));
    const bool finalCard = netplay::ranked_match::FinalOpen() && netplay::ranked_match::ResultHeld();
    if (netplay::ranked_match::BetweenGames() || previewBetween || finalCard)
    {
        // 「対戦をやめる」だけのカードでの上下: 「対戦をやめる」←→「探索もやめる」（探索のスイッチが ON のときだけ）
        const auto moveQuitOnly = []() { if (CanStopSearchLocked()) { g_betweenSel = g_betweenSel == 2 ? 1 : 2; } };
        const auto stopIfChosen = []() {
            if (g_betweenSel != 2 || !CanStopSearchLocked()) { return; }
            g_stopSearchPressed = true;
            SetWantFromMode(std::string());   // スイッチを OFF にする = 対戦のあとに、探し直さない
            g_pendingMode.clear();
            mod::Log("ranked_menu: result card - stop searching (switch off)");
        };
        // この PC の入力だけを見る（ゲームの入力欄には、相手の入力も入っているので、使わない）
        static bool s_up = false, s_down = false, s_ok = false;
        bool lu = false, ld = false, lo = false;
        netplay::key_ini::LocalMenuKeys(&lu, &ld, &lo);
        {
            // 画面が一瞬止まると、控えが古くなって「離した」に見え、戻ったときに、押しっぱなしが「押し直し」になる（1回押しただけで、2つ動く）。
            // 短い途切れ（0.8 秒まで）の間は、方向は、途切れる前の値のままにする
            static bool s_gameUp = false, s_gameDown = false;
            const uint32_t age = netplay::key_ini::LocalMenuKeysAgeMs();
            if (fg && age > 200u && age <= 800u) { lu = s_gameUp; ld = s_gameDown; }
            s_gameUp = lu; s_gameDown = ld;
        }
        const bool bu = key(VK_UP) || key(VK_LEFT) || pad.up || pad.left || (fg && lu), bd = key(VK_DOWN) || key(VK_RIGHT) || pad.down || pad.right || (fg && ld), bo = key(VK_RETURN) || key('Z') || pad.a || (fg && lo);
        // 対戦の終わりの連打・押しっぱなしを、答えにしない: 決定は、決定のボタンが、一度、0.6 秒、離されてから受け付ける。
        // 方向は、押し直し（離れた → 押した）だけを見る。カードが出てから 0.7 秒は、見ない。
        // （以前は、方向も含めて「全部が 0.6 秒離れる」まで待っていた。パッドの軸が傾いたまま・ほかのキーが鳴り続けている、と、決定が、ずっと効かなかった）
        static uint64_t s_lastMs = 0, s_okHeldMs = 0, s_shownMs = 0, s_diagMs = 0;
        static bool s_ready = false;
        static int s_diagLines = 0;
        const uint64_t tMs = NowMs();
        if (tMs - s_lastMs > 500) { s_ready = false; s_okHeldMs = tMs; s_shownMs = tMs; s_diagMs = tMs; s_diagLines = 0; g_betweenSel = 0; }
        s_lastMs = tMs;
        if (bo && !s_ready) { s_okHeldMs = tMs; }
        if (!s_ready && tMs - s_okHeldMs >= 600) { s_ready = true; }
        const bool dirOk = tMs - s_shownMs >= 700;
        const bool eUp = dirOk && bu && !s_up, eDown = dirOk && bd && !s_down, eOk = s_ready && bo && !s_ok;
        if (tMs - s_diagMs >= 3000 && s_diagLines < 20)
        {
            // 診断: カードが出ている間、3秒ごとに、入力の見え方（「押しても効かない」の切り分け用）
            s_diagMs = tMs;
            ++s_diagLines;
            mod::Log("ranked_menu: result card input: foreground=%d game-read-age=%ums ready=%d ok=%d (key=%d pad=%d game=%d) up/left=%d (key=%d pad=%d game=%d) down/right=%d (key=%d pad=%d game=%d)",
                     fg ? 1 : 0, static_cast<unsigned>(netplay::key_ini::LocalMenuKeysAgeMs()), s_ready ? 1 : 0, bo ? 1 : 0, (key(VK_RETURN) || key('Z')) ? 1 : 0, pad.a ? 1 : 0, lo ? 1 : 0,
                     bu ? 1 : 0, (key(VK_UP) || key(VK_LEFT)) ? 1 : 0, (pad.up || pad.left) ? 1 : 0, lu ? 1 : 0,
                     bd ? 1 : 0, (key(VK_DOWN) || key(VK_RIGHT)) ? 1 : 0, (pad.down || pad.right) ? 1 : 0, ld ? 1 : 0);
        }
        s_up = bu; s_down = bd; s_ok = bo;
        if (previewBetween)
        {
            if (g_previewBetween == 3 || g_previewBetween >= 6) { if (eUp || eDown) { moveQuitOnly(); } }
            else if (eUp || eDown) { g_betweenSel = (g_betweenSel + (eDown ? 1 : 2)) % 3; }
            if (eOk) { mod::Log("ranked_menu: preview - confirmed (sel=%d)", g_betweenSel); stopIfChosen(); netplay::ranked_match::ReleasePreview(); }
            return;
        }
        if (finalCard)
        {
            if (eUp || eDown) { moveQuitOnly(); }
            if (eOk) { mod::Log("ranked_menu: final card - leaving by input"); stopIfChosen(); g_leaveRequested = true; netplay::ranked_match::FinalLeave(); }
            return;
        }
        // 1本が終わって試合が続く: リザルト画面で、「続ける／対戦をやめる」を聞く。時間切れは、やめる
        const uint64_t nowMs = NowMs();
        if (g_betweenShownMs == 0) { g_betweenShownMs = nowMs; g_betweenSel = 0; g_leaveRequested = false; }
        const bool grace = nowMs - g_betweenShownMs < 700;   // 出た直後は、押しっぱなしの入力を、答えにしない
        if (!grace && netplay::ranked_match::BetweenMine() == ranked::kBetweenChoosing && (eUp || eDown) && netplay::ranked_match::BetweenPeer() != ranked::kBetweenQuit)
        {
            const int count = CanStopSearchLocked() ? 3 : 2;
            g_betweenSel = (g_betweenSel + (eDown ? 1 : count - 1)) % count;
        }
        const int mine = netplay::ranked_match::BetweenMine(), peer = netplay::ranked_match::BetweenPeer();
        if ((mine == ranked::kBetweenQuit || peer == ranked::kBetweenQuit) && !g_leaveRequested && !grace && (eUp || eDown)) { moveQuitOnly(); }
        // 「対戦をやめる」しか選べない状態（時間切れで、やめた扱いになった／相手がやめた）: 押すまで、画面は残る。押したら、対戦の終わりと同時に戻る
        if ((mine == ranked::kBetweenQuit || peer == ranked::kBetweenQuit) && !g_leaveRequested && !grace && eOk)
        {
            mod::Log("ranked_menu: between games - quit pressed on the quit-only card (mine=%d peer=%d)", mine, peer);
            stopIfChosen();
            g_leaveRequested = true;
        }
        if (mine == ranked::kBetweenQuit)
        {
            // やめる: 終わった1本が、サーバーで確定してから伝える（先に伝えると、その1本が、数えられない）。相手へも、少しの間、送り続ける
            const int waited = netplay::ranked_match::BetweenSinceMineMs();
            const bool settled = netplay::ranked_match::ResultsPosted() && g_session.GamesSettled() >= netplay::ranked_match::BetweenRound();
            static int s_leftRound = 0;
            static uint64_t s_leftAtMs = 0;
            const bool already = s_leftRound == netplay::ranked_match::BetweenRound() && nowMs - s_leftAtMs < 60000;   // 同じ本の合間で、もう伝えた（毎フレーム、送り直さない）
            if (!already && waited >= 600 && (settled || waited >= 6000))
            {
                s_leftRound = netplay::ranked_match::BetweenRound();
                s_leftAtMs = nowMs;
                mod::Log("ranked_menu: between games - leaving (settled=%d waited=%dms)", settled ? 1 : 0, waited);
                if (!settled || !g_session.MatchLeave()) { g_session.MatchAbort("quit", "quit_between_games"); }
            }
        }
        else if (mine == ranked::kBetweenChoosing && peer != ranked::kBetweenQuit)   // 相手がやめたら、答えることは無い（サーバーの知らせで終わる）
        {
            const bool timeUp = netplay::ranked_match::BetweenSecondsLeft() <= 0;
            if (timeUp || (!grace && eOk))
            {
                const bool quit = timeUp || g_betweenSel >= 1;
                if (timeUp) { if (g_betweenSel == 0) { g_betweenSel = 1; } }   // 時間切れで、探索まで切ることはしない。「探索もやめる」を選んでいたら、そのまま（直後の決定で、別のボタンを押したことにしない）
                else { stopIfChosen(); }
                if (quit && !timeUp) { g_leaveRequested = true; }   // 自分で押した: 対戦が終わりしだい、戻る。時間切れは、相手に「やめた」と伝えるだけで、画面は残す
                mod::Log("ranked_menu: between games - %s (timeout=%d)", quit ? "QUIT" : "CONTINUE", timeUp ? 1 : 0);
                netplay::ranked_match::BetweenChoose(quit);
            }
        }
        return;
    }
    g_betweenShownMs = 0;
    g_betweenMe.clear();
    const ranked::SessionView v = g_session.View(NowMs());
    const ranked::SessionPhase phase = v.phase;
    {
        // この PC の入力だけを見る（ゲームの入力欄には、相手の入力も入っている）。ゲームへ渡さないのは、通信に乗る前で行う（ResultFrame）
        g_leaveBoxAvailable = ReadScreenIndex() == 1
            && (g_previewLeave || (phase == ranked::SessionPhase::Playing && netplay::ranked_match::OpponentCannotAsk()));
        bool lu = false, ld = false, lo = false;
        netplay::key_ini::LocalMenuKeys(&lu, &ld, &lo);
        const bool move = up || down || key(VK_LEFT) || key(VK_RIGHT) || pad.up || pad.down || pad.left || pad.right || (fg && (lu || ld));
        const ranked::LeaveBox::Act act = g_leaveBox.Update(NowMs(), g_leaveBoxAvailable || g_leaveQuitMs != 0, key(VK_TAB) || pad.back, escDlg, move,
                                                            key(VK_RETURN) || key('Z') || pad.a || (fg && lo), no);
        netplay::ranked_match::MaskForLeaveBox(g_leaveBox.Masks());
        if (act == ranked::LeaveBox::Act::Open) { mod::Log("ranked_menu: quit box opened on the character select"); }
        if (act == ranked::LeaveBox::Act::Close) { mod::Log("ranked_menu: quit box closed - the match goes on"); }
        if (act == ranked::LeaveBox::Act::Quit) { mod::Log("ranked_menu: quit box - QUIT"); if (!g_previewLeave) { g_leaveQuitMs = NowMs(); g_leaveRequested = true; } }
        if (g_leaveQuitMs != 0)
        {
            // 終わった本が、サーバーで確定してから伝える（先に伝えると、その 1 本が数えられない）。待つのは 6 秒まで
            int mine = 0, theirs = 0;
            netplay::ranked_match::BetweenScore(&mine, &theirs);
            const uint64_t waited = NowMs() - g_leaveQuitMs;
            const bool settled = netplay::ranked_match::ResultsPosted() && g_session.GamesSettled() >= mine + theirs;
            if (phase != ranked::SessionPhase::Playing) { g_leaveQuitMs = 0; }
            else if (settled || waited >= 6000)
            {
                mod::Log("ranked_menu: quit box - leaving (settled=%d waited=%dms)", settled ? 1 : 0, static_cast<int>(waited));
                if (!settled || !g_session.MatchLeave()) { g_session.MatchAbort("quit", "quit_char_select"); }
                g_leaveQuitMs = 0;
            }
        }
        if (g_leaveBox.Masks()) { return; }
    }
    if (InviteUiLocked())
    {
        const ranked::InviteState st = InviteShownLocked().state;
        bool lu = false, ld = false, lo = false;
        netplay::key_ini::LocalMenuKeys(&lu, &ld, &lo);
        const ranked::OfferGate::Act act = g_inviteGate.Update(NowMs(), eTab, escDlg, ok || (fg && lo), no);
        if (!g_inviteGate.Opened() || g_inviteAcceptWait || st == ranked::InviteState::Answered) { return; }
        const bool yes = act == ranked::OfferGate::Act::Ok, refuse = act == ranked::OfferGate::Act::No;
        if (st == ranked::InviteState::Incoming)
        {
            if (g_inviteGate.Ready() && toggle) { g_inviteSel = 1 - g_inviteSel; }
            if (yes && g_inviteSel == 0) { mod::Log("ranked_menu: custom invite - accepted"); g_inviteAcceptWait = true; }
            else if (refuse || yes) { mod::Log("ranked_menu: custom invite - refused by input"); g_session.RespondInvite(false, NowMs()); }
        }
        else if (yes || refuse)
        {
            if (g_inviteAsk.on || st == ranked::InviteState::Waiting) { mod::Log("ranked_menu: custom invite - cancelled by input"); g_inviteAsk = InviteAsk(); g_session.CancelInvite(); }
            else { g_inviteMsg.clear(); }
        }
        return;
    }
    if (phase == ranked::SessionPhase::Found)
    {
        if (v.offer.matchId != g_dialogMatchId)
        {
            g_dialogMatchId = v.offer.matchId; g_dialogSel = 0; g_offerGate.Reset(NowMs()); g_offerFoundMs = NowMs();
            mod::Log("ranked_menu: offer shown mode=%s role=%s withinMs=%d", v.offer.mode.c_str(), v.offer.role.c_str(), v.offer.acceptWithinMs);
            mod::Log("ranked_menu: offer state foreground=%d autoAccept=%d", fg ? 1 : 0, g_autoAccept ? 1 : 0);   // 時間切れの原因を調べるため
            if (!fg || !g_autoAccept) { NotifyOfferArrived(); }
        }
        if (g_autoAccept && g_autoAcceptedMatch != v.offer.matchId)
        {
            g_autoAcceptedMatch = v.offer.matchId;   // 成立ごとに、1回だけ
            mod::Log("ranked_menu: offer ACCEPT automatically");
            g_session.Accept();
            g_waitGate.Reset(NowMs(), true); g_waitIgnoredLogged = false;
            return;
        }
        // まず、細い帯で知らせる。Tab か決定で、確認のダイアログが開く。対戦画面（トレーニングなど）では、ゲームのメニュー用の入力が来ないので、
        // この PC の 1P の A（LocalMenuKeys）も、決定として見る
        bool lu = false, ld = false, lo = false;
        netplay::key_ini::LocalMenuKeys(&lu, &ld, &lo);
        const ranked::OfferGate::Act act = g_offerGate.Update(NowMs(), eTab || eF2, escDlg, ok || (fg && lo), no);
        if (act == ranked::OfferGate::Act::Open) { mod::Log("ranked_menu: offer window opened by %s", eTab ? "tab" : "confirm"); return; }
        if (!g_offerGate.Opened()) { return; }
        if (g_offerGate.Ready() && toggle) { g_dialogSel = 1 - g_dialogSel; }
        const bool yes = act == ranked::OfferGate::Act::Ok, refuse = act == ranked::OfferGate::Act::No;
        if (yes && g_dialogSel == 0)
        {
            mod::Log("ranked_menu: offer ACCEPT by input ok=%d sel=%d (key/game/pad ok=%d/%d/%d)", yes ? 1 : 0, g_dialogSel, key(VK_RETURN) || key('Z') ? 1 : 0, gi.ok ? 1 : 0, pad.a ? 1 : 0);
            g_session.Accept();
            g_waitGate.Reset(NowMs(), false); g_waitIgnoredLogged = false;
        }
        else if (refuse || (yes && g_dialogSel == 1))
        {
            mod::Log("ranked_menu: offer DECLINE by input no=%d esc=%d ok=%d sel=%d (key/game/pad no=%d/%d/%d)", refuse ? 1 : 0, escDlg ? 1 : 0, yes ? 1 : 0, g_dialogSel, key('X') ? 1 : 0, gi.no ? 1 : 0, pad.b ? 1 : 0);
            g_session.Decline();
        }
    }
    else if (phase == ranked::SessionPhase::Accepted)
    {
        bool lu = false, ld = false, lo = false;
        netplay::key_ini::LocalMenuKeys(&lu, &ld, &lo);
        const uint64_t tMs = NowMs();
        const bool any = ok || no || (fg && lo);
        const ranked::WaitGate::Act act = g_waitGate.Update(tMs, escDlg, any, WaitButtonsUsable());
        const auto log = [&](const char* what) {
            mod::Log("ranked_menu: waiting for the opponent - %s (auto=%d waited=%dms enter=%d z=%d x=%d esc=%d game=%d local=%d pad a/b=%d/%d menu=%d)", what, g_waitGate.Automatic() ? 1 : 0,
                     static_cast<int>(g_waitGate.WaitedMs(tMs)), key(VK_RETURN) ? 1 : 0, key('Z') ? 1 : 0, key('X') ? 1 : 0, escDlg ? 1 : 0, gi.ok ? 1 : 0, (fg && lo) ? 1 : 0, pad.a ? 1 : 0, pad.b ? 1 : 0, WaitButtonsUsable() ? 1 : 0);
        };
        if (act != ranked::WaitGate::Act::None)
        {
            log(act == ranked::WaitGate::Act::Esc ? "DECLINE by Esc" : "DECLINE by button");
            g_session.Decline();
        }
        else if ((any || escDlg) && !g_waitIgnoredLogged) { g_waitIgnoredLogged = true; log("input ignored"); }   // 1 回の待ちに 1 行だけ
    }
}

std::string TierText(const ranked::RankInfo& r);
void NoteRankImage(const std::string& rankName, int tier);
const ranked::SessionView* PreviewSession();

// プロフィールのタブの中身（g_mutex を持って呼ぶ）
// 名前の前に称号を付ける（「【初段】aikatsu.」）。称号が分からなければ、名前だけ
std::string WithTitle(const std::string& name, const ranked::TitleRef& ref)
{
    const std::string& titleId = ref.id;
    const std::string& titleChar = ref.chr;
    const int titleYears = ref.years;
    if (const auto cat = ranked::GetTitleCatalog())
    {
        // Names from the server: new titles show up without a mod update. Japanese is used only when the screen font can draw it.
        const std::string text = ranked::CatalogTitleText(*cat, titleId, netplay::i18n::IsTranslationActive(), titleChar, titleYears,
                                                          [](const std::string& s) { return netplay::debug_overlay::SettingsFontHasText(s); });
        if (!text.empty()) { netplay::title_plate::NoteText(text, ranked::TitleImageId(*cat, ref, netplay::i18n::IsTranslationActive())); }   // プレート画像があれば、描画側が、この文字の代わりに出す
        return text.empty() ? name : std::string("[") + text + "] " + name;
    }
    const std::string en = ranked::TitleEnglish(titleId);
    if (en.empty()) { return name; }
    char text[160] = {};
    const char* fmt = netplay::i18n::Tr(en.c_str());
    if (en.find("%s") != std::string::npos)
    {
        if (titleChar.empty()) { return name; }                      // the character is missing: show the name only
        std::snprintf(text, sizeof(text), fmt, netplay::i18n::Tr(titleChar.c_str()));
    }
    else if (en.find("%d") != std::string::npos)
    {
        if (titleYears <= 0) { return name; }
        std::snprintf(text, sizeof(text), fmt, titleYears);
    }
    else { std::snprintf(text, sizeof(text), "%s", fmt); }
    return std::string("[") + text + "] " + name;
}

int g_backBtn = 0;   // マルチメニュー: 「戻る」の行のカーソル。0 戻る / 1 タイトルへ / 2 キャラ選択へ（対戦画面だけ）

// いまの画面の番号（ゲームの 0x00790148: 0 タイトル、1 キャラ選択、2 読み込み、3 対戦）。読めなければ 0xFF
uint8_t ReadScreenIndex()
{
    __try { return *reinterpret_cast<const volatile uint8_t*>(0x00790148); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0xFF; }
}

// 「よく使っているキャラ」: 自分の戦績で、試合数がいちばん多いキャラ。1回も使っていなければ、長森
// （戦績が読めるまでは、前に保存した値。それも無ければ、長森）
std::string MainCharKey()
{
    if (g_snap.haveDetail)
    {
        std::string found;
        for (const ranked::ProfileDetail::CharStat& cs : g_snap.detail.characters)
        {
            const std::string k = CharKeyFromServerName(cs.name);
            if (!k.empty() && netplay::chara_art::FindByKey(k) >= 0) { found = k; break; }
        }
        g_charKey = found.empty() ? std::string("nagamori") : found;
    }
    else if (g_charKey.empty()) { return "nagamori"; }
    return g_charKey;
}

// プロフィールの画面（自分・相手）の、中身をつくる（g_mutex を持って呼ぶ）
void FillProfileCard(DialogInfo::ProfileCard* out, const std::string& name, const ranked::Profile* pr, const ranked::ProfileDetail& d, int charIdx, const char* charLabel)
{
    using netplay::i18n::Tr;
    char buf[128] = {};
    DialogInfo::ProfileCard& pc = *out;
    pc = DialogInfo::ProfileCard();
    pc.valid = true;
    pc.name = name;
    pc.charLabel = charLabel;
    if (pr != nullptr)
    {
        const std::string wt = WithTitle(std::string(), pr->title);   // "[称号] " か、空
        if (wt.size() > 3 && wt[0] == '[') { const size_t e = wt.find(']'); if (e != std::string::npos) { pc.titleText = wt.substr(1, e - 1); } }
        pc.rankText = TierText(pr->rank);
    }
    if (d.hasRating) { char r2[48] = {}; std::snprintf(r2, sizeof(r2), Tr("Rating %d"), d.rating); pc.ratingText = r2; }
    std::snprintf(buf, sizeof(buf), "%s %d", Tr("Games"), d.games);
    pc.gamesText = buf;
    pc.charIdx = charIdx;
    if (pc.charIdx >= 0) { pc.charName = Tr(netplay::chara_art::Get(pc.charIdx).name); }
    for (const ranked::ProfileDetail::CharStat& cs : d.characters)
    {
        DialogInfo::ProfileCard::Slice sl;
        const std::string k = CharKeyFromServerName(cs.name);
        const int ci = k.empty() ? -1 : netplay::chara_art::FindByKey(k);
        sl.name = ci >= 0 ? std::string(Tr(netplay::chara_art::Get(ci).name)) : cs.name;
        sl.games = cs.games;
        pc.slices.push_back(std::move(sl));
    }
    const char* labels[3] = {"Ranked", "Free", "Custom"};
    const ranked::WinLoss* recs[3] = {&d.rankedRecord, &d.freeRecord, &d.customRecord};
    for (int i = 0; i < 3; ++i)
    {
        char wl[64] = {};
        std::snprintf(wl, sizeof(wl), Tr("%dW %dL %dD"), recs[i]->wins, recs[i]->losses, recs[i]->draws);
        char rate[16] = "-";
        if (recs[i]->wins + recs[i]->losses > 0) { std::snprintf(rate, sizeof(rate), "%d%%", (recs[i]->wins * 100) / (recs[i]->wins + recs[i]->losses)); }
        pc.rec[i].label = Tr(labels[i]); pc.rec[i].wl = wl; pc.rec[i].rate = rate;
    }
    int shown = 0;
    for (const ranked::RecentMatch& m : d.recent)
    {
        if (shown++ >= 3) { break; }
        DialogInfo::ProfileCard::Recent rc;
        rc.mode = Tr(m.mode == "ranked" ? "Ranked" : m.mode == "free" ? "Free" : "Custom");
        rc.opp = m.opponent;
        char score[24] = {};
        std::snprintf(score, sizeof(score), "%d - %d", m.scoreMe, m.scoreOpp);
        rc.score = score;
        rc.result = Tr(m.result == "win" ? "Win" : m.result == "lose" ? "Lose" : "Draw");
        if (m.hasDelta) { char dl2[24] = {}; std::snprintf(dl2, sizeof(dl2), "  %+d", m.delta); rc.result += dl2; }
        rc.kind = m.result == "win" ? 4 : m.result == "lose" ? 5 : 0;
        pc.recent.push_back(std::move(rc));
    }
    pc.noRecent = Tr("No matches yet.");
    if (!d.presence.empty()) { pc.presence = Tr(d.presence == "offline" ? "Offline" : d.presence == "searching" ? "Searching" : d.presence == "in_match" ? "In a match" : "Online"); }
}

void BuildProfileLines(DialogInfo* p)
{
    using netplay::i18n::Tr;
    auto add = [&](int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line;
        line.kind = kind; line.left = l; line.mid = m; line.right = r;
        p->profLines.push_back(std::move(line));
    };
    if (g_snap.phase == Phase::Loading || g_snap.phase == Phase::Idle) { add(0, "..."); return; }
    if (g_snap.phase == Phase::Failed) { add(0, "ERROR: " + g_snap.error); return; }
    if (!g_snap.registered) { add(0, RegisterHint()); return; }
    char buf[128] = {};
    add(2, g_snap.haveMe ? WithTitle(g_snap.me.name, g_snap.me.title) : g_playerName, "", g_snap.haveMe ? TierText(g_snap.me.rank) : std::string());
    const ranked::ProfileDetail& d = g_snap.detail;
    if (!g_snap.haveDetail) { add(0, "-"); return; }
    {
        std::snprintf(buf, sizeof(buf), "%s %d", Tr("Games"), d.games);
        std::string right;
        if (d.hasRating) { char r[48] = {}; std::snprintf(r, sizeof(r), Tr("Rating %d"), d.rating); right = r; }
        add(0, buf, "", right);
    }
    FillProfileCard(&p->prof, g_snap.haveMe ? g_snap.me.name : g_playerName, g_snap.haveMe ? &g_snap.me : nullptr, d, netplay::chara_art::FindByKey(MainCharKey()), Tr("Main Character"));
    if (g_snap.haveMe && !g_snap.me.id.empty())   // 自分のプロフィールだけ。長い ID は、先頭8字と末尾4字に縮める（トークンではない）
    {
        const std::string& id = g_snap.me.id;
        p->prof.userId = id.size() > 14 ? (id.substr(0, 8) + ".." + id.substr(id.size() - 4)) : id;
    }
    p->prof.rename = Tr("Keyboard R / Pad Y : CHANGE NAME   H / X : HANDOVER");
    add(7, Tr("Keyboard R / Pad Y : CHANGE NAME   H / X : HANDOVER"));
    add(1, Tr("Record"));
    auto rec = [&](const char* label, const ranked::WinLoss& w) {
        char wl[64] = {};
        std::snprintf(wl, sizeof(wl), Tr("%dW %dL %dD"), w.wins, w.losses, w.draws);
        char rate[16] = "-";
        if (w.wins + w.losses > 0) { std::snprintf(rate, sizeof(rate), "%d%%", (w.wins * 100) / (w.wins + w.losses)); }
        add(0, Tr(label), wl, rate);
    };
    rec("Ranked", d.rankedRecord);
    rec("Free", d.freeRecord);
    rec("Custom", d.customRecord);
    add(6, "");
    add(1, Tr("Recent matches"));
    if (d.recent.empty()) { add(0, Tr("No matches yet.")); return; }
    int shown = 0;
    for (const ranked::RecentMatch& m : d.recent)
    {
        if (shown++ >= 3) { break; }
        const char* modeKey = m.mode == "ranked" ? "Ranked" : m.mode == "free" ? "Free" : "Custom";
        char score[24] = {};
        std::snprintf(score, sizeof(score), "%d - %d", m.scoreMe, m.scoreOpp);
        std::string right = Tr(m.result == "win" ? "Win" : m.result == "lose" ? "Lose" : "Draw");
        if (m.hasDelta) { char dl[24] = {}; std::snprintf(dl, sizeof(dl), "  %+d", m.delta); right += dl; }
        add(m.result == "win" ? 4 : m.result == "lose" ? 5 : 0, std::string(Tr(modeKey)) + "  " + m.opponent, score, right);
    }
}

// ランキング・リプレイのタブの中身（g_mutex を持って呼ぶ）
void BuildRankingLines(DialogInfo* p)
{
    using netplay::i18n::Tr;
    auto add = [&](int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line; line.kind = kind; line.left = l; line.mid = m; line.right = r;
        p->profLines.push_back(std::move(line));
    };
    if (g_snap.phase == Phase::Loading || g_snap.phase == Phase::Idle) { add(0, "..."); return; }
    if (g_snap.phase == Phase::Failed) { add(0, "ERROR: " + g_snap.error); return; }
    add(1, Tr("Ranking"));
    if (!g_snap.haveLeaders) { add(0, "-"); return; }
    if (g_snap.leaders.empty()) { add(0, Tr("No ranked players yet.")); return; }
    const std::string me = g_snap.haveMe ? g_snap.me.name : g_playerName;
    const size_t kTop = 8;
    size_t mine = g_snap.leaders.size();
    for (size_t i = 0; i < g_snap.leaders.size(); ++i) { if (!me.empty() && g_snap.leaders[i].name == me) { mine = i; break; } }
    auto row = [&](size_t i) {
        const ranked::LeaderRow& r = g_snap.leaders[i];
        char pos[24] = {};
        std::snprintf(pos, sizeof(pos), "%d", r.position);
        add(i == mine ? 3 : 0, std::string(pos) + "  " + WithTitle(r.name, r.title), "", TierText(r.rank));
    };
    for (size_t i = 0; i < g_snap.leaders.size() && i < kTop; ++i) { row(i); }
    if (mine >= kTop && mine < g_snap.leaders.size()) { add(0, "..."); row(mine); }
    else if (mine >= g_snap.leaders.size() && g_snap.registered) { add(0, "..."); add(3, "-  " + me, "", g_snap.haveMe ? TierText(g_snap.me.rank) : std::string()); }
}

void BuildReplayLines(DialogInfo* p)
{
    using netplay::i18n::Tr;
    auto add = [&](int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line; line.kind = kind; line.left = l; line.mid = m; line.right = r;
        p->profLines.push_back(std::move(line));
    };
    if (g_snap.phase == Phase::Loading || g_snap.phase == Phase::Idle) { add(0, "..."); return; }
    if (g_snap.phase == Phase::Failed) { add(0, "ERROR: " + g_snap.error); return; }
    if (!g_snap.registered) { add(0, RegisterHint()); return; }
    add(1, Tr("Replays"));
    if (!g_snap.haveReplays) { add(0, "-"); return; }
    if (g_snap.replays.empty()) { add(0, Tr("No replays yet.")); return; }
    int shown = 0;
    for (const ranked::ReplayRow& r : g_snap.replays)
    {
        if (shown++ >= 6) { break; }
        const char* modeKey = r.mode == "ranked" ? "Ranked" : r.mode == "free" ? "Free" : "Custom";
        char when[24] = {};
        if (r.at > 0)
        {
            const time_t t = static_cast<time_t>(r.at / 1000);
            struct tm tmv = {};
            if (localtime_s(&tmv, &t) == 0) { std::strftime(when, sizeof(when), "%m/%d %H:%M", &tmv); }
        }
        std::string right = Tr(r.result == 1 ? "Win" : r.result == 0 ? "Lose" : "Draw");
        if (r.videos > 0) { right += std::string("  ") + Tr("Video"); }
        add(r.result == 1 ? 4 : r.result == 0 ? 5 : 0, std::string(Tr(modeKey)) + "  " + r.opponent, when, right);
    }
}

// ランキング・リプレイの全画面（SF6 の並び）: 一覧と、カード（g_mutex を持って呼ぶ）
// ---- リプレイの画面（ランチャー版と同じ: サーバーの全リプレイを検索 → 試合 → 本 → ゲームの REPLAY 枠へ保存 / 動画を開く）
constexpr int kReplayPage = 20;   // サーバーから 1 度に読む数。画面の 1 ページ（kReplayPageRows）の倍数にする
static_assert(kReplayPage % kReplayPageRows == 0, "a server page must hold whole screen pages");
struct ReplayUi
{
    int mode = 0;                 // 0 すべて / 1 ランク / 2 フリー
    bool mine = false, video = false;
    int offset = 0, total = 0;
    int shown = 0;                // いま items に入っている分の offset（読んでいる間は、offset と違う）
    int nextSel = -1;             // 読み終わったら選ぶ行（ページ送りで、前後の分を読むとき）
    int level = 0;                // 0 試合の一覧 / 1 その試合の、本の一覧
    int matchSel = 0;             // level 1 に入ったときの、試合の一覧の位置
    bool filterFocus = false;
    int filterSel = 0;
    bool busy = false;
    bool failed = false;
    unsigned seq = 0;
    std::vector<ranked::ReplayMatch> items;
    std::map<std::string, std::string> saved;   // "matchId/gameNo" -> "ページ-番"
    std::string note;
    uint64_t noteUntilMs = 0;
    std::string videoBusyId;      // いま動画をダウンロードしている本
    int col = 0;                  // 本の一覧のカーソル: 0 保存 / 1 動画
};
ReplayUi g_rs;

void ReplayNoteLocked(const std::string& t, uint64_t ms = 6000) { g_rs.note = t; g_rs.noteUntilMs = NowMs() + ms; }

void ReplaySearchLocked()
{
    const unsigned seq = ++g_rs.seq;
    g_rs.busy = true;
    const std::string url = g_serverUrl, token = g_token;
    const std::string mode = g_rs.mode == 1 ? "ranked" : g_rs.mode == 2 ? "free" : "";
    const bool mine = g_rs.mine, video = g_rs.video;
    const int offset = g_rs.offset;
    std::thread([=]() {
        ranked::ReplaySearch res;
        std::string err;
        const bool ok = ranked::FetchReplaySearch(url, token, mode, mine, video, offset, kReplayPage, &res, &err);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (seq != g_rs.seq) { return; }   // もっと新しい検索が出ている
        g_rs.busy = false;
        g_rs.failed = !ok;
        if (ok)
        {
            g_rs.items = std::move(res.items); g_rs.total = res.total; g_rs.shown = offset;
            if (g_rs.nextSel >= 0 && g_multi == 4 && g_panelTab == 4 && g_rs.level == 0) { g_subSel = g_rs.nextSel; }   // 多すぎる分は、画面を作るときに直る
        }
        g_rs.nextSel = -1;
        if (!ok) { g_rs.items.clear(); g_rs.total = 0; mod::Log("ranked_menu: replay search failed (%s)", err.c_str()); }
    }).detach();
}

void LoadSavedListLocked();

// 一覧の、全体で row 番目（0 から）の試合へ動く。読んである分の外なら、その分を読んでから動く
void ReplayGoLocked(int row)
{
    if (g_rs.busy || row < 0 || row >= g_rs.total) { return; }
    const int off = row / kReplayPage * kReplayPage;
    if (off == g_rs.shown) { g_subSel = row - off; return; }
    g_rs.offset = off;
    g_rs.nextSel = row - off;
    ReplaySearchLocked();
}

void ReplayEnterLocked()
{
    g_rs.items.clear(); g_rs.total = 0; g_rs.shown = 0; g_rs.nextSel = -1;
    g_rs.level = 0; g_rs.matchSel = 0; g_rs.offset = 0; g_rs.filterFocus = false; g_rs.filterSel = 0; g_rs.note.clear();
    g_subSel = 0;
    LoadSavedListLocked();
    ReplaySearchLocked();
}

std::wstring GameReplayDir()
{
    wchar_t exe[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(sizeof(exe) / sizeof(exe[0])));
    std::wstring dir(exe);
    const size_t slash = dir.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash + 1)) + L"replay\\";
}

// ゲームのリプレイ画面は、replay\ の data{ページ}-{番}.rep（9 x 9 枠）だけを読む。空き（無い・0 バイト）に保存。中身のある枠は、上書きしない。
// 同じ中身が、すでにあれば、そこを返す。戻り値: ページ*10+番（0 = 空きなし、-1 = 失敗）
int SaveReplayToSlot(const std::string& bytes)
{
    const std::wstring dir = GameReplayDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    int freeSlot = 0;
    for (int page = 1; page <= 9; ++page)
    {
        for (int slot = 1; slot <= 9; ++slot)
        {
            const std::wstring path = dir + L"data" + std::to_wstring(page) + L"-" + std::to_wstring(slot) + L".rep";
            WIN32_FILE_ATTRIBUTE_DATA fa = {};
            unsigned long long size = 0;
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) { size = (static_cast<unsigned long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow; }
            if (size == 0) { if (freeSlot == 0) { freeSlot = page * 10 + slot; } continue; }
            if (size != bytes.size()) { continue; }
            const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) { continue; }
            std::string cur(bytes.size(), '\0');
            DWORD got = 0;
            const bool same = ReadFile(h, &cur[0], static_cast<DWORD>(cur.size()), &got, nullptr) && got == cur.size() && cur == bytes;
            CloseHandle(h);
            if (same) { return page * 10 + slot; }
        }
    }
    if (freeSlot == 0) { return 0; }
    const std::wstring path = dir + L"data" + std::to_wstring(freeSlot / 10) + L"-" + std::to_wstring(freeSlot % 10) + L".rep";
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return -1; }
    DWORD wrote = 0;
    const bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) && wrote == bytes.size();
    CloseHandle(h);
    return ok ? freeSlot : -1;
}

// 保存済みの記録は、replay\\efz_rank_saved.txt に残す（ゲームを再起動しても、「保存済み」が分かる）。
// 1 行: 試合ID/本<TAB>ページ-番。その枠のファイルが、いまも中身ありのときだけ、有効にする（ゲームの画面で消された枠は、また保存できる）。
std::wstring SavedListPath() { return GameReplayDir() + L"efz_rank_saved.txt"; }

bool SlotHasData(const std::string& slot)
{
    int page = 0, num = 0;
    if (std::sscanf(slot.c_str(), "%d-%d", &page, &num) != 2 || page < 1 || page > 9 || num < 1 || num > 9) { return false; }
    const std::wstring path = GameReplayDir() + L"data" + std::to_wstring(page) + L"-" + std::to_wstring(num) + L".rep";
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh != 0 || fa.nFileSizeLow > 0);
}

void LoadSavedListLocked()
{
    g_rs.saved.clear();
    const HANDLE h = CreateFileW(SavedListPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return; }
    std::string text(1 << 20, '\0');
    DWORD got = 0;
    if (!ReadFile(h, &text[0], static_cast<DWORD>(text.size()), &got, nullptr)) { got = 0; }
    CloseHandle(h);
    text.resize(got);
    size_t pos = 0;
    while (pos < text.size())
    {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) { end = text.size(); }
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
        const size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || line.size() > 120) { continue; }
        const std::string slot = line.substr(tab + 1);
        if (SlotHasData(slot)) { g_rs.saved[line.substr(0, tab)] = slot; }
    }
}

void StoreSavedListLocked()
{
    std::string text;
    for (const auto& kv : g_rs.saved) { text += kv.first + "\t" + kv.second + "\n"; }
    const HANDLE h = CreateFileW(SavedListPath().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return; }
    DWORD wrote = 0;
    WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr);
    CloseHandle(h);
}

void ReplaySaveGameLocked()
{
    if (g_rs.busy || g_rs.level != 1 || g_rs.matchSel < 0 || g_rs.matchSel >= static_cast<int>(g_rs.items.size())) { return; }
    const ranked::ReplayMatch& m = g_rs.items[static_cast<size_t>(g_rs.matchSel)];
    if (g_subSel < 0 || g_subSel >= static_cast<int>(m.games.size())) { return; }
    const ranked::ReplayGame game = m.games[static_cast<size_t>(g_subSel)];
    if (game.replayId.empty()) { ReplayNoteLocked(netplay::i18n::Tr("No replay file for this game")); return; }
    const std::string key = m.matchId + "/" + std::to_string(game.no);
    const auto done = g_rs.saved.find(key);
    if (done != g_rs.saved.end())
    {
        char msg[96] = {};
        std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Already saved in slot %s"), done->second.c_str());
        ReplayNoteLocked(msg);
        return;
    }
    const std::string url = g_serverUrl, token = g_token;
    ReplayNoteLocked(netplay::i18n::Tr("Saving..."), 60000);
    g_rs.busy = true;
    std::thread([game, key, url, token]() {
        std::string bytes, err;
        int slot = -1;
        const bool got = ranked::DownloadReplay(url, token, game.replayId, &bytes, &err);
        if (got) { slot = SaveReplayToSlot(bytes); } else { mod::Log("ranked_menu: replay download failed (%s)", err.c_str()); }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_rs.busy = false;
        if (slot > 0)
        {
            char buf[16] = {};
            std::snprintf(buf, sizeof(buf), "%d-%d", slot / 10, slot % 10);
            g_rs.saved[key] = buf;
            StoreSavedListLocked();
            char msg[96] = {};
            std::snprintf(msg, sizeof(msg), netplay::i18n::Tr("Saved to slot %s of the game's REPLAY"), buf);
            ReplayNoteLocked(msg);
        }
        else if (slot == 0) { ReplayNoteLocked(netplay::i18n::Tr("The game's REPLAY slots are full")); }
        else { ReplayNoteLocked(netplay::i18n::Tr("Could not save the replay")); }
    }).detach();
}

// 動画: <ゲームのフォルダ>\\videos\\<試合>_<本>_<リプレイ8桁>.mp4（サーバーの名前と同じ）
std::wstring VideoPathFor(const std::string& matchId, const ranked::ReplayGame& g)
{
    const std::string name = matchId + "_" + std::to_string(g.no) + "_" + g.replayId.substr(0, 8) + ".mp4";
    std::wstring dir = GameReplayDir();   // ...\\replay\\
    dir.erase(dir.size() - 7);            // "replay\\" を除く
    return dir + L"videos\\" + std::wstring(name.begin(), name.end());
}

bool VideoDownloaded(const std::string& matchId, const ranked::ReplayGame& g)
{
    if (g.replayId.size() < 8) { return false; }
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    return GetFileAttributesExW(VideoPathFor(matchId, g).c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh != 0 || fa.nFileSizeLow > 1000);
}

// 動画のボタン: まだ → ダウンロード（そのあと「動画再生」に変わる）。済み → 再生（普段使いのプレーヤーで開く）
void ReplayVideoLocked()
{
    if (g_rs.busy || g_rs.level != 1 || g_rs.matchSel < 0 || g_rs.matchSel >= static_cast<int>(g_rs.items.size())) { return; }
    const ranked::ReplayMatch& m = g_rs.items[static_cast<size_t>(g_rs.matchSel)];
    if (g_subSel < 0 || g_subSel >= static_cast<int>(m.games.size())) { return; }
    const ranked::ReplayGame game = m.games[static_cast<size_t>(g_subSel)];
    if (game.replayId.size() < 8 || !game.video) { ReplayNoteLocked(netplay::i18n::Tr("No video yet")); return; }
    const std::wstring path = VideoPathFor(m.matchId, game);
    if (VideoDownloaded(m.matchId, game))
    {
        // ゲームの中で再生する（映像＋音）。Media Foundation が無い Windows などで開けなかったときだけ、普段使いのプレーヤーで開く
        std::string perr;
        if (netplay::video_player::Open(path, &perr)) { ReplayNoteLocked(netplay::i18n::Tr("Playing the video")); return; }
        mod::Log("ranked_menu: in-game video playback failed (%s) - opening it with the default player", perr.c_str());
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        ReplayNoteLocked(netplay::i18n::Tr("Playing the video"));
        return;
    }
    const std::string srv = g_serverUrl, token = g_token;
    ReplayNoteLocked(netplay::i18n::Tr("Downloading the video..."), 120000);
    g_rs.busy = true;
    g_rs.videoBusyId = game.replayId;
    std::thread([game, srv, token, path]() {
        std::string url, err;
        long long size = 0;
        bool ok = ranked::FetchVideoInfo(srv, token, game.replayId, &url, &size, &err);
        if (ok)
        {
            std::string bytes;
            // Google ドライブは、組み込みの TLS の証明書一覧に無いので、Windows の標準（WinInet）で受け取る。合言葉は、送らない
            bytes = netplay::lobby::HttpGetViaWinInet(url, 10000, 120000);
            ok = bytes.size() > 1000 && bytes.size() < 100u * 1024u * 1024u && bytes.compare(4, 4, "ftyp") == 0 && (size <= 0 || static_cast<long long>(bytes.size()) == size);
            if (!ok) { err = "download failed (size " + std::to_string(bytes.size()) + ")"; }
            if (ok)
            {
                const std::wstring tmp = path + L".part";
                CreateDirectoryW(path.substr(0, path.find_last_of(L'\\')).c_str(), nullptr);
                const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                DWORD wrote = 0;
                ok = h != INVALID_HANDLE_VALUE && WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) && wrote == bytes.size();
                if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); }
                ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                if (!ok) { DeleteFileW(tmp.c_str()); }
            }
        }
        if (!ok) { mod::Log("ranked_menu: video download failed (%s)", err.c_str()); }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_rs.busy = false;
        g_rs.videoBusyId.clear();
        ReplayNoteLocked(netplay::i18n::Tr(ok ? "Video downloaded: press again to play" : "Could not download the video"));
    }).detach();
}

// ランキングで選んだ人のプロフィール（決定で開く。戻るで一覧に戻る）
struct RankView
{
    bool active = false, busy = false, failed = false;
    unsigned seq = 0;
    int backSel = 0;    // 一覧で選んでいた行
    std::string id;
    ranked::Profile prof;
    ranked::ProfileDetail det;
};
RankView g_rv;

// ---- フレンド / ブロック（サーバーに API があるときだけ、入り口を出す。古いサーバーは 404） ----
struct FriendsData
{
    ranked::FriendSupport support = ranked::FriendSupport::Unknown;
    ranked::FriendList f;
    std::vector<ranked::Person> blocks;
    bool loading = false, loaded = false, failed = false, acting = false;
    long long fetchedAt = 0, startedAt = 0;
    std::string note, token;   // token: 読んだときのアカウント（変わったら、捨てる。表示・記録しない）
};
FriendsData g_fr;
ranked::FriendCursor g_frCur;
ranked::ProfileBar g_pbar;

// 一覧が古ければ、読み直す。g_mutex を持って呼ぶこと
void FriendsEnsureLocked(long long maxAgeMs)
{
    if (g_token.empty() || g_serverUrl.empty()) { return; }
    if (g_fr.token != g_token) { g_fr = FriendsData(); g_fr.token = g_token; }
    if (g_fr.loading) { return; }
    const long long now = NowMs();
    if (g_fr.fetchedAt != 0 && now - g_fr.fetchedAt < maxAgeMs) { return; }
    g_fr.loading = true;
    g_fr.startedAt = now;
    const std::string url = g_serverUrl, token = g_token;
    std::thread([=]() {
        ranked::FriendList f; std::vector<ranked::Person> blocks; int status = 0;
        const bool okF = ranked::FetchFriends(url, token, &f, &status);
        const bool okB = status == 200 && ranked::FetchBlocks(url, token, &blocks);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_fr.token != token) { return; }
        g_fr.loading = false;
        g_fr.fetchedAt = NowMs();
        g_fr.support = ranked::NextSupport(g_fr.support, status);
        g_fr.failed = !(okF && okB);
        if (okF && okB) { g_fr.f = std::move(f); g_fr.blocks = std::move(blocks); g_fr.loaded = true; }
        else if (status != 404) { mod::Log("ranked_menu: friend lists failed (http %d)", status); }
    }).detach();
}

void FriendsActLocked(ranked::FriendAction action, const std::string& id)
{
    if (g_fr.acting || g_token.empty()) { return; }
    g_fr.acting = true;
    g_fr.note.clear();
    const std::string url = g_serverUrl, token = g_token;
    std::thread([=]() {
        const ranked::ApiResult r = ranked::RunFriendAction(url, token, action, id);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_fr.token != token) { return; }
        g_fr.acting = false;
        if (!r.ok) { g_fr.note = netplay::i18n::Tr(ranked::FriendErrorText(r.code)); mod::Log("ranked_menu: friend action failed (http %d %s)", r.status, r.code.c_str()); }
        g_fr.fetchedAt = 0;   // 一覧を読み直す
        FriendsEnsureLocked(0);
    }).detach();
}

// 相手のプロフィールに、ボタンを出せるか
bool ProfileButtonsLocked()
{
    return g_multi == 4 && (g_panelTab == 3 || g_panelTab == 6 || g_panelTab == 8) && g_rv.active && !g_rv.busy && !g_rv.failed
        && g_fr.support == ranked::FriendSupport::Yes && g_fr.loaded && g_fr.token == g_token
        && !(g_snap.haveMe && g_rv.id == g_snap.me.id);
}

// 「カスタムマッチを申し込む」を押せない理由
ranked::InviteRefusal InviteRefusalLocked()
{
    const bool me = g_snap.haveMe && g_rv.id == g_snap.me.id;
    const bool netplayOn = g_netplayHold.Holding() || ranked::HoldsSearch(NetplaySessionNow());
    return ranked::RefuseInvite(me, ranked::RelationOf(g_fr.f, g_fr.blocks, g_rv.id), g_rv.det.presence, g_session.View(NowMs()).phase, netplayOn);
}

void OpenRankViewLocked(const std::string& id)
{
    if (id.empty()) { return; }
    g_pbar = ranked::ProfileBar();
    g_fr.note.clear();
    FriendsEnsureLocked(5000);
    g_rv = RankView();
    g_rv.active = true; g_rv.busy = true; g_rv.id = id; g_rv.backSel = g_subSel;
    static unsigned s_rvSeq = 0;
    const unsigned seq = ++s_rvSeq;
    g_rv.seq = seq;
    const std::string url = g_serverUrl, token = g_token;
    std::thread([=]() {
        ranked::Profile pr; ranked::ProfileDetail dt; std::string err;
        const bool ok = ranked::FetchPlayerProfile(url, token, id, &pr, &dt, &err);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_rv.active || g_rv.id != id || g_rv.seq != seq) { return; }
        g_rv.busy = false; g_rv.failed = !ok;
        if (ok) { g_rv.prof = std::move(pr); g_rv.det = std::move(dt); }
        else { mod::Log("ranked_menu: player profile failed (%s)", err.c_str()); }
    }).detach();
}

// ランキング・プレイヤー一覧の、ページの位置（「2 / 13」）。1 ページに収まるときは、出さない
void SetRankPageText(DialogInfo* p)
{
    if (g_subCount <= kRankPageRows) { return; }
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%d / %d", g_subSel / kRankPageRows + 1, (g_subCount + kRankPageRows - 1) / kRankPageRows);
    p->subPage = buf;
}

void BuildRankViewSub(DialogInfo* p)
{
    using netplay::i18n::Tr;
    auto add = [&](std::vector<DialogInfo::ProfLine>& v, int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line; line.kind = kind; line.left = l; line.mid = m; line.right = r;
        v.push_back(std::move(line));
    };
    p->subReplay = false;
    g_subCount = 0;
    if (g_rv.busy) { add(p->subRows, 0, "..."); return; }
    if (g_rv.failed || !g_rv.det.ok) { add(p->subRows, 0, Tr("Could not load the profile")); return; }
    const ranked::Profile& pr = g_rv.prof;
    const ranked::ProfileDetail& d = g_rv.det;
    {
        // 相手のプロフィール: 自分のプロフィールと同じパネル。左には、よく使うキャラの立ち絵を大きく出す
        int ci = -1;
        for (const ranked::ProfileDetail::CharStat& cs : d.characters) { const std::string k = CharKeyFromServerName(cs.name); if (!k.empty()) { ci = netplay::chara_art::FindByKey(k); if (ci >= 0) { break; } } }
        FillProfileCard(&p->prof, pr.name, &pr, d, ci, Tr("Main Character"));
        p->profView = true; p->subFull = false; p->tabless = true; p->tabIndex = 2;
        p->header = Tr("Profile");
        p->subRows.clear(); p->subCard.clear();
        g_subCount = 0;
        FriendsEnsureLocked(30000);
        if (ProfileButtonsLocked())
        {
            const ranked::Relation rel = ranked::RelationOf(g_fr.f, g_fr.blocks, g_rv.id);
            const std::vector<ranked::FriendAction> acts = ranked::ActionsFor(rel);
            if (g_pbar.sel >= static_cast<int>(acts.size())) { g_pbar.sel = 0; }
            for (size_t i = 0; i < acts.size(); ++i)
            {
                p->profBtns.push_back(Tr(ranked::ActionLabel(acts[i], false)));
                if (acts[i] == ranked::FriendAction::Block) { p->profDangerIdx = static_cast<int>(i); }
            }
            const ranked::InviteRefusal refusal = InviteRefusalLocked();
            const bool onInvite = g_pbar.focused && !g_pbar.confirm && g_pbar.onInvite;
            p->profInvite = Tr("Invite to a custom match");
            p->profInviteOff = refusal != ranked::InviteRefusal::None;
            p->profInviteSel = onInvite;
            p->profBtnSel = (g_pbar.focused && !g_pbar.confirm && !g_pbar.onInvite) ? g_pbar.sel : -1;
            p->backFocus = !g_pbar.focused && !g_pbar.confirm;
            const char* state = rel == ranked::Relation::Friend ? "Friend" : rel == ranked::Relation::Outgoing ? "Request sent"
                : rel == ranked::Relation::Incoming ? "New request" : rel == ranked::Relation::Blocked ? "Blocked" : "";
            if (state[0] != '\0') { p->profState = Tr(state); }
            p->profNote = g_fr.acting ? "..." : g_fr.note;
            if (onInvite && p->profInviteOff) { p->profNote = Tr(ranked::RefusalText(refusal)); }
            if (g_pbar.confirm && g_pbar.askInvite)
            {
                p->confirmOn = true;
                p->confirmSel = g_pbar.confirmYes ? 0 : 1;
                p->confirmDanger = false;
                p->confirmTitle = InviteText("Invite %s to a custom match?", pr.name);
                p->confirmLine1 = Tr("The rating does not change, and there is no limit of games.");
                p->confirmLine2 = Tr("It goes on until one of you quits.");
                p->confirmYes = Tr("Invite");
                p->confirmNo = Tr("Cancel");
            }
            else if (g_pbar.confirm)
            {
                p->confirmOn = true;
                p->confirmSel = g_pbar.confirmYes ? 0 : 1;
                const bool ask = g_pbar.asking == ranked::FriendAction::Request;
                p->confirmDanger = !ask;
                char q[160] = {};
                std::snprintf(q, sizeof(q), Tr(ask ? "Send a friend request to %s?" : "Block %s?"), pr.name.c_str());
                p->confirmTitle = q;
                p->confirmLine1 = Tr(ask ? "If they accept, you appear on each other's friend list." : "You will not be matched with this player, and their chat is hidden.");
                p->confirmLine2 = Tr(ask ? "You can cancel the request from their profile." : "Friendship and requests are removed. The player is not told.");
                p->confirmYes = Tr(ask ? "Send request" : "Block");
                p->confirmNo = Tr("Cancel");
            }
        }
        return;
    }
    char buf[96] = {};
    add(p->subCard, 2, WithTitle(pr.name, pr.title), "", TierText(pr.rank));
    if (d.hasRating) { std::snprintf(buf, sizeof(buf), Tr("Rating %d"), d.rating); add(p->subCard, 0, buf); }
    std::snprintf(buf, sizeof(buf), "%s %d", Tr("Games"), d.games);
    add(p->subCard, 0, buf);
    if (!d.presence.empty())
    {
        add(p->subCard, 3, Tr(d.presence == "offline" ? "Offline" : d.presence == "searching" ? "Searching" : d.presence == "in_match" ? "In a match" : "Online"));
    }
    add(p->subRows, 1, Tr("Record"));
    auto rec = [&](const char* label, const ranked::WinLoss& w) {
        char wl[64] = {};
        std::snprintf(wl, sizeof(wl), Tr("%dW %dL %dD"), w.wins, w.losses, w.draws);
        char rate[16] = "-";
        if (w.wins + w.losses > 0) { std::snprintf(rate, sizeof(rate), "%d%%", (w.wins * 100) / (w.wins + w.losses)); }
        add(p->subRows, 0, Tr(label), "", std::string(wl) + "  " + rate);
    };
    rec("Ranked", d.rankedRecord);
    rec("Free", d.freeRecord);
    rec("Custom", d.customRecord);
    if (!d.characters.empty())
    {
        add(p->subRows, 1, Tr("Characters"));
        int n = 0;
        for (const ranked::ProfileDetail::CharStat& c : d.characters)
        {
            if (n++ >= 3) { break; }
            char gw[48] = {};
            std::snprintf(gw, sizeof(gw), Tr("%d games"), c.games);
            char rate[16] = "-";
            if (c.games > 0) { std::snprintf(rate, sizeof(rate), "%d%%", (c.wins * 100) / c.games); }
            add(p->subRows, 0, c.name, "", std::string(gw) + "  " + rate);
        }
    }
    add(p->subRows, 1, Tr("Recent matches"));
    if (d.recent.empty()) { add(p->subRows, 0, Tr("No matches yet.")); return; }
    int shown = 0;
    for (const ranked::RecentMatch& m : d.recent)
    {
        if (shown++ >= 3) { break; }
        const char* modeKey = m.mode == "ranked" ? "Ranked" : m.mode == "free" ? "Free" : "Custom";
        char score[24] = {};
        std::snprintf(score, sizeof(score), "%d - %d", m.scoreMe, m.scoreOpp);
        add(p->subRows, m.result == "win" ? 4 : m.result == "lose" ? 5 : 0, std::string(Tr(modeKey)) + "  " + m.opponent, "", std::string(score) + "  " + Tr(m.result == "win" ? "Win" : m.result == "lose" ? "Lose" : "Draw"));
    }
}

void BuildRankingSub(DialogInfo* p)
{
    if (g_rv.active)
    {
        BuildRankViewSub(p);
        g_subCount = static_cast<int>(p->subRows.size());
        if (g_subSel >= g_subCount) { g_subSel = g_subCount - 1; }
        if (g_subSel < 0) { g_subSel = 0; }
        p->subSel = g_subSel;
        return;
    }
    using netplay::i18n::Tr;
    auto add = [&](std::vector<DialogInfo::ProfLine>& v, int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line; line.kind = kind; line.left = l; line.mid = m; line.right = r;
        v.push_back(std::move(line));
    };
    p->subReplay = false;
    g_subCount = 0;
    const std::string me = g_snap.haveMe ? g_snap.me.name : g_playerName;
    p->subRank = true;
    auto titleOf = [](const ranked::TitleRef& ref) {
        const std::string w = WithTitle(std::string(), ref);   // "[称号] " か、空
        if (w.size() > 2 && w[0] == '[') { const size_t e = w.find(']'); if (e != std::string::npos) { return w.substr(1, e - 1); } }
        return std::string();
    };
    {
        DialogInfo::RankCard& rk = p->rkcard;
        rk.valid = true;
        rk.name = me;
        if (g_snap.haveMe) { rk.title = titleOf(g_snap.me.title); rk.tier = TierText(g_snap.me.rank); }
        rk.charIdx = netplay::chara_art::FindByKey(MainCharKey());
    }
    // 左: 自分のカード
    add(p->subCard, 2, g_snap.haveMe ? WithTitle(g_snap.me.name, g_snap.me.title) : me, "", g_snap.haveMe ? TierText(g_snap.me.rank) : std::string());
    if (g_snap.phase == Phase::Loading || g_snap.phase == Phase::Idle) { add(p->subRows, 0, "..."); return; }
    if (g_snap.phase == Phase::Failed) { add(p->subRows, 0, "ERROR: " + g_snap.error); return; }
    if (!g_snap.haveLeaders) { add(p->subRows, 0, "-"); return; }
    if (g_snap.leaders.empty()) { add(p->subRows, 0, Tr("No ranked players yet.")); return; }
    size_t mine = g_snap.leaders.size();
    for (size_t i = 0; i < g_snap.leaders.size(); ++i) { if (!me.empty() && g_snap.leaders[i].name == me) { mine = i; break; } }
    char buf[64] = {};
    if (g_snap.haveDetail && g_snap.detail.hasRating) { std::snprintf(buf, sizeof(buf), Tr("Rating %d"), g_snap.detail.rating); add(p->subCard, 0, buf); p->rkcard.rating = buf; }
    if (mine < g_snap.leaders.size()) { std::snprintf(buf, sizeof(buf), "#%d", g_snap.leaders[mine].position); add(p->subCard, 3, buf); p->rkcard.pos = buf; }
    const size_t kMax = kListMax;
    for (size_t i = 0; i < g_snap.leaders.size() && i < kMax; ++i)
    {
        const ranked::LeaderRow& r = g_snap.leaders[i];
        std::snprintf(buf, sizeof(buf), "%d", r.position);
        add(p->subRows, i == mine ? 3 : 0, r.name, buf, TierText(r.rank));
        p->subRows.back().tag = titleOf(r.title);
    }
    if (mine >= kMax && g_snap.registered) { add(p->subRows, 3, me, "-", g_snap.haveMe ? TierText(g_snap.me.rank) : std::string()); p->subRows.back().tag = g_snap.haveMe ? titleOf(g_snap.me.title) : std::string(); }
    g_subCount = static_cast<int>(p->subRows.size());
    if (g_subSel >= g_subCount) { g_subSel = g_subCount - 1; }
    if (g_subSel < 0) { g_subSel = 0; }
    p->subSel = g_subSel;
    SetRankPageText(p);
}

// プレイヤー一覧: カーソルのある人の詳細（よく使うキャラ・戦績）を、止まってから読む（サーバーからの読み取りだけ。1人 60 秒は、読み直さない）
struct PeekEntry { bool ok = false; long long at = 0; ranked::Profile prof; ranked::ProfileDetail det; };
std::map<std::string, PeekEntry> g_peekCache;
std::string g_peekWant, g_peekBusyId;
long long g_peekWantSince = 0;

void PeekFetchLocked(const std::string& id)
{
    g_peekBusyId = id;
    const std::string url = g_serverUrl, token = g_token;
    std::thread([=]() {
        ranked::Profile pr; ranked::ProfileDetail dt; std::string err;
        const bool ok = ranked::FetchPlayerProfile(url, token, id, &pr, &dt, &err);
        std::lock_guard<std::mutex> lock(g_mutex);
        PeekEntry e; e.ok = ok; e.at = NowMs();
        if (ok) { e.prof = std::move(pr); e.det = std::move(dt); } else { mod::Log("ranked_menu: peek failed (%s)", err.c_str()); }
        g_peekCache[id] = std::move(e);
        if (g_peekBusyId == id) { g_peekBusyId.clear(); }
    }).detach();
}

// EFZ Network > Players: 登録済みの全員。左は自分のカード、右は一覧（オンラインの人が先）。決定で、その人のプロフィール（ランキングと同じ画面）
void BuildPlayersSub(DialogInfo* p)
{
    if (g_rv.active)
    {
        BuildRankViewSub(p);
        g_subCount = static_cast<int>(p->subRows.size());
        if (g_subSel >= g_subCount) { g_subSel = g_subCount - 1; }
        if (g_subSel < 0) { g_subSel = 0; }
        p->subSel = g_subSel;
        return;
    }
    using netplay::i18n::Tr;
    auto add = [&](std::vector<DialogInfo::ProfLine>& v, int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line; line.kind = kind; line.left = l; line.mid = m; line.right = r;
        v.push_back(std::move(line));
    };
    p->subReplay = false;
    g_subCount = 0;
    const std::string me = g_snap.haveMe ? g_snap.me.name : g_playerName;
    p->subRank = true; p->subPlayers = true;
    auto titleOf = [](const ranked::TitleRef& ref) {
        const std::string w = WithTitle(std::string(), ref);   // "[称号] " か、空
        if (w.size() > 2 && w[0] == '[') { const size_t e = w.find(']'); if (e != std::string::npos) { return w.substr(1, e - 1); } }
        return std::string();
    };
    {
        DialogInfo::RankCard& rk = p->rkcard;
        rk.valid = true;
        rk.name = me;
        if (g_snap.haveMe) { rk.title = titleOf(g_snap.me.title); rk.tier = TierText(g_snap.me.rank); }
        rk.charIdx = netplay::chara_art::FindByKey(MainCharKey());
        if (g_snap.haveDetail && g_snap.detail.hasRating) { char rb[48] = {}; std::snprintf(rb, sizeof(rb), Tr("Rating %d"), g_snap.detail.rating); rk.rating = rb; }
    }
    add(p->subCard, 2, g_snap.haveMe ? WithTitle(g_snap.me.name, g_snap.me.title) : me, "", g_snap.haveMe ? TierText(g_snap.me.rank) : std::string());
    if (g_snap.phase == Phase::Loading || g_snap.phase == Phase::Idle) { add(p->subRows, 0, "..."); return; }
    if (g_snap.phase == Phase::Failed) { add(p->subRows, 0, "ERROR: " + g_snap.error); return; }
    if (!g_snap.havePlayers) { add(p->subRows, 0, "-"); return; }
    if (g_snap.players.empty()) { add(p->subRows, 0, Tr("No players yet.")); return; }
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), Tr("%d players"), static_cast<int>(g_snap.players.size()));
    add(p->subCard, 0, buf);   // 人数は、新しいカードには出さない（rkcard.pos は、空のまま）
    const size_t kMax = kListMax;
    for (size_t i = 0; i < g_snap.players.size() && i < kMax; ++i)
    {
        const ranked::LeaderRow& r = g_snap.players[i];
        // 状態は、バッジの色と、右の段位の下の小さい文字で見せる（オフラインは、段位だけ）
        std::string label;
        if (r.presence == "online") { label = Tr("Online"); }
        else if (r.presence == "searching") { label = Tr("Searching"); }
        else if (r.presence == "in_match") { label = Tr("In a match"); }
        add(p->subRows, (!me.empty() && r.name == me) ? 3 : 0, r.name, label, TierText(r.rank));
        p->subRows.back().tag = titleOf(r.title);
        p->subRows.back().b2 = r.presence;
    }
    g_subCount = static_cast<int>(p->subRows.size());
    if (g_subSel >= g_subCount) { g_subSel = g_subCount - 1; }
    if (g_subSel < 0) { g_subSel = 0; }
    p->subSel = g_subSel;
    SetRankPageText(p);
    if (g_subSel >= 0 && g_subSel < static_cast<int>(g_snap.players.size()) && g_subSel < static_cast<int>(kMax))
    {
        // 右のカード: カーソルのある人。名前・称号・段位・状態は一覧から、キャラ・レート・戦績は、止まってから読んだもの
        const ranked::LeaderRow& sr = g_snap.players[static_cast<size_t>(g_subSel)];
        const long long now = NowMs();
        if (g_peekWant != sr.id) { g_peekWant = sr.id; g_peekWantSince = now; }
        const auto it = g_peekCache.find(sr.id);
        const bool have = it != g_peekCache.end();
        const bool fresh = have && now - it->second.at < 60000;
        if (!fresh && g_peekBusyId.empty() && now - g_peekWantSince >= 200) { PeekFetchLocked(sr.id); }
        else if (fresh && g_peekBusyId.empty())
        {
            // 止まっている間に、前後の行を、先に読んでおく（カーソルを動かしたとき、すぐ出る）
            for (int dlt : {1, -1, 2, -2})
            {
                const int j = g_subSel + dlt;
                if (j < 0 || j >= static_cast<int>(g_snap.players.size()) || j >= static_cast<int>(kMax)) { continue; }
                const std::string& jid = g_snap.players[static_cast<size_t>(j)].id;
                const auto jt = g_peekCache.find(jid);
                if (jt == g_peekCache.end() || now - jt->second.at >= 60000) { PeekFetchLocked(jid); break; }
            }
        }
        DialogInfo::RankCard& rk = p->rkcard;
        rk = DialogInfo::RankCard();
        rk.valid = true;
        rk.name = sr.name;
        rk.title = titleOf(sr.title);
        rk.tier = TierText(sr.rank);
        const char* ps = sr.presence == "online" ? "Online" : sr.presence == "searching" ? "Searching" : sr.presence == "in_match" ? "In a match" : "Offline";
        if (have && it->second.ok)
        {
            const ranked::ProfileDetail& d = it->second.det;
            if (d.hasRating) { char rb[48] = {}; std::snprintf(rb, sizeof(rb), Tr("Rating %d"), d.rating); rk.rating = rb; }
            for (const ranked::ProfileDetail::CharStat& cs : d.characters)
            {
                const std::string k = CharKeyFromServerName(cs.name);
                const int ci = k.empty() ? -1 : netplay::chara_art::FindByKey(k);
                if (ci >= 0) { rk.charIdx = ci; break; }
            }
            if (rk.charIdx < 0) { rk.charIdx = netplay::chara_art::FindByKey("nagamori"); }   // 使用キャラの記録が無い人は、長森（自分の初期値と同じ）
        }
        rk.lines.push_back(Tr(ps));
    }
}

// EFZ Network > Friends: 上に 4 つの見出し、左に人の行、右に、選んでいる人のカード
void BuildFriendsSub(DialogInfo* p)
{
    if (g_rv.active)
    {
        BuildRankViewSub(p);
        g_subCount = static_cast<int>(p->subRows.size());
        p->subSel = 0;
        return;
    }
    using netplay::i18n::Tr;
    FriendsEnsureLocked(15000);
    p->subReplay = false; p->subRank = true; p->subPlayers = true;
    p->friendsView = true;
    g_subCount = 0;
    auto titleOf = [](const ranked::TitleRef& ref) {
        const std::string w = WithTitle(std::string(), ref);
        if (w.size() > 2 && w[0] == '[') { const size_t e = w.find(']'); if (e != std::string::npos) { return w.substr(1, e - 1); } }
        return std::string();
    };
    const int incoming = static_cast<int>(g_fr.f.incoming.size());
    for (int i = 0; i < 4; ++i) { p->friendHeads[i] = Tr(ranked::SectionLabel(i)); }
    p->friendBadge = incoming;
    if (g_fr.loaded) { ranked::ClampCursor(g_frCur, g_fr.f, g_fr.blocks); }
    p->friendSection = g_frCur.section;
    p->friendOnHeads = g_frCur.onHeads && !g_panelFocusBack;
    p->friendSel = (g_frCur.onHeads || g_panelFocusBack) ? -1 : g_frCur.row;
    p->friendCol = g_frCur.col;
    p->friendNote = ranked::FriendNoteKey(g_fr.acting, g_fr.note, g_fr.failed, g_fr.loaded);
    if (p->friendNote == "Could not load the list") { p->friendNote = netplay::i18n::Tr("Could not load the list"); }
    const std::vector<ranked::Person>& list = ranked::SectionList(g_fr.f, g_fr.blocks, g_frCur.section);
    const std::vector<ranked::FriendAction> acts = ranked::RowActions(static_cast<ranked::FriendSection>(g_frCur.section));
    for (const ranked::Person& person : list)
    {
        DialogInfo::FriendRow r;
        r.name = person.name;
        r.tag = titleOf(person.title);
        r.tier = TierText(person.rank);
        if (!person.presence.empty())
        {
            r.stateKind = person.presence == "online" ? 1 : person.presence == "searching" ? 2 : person.presence == "in_match" ? 3 : 0;
            r.state = Tr(r.stateKind == 1 ? "Online" : r.stateKind == 2 ? "In search" : r.stateKind == 3 ? "In a match" : "Offline");
        }
        for (size_t k = 0; k < acts.size() && k < 2; ++k) { r.btn[k] = Tr(ranked::ActionLabel(acts[k], true)); }
        p->friendRows.push_back(std::move(r));
    }
    if (!g_fr.loaded) { p->friendEmpty = g_fr.failed ? Tr("Could not load the list") : "..."; }
    else if (list.empty())
    {
        static const char* const kEmpty[4] = {"No friends yet. Send a request from a player's profile.", "No requests.", "No requests waiting for an answer.", "No one is blocked."};
        p->friendEmpty = Tr(kEmpty[g_frCur.section]);
    }
    // 右のカード: カーソルのある人（見出しにいるときは、一覧の先頭の人）
    if (g_frCur.row >= 0 && g_frCur.row < static_cast<int>(list.size()))
    {
        const ranked::Person& sr = list[static_cast<size_t>(g_frCur.row)];
        const long long now = NowMs();
        if (g_peekWant != sr.id) { g_peekWant = sr.id; g_peekWantSince = now; }
        const auto it = g_peekCache.find(sr.id);
        const bool have = it != g_peekCache.end();
        if ((!have || now - it->second.at >= 60000) && g_peekBusyId.empty() && now - g_peekWantSince >= 200) { PeekFetchLocked(sr.id); }
        DialogInfo::RankCard& rk = p->rkcard;
        rk.valid = true;
        rk.name = sr.name;
        rk.title = titleOf(sr.title);
        rk.tier = TierText(sr.rank);
        if (have && it->second.ok)
        {
            const ranked::ProfileDetail& d = it->second.det;
            if (d.hasRating) { char rb[48] = {}; std::snprintf(rb, sizeof(rb), Tr("Rating %d"), d.rating); rk.rating = rb; }
            for (const ranked::ProfileDetail::CharStat& cs : d.characters)
            {
                const std::string k = CharKeyFromServerName(cs.name);
                const int ci = k.empty() ? -1 : netplay::chara_art::FindByKey(k);
                if (ci >= 0) { rk.charIdx = ci; break; }
            }
            if (rk.charIdx < 0) { rk.charIdx = netplay::chara_art::FindByKey("nagamori"); }
        }
    }
}

void BuildReplaySub(DialogInfo* p)
{
    using netplay::i18n::Tr;
    auto add = [&](std::vector<DialogInfo::ProfLine>& v, int kind, const std::string& l, const std::string& m = std::string(), const std::string& r = std::string()) {
        DialogInfo::ProfLine line; line.kind = kind; line.left = l; line.mid = m; line.right = r;
        v.push_back(std::move(line));
    };
    p->subReplay = true;
    g_subCount = 0;
    // 絞り込み（モード / 自分の試合 / 動画のある試合）
    p->subFilter[0] = std::string(Tr("Mode")) + ": " + Tr(g_rs.mode == 1 ? "Ranked" : g_rs.mode == 2 ? "Free" : "All");
    p->subFilter[1] = std::string(Tr("Mine")) + ": " + Tr(g_rs.mine ? "On" : "Off");
    p->subFilter[2] = std::string(Tr("Video")) + ": " + Tr(g_rs.video ? "On" : "Off");
    p->subFilterSel = g_rs.filterFocus ? g_rs.filterSel : -1;
    p->subFilterOn[0] = g_rs.mode != 0; p->subFilterOn[1] = g_rs.mine; p->subFilterOn[2] = g_rs.video;
    if (!g_rs.note.empty() && NowMs() < g_rs.noteUntilMs) { p->subNote = g_rs.note; }
    if (!g_snap.registered && g_snap.phase == Phase::Ready) { add(p->subRows, 0, RegisterHint()); return; }
    if (g_rs.busy && g_rs.items.empty()) { add(p->subRows, 0, "..."); return; }
    if (g_rs.failed) { add(p->subRows, 0, Tr("Could not load the replays")); return; }
    if (g_rs.items.empty()) { add(p->subRows, 0, Tr("No replays yet.")); return; }
    auto whenOf = [](long long at) {
        char when[24] = {};
        if (at > 0)
        {
            const time_t t = static_cast<time_t>(at / 1000);
            struct tm tmv = {};
            if (localtime_s(&tmv, &t) == 0) { std::strftime(when, sizeof(when), "%m/%d %H:%M", &tmv); }
        }
        return std::string(when);
    };
    auto modeOf = [](const std::string& m) { return std::string(netplay::i18n::Tr(m == "ranked" ? "Ranked" : m == "free" ? "Free" : "Custom")); };
    char buf[64] = {};
    const int n = static_cast<int>(g_rs.items.size());
    auto titleOf = [](const ranked::TitleRef& ref) {
        if (ref.id.empty()) { return std::string(); }          // 称号を送らない、前の版のサーバー
        const std::string w = WithTitle(std::string(), ref);   // "[称号] " か、空
        const size_t e = w.find(']');
        return w.size() > 2 && w[0] == '[' && e != std::string::npos ? w.substr(1, e - 1) : std::string();
    };
    if (g_rs.level == 0)
    {
        for (const ranked::ReplayMatch& m : g_rs.items)
        {
            std::snprintf(buf, sizeof(buf), "%d - %d", m.hostWins(), m.guestWins());
            const int kind = m.role.empty() ? 0 : (m.winner == m.role ? 4 : m.winner.empty() ? 0 : 5);
            add(p->subRows, kind, m.host + " vs " + m.guest, whenOf(m.at) + "  " + modeOf(m.mode), buf);
            DialogInfo::ProfLine& row = p->subRows.back();
            row.p1 = m.host; row.p2 = m.guest;
            row.t1 = titleOf(m.hostTitle); row.t2 = titleOf(m.guestTitle);
            if (kind == 4) { p->subRows.back().tag = Tr("Win"); } else if (kind == 5) { p->subRows.back().tag = Tr("Lose"); }
        }
        g_subCount = n;
        if (g_subSel >= g_subCount) { g_subSel = g_subCount - 1; }
        if (g_subSel < 0) { g_subSel = 0; }
        p->subSel = g_rs.filterFocus ? -1 : g_subSel;
        p->subReplayList = true;
        {
            const int page = (g_rs.shown + g_subSel) / kReplayPageRows, last = (std::max)(0, g_rs.total - 1) / kReplayPageRows;
            std::snprintf(buf, sizeof(buf), "%d / %d", page + 1, last + 1);
            p->subPage = buf;
            p->subPrev = page > 0; p->subNext = page < last;
        }
        const ranked::ReplayMatch& m = g_rs.items[static_cast<size_t>(g_subSel)];
        add(p->subCard, 2, m.host + " vs " + m.guest);
        add(p->subCard, 0, modeOf(m.mode), "", whenOf(m.at));
        std::snprintf(buf, sizeof(buf), "%d-%d", m.hostWins(), m.guestWins());
        add(p->subCard, 0, Tr("Games"), "", buf);
        int vids = 0; for (const ranked::ReplayGame& g : m.games) { if (g.video) { ++vids; } }
        std::snprintf(buf, sizeof(buf), "%d", vids);
        add(p->subCard, 0, Tr("Video"), "", buf);
        {
            // 新しい詳細カード: 2人の顔・スコア・ゲームごとの行
            DialogInfo::ReplayCard& rc = p->rcard;
            rc.valid = true;
            rc.host = m.host; rc.guest = m.guest;
            std::snprintf(buf, sizeof(buf), "%d - %d", m.hostWins(), m.guestWins());
            rc.score = buf;
            rc.kind = m.role.empty() ? 0 : (m.winner == m.role ? 4 : m.winner.empty() ? 0 : 5);
            rc.tag = rc.kind == 4 ? Tr("Win") : rc.kind == 5 ? Tr("Lose") : "";
            rc.mode = modeOf(m.mode); rc.date = whenOf(m.at);
            rc.videos = vids;
            auto idxOf = [](const std::string& n) { const std::string k = CharKeyFromServerName(n); return k.empty() ? -1 : netplay::chara_art::FindByKey(k); };
            auto nameOf = [&](int ci, const std::string& raw) { return ci >= 0 ? std::string(Tr(netplay::chara_art::Get(ci).name)) : raw; };
            for (const ranked::ReplayGame& g : m.games)
            {
                DialogInfo::ReplayCard::Game rg;
                rg.no = g.no; rg.hi = idxOf(g.hostChar); rg.gi = idxOf(g.guestChar);
                rg.h = nameOf(rg.hi, g.hostChar); rg.g = nameOf(rg.gi, g.guestChar);
                rg.win = g.winner == "host" ? 0 : g.winner == "guest" ? 1 : -1;
                if (rc.hostIdx < 0 && rg.hi >= 0) { rc.hostIdx = rg.hi; rc.hostChar = rg.h; }
                if (rc.guestIdx < 0 && rg.gi >= 0) { rc.guestIdx = rg.gi; rc.guestChar = rg.g; }
                rc.games.push_back(std::move(rg));
            }
        }
    }
    else
    {
        if (g_rs.matchSel >= n) { g_rs.matchSel = n - 1; }
        const ranked::ReplayMatch& m = g_rs.items[static_cast<size_t>(g_rs.matchSel)];
        auto charText = [](const std::string& raw) {   // 表示の言語のキャラ名
            const std::string k = CharKeyFromServerName(raw);
            const int ci = k.empty() ? -1 : netplay::chara_art::FindByKey(k);
            return ci >= 0 ? std::string(Tr(netplay::chara_art::Get(ci).name)) : raw.empty() ? std::string("?") : raw;
        };
        for (const ranked::ReplayGame& g : m.games)
        {
            const std::string key = m.matchId + "/" + std::to_string(g.no);
            const auto sv = g_rs.saved.find(key);
            std::snprintf(buf, sizeof(buf), "%d  ", g.no);
            add(p->subRows, m.role.empty() ? 0 : (g.winner == m.role ? 4 : 5), buf + charText(g.hostChar) + " - " + charText(g.guestChar), g.winner == "host" || g.winner == "guest" ? std::string(Tr("Win")) + ": " + (g.winner == "host" ? m.host : m.guest) : std::string("-"));
            DialogInfo::ProfLine& row = p->subRows.back();
            row.b1 = g.replayId.empty() ? std::string("-") : (sv != g_rs.saved.end() ? sv->second : std::string(Tr("Save")));
            row.b1On = !g.replayId.empty() && sv == g_rs.saved.end();   // 保存済みは、押せない（灰色）
            if (!g.video || g.replayId.empty()) { row.b2 = "-"; row.b2On = false; }
            else if (g_rs.videoBusyId == g.replayId) { row.b2 = "..."; row.b2On = false; }
            else { row.b2 = Tr(VideoDownloaded(m.matchId, g) ? "Play video" : "Video"); }
        }
        p->subCol = g_rs.col;
        g_subCount = static_cast<int>(m.games.size());
        if (g_subSel >= g_subCount) { g_subSel = g_subCount - 1; }
        if (g_subSel < 0) { g_subSel = 0; }
        p->subSel = g_subSel;
        add(p->subCard, 2, m.host + " vs " + m.guest);
        add(p->subCard, 0, modeOf(m.mode), "", whenOf(m.at));
        const ranked::ReplayGame& g = m.games[static_cast<size_t>(g_subSel)];
        std::snprintf(buf, sizeof(buf), "%d", g.no);
        add(p->subCard, 0, Tr("Games"), "", buf);
        add(p->subCard, 0, m.host, "", g.hostChar.empty() ? std::string("?") : g.hostChar);
        add(p->subCard, 0, m.guest, "", g.guestChar.empty() ? std::string("?") : g.guestChar);
        {
            // 新しい詳細カード（選んだ1ゲームだけ）: 2人の顔・そのゲームの勝敗
            DialogInfo::ReplayCard& rc = p->rcard;
            rc.valid = true;
            rc.host = m.host; rc.guest = m.guest;
            rc.score = g.winner == "host" ? "1 - 0" : g.winner == "guest" ? "0 - 1" : "- - -";
            const int gk = m.role.empty() ? 0 : (g.winner == m.role ? 4 : g.winner.empty() ? 0 : 5);
            rc.kind = gk;
            rc.tag = gk == 4 ? Tr("Win") : gk == 5 ? Tr("Lose") : "";
            rc.mode = modeOf(m.mode); rc.date = whenOf(m.at);
            rc.videos = g.video ? 1 : 0;
            auto idxOf = [](const std::string& n) { const std::string k = CharKeyFromServerName(n); return k.empty() ? -1 : netplay::chara_art::FindByKey(k); };
            auto nameOf = [&](int ci, const std::string& raw) { return ci >= 0 ? std::string(Tr(netplay::chara_art::Get(ci).name)) : raw; };
            DialogInfo::ReplayCard::Game rg;
            rg.no = g.no; rg.hi = idxOf(g.hostChar); rg.gi = idxOf(g.guestChar);
            rg.h = nameOf(rg.hi, g.hostChar); rg.g = nameOf(rg.gi, g.guestChar);
            rg.win = g.winner == "host" ? 0 : g.winner == "guest" ? 1 : -1;
            rc.hostIdx = rg.hi; rc.guestIdx = rg.gi; rc.hostChar = rg.h; rc.guestChar = rg.g;
            rc.games.push_back(std::move(rg));
        }
    }
}
// ---- 称号の切り替え（プロフィール画面）。左右で選び、決定で、サーバーへ保存する（g_mutex を持って呼ぶ）
std::vector<std::string> TitleChoicesLocked()   // 持っている称号（サーバーの順）。「おまかせ」は、選択肢に入れない
{
    std::vector<std::string> v;
    const auto cat = ranked::GetTitleCatalog();
    if (!cat) { return v; }
    for (const std::string& id : cat->order) { if (std::find(g_snap.me.titles.begin(), g_snap.me.titles.end(), id) != g_snap.me.titles.end()) { v.push_back(id); } }
    return v;
}

std::string TitleParamKind(const std::string& id)
{
    const auto cat = ranked::GetTitleCatalog();
    if (!cat || id.empty()) { return std::string(); }
    const auto it = cat->titles.find(id);
    return it == cat->titles.end() ? std::string() : it->second.param;
}

int TitleParamCount(const std::string& kind)
{
    if (kind == "years") { return 30; }
    const auto cat = ranked::GetTitleCatalog();
    return (kind == "char" && cat) ? static_cast<int>(cat->charOrder.size()) : 0;
}

ranked::TitleRef TitleChosenRef(const std::vector<std::string>& choices)
{
    ranked::TitleRef r;
    if (g_titleIdx < 0 || g_titleIdx >= static_cast<int>(choices.size())) { return r; }
    r.id = choices[static_cast<size_t>(g_titleIdx)];
    const std::string kind = TitleParamKind(r.id);
    const auto cat = ranked::GetTitleCatalog();
    if (kind == "char" && cat && g_titleParam >= 0 && g_titleParam < static_cast<int>(cat->charOrder.size())) { r.chr = cat->charOrder[static_cast<size_t>(g_titleParam)]; }
    else if (kind == "years") { r.years = g_titleParam + 1; }
    return r;
}

void InitTitleEditLocked()
{
    if (g_titleInit) { return; }
    g_titleInit = true;
    g_titleRow = 0; g_titleIdx = 0; g_titleParam = 0;
    const std::vector<std::string> ch = TitleChoicesLocked();
    if (ch.empty()) { return; }
    for (size_t i = 0; i < ch.size(); ++i) { if (ch[i] == g_snap.me.title.id) { g_titleIdx = static_cast<int>(i); } }
    const std::string kind = TitleParamKind(ch[static_cast<size_t>(g_titleIdx)]);
    const auto cat = ranked::GetTitleCatalog();
    if (kind == "char" && cat) { for (size_t i = 0; i < cat->charOrder.size(); ++i) { if (cat->charOrder[i] == g_snap.me.title.chr) { g_titleParam = static_cast<int>(i); } } }
    else if (kind == "years" && g_snap.me.title.years >= 1 && g_snap.me.title.years <= 30) { g_titleParam = g_snap.me.title.years - 1; }
}

void BuildTitleEdit(DialogInfo* p)
{
    using netplay::i18n::Tr;
    if (!g_snap.haveMe || g_snap.phase != Phase::Ready || g_snap.me.titles.empty() || !ranked::GetTitleCatalog()) { return; }
    InitTitleEditLocked();
    const std::vector<std::string> ch = TitleChoicesLocked();
    if (ch.empty()) { return; }   // 一覧に、持っている称号が 1 つも無い（一覧が古いなど）: 称号の行は出さない
    if (g_titleIdx >= static_cast<int>(ch.size())) { g_titleIdx = 0; g_titleParam = 0; }
    const ranked::TitleRef ref = TitleChosenRef(ch);
    const auto cat = ranked::GetTitleCatalog();
    p->titleEdit = true;
    p->titleLabel = Tr("Title");
    if (ref.id.empty()) { p->titleValue = Tr("Auto"); }
    else
    {
        p->titleValue = ranked::CatalogTitleText(*cat, ref.id, netplay::i18n::IsTranslationActive(), ref.chr.empty() && TitleParamKind(ref.id) == "char" ? std::string() : ref.chr, ref.years,
            [](const std::string& t) { return netplay::debug_overlay::SettingsFontHasText(t); });
        if (p->titleValue.empty()) { p->titleValue = ref.id; }
        else { netplay::title_plate::NoteText(p->titleValue, ranked::TitleImageId(*cat, ref, netplay::i18n::IsTranslationActive())); }
    }
    const std::string kind = TitleParamKind(ref.id);
    const bool hasParam = !kind.empty() && TitleParamCount(kind) > 0;
    p->titleHasParam = false;   // キャラ・年数の行は、出さない（一覧の 2 段目で選ぶ。称号の行に、選んだ結果がそのまま出る）
    p->titleEditing = g_titleEditing;
    if (hasParam)
    {
        p->titleParamLabel = Tr(kind == "char" ? "Character" : "Years");
        if (kind == "years") { p->titleParamValue = std::to_string(ref.years); }
        else
        {
            const auto c = cat->chars.find(ref.chr);
            const bool ja = netplay::i18n::IsTranslationActive();
            p->titleParamValue = c == cat->chars.end() ? ref.chr : (ja && !c->second.first.empty() && netplay::debug_overlay::SettingsFontHasText(c->second.first) ? c->second.first : c->second.second);
        }
    }
    p->titleFocus = g_panelFocusBack ? -1 : 0;
    if (!g_titleNote.empty() && NowMs() < g_titleNoteUntilMs) { p->titleNote = g_titleNote; }
    if (g_titleEditing)
    {
        // 称号の一覧（決定で開く）。1 段目 = 持っている称号、2 段目 = その称号のキャラ・年数
        const bool ja = netplay::i18n::IsTranslationActive();
        const auto canShow = [](const std::string& t) { return netplay::debug_overlay::SettingsFontHasText(t); };
        auto textOf = [&](const ranked::TitleRef& r) {
            std::string t = ranked::CatalogTitleText(*cat, r.id, ja, r.chr, r.years, canShow);
            if (t.empty()) { t = r.id; }
            else { netplay::title_plate::NoteText(t, ranked::TitleImageId(*cat, r, ja)); }
            return t;
        };
        p->titleListOpen = true;
        if (g_titleRow == 0 || !hasParam)
        {
            p->titleListHead = Tr("Choose a title");
            p->titleListSel = g_titleIdx;
            for (size_t i = 0; i < ch.size(); ++i)
            {
                if (ch[i].empty()) { p->titleList.push_back(Tr("Auto")); continue; }
                const std::string k = TitleParamKind(ch[i]);
                if (k.empty()) { ranked::TitleRef r; r.id = ch[i]; p->titleList.push_back(textOf(r)); continue; }
                // キャラ・年数を取る称号: いま付けているものは、そのまま。ほかは「〇〇」を入れた名前（次の段で選ぶ）
                if (ch[i] == g_snap.me.title.id && (!g_snap.me.title.chr.empty() || g_snap.me.title.years > 0)) { p->titleList.push_back(textOf(g_snap.me.title)); continue; }
                const auto it = cat->titles.find(ch[i]);
                const std::string blank = canShow("\xE3\x80\x87\xE3\x80\x87") ? "\xE3\x80\x87\xE3\x80\x87" : "--";   // 〇〇
                std::string name = it == cat->titles.end() ? ch[i] : ranked::FillParam((ja && !it->second.ja.empty() && canShow(it->second.ja)) ? it->second.ja : it->second.en, ja ? blank : std::string("..."));
                { ranked::TitleRef g; g.id = ch[i]; netplay::title_plate::NoteText(name, ranked::TitleImageId(*cat, g, ja)); }   // 「〇〇」のプレート（サーバーにあれば）
                p->titleList.push_back(name);
            }
        }
        else
        {
            p->titleListHead = Tr(kind == "char" ? "Choose a character" : "Choose the years");
            p->titleListSel = g_titleParam;
            const int pc = TitleParamCount(kind);
            for (int i = 0; i < pc; ++i)
            {
                ranked::TitleRef r; r.id = ref.id;
                if (kind == "char") { r.chr = cat->charOrder[static_cast<size_t>(i)]; } else { r.years = i + 1; }
                p->titleList.push_back(textOf(r));
            }
        }
    }
}

void SaveTitleLocked()
{
    if (g_titleBusy.exchange(true)) { return; }
    const std::vector<std::string> ch = TitleChoicesLocked();
    const ranked::TitleRef ref = TitleChosenRef(ch);
    const std::string url = g_serverUrl, token = g_token;
    std::thread([ref, url, token]() {
        std::string err;
        const bool ok = ranked::PutMyTitle(url, token, ref.id, ref.chr, ref.years, &err);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (ok)
        {
            if (!ref.id.empty()) { g_snap.me.title = ref; }
            g_lastFetchMs = 0;   // 静かな更新で、すぐ取り直す
            g_titleNote = netplay::i18n::Tr("Title saved");
        }
        else
        {
            g_titleNote = netplay::i18n::Tr("Could not save the title");
            if (!g_titleEditing) { g_titleInit = false; }   // 選んだ称号のままにせず、いま付いている称号の表示に戻す
            mod::Log("ranked_menu: title save failed (%s)", err.c_str());
        }
        g_titleNoteUntilMs = NowMs() + 3000;
        g_titleBusy = false;
    }).detach();
}

void EnsureKeyCfgLoaded()
{
    if (g_keyCfgLoaded) { return; }
    g_keyCfgLoaded = true;
    g_keyCfgOk = netplay::key_ini::Load(&g_keyCfg);
    g_keyCfgOpened = g_keyCfg;
    netplay::key_ini::LoadPadMap(&g_padMap);
    g_padMapOpened = g_padMap;
}

void SetCtrlNote(const std::string& text)
{
    g_ctrlNote = text;
    g_ctrlNoteUntilMs = NowMs() + 4000;
}

// 1つの項目の、キーボード（KEY.ini）とパッド（mod の層）の割り当てを、並べて見せる。「Q  /  PAD1 Button 1」
std::string BindText(int player, int slot)
{
    netplay::key_ini::Binding k = g_keyCfg.Get(player, slot);
    netplay::key_ini::Binding pd = g_padMap.b[player][slot];
    if (k.device != 0 && k.code != 0 && pd.code == 0) { pd = k; k = netplay::key_ini::Binding(); }   // 古い設定: KEY.ini に、パッドの割り当てが入っている
    const std::string kt = (k.code != 0 && k.device == 0 && !netplay::key_ini::IsReservedDik(k.code)) ? netplay::key_ini::Describe(k) : std::string();
    const std::string pt = pd.code != 0 ? netplay::key_ini::Describe(pd) : std::string();
    if (!kt.empty() && !pt.empty()) { return kt + "  /  " + pt; }
    if (!kt.empty()) { return kt; }
    if (!pt.empty()) { return pt; }
    return "-";
}

// コントローラーのタブ: 左にメニュー、右に8つの割り当て（キーボード = KEY.ini、パッド = mod の層。両方を同時に使える）
void BuildControllerTab(DialogInfo* p)
{
    EnsureKeyCfgLoaded();
    const bool inContent = !g_panelFocusTabs && !g_panelFocusBack;
    p->ctrlTitle = std::string(g_ctrlPlayer == 0 ? "1P " : "2P ") + netplay::i18n::Tr("Controller");
    p->ctrlMenu[0] = netplay::i18n::Tr("Player");
    p->ctrlMenuValue[0] = g_ctrlPlayer == 0 ? "1P" : "2P";
    p->ctrlMenu[1] = netplay::i18n::Tr("Change Keys");
    p->ctrlMenu[2] = netplay::i18n::Tr("Revert");
    p->ctrlMenuSel = (inContent && g_ctrlListSel < 0) ? g_ctrlMenuSel : -1;
    p->ctrlListSel = (inContent && g_ctrlListSel >= 0) ? g_ctrlListSel : -1;
    p->ctrlCapture = g_ctrlCapturing;
    const char* names[8] = {"Up", "Down", "Left", "Right", "Weak", "Medium", "Strong", "SP"};   // A / B / C / D = 弱 / 中 / 強 / SP
    for (int i = 0; i < 8; ++i)
    {
        p->ctrlSlot[i] = netplay::i18n::Tr(names[i]);
        p->ctrlBind[i] = g_ctrlCapturing && i == g_ctrlListSel ? std::string("...")
            : (g_keyCfgOk ? BindText(g_ctrlPlayer, i) : std::string("-"));
    }
    if (!g_keyCfgOk) { p->ctrlNote = netplay::i18n::Tr("KEY.ini was not found"); }
    else if (g_ctrlCapturing && g_ctrlAuto)
    {
        char nb[200] = {};
        std::snprintf(nb, sizeof(nb), "%d / 8   %s", g_ctrlListSel + 1, netplay::i18n::Tr("Press a key, button or stick for each.  Esc / Pad Back: stop   Backspace / Pad Start: skip (clear)"));
        p->ctrlNote = nb;
    }
    else if (g_ctrlCapturing) { p->ctrlNote = netplay::i18n::Tr("Press a key, button or stick.  Esc / Pad Back: cancel   Backspace / Pad Start: clear"); }
    else if (!g_ctrlNote.empty() && NowMs() < g_ctrlNoteUntilMs) { p->ctrlNote = g_ctrlNote; }
}

void DriveInviteLocked();
void EnsureChatConnectionLocked();   // 後ろで定義（探索の接続の仕組みを使う）

bool ChatConnected()
{
    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    return g_client != nullptr && ph != ranked::SessionPhase::Offline && ph != ranked::SessionPhase::Connecting && ph != ranked::SessionPhase::Failed;
}

std::vector<const ranked::ChatPhrase*> ChatItemsOf(const ranked::ChatCatalog& cat, int catIndex)
{
    std::vector<const ranked::ChatPhrase*> out;
    if (catIndex < 0 || catIndex >= static_cast<int>(cat.cats.size())) { return out; }
    for (const ranked::ChatPhrase& ph : cat.phrases) { if (ph.cat == cat.cats[static_cast<size_t>(catIndex)].id) { out.push_back(&ph); } }
    return out;
}

bool ChatCanShow(const std::string& t) { return netplay::debug_overlay::SettingsFontHasText(t); }

std::string ChatLineText(const ranked::ChatCatalog& cat, const ranked::ChatEntry& e)
{
    const ranked::ChatPhrase* ph = ranked::FindChatPhrase(cat, e.phrase);
    if (ph == nullptr) { return std::string(); }   // 新しい一覧にだけある定型文: この一覧には無いので出さない
    return WithTitle(e.name, e.title) + ": " + ranked::ChatText(*ph, netplay::i18n::IsTranslationActive(), ChatCanShow);
}

void BuildChatTab(DialogInfo* p)
{
    EnsureChatConnectionLocked();   // チャットのタブを見ている間は、探していなくても、つないでおく
    if (!g_chatHistoryAsked && ChatConnected()) { g_chatHistoryAsked = true; g_session.RequestChatHistory(); }
    const bool inContent = !g_panelFocusTabs && !g_panelFocusBack;
    const auto cat = ranked::GetChatCatalog();
    const bool ja = netplay::i18n::IsTranslationActive();
    for (const ranked::ChatCat& c : cat->cats) { p->chatCats.push_back(ranked::ChatCatText(c, ja, ChatCanShow)); }
    p->chatCatSel = g_chatCat;
    for (const ranked::ChatPhrase* ph : ChatItemsOf(*cat, g_chatCat)) { p->chatItems.push_back(ranked::ChatText(*ph, ja, ChatCanShow)); }
    p->chatPicker = g_chatPicker;
    p->chatItemSel = (inContent && g_chatPicker) ? g_chatItem : -1;
    p->chatOpenLabel = netplay::i18n::Tr("Open the phrases");
    p->chatHeadPhrases = netplay::i18n::Tr("Phrases");
    p->chatHeadMessages = netplay::i18n::Tr("Messages");
    const std::vector<ranked::ChatEntry> all = ranked::ChatLog::Get().Snapshot();
    std::vector<std::string> lines;
    for (const ranked::ChatEntry& e : all) { const std::string t = ChatLineText(*cat, e); if (!t.empty()) { lines.push_back(t); } }
    for (size_t i = lines.size() > 12 ? lines.size() - 12 : 0; i < lines.size(); ++i) { p->chatLog.push_back(lines[i]); }
    {
        std::vector<DialogInfo::ChatMsg> msgs;
        for (const ranked::ChatEntry& e : all)
        {
            const ranked::ChatPhrase* ph = ranked::FindChatPhrase(*cat, e.phrase);
            if (ph == nullptr) { continue; }
            DialogInfo::ChatMsg m;
            m.name = e.name;
            const std::string wt = WithTitle(std::string(), e.title);   // "[称号] " か、空
            if (wt.size() > 2 && wt[0] == '[') { const size_t en = wt.find(']'); if (en != std::string::npos) { m.title = wt.substr(1, en - 1); } }
            m.text = ranked::ChatText(*ph, ja, ChatCanShow);
            m.mine = e.mine;
            msgs.push_back(std::move(m));
        }
        for (size_t i = msgs.size() > 12 ? msgs.size() - 12 : 0; i < msgs.size(); ++i) { p->chatMsgs.push_back(msgs[i]); }
    }
    if (!ChatConnected())
    {
        // 引き継ぎ・無効化・無効なトークンで止まっているときは、その理由を、ここにも出す（通知は、数秒で消えるので）
        p->chatNote = netplay::i18n::Tr("Not connected to the server yet");
        if (g_yieldedBadToken)
        {
            const ranked::SessionView sv = g_session.View(NowMs());
            p->chatNote = netplay::i18n::Tr(sv.notice == "TOKEN REPLACED" ? "This token was replaced by a transfer"
                : sv.notice == "ACCOUNT DISABLED" ? "This account is disabled" : "This token is not valid now. Enter a handover code (profile screen: H / X)");
        }
    }
    else if (!g_chatNote.empty() && NowMs() < g_chatNoteUntilMs) { p->chatNote = g_chatNote; }
}

void BuildTabLines(DialogInfo* p, int tab)
{
    if (tab == 1) { BuildProfileLines(p); }
    else if (tab == 2) { BuildRankingLines(p); }
    else if (tab == 3) { BuildReplayLines(p); }
}

// 招待の窓の中身（確認の箱と同じ形）
void FillInviteBoxLocked(DialogInfo* d)
{
    using netplay::i18n::Tr;
    const ranked::InviteView iv = InviteShownLocked();
    d->confirmOn = true;
    d->confirmDanger = false;
    d->confirmTag = Tr("Custom Match");
    d->confirmTitle.clear(); d->confirmLine1.clear(); d->confirmLine2.clear(); d->confirmYes.clear(); d->confirmNo.clear();
    d->confirmSel = 0;
    char buf[160] = {};
    if (iv.state == ranked::InviteState::Answered || g_inviteAcceptWait) { d->confirmTitle = Tr("Starting the custom match..."); }
    else if (iv.state == ranked::InviteState::Incoming)
    {
        d->confirmTitle = InviteText("%s invites you to a custom match", iv.name);
        d->confirmLine1 = Tr("The rating does not change, and there is no limit of games.");
        std::snprintf(buf, sizeof(buf), Tr("It goes on until one of you quits. (%d s left)"), iv.secondsLeft);
        d->confirmLine2 = buf;
        d->confirmYes = Tr("Take it");
        d->confirmNo = Tr("Refuse");
        d->confirmSel = g_inviteSel;
    }
    else if (g_inviteAsk.on || iv.state == ranked::InviteState::Waiting)
    {
        d->confirmTitle = InviteText("Waiting for %s to answer", g_inviteAsk.on ? g_inviteAsk.name : iv.name);
        std::snprintf(buf, sizeof(buf), Tr("%d s left"), g_inviteAsk.on ? 30 : iv.secondsLeft);
        d->confirmLine1 = buf;
        d->confirmYes = Tr("Cancel the invitation");
    }
    else { d->confirmTitle = g_inviteMsg; d->confirmYes = Tr("Close"); }
}

void UpdateDialogLocked()
{
    const uint64_t now = NowMs();
    {
        // 受け取った定型文を、左上に出す（パネルを開いている間は、パネルの記録に出るので、出さない）。いちばん新しいものだけ
        const std::vector<ranked::ChatEntry> chatAll = ranked::ChatLog::Get().Snapshot();
        if (!chatAll.empty() && chatAll.back().serverId > g_chatLastShownId)
        {
            g_chatLastShownId = chatAll.back().serverId;
            if (!g_panelOpen && !chatAll.back().mine)
            {
                const std::string t = ChatLineText(*ranked::GetChatCatalog(), chatAll.back());
                if (!t.empty()) { g_localNotice = t; g_localNoticeUntilMs = now + 6000; }
            }
        }
    }
    const ranked::SessionView v = g_session.View(now);
    if (v.missedOffers >= 3 && (g_wantRanked || g_wantFree))
    {
        // 対戦相手の確認に、続けて3回、答えなかった（席を外している）: 探すのを、やめる。相手を待たせ続けない
        g_wantRanked = false;
        g_wantFree = false;
        g_session.ClearMissedOffers();
        g_localNotice = netplay::i18n::Tr("Search stopped: no answer to the match offers");
        g_localNoticeUntilMs = now + 8000;
        mod::Log("ranked_menu: no answer to %d match offers in a row - search stopped", v.missedOffers);
    }
    if (v.notice != g_lastNotice)
    {
        g_lastNotice = v.notice;
        g_noticeUntilMs = v.notice.empty() ? 0 : now + 4000;
    }
    if (g_panelOpen && v.phase != ranked::SessionPhase::Found && v.phase != ranked::SessionPhase::Accepted
        && v.phase != ranked::SessionPhase::Starting && v.phase != ranked::SessionPhase::Playing)
    {
        // 設定パネル（F4）: ページを開かなくても、どの画面でも、マッチングの設定を変えられる
        DialogInfo p;
        p.settings = true;
        p.header = netplay::i18n::Tr("Battle Settings");
        p.tab = netplay::i18n::Tr("Matchmaking");
        p.tabs[0] = p.tab;
        p.tabs[1] = netplay::i18n::Tr("Controller");
        p.charChosen = netplay::chara_art::FindByKey(MainCharKey());   // マッチングの右下の立ち絵: よく使っているキャラ
        p.tabIndex = g_panelTab;   // タブの行は「マッチング」「コントローラー」だけ。プロフィール・ランキング・リプレイは、マルチメニューへ
        if (g_chatOnly)
        {
            // チャットの画面: タブの行は無い。見出しだけ
            p.header = netplay::i18n::Tr("Chat");
            for (int i = 0; i < 8; ++i) { p.tabs[i].clear(); }
            p.chatOnly = true;
        }
        if (g_multi != 0)
        {
            for (int i = 0; i < 8; ++i) { p.tabs[i].clear(); }
            if (g_multi == 1)
            {
                p.header = netplay::i18n::Tr("Multi Menu");
                p.multiGrid = true;
                p.onlineText = g_onlineText;
                p.multiTile[0] = netplay::i18n::Tr("Profile");
                p.multiTile[1] = netplay::i18n::Tr("EFZ Network");
                p.multiTile[2] = netplay::i18n::Tr("Chat");
                p.multiTile[3] = netplay::i18n::Tr("Battle Settings");
                p.multiTile[4] = netplay::i18n::Tr("Command List"); if (trial::runtime::Enabled()) { p.multiTile[5] = netplay::i18n::Tr("Combo Trial"); }
                p.multiNewsIdx = NewsTileIndex(); p.multiTile[p.multiNewsIdx] = netplay::i18n::Tr("News"); p.multiNewsUnread = NewsUnreadLocked();
                p.multiSel = g_panelFocusBack ? -1 : g_multiSel;   // 「戻る」にカーソルがあるときは、タイルを選ばない
            }
            else
            {
                p.multiSel = g_multiSel;
                if (g_multi == 3)
                {
                    p.header = netplay::i18n::Tr("EFZ Network");
                    p.netCards = true;
                    p.multiTile[0] = netplay::i18n::Tr("Ranking");
                    p.multiTile[1] = netplay::i18n::Tr("Replays");
                    p.multiTile[2] = netplay::i18n::Tr("Players");
                    FriendsEnsureLocked(30000);
                    if (g_fr.support == ranked::FriendSupport::Yes) { p.multiTile[3] = netplay::i18n::Tr("Friends"); p.friendBadge = static_cast<int>(g_fr.f.incoming.size()); }
                    else if (g_netSel > 2) { g_netSel = 2; }
                    p.multiSel = g_panelFocusBack ? -1 : g_netSel;
                }
                else if (g_multi == 4)
                {
                    p.header = netplay::i18n::Tr(g_panelTab == 3 ? "Ranking" : g_panelTab == 6 ? "Players" : g_panelTab == 8 ? "Friends" : "Replays");
                    p.subFull = true;
                }
                else if (g_multi == 5)
                {
                    // お知らせ: 見出しと、文書の行。行が無いときは、まん中に一言（読み込み中 / 無い / 取れなかった）
                    p.header = netplay::i18n::Tr("News");
                    p.newsView = true;
                    p.newsScroll = g_newsScroll;
                    p.newsRows.reserve(g_news.lines.size() + g_titleNews.size() + 2);
                    if (!g_titleNews.empty())
                    {
                        DialogInfo::NewsRow h; h.heading = true; h.text = netplay::i18n::Tr("Titles you earned"); p.newsRows.push_back(h);
                        for (const TitleNewsEntry& e : g_titleNews)
                        {
                            DialogInfo::NewsRow r; r.text = TitleNewsTime(e.ts) + "  [" + TitleNewsName(e.id) + "]"; p.newsRows.push_back(r);
                        }
                        p.newsRows.push_back(DialogInfo::NewsRow());   // 空行
                    }
                    for (const ranked::NewsLine& l : g_news.lines) { DialogInfo::NewsRow r; r.heading = l.heading; r.text = l.text; p.newsRows.push_back(r); }
                    if (p.newsRows.empty())
                    {
                        p.newsNote = netplay::i18n::Tr(g_newsBusy.load() ? "Loading the news..." : (g_newsFailed ? "The news could not be loaded." : "There is no news right now."));
                    }
                }
                else
                {
                    p.header = netplay::i18n::Tr("Profile");
                    p.tabless = true;
                    p.multiTile[0] = netplay::i18n::Tr("Profile");   // 後ろのマルチメニューも、4枚そろえる
                    p.multiTile[1] = netplay::i18n::Tr("EFZ Network");
                    p.multiTile[2] = netplay::i18n::Tr("Chat");
                    p.multiTile[3] = netplay::i18n::Tr("Battle Settings");
                    p.multiTile[4] = netplay::i18n::Tr("Command List"); if (trial::runtime::Enabled()) { p.multiTile[5] = netplay::i18n::Tr("Combo Trial"); }
                    p.multiNewsIdx = NewsTileIndex(); p.multiTile[p.multiNewsIdx] = netplay::i18n::Tr("News"); p.multiNewsUnread = NewsUnreadLocked();
                }
            }
        }
        p.tabFocus = g_panelFocusTabs;
        p.backFocus = g_panelFocusBack && !(g_multi == 1 && g_backBtn != 0 && ReadScreenIndex() != 0);
        if (g_multi == 5) { p.backFocus = true; }   // お知らせ: 選ぶものは「戻る」だけ（決定で戻る）
        if (g_multi == 1 && ReadScreenIndex() != 0)   // タイトル以外の画面では、「戻る」の隣に、「タイトルへ」のボタンを出す
        {
            p.titleBtn = netplay::i18n::Tr("Back to title");
            p.titleBtnFocus = g_panelFocusBack && g_backBtn == 1;
            if (ReadScreenIndex() == 3)   // 対戦画面では、「キャラ選択へ」も出す
            {
                p.charBtn = netplay::i18n::Tr("Back to character select");
                p.charBtnFocus = g_panelFocusBack && g_backBtn == 2;
            }
        }
        p.title = p.header;
        const std::string actual = (v.phase == ranked::SessionPhase::Queued) ? v.searchMode : g_pendingMode;
        const std::string wantNow = WantMode();
        if (g_snap.phase == Phase::Ready && !g_snap.registered)
        {
            p.status = RegisterHint();
        }
        else if (v.phase == ranked::SessionPhase::Queued)
        {
            char buf[64] = {};
            std::snprintf(buf, sizeof(buf), "%s  %d:%02d", netplay::i18n::Tr(ranked::SearchingKey(v.searchMode)), v.queuedSeconds / 60, v.queuedSeconds % 60);
            p.status = buf;
        }
        else if (actual != wantNow && !wantNow.empty())
        {
            p.status.clear();   // 「戻ると、探し始めます」は出さない
        }
        else
        {
            p.status = wantNow.empty() ? std::string() : netplay::i18n::Tr(ranked::SearchingKey(actual));   // 探していないときは、何も出さない
        }
        if (g_session.Pause().Active(now)) { p.note = PauseTextLocked(ranked::PauseText::Still); p.status.clear(); }   // 休止中: 残り時間と問い合わせ先
        p.rowLabel[0] = netplay::i18n::Tr("Ranked Match");
        p.rowLabel[1] = netplay::i18n::Tr("Free Match");
        p.rowLabel[2] = netplay::i18n::Tr("Confirm Before Accepting");   // 保存値は auto_accept のまま。表示だけ反転（ON=承諾する前に確認を出す。OFF=確認せず、すぐ承諾）
        p.rowLabel[3] = netplay::i18n::Tr("Upload Replays");
        p.rowLabel[4] = netplay::i18n::Tr("Return to Training");
        p.rowOn[0] = g_wantRanked;
        p.rowOn[1] = g_wantFree;
        p.rowOn[2] = !g_autoAccept;
        p.rowOn[3] = g_uploadReplays;
        p.rowOn[4] = g_returnTraining;
        p.rowValue[0] = netplay::i18n::Tr(g_wantRanked ? "On" : "Off");
        p.rowValue[1] = netplay::i18n::Tr(g_wantFree ? "On" : "Off");
        p.rowValue[2] = netplay::i18n::Tr(g_autoAccept ? "Off" : "On");
        p.rowValue[3] = netplay::i18n::Tr(g_uploadReplays ? "On" : "Off");
        p.rowValue[4] = netplay::i18n::Tr(g_returnTraining ? "On" : "Off");
        p.restartNeeded = netplay::update_check::IsUpdateInstalled();
        const bool rowFocus = !g_panelFocusBack && !g_panelFocusTabs;   // 「戻る」やタブの行にカーソルがあるときは、項目を明るくしない
        p.selected = rowFocus ? g_panelSel : -1;
        p.profileName = g_snap.haveMe ? g_snap.me.name : g_playerName;
        p.profileRank = g_snap.haveMe ? TierText(g_snap.me.rank) : std::string();
        {
            // 選んでいる項目の説明（左下）
            static const char* const kHelp[ranked::kPanelRows] = {
                "Search for a ranked match. The result changes your rating.",
                "Search for a casual match. The rating does not change.",
                "Choose whether a confirmation screen is shown when an opponent is found.",
                "Send the replays of your matches to the server.",
                "If a match is found during training, go back to it afterwards."};
            p.help = (rowFocus && g_panelSel >= 0 && g_panelSel < ranked::kPanelRows) ? netplay::i18n::Tr(kHelp[g_panelSel]) : std::string();
            if (!p.note.empty() && (g_panelSel == 0 || g_panelSel == 1)) { p.help.clear(); }   // 休止中は、すぐ上に、休止の知らせがある
            if (LauncherOwned() && rowFocus && (g_panelSel == 0 || g_panelSel == 1)) { p.help = netplay::i18n::Tr("Please use the launcher"); }   // ランチャーから起動: 探すのは、ランチャーで（説明の行を、この案内に置き換える）
        }
        {
            const std::string hk = netplay::panel_hotkey::Display(g_panelHotkey);
            p.backHint = (hk == "None") ? std::string("Esc / B / Select") : hk + " / Esc / B / Select";
        }
        p.hint = netplay::i18n::Tr("Back");
        p.urgent = true;
        if (g_multi == 1 || g_multi == 3 || g_multi == 5) {}
        else if (g_panelTab == 1) { BuildControllerTab(&p); }
        else if (g_panelTab == 5) { BuildChatTab(&p); }
        else if (g_multi == 4) { if (g_panelTab == 3) { BuildRankingSub(&p); } else if (g_panelTab == 6) { BuildPlayersSub(&p); } else if (g_panelTab == 8) { BuildFriendsSub(&p); } else { BuildReplaySub(&p); } }
        else if (g_panelTab >= 2) { BuildTabLines(&p, g_panelTab - 1); if (g_multi == 2 && g_panelTab == 2) { BuildTitleEdit(&p); if (!p.prof.valid) { p.multiTile[2].clear(); p.multiTile[3].clear(); } } }   // 読み込み中・失敗のときは、古い描き方（タイル2枚）   // 1: プロフィール / 2: ランキング / 3: リプレイ
        const bool inviteUi = InviteUiLocked();
        if (inviteUi) { if (!g_inviteGate.Opened()) { g_inviteGate.OpenNow(now); } FillInviteBoxLocked(&p); }   // メニューの上に、窓だけを重ねる
        g_dialog = p;
        g_hasDialog = true;
        g_dialogUp = false;   // 設定パネルは、別の仕組みで Esc を受け止める
        g_inputBlocked = true;
        return;
    }
    const bool finalCard = netplay::ranked_match::FinalOpen() && netplay::ranked_match::ResultHeld();
    if (netplay::ranked_match::BetweenGames() || finalCard || (g_previewBetween != 0 && g_previewTopRanks && !g_panelOpen) || (g_previewBetween != 0 && netplay::ranked_match::ResultHeld() && !netplay::ranked_match::PreviewReleased()))
    {
        // 1本ごとの確認: ゲームのリザルト画面の下に、1枚のカード（質問・2つのボタン・相手の状態・残り時間）
        DialogInfo b;
        b.rematch = true;
        b.urgent = true;
        b.title = netplay::i18n::Tr("Play the next game?");
        b.detail = netplay::i18n::Tr("Opponent");
        b.buttons[0] = netplay::i18n::Tr("Continue");
        b.buttons[1] = netplay::i18n::Tr("Quit the match");
        b.buttonCount = 2;
        const bool canStop = g_previewBetween != 0 || g_stopSearchPressed || CanStopSearchLocked();   // 探索のスイッチが ON のときだけ、「探索もやめる」を出す
        if (canStop) { b.buttons[2] = netplay::i18n::Tr("Stop searching too"); b.buttonCount = 3; }
        b.selected = (std::min)(g_betweenSel, b.buttonCount - 1);
        b.countdown = g_previewBetween != 0 ? 20 - static_cast<int>((now / 1000) % 20) : netplay::ranked_match::BetweenSecondsLeft();
        b.hint = netplay::i18n::Tr("Arrows: select   Enter / Z: confirm   (time up = quit)");
        if (g_previewBetween != 0) { b.rmMine = 1; b.rmTheirs = 0; b.rmOpp = "EFZ_bot"; }
        else { netplay::ranked_match::BetweenScore(&b.rmMine, &b.rmTheirs); b.rmOpp = v.offer.opponentName; }
        if (g_betweenMe.empty()) { g_betweenMe = LobbyName("YOU"); }
        b.rmMe = g_betweenMe;
        static const int kCycle[6] = {1, 2, 3, 4, 6, 7};
        const int pv = g_previewBetween == 5 ? kCycle[(now / 3000) % 6] : g_previewBetween;   // 5 = 全部の見本を、3秒ごとに回す（6 = 決着後・ランク、7 = 決着後・フリー）
        b.rmMineState = g_previewBetween != 0 ? (pv == 4 ? 1 : 0) : netplay::ranked_match::BetweenMine();
        b.rmPeerState = g_previewBetween != 0 ? (pv == 2 ? 1 : pv == 3 ? 2 : 0) : netplay::ranked_match::BetweenPeer();
        b.rmNeed = (g_previewBetween == 0 && v.custom) ? 0 : netplay::ranked_match::GamesToWin();   // 0 = 本数制限なし
        b.rmLeftMs = g_previewBetween != 0 ? 20000 - static_cast<int>(now % 20000) : netplay::ranked_match::BetweenMsLeft();
        if (b.rmPeerState == ranked::kBetweenQuit) { b.rmPeerNote = netplay::i18n::Tr("Left the match"); b.rmMineNote = netplay::i18n::Tr("The match is ending..."); }
        else
        {
            b.rmPeerNote = netplay::i18n::Tr(b.rmPeerState == ranked::kBetweenContinue ? "Continue" : "Choosing...");
            if (b.rmMineState == ranked::kBetweenContinue) { b.rmMineNote = netplay::i18n::Tr("Waiting for your opponent..."); }
            else if (b.rmMineState == ranked::kBetweenQuit) { b.rmMineNote = netplay::i18n::Tr("The match is ending..."); }
        }
        if (!b.rmMineNote.empty()) { b.countdown = -1; b.hint.clear(); }
        // 「対戦をやめる」だけのカード: 0 = ふつうの確認、1 = 決着、2 = 相手が退出、3 = 自分が時間切れ、4 = 自分で押して、終わるのを待っている
        int only = 0;
        if (g_previewBetween != 0) { only = pv == 3 ? 2 : pv >= 6 ? 1 : 0; }
        else if (finalCard) { const int kind = g_session.LastEndKind(); only = kind == 2 ? 2 : kind == 3 ? 3 : (kind == 0 && netplay::ranked_match::FinalLost()) ? 5 : 1; }
        else if (g_leaveRequested) { only = 4; }
        else if (b.rmPeerState == ranked::kBetweenQuit) { only = 2; }
        else if (b.rmMineState == ranked::kBetweenQuit) { only = 3; }
        if (only == 4) { b.title = netplay::i18n::Tr("The match ends here"); b.rmMineNote = netplay::i18n::Tr("The match is ending..."); }
        {
            // 段位（ランク・フリーとも）と、ランクのポイントの増減（この対戦の合計）
            const bool ranked = g_previewBetween != 0 ? pv != 7 : v.offer.mode == "ranked";
            const ranked::SessionView& live = v;
            const ranked::SessionView* file = PreviewSession();
            const bool fileLost = file != nullptr && file->pointsDelta < 0;
            if (file != nullptr) { b.rmOpp = file->offer.opponentName; if (fileLost) { std::swap(b.rmMine, b.rmTheirs); } }
            if (g_previewBetween != 0 && file == nullptr)
            {
                b.rmMeRank = "二段"; b.rmOppRank = "三段";
                if (g_previewTopRanks) { b.rmMeRank = "皆伝"; b.rmOppRank = "極"; NoteRankImage(b.rmMeRank, 20); NoteRankImage(b.rmOppRank, 21); }
                if (ranked) { b.rmPoints = "45pt"; const bool win = pv != 3; b.rmDelta = pv == 6 ? "+24" : win ? "+12" : "-9"; b.rmDeltaSign = win ? 1 : -1; }
            }
            else
            {
                const ranked::SessionView& v = file != nullptr ? *file : live;
                const bool known = v.myRankKnown || g_snap.haveMe;
                const bool placement = v.myRankKnown ? v.myPlacement : (g_snap.haveMe && (g_snap.me.rank.placement || !g_snap.me.rank.hasRank));
                if (known) { b.rmMeRank = placement ? netplay::i18n::Tr("Placement") : (v.myRankKnown ? v.myRankName : g_snap.me.rank.tierName); }
                if (known && !placement) { NoteRankImage(b.rmMeRank, v.myRankKnown ? v.myTier : g_snap.me.rank.tier); }
                b.rmOppRank = v.offer.opponentRank;
                NoteRankImage(b.rmOppRank, v.offer.opponentTier);
                if (ranked && known && !placement)
                {
                    char pt[24] = {};
                    std::snprintf(pt, sizeof(pt), "%dpt", v.myRankKnown ? v.myPoints : g_snap.me.rank.points);
                    b.rmPoints = pt;
                    if (v.pointsDeltaKnown)
                    {
                        std::snprintf(pt, sizeof(pt), v.pointsDelta > 0 ? "+%d" : v.pointsDelta < 0 ? "%d" : "±%d", v.pointsDelta);
                        b.rmDelta = pt;
                        b.rmDeltaSign = v.pointsDelta > 0 ? 1 : v.pointsDelta < 0 ? -1 : 0;
                    }
                }
            }
        }
        if (only == 5 || (only >= 1 && only <= 3))
        {
            // 次の1本は無い: 選べるのは「対戦をやめる」だけ。押すまで、この画面は残る（時間切れは無い）
            if (pv == 6) { const bool lost = PreviewSession() != nullptr && PreviewSession()->pointsDelta < 0; b.rmMine = lost ? 1 : 2; b.rmTheirs = lost ? 2 : 1; }
            if (pv == 7) { b.rmMine = 0; b.rmTheirs = 2; }
            b.title = only == 5 ? netplay::i18n::Tr("The connection to your opponent was lost")
                    : only == 2 ? netplay::i18n::Tr("Your opponent left the match")
                    : only == 3 ? netplay::i18n::Tr("Time is up: the match ends here")
                    : netplay::i18n::Tr(b.rmMine > b.rmTheirs ? "Match over: you won" : "Match over: you lost");
            b.detail.clear();
            b.buttons[0] = netplay::i18n::Tr("Quit the match");
            b.buttons[1] = b.buttons[2];
            b.buttons[2].clear();
            b.buttonCount = canStop ? 2 : 1;
            b.selected = canStop && g_betweenSel == 2 ? 1 : 0;
            b.rmMineState = ranked::kBetweenChoosing;
            b.rmPeerState = ranked::kBetweenUnknown;
            b.rmPeerNote.clear();
            b.rmMineNote.clear();
            b.rmLeftMs = 0;
            b.countdown = -1;
            b.hint = netplay::i18n::Tr(canStop ? "Arrows: select   Enter / Z: confirm" : "Enter / Z: confirm");
        }
        if (canStop && g_betweenSel == 2 && !b.hint.empty()) { b.hint = netplay::i18n::Tr("Ends the match and does not look for the next opponent"); }
        g_dialog = b;
        g_hasDialog = true;
        g_dialogUp = true;
        g_inputBlocked = false;   // ゲームの入力欄は、ここでは消さない（2台の片方だけが消すと、同期が崩れる）。入力は、通信に乗る前に止めている（ResultFrame）
        return;
    }
    if (InviteUiLocked())
    {
        DialogInfo d;
        d.urgent = true;
        if (g_inviteGate.Opened()) { d.confirmOnly = true; FillInviteBoxLocked(&d); }
        else
        {
            // キャラ選択・対戦画面（トレーニングなど）: いきなり窓を出さず、下の帯で知らせる。Tab か決定で、窓が開く
            d.banner = true;
            d.modeCustom = true;
            d.modeTag = netplay::i18n::Tr("Custom Match");
            d.title = InviteText("%s invites you to a custom match", v.invite.name);
            d.hint = netplay::i18n::Tr("Tab / OK button: Confirm");
            d.countdown = v.invite.secondsLeft;
            d.buttonCount = 2;   // 帯の描き方（数字つき）は、成立の知らせと同じ
            d.buttons[0] = netplay::i18n::Tr("Take it");
            d.buttons[1] = netplay::i18n::Tr("Refuse");
        }
        g_dialog = d;
        g_hasDialog = true;
        g_dialogUp = true;
        EscSeen();
        g_inputBlocked = !d.banner;   // 帯の間は、ゲームの操作を止めない
        return;
    }
    DialogInfo d;
    bool has = true;
    const bool isRanked = (v.phase == ranked::SessionPhase::Found || v.phase == ranked::SessionPhase::Accepted)
        ? (v.offer.mode == "ranked") : (v.searchMode == "ranked");
    char buf[96] = {};
    switch (v.phase)
    {
    case ranked::SessionPhase::Queued:
        std::snprintf(buf, sizeof(buf), "%s  %d:%02d", netplay::i18n::Tr(ranked::SearchingKey(v.searchMode)), v.queuedSeconds / 60, v.queuedSeconds % 60);
        d.title = buf;
        d.searching = true;
        if (!v.carriedNotice.empty()) { d.title = netplay::i18n::Tr(v.carriedNotice.c_str()); d.searching = false; }   // 相手が取り消した: 探し直しながら、少しの間、知らせる
        break;
    case ranked::SessionPhase::Found:
        d.title = isRanked ? netplay::i18n::Tr("A ranked opponent was found. Join the match?")
                           : netplay::i18n::Tr("A free-match opponent was found. Join the match?");
        d.detail = "VS " + WithTitle(v.offer.opponentName, v.offer.opponentTitle);
        d.detailRank = v.offer.opponentRank; NoteRankImage(d.detailRank, v.offer.opponentTier);
        d.buttons[0] = netplay::i18n::Tr("Join the match");
        d.buttons[1] = netplay::i18n::Tr("Cancel the match");
        d.buttonCount = 2;
        d.selected = g_dialogSel;
        d.countdown = v.acceptSecondsLeft < 0 ? 0 : v.acceptSecondsLeft;
        d.hint = netplay::i18n::Tr("Up/Down: select   Enter: confirm   Esc: cancel");
        d.urgent = true;
        if (!g_autoAccept && !g_offerGate.Opened())
        {
            // 成立の知らせ（SF6 と同じ）: 下の細い帯に「対戦相手が見つかりました！  Tab 確認する」。ゲームの操作は止めない
            d.banner = true;   // 細い帯は、urgent の描き方（暗い紫の帯＋数字）。ゲームの操作は止めない（下の g_inputBlocked）
            d.title = isRanked ? netplay::i18n::Tr("A ranked opponent was found!") : netplay::i18n::Tr("A free-match opponent was found!");
            d.detail.clear(); d.detailRank.clear();
            d.hint = netplay::i18n::Tr("Tab / OK button: Confirm");
        }
        if (g_autoAccept)   // 確認しない設定: 答えることは無いので、下の細い帯で知らせるだけ
        {
            d.banner = true;
            d.hint.clear();
        }
        break;
    case ranked::SessionPhase::Accepted:
        d.title = netplay::i18n::Tr("Waiting for your opponent...");
        d.buttons[0] = netplay::i18n::Tr("Cancel the match");
        d.buttonCount = WaitButtonsUsable() ? 1 : 0;   // 対戦画面では、Esc だけ
        d.selected = 0;
        d.hint = netplay::i18n::Tr(WaitButtonsUsable() ? "Enter / Esc: cancel the match" : "Esc: cancel the match");
        d.urgent = true;
        d.compact = true;   // 承諾したあとの待ちは、小さな箱で（画面を暗くしない）
        if (g_waitGate.Automatic()) { d.banner = true; d.compact = false; d.hint = netplay::i18n::Tr("Esc: cancel the match"); d.buttonCount = 0; }   // 自動承諾: ボタンでは取り消さない
        break;
    case ranked::SessionPhase::Starting:
        d.title = netplay::i18n::Tr("CONNECTING...");
        d.detail = netplay::i18n::Tr("PLEASE WAIT");
        break;
    default:
        if (g_pauseNotice.On())
        {
            d.note = PauseTextLocked(g_pauseNotice.Kind());
            const bool fg = ForegroundIsThisProcess();
            g_pauseNotice.Tick(now, fg && !g_pageOpen, fg && netplay::key_ini::AnyInputSource() != 0);
        }
        else if (!v.notice.empty() && now < g_noticeUntilMs) { d.title = netplay::i18n::Tr(v.notice.c_str()); }
        else if (!g_localNotice.empty() && now < g_localNoticeUntilMs) { d.title = g_localNotice; }
        else { has = false; }
        break;
    }
    if (now < g_inviteToastUntilMs && (v.phase == ranked::SessionPhase::Queued || !has)) { d = DialogInfo(); d.title = g_inviteToast; has = true; }
    // 自動承諾: 成立から承諾・接続へ、一瞬で進むので、「見つかりました」の知らせは、成立から 8 秒は出し続ける（相手の名前と段位を、読めるように）。
    // 接続が早く済んで、キャラクター選択に入っても、消さない（下の帯なので、選択のじゃまにならない）
    constexpr uint64_t kFoundNoticeMs = 8000;
    const bool foundPhase = v.phase == ranked::SessionPhase::Found;
    if (g_autoAccept && !v.offer.matchId.empty() && v.offer.matchId == g_dialogMatchId
        && (foundPhase || ((v.phase == ranked::SessionPhase::Accepted || v.phase == ranked::SessionPhase::Starting || v.phase == ranked::SessionPhase::Playing) && now - g_offerFoundMs < kFoundNoticeMs)))
    {
        d = DialogInfo();
        d.banner = true;
        d.urgent = true;
        d.title = v.offer.mode == "ranked" ? netplay::i18n::Tr("A ranked opponent was found!") : netplay::i18n::Tr("A free-match opponent was found!");
        d.detail = "VS " + WithTitle(v.offer.opponentName, v.offer.opponentTitle);
        d.detailRank = v.offer.opponentRank; NoteRankImage(d.detailRank, v.offer.opponentTier);
        if (v.phase == ranked::SessionPhase::Accepted && g_waitGate.ShowHint(now)) { d.hint = netplay::i18n::Tr("Waiting for your opponent...   Esc: cancel the match"); }
        has = true;
    }
    // RANKED ページを開いている間も、成立・承諾待ち・接続中は、ダイアログを、ページの上に重ねる。探している間と知らせは、ページの行で見せる
    const bool overlayOnPage = v.phase == ranked::SessionPhase::Found || v.phase == ranked::SessionPhase::Accepted
        || v.phase == ranked::SessionPhase::Starting;
    if (g_pageOpen && !overlayOnPage) { has = false; }
    // ランクかフリーか: 成立・承諾待ち・接続中・「見つかりました」の知らせの窓の上に、札を出す（枠の色も変える）
    const auto setMode = [](DialogInfo* x, const std::string& mode) {
        if (mode != "ranked" && mode != "free") { return; }
        x->modeRanked = mode == "ranked";
        x->modeTag = netplay::i18n::Tr(x->modeRanked ? "Ranked Match" : "Free Match");
    };
    if (has && (overlayOnPage || d.banner)) { setMode(&d, v.offer.mode); }
    if (has && overlayOnPage && v.custom) { d.modeCustom = true; d.modeRanked = false; d.modeTag = netplay::i18n::Tr("Custom Match"); d.detail = v.offer.opponentName.empty() ? d.detail : "VS " + v.offer.opponentName; }
    if (g_previewOffer && v.phase != ranked::SessionPhase::Found && v.phase != ranked::SessionPhase::Accepted)
    {
        static const bool s_previewFree = std::getenv("EFZ_PREVIEW_OFFER_FREE") != nullptr;   // 見本を、フリーマッチの成立にする
        // 見本（確認用）: 対戦は成立していない。数字は、12 から 1 まで数え直す
        d = DialogInfo();
        setMode(&d, s_previewFree ? "free" : "ranked");
        if (!g_previewOpened)
        {
            d.banner = true;
            d.title = netplay::i18n::Tr(s_previewFree ? "A free-match opponent was found!" : "A ranked opponent was found!");
            d.hint = netplay::i18n::Tr("Tab / OK button: Confirm");
            d.countdown = 12 - static_cast<int>((now / 1000) % 12);
            d.buttonCount = 2;   // 帯の描き方（紫の帯＋数字）は、ボタンがある成立のダイアログの一種として扱う
            d.buttons[0] = netplay::i18n::Tr("Join the match");
            d.buttons[1] = netplay::i18n::Tr("Cancel the match");
            d.urgent = true;
            g_dialog = d;
            g_hasDialog = true;
            g_dialogUp = true;
            g_inputBlocked = true;   // 帯が出ている間も、裏の入力は止める（本物と同じ）
            return;
        }
        d.title = netplay::i18n::Tr(s_previewFree ? "A free-match opponent was found. Join the match?" : "A ranked opponent was found. Join the match?");
        d.detail = "VS [Newcomer] aikatsu_note";
        d.detailRank = "Rank 1";
        if (g_previewTopRanks) { d.detailRank = "永遠"; NoteRankImage(d.detailRank, 22); }
        d.buttons[0] = netplay::i18n::Tr("Join the match");
        d.buttons[1] = netplay::i18n::Tr("Cancel the match");
        d.buttonCount = 2;
        d.selected = 0;
        d.countdown = 12 - static_cast<int>((now / 1000) % 12);
        d.hint = netplay::i18n::Tr("Up/Down: select   Enter: confirm   Esc: cancel");
        d.urgent = true;
        g_dialog = d;
        g_hasDialog = true;
        g_dialogUp = true;
        g_inputBlocked = true;   // 確認のダイアログが上に出ている間は、裏のゲームの入力を止める（本物と同じ）
        return;
    }
    if (g_leaveQuitMs != 0 || g_leaveBox.Opened() || (g_leaveBoxAvailable && !has))
    {
        d = DialogInfo();
        has = true;
        d.modeCustom = true; d.modeTag = netplay::i18n::Tr("Custom Match");
        if (g_leaveQuitMs != 0) { d.title = netplay::i18n::Tr("The match is ending..."); d.modeTag.clear(); }
        else if (!g_leaveBox.Opened()) { d.title = netplay::i18n::Tr("Tab / Back button: Quit the match"); d.modeTag.clear(); }
        else
        {
            d.title = netplay::i18n::Tr("Quit this custom match?");
            d.buttons[0] = netplay::i18n::Tr("Continue");
            d.buttons[1] = netplay::i18n::Tr("Quit the match");
            d.buttonCount = 2;
            d.selected = g_leaveBox.Selected();
            d.hint = netplay::i18n::Tr("Arrows: select   Enter / Z: confirm");
            d.urgent = true;
        }
        g_dialog = d;
        g_hasDialog = true;
        g_dialogUp = d.urgent;
        if (d.urgent) { EscSeen(); }
        g_inputBlocked = false;   // ゲームの入力欄は消さない（2台の片方だけが消すと、同期が崩れる）
        return;
    }
    g_dialog = d;
    g_hasDialog = has;
    g_dialogUp = has && d.urgent;
    if (g_dialogUp.load()) { EscSeen(); }
    // 上にウィンドウ（成立の知らせの帯・確認のダイアログ）が出ている間は、裏のゲームの入力を止める。
    // 止めないのは、探している間の帯と、自動承諾の帯（答えることが無い、知らせだけ）
    g_inputBlocked = has && d.urgent && !(d.banner && g_autoAccept);
}

// g_mutex を持って呼ぶこと。
void PumpSessionLocked()
{
    {
        static bool s_lobbyConn = false;
        if (netplay::hooks::IsInLobby()) { s_lobbyConn = true; }
        else if (s_lobbyConn)
        {
            s_lobbyConn = false;   // ロビーを出た: ほかに使っていなければ、つないだままにしない（サーバーは、切れた人を、ロビーから外す）
            const ranked::SessionPhase lph = g_session.View(NowMs()).phase;
            const bool idle = lph == ranked::SessionPhase::Connecting || lph == ranked::SessionPhase::Offline || lph == ranked::SessionPhase::Failed
                || lph == ranked::SessionPhase::Connected;
            if (g_client != nullptr && idle && !InviteBusyLocked() && !g_pageOpen && g_pendingMode.empty() && WantMode().empty() && !netplay::ranked_match::Active())
            {
                g_client->Stop();
                g_session.Reset();
            }
        }
    }
    if (netplay::hooks::IsInLobby()) { EnsureChatConnectionLocked(); }   // NETPLAY のロビー（LOBBY BROWSER）にいる間は、つないでおく（「ロビーにいる人」の数を知らせるため。ランチャーが開いているときは、つながない）
    if (g_client == nullptr)
    {
        return;
    }
    std::string err;
    int code = 0;
    const ranked::RankClient::State st = g_client->GetState(&err, &code);
    const ranked::SessionPhase phase = g_session.View(NowMs()).phase;
    if (st == ranked::RankClient::State::Open && phase == ranked::SessionPhase::Connecting)
    {
        g_session.OnConnected();
    }
    else if ((st == ranked::RankClient::State::Closed || st == ranked::RankClient::State::Failed)
        && phase != ranked::SessionPhase::Failed && phase != ranked::SessionPhase::Offline)
    {
        mod::Log("ranked_menu: connection ended state=%d code=%d error='%s'", static_cast<int>(st), code, err.c_str());
        g_session.OnClosed(code, err);
        if (code == 4004 || (code == 0 && err.find(" 401") != std::string::npos))   // 無効化（4004）／トークンが、サーバーで使えない（接続の 401）。再接続も、自動の新規登録も、しない
        {
            g_yielded = true; g_yieldedBadToken = true;
            const bool disabled = (code == 4004);
            mod::Log("ranked_menu: %s - not reconnecting, not registering again; reloading config.json", disabled ? "the account is disabled (close 4004)" : "the token is not accepted by the server (401)");
            g_localNotice = netplay::i18n::Tr(disabled ? "This account is disabled" : "This token is not valid now. Enter a handover code (profile screen: H / X)");
            g_localNoticeUntilMs = NowMs() + 10000;
            StartFetchLocked();
        }
        if (code == 4003)   // 引き継ぎで、このトークンは、無効になった（ランチャーなどで、新しいトークンに替わった）。再接続も、自動の新規登録も、しない
        {
            g_yielded = true; g_yieldedBadToken = true;
            mod::Log("ranked_menu: this token was replaced by a transfer (close 4003) - not reconnecting, not registering again; reloading config.json");
            g_localNotice = netplay::i18n::Tr("This token was replaced by a transfer");
            g_localNoticeUntilMs = NowMs() + 8000;
            StartFetchLocked();   // config.json を読み直す（新しいトークンに替わっていれば、次の探索から、それを使う）
        }
        if (code == 4002) { g_yielded = true; mod::Log("ranked_menu: refused by the server: a match of this account is in progress on another route (launcher / mod) - not reconnecting by itself"); g_localNotice = netplay::i18n::Tr("A match is in progress on another route"); g_localNoticeUntilMs = NowMs() + 6000; }
        if (code == 4001) { g_yielded = true; mod::Log("ranked_menu: replaced by another connection of this account (launcher / another PC) - not reconnecting by itself"); }
        g_pendingMode.clear();
        SetWantFromMode(std::string());   // サーバーとの接続が切れた: 探索は終わり。スイッチも OFF に戻す
    }
    std::string msg;
    while (g_client->Poll(&msg))
    {
        g_session.OnMessage(msg, NowMs());
    }
    if (g_session.TakePaused())
    {
        // 探索を OFF にする。明けても、自動では探さない。対戦中・結果の画面は、そのまま
        TurnSearchOffLocked();
        g_localNotice.clear();
        g_localNoticeUntilMs = 0;
        g_pauseNotice.Show(ranked::PauseText::Stopped);
        mod::Log("ranked_menu: the server paused the search (reason=%s, %d min) - switch off", g_session.Pause().reason.c_str(), g_session.Pause().MinutesLeft(NowMs()));
    }
    UpdateNetplayHoldLocked();
    TrySearchLocked();
    DriveMatchLocked();
    g_session.Tick(NowMs());
    for (const std::string& out : g_session.TakeOutbox())
    {
        g_client->Send(out);
    }
    // 「ロビーにいる人」の数: NETPLAY の「LOBBY BROWSER」の画面にいる間だけ、サーバーに知らせる。
    // 数えるだけで、名前や中身は送らない。つなぎ直したときは、知らせ直す。ランチャーで入っている人も、同じ人は1人として数える（サーバーは、アカウントごとに数える）。
    {
        static bool s_lobbySent = false;
        const bool open = (st == ranked::RankClient::State::Open);
        const bool want = open && netplay::hooks::IsInLobby();
        if (!open) { s_lobbySent = false; }
        else if (want != s_lobbySent)
        {
            g_client->Send(want ? "{\"type\":\"presence.lobby\",\"on\":true,\"kind\":\"room\"}" : "{\"type\":\"presence.lobby\",\"on\":false,\"kind\":\"room\"}");
            s_lobbySent = want;
            mod::Log("ranked_menu: lobby presence sent on=%d", want ? 1 : 0);
        }
    }
    if (g_session.TakeAlert())
    {
        MessageBeep(MB_ICONASTERISK);   // 成立の通知音（ほかの作業をしていても、気づけるように）
    }
}

void CloseSessionLocked()
{
    if (g_client != nullptr)
    {
        if (g_session.View(NowMs()).phase == ranked::SessionPhase::Queued)
        {
            g_session.Cancel();   // queue.leave を、閉じる前に送る
        }
        for (const std::string& out : g_session.TakeOutbox())
        {
            g_client->Send(out);
        }
        g_client->Stop();
    }
    netplay::ranked_match::End("close");
    DestroyBridgeLocked();
    g_session.Reset();
    g_matchBusy = false;
    g_pendingMode.clear();
    g_sessionMessage.clear();
    g_hasDialog = false;
    g_dialogUp = false;
    g_inputBlocked = false;
}

// 上位の段位（皆伝・極・永遠）は、段位の名前を画像で出す。描画側が名前から引けるように、覚えさせる（画像が無ければ、文字のまま）
void NoteRankImage(const std::string& rankName, int tier)
{
    if (tier < ranked::kFirstImageTier || rankName.empty()) { return; }
    const auto cat = ranked::GetTitleCatalog();
    netplay::title_plate::NoteRank(rankName, cat ? ranked::RankImageId(*cat, tier, netplay::i18n::IsTranslationActive()) : std::string());
}

// 結果のカードの見本を、サーバーからの知らせ（1行に1つの JSON。環境変数 EFZ_PREVIEW_SESSION_FILE）で作る。昇段・降段の表示の確認用
const ranked::SessionView* PreviewSession()
{
    static bool s_read = false, s_ok = false;
    static ranked::SessionView s_view;
    if (!s_read)
    {
        s_read = true;
        const char* path = g_previewBetween != 0 ? std::getenv("EFZ_PREVIEW_SESSION_FILE") : nullptr;
        std::ifstream in;
        if (path != nullptr) { in.open(path); }
        if (path != nullptr && in)
        {
            ranked::Session s;
            s.SetAbortOnStart(false);
            s.OnConnecting();
            s.OnConnected();
            std::string line;
            while (std::getline(in, line))
            {
                s.OnMessage(line, 0);
                if (line.find("\"match.found\"") != std::string::npos) { s.Accept(); }
            }
            s_view = s.View(0);
            s_ok = true;
        }
    }
    return s_ok ? &s_view : nullptr;
}

std::string TierText(const ranked::RankInfo& r)
{
    if (r.placement)
    {
        char buf[48] = {};
        std::snprintf(buf, sizeof(buf), "PLACEMENT (%d LEFT)", r.placementGamesLeft);
        return buf;
    }
    if (!r.hasRank)
    {
        return "-";
    }
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf), "%s %dpt", r.tierName.c_str(), r.points);
    NoteRankImage(r.tierName, r.tier);
    return buf;
}

std::atomic<bool> g_quietBusy{false};

// ランキング・プレイヤー一覧を、最後のページまで読む（サーバーは 1 ページ 50 人）。途中で失敗したら、読めたところまでを使う
using FetchRowsFn = bool (*)(const std::string&, int, std::vector<ranked::LeaderRow>*, std::string*);
bool FetchAllRows(FetchRowsFn fetch, const std::string& url, std::vector<ranked::LeaderRow>* out)
{
    constexpr size_t kServerPage = 50;
    std::string err;
    if (!fetch(url, 0, out, &err)) { return false; }
    size_t got = out->size();
    for (int page = 1; got == kServerPage && out->size() < kListMax; ++page)
    {
        std::vector<ranked::LeaderRow> more;
        if (!fetch(url, page, &more, &err)) { break; }
        got = more.size();
        for (ranked::LeaderRow& r : more)
        {
            // 読んでいる間に順番が変わると、同じ人が 2 度出ることがある: 2 度目は捨てる
            const bool dup = !r.id.empty() && std::any_of(out->begin(), out->end(), [&](const ranked::LeaderRow& o) { return o.id == r.id; });
            if (!dup) { out->push_back(std::move(r)); }
        }
    }
    return true;
}

void FetchWorker(unsigned generation, bool quiet)
{
    Snapshot next;
    next.phase = Phase::Failed;

    ranked::RankConfig cfg;
    if (!ranked::LoadRankConfig(&cfg, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv()) || cfg.serverUrl.empty())
    {
        ranked::ApplyDefaultConfig(&cfg, ranked::UseDevConfig());   // 登録の前は、config.json が無くてもよい（既定のサーバーを見る）
    }
    {
        next.registered = cfg.registered();
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_serverUrl = cfg.serverUrl;
            g_token = cfg.token;
            g_playerName = cfg.playerName;
            g_udpHost = cfg.udpHost;
            g_udpPort = cfg.udpPort;
            if (!g_settingsLoaded)
            {
                g_settingsLoaded = true;
                g_autoAccept = cfg.autoAccept;          // 初期値は「確認せずに承諾」。mod 版で変えたものが、あれば、そちらが優先
                g_uploadReplays = cfg.uploadReplays;
                bool aa = g_autoAccept, ur = g_uploadReplays;
                std::string ck;
                ranked::ModSettingsMigration mg = ranked::ModSettingsMigration::None;
                if (ranked::LoadModSettings(&aa, &ur, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv(), &ck, &mg, &g_returnTraining))
                {
                    if (mg == ranked::ModSettingsMigration::Reset) { mod::Log("ranked_menu: settings from an older version - \"confirm before accepting\" turned off once"); }
                    else if (mg == ranked::ModSettingsMigration::SaveFailed) { mod::Log("ranked_menu: settings from an older version - accepting automatically, but the file could not be saved (trying again next time)"); }
                    g_autoAccept = aa;
                    g_uploadReplays = ur;
                    const int ci = netplay::chara_art::FindByKey(ck);
                    if (ci >= 0) { g_charKey = ck; g_charCursor = ci; }
                    g_charCleared = (ck == "none");
                }
                netplay::origin_return::SetEnabled(g_returnTraining);
                mod::Log("ranked_menu: settings autoAccept=%d uploadReplays=%d returnTraining=%d", g_autoAccept ? 1 : 0, g_uploadReplays ? 1 : 0, g_returnTraining ? 1 : 0);
            }
            g_queueAllowed = next.registered;   // 登録済みなら、本番サーバーでも探せる
            g_session.SetAbortOnStart(false);   // 成立したら、本当に接続する
            g_configChecked = true;
        }
        { ranked::ChatCatalog cc; if (ranked::FetchChatPhrases(cfg.serverUrl, &cc)) { ranked::SetChatCatalog(std::move(cc)); } }   // 定型文の一覧（サーバー）
        {
            ranked::TitleCatalog cat;
            bool got = false;
            // 試験用: EFZ_RANK_TEST_TITLES_FILE に、GET /titles の応答と同じ形のファイルを指すと、サーバーの代わりに、それを使う（画像つきの一覧を、サーバーなしで試す）
            if (const char* testFile = std::getenv("EFZ_RANK_TEST_TITLES_FILE"); testFile != nullptr && testFile[0] != 0)
            {
                if (FILE* f = std::fopen(testFile, "rb"))
                {
                    std::string body; char buf[4096]; size_t n = 0;
                    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0 && body.size() < 1024u * 1024u) { body.append(buf, n); }
                    std::fclose(f);
                    got = ranked::ParseTitleCatalog(body, &cat);
                    mod::Log("ranked_menu: TEST titles file used (parsed=%d images=%u)", got ? 1 : 0, static_cast<unsigned>(cat.images.size()));
                }
            }
            if (!got) { got = ranked::FetchTitles(cfg.serverUrl, &cat); }
            if (got) { ranked::SetTitleCatalog(std::move(cat)); }   // 称号の名前と、プレート画像の ID（サーバーの一覧）
        }
        // 自分の段位だけ取る（人数・ランキングは、この画面では見せない）
        if (next.registered)
        {
            next.haveMe = ranked::FetchMe(cfg.serverUrl, cfg.token, &next.me);
            next.haveDetail = ranked::FetchMyProfileDetail(cfg.serverUrl, cfg.token, &next.detail);
            next.haveLeaders = FetchAllRows(ranked::FetchLeaderboard, cfg.serverUrl, &next.leaders);
            next.havePlayers = FetchAllRows(ranked::FetchPlayers, cfg.serverUrl, &next.players);
            next.haveReplays = ranked::FetchMyReplays(cfg.serverUrl, cfg.token, &next.replays);
        }
        next.phase = Phase::Ready;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_lastFetchMs = NowMs();
    if (quiet) { g_quietBusy = false; }
    if (generation != g_generation.load())
    {
        return;   // ページを閉じた／更新が重なった: 古い結果は、捨てる
    }
    if (quiet && next.phase != Phase::Ready)
    {
        return;   // 静かな更新が失敗しても、いまの表示は、変えない
    }
    g_snap = std::move(next);
    mod::Log("ranked_menu: fetch done phase=%d top=%d", static_cast<int>(g_snap.phase),
        static_cast<int>(g_snap.top.size()));
    if (g_registerPromptPending.load() && g_snap.phase == Phase::Ready)
    {
        g_registerPromptPending = false;
        if (!g_snap.registered) { BeginRegistration(); }   // 入力窓は、別のスレッドで開く
    }
}

// ページを開いている間、10秒ごとに、画面を「読み込み中」にせず、人数・ランキング・自分の段位を取り直す。
void MaybeQuietRefresh()
{
    unsigned generation = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_pageOpen || g_snap.phase != Phase::Ready || g_quietBusy.load()) { return; }
        if (NowMs() - g_lastFetchMs.load() < 10000) { return; }
        g_quietBusy = true;
        generation = g_generation.load();
    }
    std::thread(FetchWorker, generation, true).detach();
}

void StartFetch()
{
    unsigned generation = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_snap.phase == Phase::Loading)
        {
            return;
        }
        g_snap.phase = Phase::Loading;
        generation = ++g_generation;
    }
    std::thread(FetchWorker, generation, false).detach();
}

void StartFetchLocked()
{
    if (g_snap.phase == Phase::Loading) { return; }
    g_snap.phase = Phase::Loading;
    const unsigned generation = ++g_generation;
    std::thread(FetchWorker, generation, false).detach();
}
}

const NetplayMenuSpec* GetMenuSpec()
{
    return &kSpec;
}

bool EnterMenu()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_pageOpen = true;
        const ranked::SessionView v = g_session.View(NowMs());
        SetWantFromMode((v.phase == ranked::SessionPhase::Queued) ? v.searchMode : g_pendingMode);
        if (v.phase == ranked::SessionPhase::Queued)
        {
            g_session.Cancel();      // 設定を開いたら、探すのを、いったんやめる（出るときに、設定どおり、探し直す）
            PumpSessionLocked();
        }
    }
    StartFetch();
    return true;
}

namespace
{
void StartSearchLocked(const char* mode);
}

// 画面を出るときに、スイッチの設定を反映する（ON なら探し始める、OFF なら探すのをやめる）。
void ApplyWantedModeLocked()
{
    if (!WantMode().empty()) { (void)RefuseWhilePausedLocked("apply"); }
    const ranked::SessionView v = g_session.View(NowMs());
    switch (v.phase)
    {
    case ranked::SessionPhase::Queued:
        if (WantMode().empty()) { g_session.Cancel(); g_pendingMode.clear(); }
        else if (v.searchMode != WantMode() || g_searchConsent != g_uploadReplays) { g_session.Cancel(); g_pendingMode = WantMode(); }   // 同意を変えたときも、探し直して申告し直す
        break;
    case ranked::SessionPhase::Found:
    case ranked::SessionPhase::Accepted:
    case ranked::SessionPhase::Starting:
    case ranked::SessionPhase::Playing:
        break;
    case ranked::SessionPhase::Connecting:
    case ranked::SessionPhase::Connected:
        if (!WantMode().empty()) { EnsureBridgeLocked(); }   // 試合のあとは橋を壊してある。橋なしで探索を出さない
        g_pendingMode = WantMode();
        break;
    default:   // Offline / Failed
        if (WantMode().empty()) { g_pendingMode.clear(); }
        else { StartSearchLocked(WantMode().c_str()); }
        break;
    }
    PumpSessionLocked();   // 送るものを、すぐ送る
}

namespace
{
void LeaveMenuLocked()
{
    g_backBtn = 0;
    ApplyWantedModeLocked();
    g_fromMulti = false;
    g_pageOpen = false;
    ++g_generation;
    g_snap = Snapshot();
    {
        const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
        if (!g_pendingMode.empty() || InviteBusyLocked() || ph == ranked::SessionPhase::Connecting || ph == ranked::SessionPhase::Queued || ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted
            || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing)
        {
            return;   // 探している・承諾待ち・接続中・対戦中は、ページを出ても続ける（画面に、ダイアログを出す）。終わったら、自分で閉じる
        }
    }
    CloseSessionLocked();   // ページを出たら、探すのをやめて、接続も閉じる（裏で探し続けない）
    g_queueAllowed = false;
    g_configChecked = false;
}
}

void LeaveMenu()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    LeaveMenuLocked();
}

void ToggleModeLocked(const char* mode);

namespace
{
// 設定画面を開く（F4 でも、NETPLAY の RANKED からでも、同じ画面）。開いたとき true（取得は、ロックの外で始める）
// マルチメニュー・バトル設定（F4 / ランクマッチ・フリーマッチの行）のどれかを開いたとき、未登録なら、名前の入力窓を出す。
// 設定をまだ読んでいなければ、読み終わったときに（g_mutex を持って呼ぶこと）。
void CheckRegistrationOnOpenLocked()
{
    g_registerPromptPending = true;
    if (g_snap.phase == Phase::Ready)
    {
        g_registerPromptPending = false;
        if (!g_snap.registered) { BeginRegistration(); }
    }
}

bool OpenPanelLocked(bool fromMenu)
{
    const ranked::SessionView v = g_session.View(NowMs());
    const ranked::SessionPhase ph = v.phase;
    const bool busy = ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted
        || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing || netplay::ranked_match::Active();
    if (busy || g_pageOpen || g_panelOpen) { return false; }
    g_panelOpen = true;
    g_pageOpen = true;      // 取得・静かな更新のために、ページを開いたのと同じ扱い
    g_panelSel = 0;
    g_panelTab = 0;
    g_panelFocusTabs = false;
    g_panelFocusBack = false;
    g_keyCfgLoaded = false;   // 開くたびに、KEY.ini を読み直す（「元に戻す」は、開いたときの状態へ）
    g_ctrlMenuSel = 0;
    g_ctrlListSel = -1;
    g_ctrlCapturing = false; g_ctrlAuto = false;
    g_chatOnly = false;
    g_multi = 0;
    g_chatPicker = false;
    g_chatCat = 0;
    g_chatItem = 0;
    g_chatHistoryAsked = false;
    g_chatNote.clear();
    if (ph == ranked::SessionPhase::Queued) { SetWantFromMode(v.searchMode); }   // 探していないときは、スイッチの値を、そのまま（辞退のあとも、ON のまま）
    if (ph == ranked::SessionPhase::Queued) { g_session.Cancel(); }   // 設定を開いたら、探すのを、いったんやめる（閉じるときに、設定どおり、探し直す）
    g_localNotice.clear();
    g_pauseNotice.Hide();   // 休止中なら、画面の中の行で見せる
    if (fromMenu) { g_pOk = true; g_pNo = true; g_pF4 = true; }       // 選んだときに押していたキーを、読み飛ばす
    return true;
}

// 対戦画面（オンライン以外）でパネルを開いている間は、対戦の更新を止める（frontend_return の対戦更新フックが、IsBattleFrozen() を見て、元の更新を呼ばない）。
// 閉じれば、そのまま続きから動く。戻る処理（タイトル・キャラ選択へ）を始めるときは、窓を閉じるので、止めない。
std::atomic<bool> g_battleFrozen{false};

// ---------------- お知らせ（マルチメニューのタイル）----------------
// 配布元は、Google ドライブの公開フォルダー（コンボトライアルのパックと同じ所）にある Google ドキュメント「お知らせ」。
// ドライブ上で書き換えると、そのまま出る。テキストとして取り出して（ログイン不要）、mod のフォルダーの news\news.txt に写しを置く
// （次に開いたとき、通信の前から出せる）。送るのは、文書の ID だけ。取るのは、マルチメニューを開いたときで、10 分に1回まで。
// 既読かどうかは、内容の指紋（ranked::NewsDoc::hash）を、最後に開いたときの指紋（news\read.txt）と比べて決める。
// efz_rank_mod.ini の [News] Fetch=0 で、取りに行かない。

std::wstring NewsModDir()
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&NewsModDir), &self)) { return L""; }
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { return L""; }
    std::wstring dir(path);
    const size_t sep = dir.find_last_of(L"\\/");
    if (sep == std::wstring::npos) { return L""; }
    return dir.substr(0, sep + 1);
}
bool NewsReadFile(const std::wstring& path, std::string* out)
{
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    const DWORD size = GetFileSize(h, nullptr);
    bool ok = size != INVALID_FILE_SIZE && size <= ranked::kNewsMaxBytes;
    if (ok)
    {
        out->resize(size);
        DWORD got = 0;
        ok = size == 0 || (ReadFile(h, &(*out)[0], size, &got, nullptr) && got == size);
    }
    CloseHandle(h);
    return ok;
}
bool NewsWriteFile(const wchar_t* name, const std::string& body)
{
    const std::wstring mod = NewsModDir();
    if (mod.empty()) { return false; }
    const std::wstring dir = mod + L"news\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = dir + name, tmp = path + L".part";
    const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD wrote = 0;
    bool ok = h != INVALID_HANDLE_VALUE && (body.empty() || (WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &wrote, nullptr) && wrote == body.size()));
    if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); }
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) { DeleteFileW(tmp.c_str()); }
    return ok;
}
void SaveTitleNews()
{
    std::string body;
    for (const TitleNewsEntry& e : g_titleNews) { body += std::to_string(e.ts) + "\t" + e.id + "\n"; }
    if (!NewsWriteFile(L"titles.txt", body)) { mod::Log("ranked_menu: news: the title list could not be saved"); }
}
void PumpNewsLocked()
{
    if (!g_newsLocalLoaded)
    {
        // 起動して最初の1回: 前に取った写しと、既読の記録を読む（通信はしない）
        g_newsLocalLoaded = true;
        const std::wstring mod = NewsModDir();
        std::string text;
        if (!mod.empty() && NewsReadFile(mod + L"news\\news.txt", &text)) { ranked::ParseNews(text, &g_news); }
        text.clear();
        if (!mod.empty() && NewsReadFile(mod + L"news\\read.txt", &text)) { g_newsReadHash = std::strtoull(text.c_str(), nullptr, 16); }
        text.clear();
        if (!mod.empty() && NewsReadFile(mod + L"news\\titles.txt", &text))
        {
            size_t pos = 0;
            while (pos < text.size() && g_titleNews.size() < kTitleNewsMax)
            {
                size_t end = text.find('\n', pos);
                if (end == std::string::npos) { end = text.size(); }
                const std::string line = text.substr(pos, end - pos);
                pos = end + 1;
                const size_t tab = line.find('\t');
                if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) { continue; }
                TitleNewsEntry e;
                e.ts = std::strtoll(line.substr(0, tab).c_str(), nullptr, 10);
                e.id = line.substr(tab + 1);
                while (!e.id.empty() && (e.id.back() == '\r' || e.id.back() == ' ')) { e.id.pop_back(); }
                if (e.ts > 0 && !e.id.empty() && e.id.size() <= 64) { g_titleNews.push_back(e); }
            }
        }
        text.clear();
        if (!mod.empty() && NewsReadFile(mod + L"news\\titles_read.txt", &text)) { g_titleNewsReadTs = std::strtoll(text.c_str(), nullptr, 10); }
        if (!mod.empty()) { g_newsFetchOn = GetPrivateProfileIntW(L"News", L"Fetch", 1, (mod + L"efz_rank_mod.ini").c_str()) != 0; }
        mod::Log("ranked_menu: news: local copy %d line(s), %s, fetch %s", static_cast<int>(g_news.lines.size()), NewsUnreadLocked() ? "unread" : "nothing unread", g_newsFetchOn ? "on" : "off (ini)");
    }
    {
        // 対戦の結果で、新しい称号が付いた: お知らせの先頭（新しい順）に足して、残す
        if (g_session.TakeFriendsChanged()) { g_fr.fetchedAt = 0; }   // 申請が届いた・成立した: 次に画面を作るとき、読み直す
        const std::vector<std::string> got = g_session.TakeNewTitles();
        if (!got.empty())
        {
            const long long now = static_cast<long long>(time(nullptr));
            for (const std::string& id : got) { g_titleNews.insert(g_titleNews.begin(), TitleNewsEntry{now, id}); mod::Log("ranked_menu: news: new title '%s'", id.c_str()); }
            if (g_titleNews.size() > kTitleNewsMax) { g_titleNews.resize(kTitleNewsMax); }
            SaveTitleNews();
        }
    }
    if (g_panelOpen && g_multi == 5 && TitleNewsUnreadLocked())
    {
        for (const TitleNewsEntry& e : g_titleNews) { g_titleNewsReadTs = (std::max)(g_titleNewsReadTs, e.ts); }
        NewsWriteFile(L"titles_read.txt", std::to_string(g_titleNewsReadTs));
    }
    if (g_panelOpen && g_multi == 5 && NewsUnreadLocked())
    {
        // お知らせの画面を開いている: いま出ている内容を、既読にする（タイルの NEW の印が消える）
        g_newsReadHash = g_news.hash;
        char hex[32] = {0};
        std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(g_newsReadHash));
        const bool saved = NewsWriteFile(L"read.txt", hex);
        mod::Log("ranked_menu: news: marked as read (%s)%s", hex, saved ? "" : "; the mark could not be saved");
    }
    if (!g_panelOpen || (g_multi != 1 && g_multi != 5) || !g_newsFetchOn || g_newsBusy.load()) { return; }
    const uint64_t now = NowMs();
    if (g_newsAtMs != 0 && now - g_newsAtMs < 10u * 60u * 1000u) { return; }
    g_newsAtMs = now;
    g_newsBusy = true;
    std::thread([]() {
        const std::string body = netplay::lobby::HttpGetViaWinInet(std::string("https://docs.google.com/document/d/") + kNewsDocId + "/export?format=txt", 10000, 20000);
        ranked::NewsDoc doc;
        const bool ok = !body.empty() && ranked::ParseNews(body, &doc);
        const bool saved = ok && NewsWriteFile(L"news.txt", body);
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (ok) { changed = doc.hash != g_news.hash; g_news = doc; g_newsFailed = false; if (changed) { g_newsScroll = 0; } }
            else { g_newsFailed = true; }
        }
        mod::Log("ranked_menu: news: fetch %s (%d byte(s), %d line(s))%s%s", ok ? "ok" : "failed", static_cast<int>(body.size()), static_cast<int>(doc.lines.size()),
                 ok ? (changed ? ", changed" : ", same as before") : "", ok && !saved ? "; the copy could not be saved" : "");
        g_newsBusy = false;
    }).detach();
}
// マルチメニューの右上に出す、オンライン人数（GET /stats。マルチメニューを開いている間だけ、5 秒おきに取る。取れないときは、出さない）
std::atomic<bool> g_statsBusy{false};
uint64_t g_statsAtMs = 0;
void PumpOnlineStatsLocked()
{
    if (!g_panelOpen || g_multi != 1) { g_statsAtMs = 0; return; }
    if (LauncherOwned() || !g_configChecked || g_serverUrl.empty() || g_statsBusy.load()) { return; }
    const uint64_t now = NowMs();
    if (g_statsAtMs != 0 && now - g_statsAtMs < 5000) { return; }
    g_statsAtMs = now;
    g_statsBusy = true;
    const std::string url = g_serverUrl;
    std::thread([url]() {
        ranked::ServerStats st;
        const bool ok = ranked::FetchStats(url, &st);
        char buf[160] = {0};
        if (ok) { std::snprintf(buf, sizeof(buf), netplay::i18n::Tr("Online: %d  Ranked queue: %d  Free queue: %d  In match: %d"), st.online, st.queueRanked, st.queueFree, st.matches); }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_onlineText = buf;
        }
        g_statsBusy = false;
    }).detach();
}
void UpdateBattlePauseLocked()
{
    // 止めるのは、オフラインの対戦画面だけ。オンラインの試合（探索・成立・対戦・終了後の復帰）や、画面を戻している最中は、止めない（復帰の処理が、対戦の更新を必要とする）
    namespace fr = netplay::bridge::frontend_return;
    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    const bool onlineBusy = ph == ranked::SessionPhase::Queued || ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing || netplay::ranked_match::Active() || g_exitRecoveryPending.load() || g_haveDeferredBegin
        || static_cast<netplay::bridge::NetbridgePhase>(netplay::bridge::GetStatus().phase) != netplay::bridge::NetbridgePhase::Idle
        || fr::HasPendingReturn() || fr::IsReturningToFrontend();
    const bool want = g_panelOpen && ReadScreenIndex() == 3 && !onlineBusy;
    if (want == g_battleFrozen.load()) { return; }
    if (want) { netplay::bridge::frontend_return::EnsureFrontendReturnUpdateHooks(); }
    g_battleFrozen = want;
    mod::Log("ranked_menu: battle %s for the menu", want ? "frozen" : "resumed");
}

// F4 で、設定パネルを開閉する（どの画面でも）。開いたとき true（取得を始める合図。ロックの外で始める）
void StartInviteLocked(const std::string& id, const std::string& name);   // 後ろで定義（探索の接続の仕組みを使う）
bool HandlePanelKeysLocked()
{
    UpdateBattlePauseLocked();
    PumpOnlineStatsLocked();
    PumpNewsLocked();
    // コンボトライアルの一覧が開いている間は、こちらのメニューは動かさない（Start / Back で、パネルが重ならないように）。
    // ただし、キーの「前の状態」は、下で更新し続ける（一覧を閉じた直後に、押しっぱなしのキーが、押した瞬間として数えられないように）。Start / F9 は、一覧を閉じる
    const bool trialMenuOpen = trial::runtime::MenuOpen() || trial::commands::MenuOpen();
    if (!g_panelOpen && netplay::video_player::IsActive()) { netplay::video_player::Close(); }
    {
        // 試験用: EFZ_RANK_TEST_VIDEO に mp4 のパスがあれば、メニューを開いた最初の1回だけ、動画の再生画面を開く（実際の動画のダウンロード無しで、再生を確かめる）
        static bool s_testVideoDone = false;
        const char* tv = std::getenv("EFZ_RANK_TEST_VIDEO");
        if (g_panelOpen && !s_testVideoDone && tv != nullptr && *tv != 0 && !netplay::video_player::IsActive())
        {
            s_testVideoDone = true;
            const int n = MultiByteToWideChar(CP_UTF8, 0, tv, -1, nullptr, 0);
            std::wstring wp(static_cast<size_t>(n > 0 ? n : 1), L'\0');
            if (n > 0) { MultiByteToWideChar(CP_UTF8, 0, tv, -1, wp.data(), n); wp.resize(static_cast<size_t>(n - 1)); }
            std::string perr;
            const bool ok = netplay::video_player::Open(wp, &perr);
            mod::Log("ranked_menu: test video open=%d (%s)", ok ? 1 : 0, perr.c_str());
        }
    }
    const bool fg = ForegroundIsThisProcess();
    auto key = [&](int vk) { return fg && (GetAsyncKeyState(vk) & 0x8000) != 0; };
    const bool alt = key(VK_MENU);   // Alt+F4（窓を閉じる）には、反応しない
    const GameMenuInput gi = fg ? ReadGameMenuInput() : GameMenuInput();   // ゲーム自身の入力（キー・パッドの設定どおり）
    const PadState pad = fg ? ReadPad() : PadState();                       // XInput のコントローラー
    // F4 は、トレーニングなどのゲーム画面では、ゲーム自身の機能と重なる。F9 でも開けるようにしてある
    const bool escPressed = g_escRequested.exchange(false);
    if (g_panelOpen || trialMenuOpen) { EscSeen(); }   // ほかのボタンで閉じた直後の Esc も、ゲームに渡さない
    if (escPressed && trialMenuOpen)   // コマンドリスト・お題の一覧: Esc は「戻る」（X・B と同じ）
    {
        if (trial::commands::MenuOpen()) { trial::commands::PressBack(); }
        else { trial::runtime::PressBack(); }
    }
    if (GetTickCount64() >= g_nextHotkeyLoadMs)   // EfzConfig+ で変えた値も、2秒以内に効く
    {
        g_nextHotkeyLoadMs = GetTickCount64() + 2000;
        g_panelHotkey = netplay::panel_hotkey::Load();
        g_chatHotkey = netplay::panel_hotkey::LoadChat();
        g_multiHotkey = netplay::panel_hotkey::LoadMulti();
        g_previewOffer = netplay::panel_hotkey::LoadPreviewOffer();
        g_dumpInput = netplay::panel_hotkey::LoadDumpInput();
    }
    const bool hotkeyDown = fg && netplay::options::keybinds::IsBindingValueDown(g_panelHotkey);
    // パッドの Start: マルチメニューを開く（対戦中の画面（画面の番号 3）は除く: Start は、ゲームのポーズ）。バトル設定・チャットは、マルチメニューの中から。
    // パッドの Back（Select）: 窓が開いているときだけ、押した瞬間に閉じる。
    bool eStartMulti = false;
    {
        static bool prevStart = false, prevBackOpen = false;
        // トレモ（efz_training_mode）の Mod が入っている対戦画面では、パッドの Start は、そちらのメニューを開くボタン。こちらは、Back（Select）で開く
        // コンボトライアルが、トレモを休ませている間は、Start は、トレモには届かない。こちらで使う（一覧の開閉。Back は、リセット）
        const bool trainingStart = ReadScreenIndex() == 3 && GetModuleHandleW(L"efz_training_mode.dll") != nullptr && !trial::runtime::TrainingSuspended();
        // 閉じているときは開く。マルチメニューのタイル（g_multi == 1）を開いているときは、もう一度押すと閉じる（中の画面では、Start は、称号を外す操作に使うので、反応しない）
        if (!trainingStart && pad.start && !prevStart && (!g_panelOpen || g_multi == 1))   // 対戦画面でも開く（オンライン対戦中と、キャラ選択では、あとの条件で止める）
        { eStartMulti = true; }
        if (trainingStart && pad.back && !prevBackOpen && !g_panelOpen) { eStartMulti = true; }
        prevStart = pad.start; prevBackOpen = pad.back;
    }
    // キーボードのショートカットは、F9（ini で変更可）の 1 つだけ。窓が閉じているとき: F9 = マルチメニュー（バトル設定・チャットは、そこから／パッドの Back・Start から）。開いているとき: F9 で閉じる。
    static bool s_pHot = false;
    const bool hotNow = hotkeyDown && !alt;
    const bool eHotOpen = hotNow && !s_pHot && !g_panelOpen;
    s_pHot = hotNow;
    const bool f4 = g_panelOpen && (hotNow || pad.back || escPressed);
    const bool up = key(VK_UP) || gi.up || pad.up, down = key(VK_DOWN) || gi.down || pad.down;
    const bool left = key(VK_LEFT) || gi.left || pad.left, right = key(VK_RIGHT) || gi.right || pad.right;
    // トレモ（efz_training_mode）の Mod が入っている対戦画面では、Z は、そちらのメニューを開くキー。こちらのメニューの決定に使うと、裏で、トレモのメニューも開いてしまうので、使わない（Enter・パッドの A・ゲームのキー設定の決定は使える）
    const bool zIsTrainingMenu = g_panelOpen && ReadScreenIndex() == 3 && GetModuleHandleW(L"efz_training_mode.dll") != nullptr && !trial::runtime::TrainingSuspended();
    const bool ok = key(VK_RETURN) || (key('Z') && !zIsTrainingMenu) || gi.ok || pad.a;
    const bool no = key('X') || pad.b;   // 取り消し: キーボードの X、パッドの B。ゲームのキー設定の「中」には従わない（割り当てによっては、パッドの X になってしまうため）
    const bool chatKey = fg && !alt && netplay::options::keybinds::IsBindingValueDown(g_chatHotkey);
    const bool eChat = chatKey && !g_pChat;
    g_pChat = chatKey;
    const bool multiKey = fg && !alt && netplay::options::keybinds::IsBindingValueDown(g_multiHotkey);
    bool eMulti = (multiKey && !g_pMulti) || eStartMulti || eHotOpen;
    g_pMulti = multiKey;
    const bool trialAskedMulti = g_trialWantsMulti.exchange(false);
    if (trialAskedMulti) { eMulti = true; }
    else if (eMulti && !g_panelOpen && trial::commands::MenuOpen()) { trial::commands::CloseMenu(); eMulti = false; }   // コマンドリスト: スタート / F9 で、閉じる   // コンボトライアルの一覧の「マルチメニュー」
    else if (eMulti && !g_panelOpen && TrialAllowed())
    {
        // コンボトライアル中の対戦画面: Start / F9 は、お題の一覧の開閉（マルチメニューへは、一覧の「マルチメニュー」から）
        if (trial::runtime::MenuOpen()) { trial::runtime::CloseMenu(); eMulti = false; }
        else if (trial::runtime::ActiveInBattle()) { trial::runtime::OpenMenu(); eMulti = false; }
    }
    const bool eF4 = f4 && !g_pF4, eUp = up && !g_pUp, eDown = down && !g_pDown;
    // Q / E でも、タブを切り替える（設定の窓のタブの行に出す、キーの表示と同じ。キー割り当ての取り込み中は、使わない）
    const bool qeOk = !g_ctrlCapturing && g_multi == 0 && !g_chatOnly;
    const bool tabK = key(VK_TAB) || pad.rb || (qeOk && key('E')), pgU = key(VK_PRIOR) || pad.lb || (qeOk && key('Q')), pgD = key(VK_NEXT);
    const bool eTab = tabK && !g_pTab, ePgU = pgU && !g_pPgUp, ePgD = pgD && !g_pPgDn;
    g_pTab = tabK; g_pPgUp = pgU; g_pPgDn = pgD;
    const bool eLeft = left && !g_pLeft, eRight = right && !g_pRight, eOk = ok && !g_pOk, eNo = no && !g_pNo;
    g_titleSkipOk = false;   // 「プロフィールを開いた決定」は、その1フレームだけ、数えない（開く処理が、あとで立てる）
    if (g_panelOpen && (eNo || (f4 && !g_pF4))) { mod::Log("ranked_menu: panel back/close by keyX=%d padB=%d padBack=%d esc=%d f4key=%d", key('X') ? 1 : 0, pad.b ? 1 : 0, pad.back ? 1 : 0, escPressed ? 1 : 0, (key(VK_F4) || hotkeyDown) ? 1 : 0); }
    g_pF4 = f4; g_pUp = up; g_pDown = down; g_pLeft = left; g_pRight = right; g_pOk = ok; g_pNo = no; g_pMove = gi.move;
    if (trialMenuOpen || trial::runtime::MenuOpen() || trial::commands::MenuOpen()) { return false; }

    {
        // 招待の窓が上に出ている（帯だけのときは、メニューを開ける）: キーは、窓の操作だけに使う。メニューの Esc も、窓へ渡す。
        // 窓を閉じた決定・取り消しが、後ろのメニューにも届かないように、閉じたフレームも読み飛ばす（押しっぱなしは、上の「前の状態」で数えない）
        static bool s_inviteUi = false;
        const bool ui = InviteUiLocked(), was = s_inviteUi;
        s_inviteUi = ui;
        if (ui && escPressed) { g_escDialog = true; }
        if ((ui || was) && (g_panelOpen || g_inviteGate.Opened())) { return false; }
    }

    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    const bool busy = ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted
        || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing || netplay::ranked_match::Active();
    if (!g_panelOpen)
    {
        // 直接接続（HOST / JOIN）の対戦や接続の最中は、開かない（ランクマッチ自身の対戦は、busy で別に止める）
        // 「対戦が終わった」（SessionEnded）は、最中ではない: 対戦のあと NETPLAY メニューへ戻ると、メニューを出るまで、この状態のまま残る。
        // これを「最中」に数えていたので、対戦のあとは、タイトルへ戻るまで、マルチメニュー・バトル設定・チャットが、開かなかった
        const netplay::bridge::NetbridgePhase bridgePhase = static_cast<netplay::bridge::NetbridgePhase>(netplay::bridge::GetStatus().phase);
        const bool inOtherSession = bridgePhase != netplay::bridge::NetbridgePhase::Idle && bridgePhase != netplay::bridge::NetbridgePhase::SessionEnded;
        if (eMulti || eChat) { mod::Log("ranked_menu: menu key pressed (multi=%d chat=%d busy=%d pageOpen=%d bridgePhase=%d screen=%d)", eMulti ? 1 : 0, eChat ? 1 : 0, busy ? 1 : 0, g_pageOpen ? 1 : 0, static_cast<int>(bridgePhase), ReadScreenIndex()); }
        if (eF4) { mod::Log("ranked_menu: panel key pressed (busy=%d pageOpen=%d otherSession=%d phase=%d matchActive=%d)", busy ? 1 : 0, g_pageOpen ? 1 : 0, inOtherSession ? 1 : 0, static_cast<int>(ph), netplay::ranked_match::Active() ? 1 : 0); }
        // キャラ選択の画面（画面の番号 1）では、バトル設定・マルチメニュー・チャットのどれも開かない（オンライン対戦中は、busy / inOtherSession で止める）
        const bool onCharSelect = ReadScreenIndex() == 1;
        if (eF4 && !busy && !g_pageOpen && !inOtherSession && !onCharSelect) { CheckRegistrationOnOpenLocked(); return OpenPanelLocked(false); }
        if (eMulti && !busy && !g_pageOpen && !inOtherSession && !onCharSelect)
        {
            const bool started = OpenPanelLocked(false);
            if (started)
            {
                const int tile = trialAskedMulti ? g_trialWantsTile.exchange(-1) : -1;   // コマンドリストから戻ったときは、そのタイルに
                g_multi = 1; g_multiSel = (tile >= 0 && tile < (trial::runtime::Enabled() ? 6 : 5)) ? tile : 0; g_panelTab = 2; g_pStartPad = true; g_pF4 = true;
            }   // マルチメニュー（押していた Start・F9 を、読み飛ばす）
            if (started) { CheckRegistrationOnOpenLocked(); }
            return started;
        }
        if (eChat && !busy && !g_pageOpen && !inOtherSession && !onCharSelect)
        {
            const bool started = OpenPanelLocked(false);
            if (started) { g_panelTab = 5; g_chatOnly = true; }   // チャットだけの画面
            return started;
        }
        return false;
    }
    if (busy)
    {
        netplay::video_player::Close();   // 成立した・対戦中: 動画は、閉じる
        g_panelOpen = false;        // 成立した・対戦中: パネルを閉じて、ダイアログに任せる
        LeaveMenuLocked();
        return false;
    }
    if (netplay::video_player::IsActive())
    {
        // 動画の再生中: キーは、再生の操作だけに使う（メニューは、動かさない）
        namespace vp = netplay::video_player;
        if (eNo || eF4) { vp::Close(); }
        else if (eOk) { const vp::Status vs = vp::GetStatus(); if (vs.ended) { vp::SeekTo(0.0); if (vs.paused) { vp::TogglePause(); } } else { vp::TogglePause(); } }
        else if (eLeft) { vp::SeekBy(-5.0); }
        else if (eRight) { vp::SeekBy(5.0); }
        else if (ePgU) { vp::SeekBy(-30.0); }
        else if (ePgD) { vp::SeekBy(30.0); }
        else if (eUp) { vp::AddVolume(10); }
        else if (eDown) { vp::AddVolume(-10); }
        return false;
    }
    if (g_ctrlCapturing)
    {
        // 割り当て待ち: Esc で取り消し、Backspace で外す。それ以外は、押したものを割り当てる（パネルは閉じない）
        if (g_panelTab != 1) { g_ctrlCapturing = false; g_ctrlAuto = false; }
        else
        {
            const bool bs = key(VK_BACK);
            const bool eBs = (bs && !g_pBackspace) || (pad.start && !g_pStartPad);   // 外す: Backspace か、パッドの Start
            const bool ePadCancel = pad.back && !g_pBackPad;                          // 取り消し: パッドの Back（Select）
            g_pBackspace = bs; g_pBackPad = pad.back; g_pStartPad = pad.start;
            const int slot = g_ctrlListSel >= 0 ? g_ctrlListSel : 0;
            auto endAuto = [&]() { if (g_ctrlAuto) { g_ctrlAuto = false; g_ctrlListSel = -1; g_ctrlMenuSel = 1; } };
            auto nextOrFinish = [&](bool saved)
            {
                if (g_ctrlAuto && slot < 7)
                {
                    ++g_ctrlListSel;   // 次の項目へ（いま押しているものは、読み飛ばす）
                    g_ctrlIgnoreUntilMs = NowMs() + 400;
                    netplay::key_ini::PrimeCapture(&g_ctrlCap);
                    g_pBackspace = key(VK_BACK); g_pBackPad = pad.back; g_pStartPad = pad.start;
                }
                else { g_ctrlCapturing = false; endAuto(); }
                SetCtrlNote(netplay::i18n::Tr(saved ? "Saved (the game may need a restart to use it)" : "KEY.ini was not found"));
            };
            if (escPressed || ePadCancel) { g_ctrlCapturing = false; endAuto(); }
            else if (eBs)
            {
                g_keyCfg.Clear(g_ctrlPlayer, slot);
                g_padMap.b[g_ctrlPlayer][slot] = netplay::key_ini::Binding();   // 外す: キーボードも、パッドも
                netplay::key_ini::SetActivePadMap(g_padMap);
                const bool saved = netplay::key_ini::Save(g_keyCfg) && netplay::key_ini::SavePadMap(g_padMap);
                nextOrFinish(saved);
            }
            else
            {
                netplay::key_ini::Binding b;
                bool got = netplay::key_ini::Capture(&g_ctrlCap, &b);
                if (got && g_ctrlAuto && (NowMs() < g_ctrlIgnoreUntilMs || (b.device == g_ctrlLastBind.device && b.code == g_ctrlLastBind.code)))
                {
                    got = false;   // 押しっぱなし・連打（直前と同じ）は、次の項目に入れない。離して、押し直すと、入る
                    if (b.device != g_ctrlLastBind.device || b.code != g_ctrlLastBind.code) { /* 待ち時間の間に押した別のものも、捨てる */ }
                }
                if (got)
                {
                    g_ctrlLastBind = b;
                    if (b.device == 0)
                    {
                        // キーボード: KEY.ini へ。古い設定で、この項目の KEY.ini にパッドが入っていれば、パッドの層へ移す
                        const netplay::key_ini::Binding old = g_keyCfg.Get(g_ctrlPlayer, slot);
                        if (old.device != 0 && old.code != 0 && g_padMap.b[g_ctrlPlayer][slot].code == 0) { g_padMap.b[g_ctrlPlayer][slot] = old; }
                        g_keyCfg.Set(g_ctrlPlayer, slot, b);
                    }
                    else
                    {
                        // パッド: mod の層へ（キーボードの割り当ては、そのまま残る）。同じ入力が、ほかの項目にあれば、そちらを空にする
                        for (int pp = 0; pp < 2; ++pp) { for (int ss = 0; ss < 8; ++ss) { if (g_padMap.b[pp][ss].device == b.device && g_padMap.b[pp][ss].code == b.code) { g_padMap.b[pp][ss] = netplay::key_ini::Binding(); } } }
                        g_padMap.b[g_ctrlPlayer][slot] = b;
                        if (g_keyCfg.Get(g_ctrlPlayer, slot).device != 0) { g_keyCfg.Clear(g_ctrlPlayer, slot); }   // 古い、KEY.ini のパッドの割り当ては、外す
                        // キーボードの割り当てが無い項目には、予約したキー（F13〜）を割り当てる。ゲームには、そのキーを押したと見せる（パッドの押下を、合成する）
                        if (g_keyCfg.Get(g_ctrlPlayer, slot).code == 0) { netplay::key_ini::Binding rk; rk.device = 0; rk.code = netplay::key_ini::ReservedDik(g_ctrlPlayer, slot); g_keyCfg.Set(g_ctrlPlayer, slot, rk); }
                    }
                    netplay::key_ini::SetActivePadMap(g_padMap);
                    const bool saved = netplay::key_ini::Save(g_keyCfg) && netplay::key_ini::SavePadMap(g_padMap);
                    mod::Log("ranked_menu: controller P%d slot %d -> %s", g_ctrlPlayer + 1, slot, netplay::key_ini::Describe(b).c_str());
                    nextOrFinish(saved);
                }
                else if (g_ctrlCap.blockedKey) { SetCtrlNote(netplay::i18n::Tr("That key cannot be used")); }
                else if (g_ctrlCap.needsControllsFix) { SetCtrlNote(netplay::i18n::Tr("Triggers and the right stick need the ControllsFix mod")); }
            }
            return false;
        }
    }
    bool noConsumed = false;
    if (g_multi == 1)
    {
        // マルチメニュー（タイル）: 左右で選び、決定で開く。Esc・キャンセル・もう一度キーで閉じる
        if (g_panelFocusBack)
        {
            // 「戻る」にカーソルがある（下で移る。パッドでも届く）: 決定で閉じる。上で、タイルへ戻る
            const uint8_t scrNow = ReadScreenIndex();
            const int maxBtn = scrNow == 0 ? 0 : (scrNow == 3 ? 2 : 1);   // 右へ行ける所まで: 戻る / タイトルへ / キャラ選択へ
            if (g_backBtn > maxBtn) { g_backBtn = maxBtn; }
            if (eUp) { g_panelFocusBack = false; g_backBtn = 0; }
            else if (eRight) { if (g_backBtn < maxBtn) { ++g_backBtn; } }
            else if (eLeft) { if (g_backBtn > 0) { --g_backBtn; } }
            else if (eOk && g_backBtn > 0)
            {
                // タイトル / キャラ選択へ戻る（ゲームの画面から、ゲーム自身の戻り方で）。窓は閉じる
                namespace fr = netplay::bridge::frontend_return;
                fr::ReturnRequest req;
                req.target = g_backBtn == 2 ? fr::ReturnTarget::CharacterSelect : fr::ReturnTarget::Title;
                req.owner = fr::ReturnOwner::UserMenuExit;
                req.reason = g_backBtn == 2 ? "multi_menu_back_to_charselect" : "multi_menu_back_to_title";
                req.preserveHelper = true;
                req.allowNativeBattleExit = true;
                req.allowNativeResultExit = true;
                req.allowForcedFallback = true;
                const fr::ReturnResult r = fr::BeginReturnToFrontend(req);
                mod::Log("ranked_menu: multi menu return (%s) accepted=%d pending=%d completed=%d screen=%d", req.reason, r.accepted ? 1 : 0, r.pending ? 1 : 0, r.completed ? 1 : 0, static_cast<int>(r.startScreen));
                g_panelFocusBack = false; g_backBtn = 0; g_multi = 0; g_panelOpen = false; LeaveMenuLocked(); return false;
            }
            else if (eOk) { g_panelFocusBack = false; g_backBtn = 0; g_multi = 0; g_panelOpen = false; LeaveMenuLocked(); return false; }
        }
        else if (eDown) { g_panelFocusBack = true; g_backBtn = 0; }
        else if (eLeft || eRight)
        {
            // タイルは、プロフィール / EFZ Network / チャット / バトル設定 / コマンドリスト（/ コンボトライアル: 入れているビルドだけ）
            const int n = NewsTileIndex() + 1;   // 最後は、お知らせ
            g_multiSel = (g_multiSel + (eLeft ? n - 1 : 1)) % n;
        }   // タイルは4つ（プロフィール / EFZ Network / チャット / バトル設定）
        else if (eOk && g_multiSel == NewsTileIndex())
        {
            // お知らせ: 文書の先頭から出す（開いた時点で既読になる。PumpNewsLocked）
            g_multi = 5; g_newsScroll = 0;
            g_panelFocusBack = false;
            g_panelFocusTabs = false;
            return false;
        }
        else if (eOk)
        {
            if ((g_multiSel == 4 || g_multiSel == 5) && !TrialAllowed())
            {
                mod::Log("ranked_menu: combo trial / command list is not available during an online session");
                return false;
            }
            else if (g_multiSel == 4)
            {
                // コマンドリスト: パネルを閉じて、技の表を開く（戻ると、マルチメニューに帰る）
                g_panelFocusBack = false; g_backBtn = 0; g_multi = 0; g_panelOpen = false; LeaveMenuLocked();
                trial::commands::Open();
                return false;
            }
            else if (g_multiSel == 5)
            {
                // コンボトライアル: パネルを閉じて、お題の一覧を開く（操作は、同じキー・パッド）
                g_panelFocusBack = false; g_backBtn = 0; g_multi = 0; g_panelOpen = false; LeaveMenuLocked();
                trial::runtime::OpenMenu();
                return false;
            }
            if (g_multiSel == 0) { g_multi = 2; g_panelTab = 2; g_titleInit = false; g_titleRow = 0; g_titleEditing = false; g_titleSkipOk = true; }   // プロフィール
            else if (g_multiSel == 2) { g_multi = 0; g_panelTab = 5; g_chatOnly = true; g_fromMulti = true; }   // チャット（チャットだけの画面）
            else if (g_multiSel == 3) { g_multi = 0; g_panelTab = 0; g_fromMulti = true; }   // バトル設定（マッチング設定の窓）
            else { g_multi = 3; g_netSel = 0; }                      // EFZ Network（ランキング・リプレイのカード）
            g_panelFocusBack = false;
            g_panelFocusTabs = false;
            return false;
        }
        if (eF4 || eNo || eMulti)
        {
            g_multi = 0;
            g_panelOpen = false;
            LeaveMenuLocked();
        }
        return false;
    }
    if (g_multi == 5)
    {
        // お知らせ: 上下で送る。決定・キャンセル・Esc・メニューのキーで、マルチメニューのタイルへ戻る
        const int maxScroll = g_newsScrollMax.load();
        if (g_newsScroll > maxScroll) { g_newsScroll = maxScroll; }
        if (eUp) { g_newsScroll = (std::max)(0, g_newsScroll - 2); }
        else if (eDown) { g_newsScroll = (std::min)(maxScroll, g_newsScroll + 2); }
        else if (eOk || eF4 || eNo || eMulti) { g_multi = 1; g_panelFocusBack = false; g_panelFocusTabs = false; }
        return false;
    }
    if (g_multi == 3)
    {
        // EFZ Network: 左右でカード（ランキング / リプレイ）を選び、決定で開く。Esc・キャンセルで、マルチメニューへ
        if (g_panelFocusBack)
        {
            if (eUp) { g_panelFocusBack = false; }
            else if (eOk) { g_panelFocusBack = false; g_multi = 1; return false; }   // 「戻る」: マルチメニューへ
        }
        else if (eDown) { g_panelFocusBack = true; }
        else if (eLeft) { const int n = g_fr.support == ranked::FriendSupport::Yes ? 4 : 3; g_netSel = (g_netSel + n - 1) % n; }
        else if (eRight) { const int n = g_fr.support == ranked::FriendSupport::Yes ? 4 : 3; g_netSel = (g_netSel + 1) % n; }
        else if (eOk) { g_rv = RankView(); if (g_netSel == 3) { g_frCur = ranked::FriendCursor(); g_fr.note.clear(); g_fr.fetchedAt = 0; }
            g_multi = 4; g_panelTab = (g_netSel == 3) ? 8 : (g_netSel == 2) ? 6 : 3 + g_netSel; g_subSel = 0; g_panelFocusBack = false; g_panelFocusTabs = false; if (g_panelTab == 4) { ReplayEnterLocked(); } return false; }
        if (eF4 || eNo || eMulti) { g_multi = 1; g_panelFocusBack = false; }
        return false;
    }
    if (ProfileButtonsLocked())
    {
        // 相手のプロフィールのボタン。はじめは「戻る」（決定を続けて押しても、申請は送らない）。上で、ボタンへ
        if (g_pbar.confirm && (eNo || eF4 || eMulti)) { g_pbar.confirm = false; return false; }
        if (g_pbar.focused || g_pbar.confirm)
        {
            if (eLeft || eRight || eOk || eDown || eUp)
            {
                const ranked::FriendKey k = eOk ? ranked::FriendKey::Ok : eLeft ? ranked::FriendKey::Left : eRight ? ranked::FriendKey::Right : eUp ? ranked::FriendKey::Up : ranked::FriendKey::Down;
                const ranked::FriendCommand cmd = ranked::ProfileBarKey(g_pbar, k, ranked::RelationOf(g_fr.f, g_fr.blocks, g_rv.id), true, InviteRefusalLocked() == ranked::InviteRefusal::None);
                if (cmd.kind == ranked::FriendCommand::Invite) { StartInviteLocked(g_rv.id, g_rv.prof.name); }
                if (cmd.kind == ranked::FriendCommand::Act) { FriendsActLocked(cmd.action, g_rv.id); }
                return false;
            }
            if (g_pbar.confirm || !(eNo || eF4 || eMulti)) { return false; }
        }
        else if (eUp) { g_pbar.focused = true; g_panelFocusBack = false; return false; }
        else if (eDown) { return false; }
    }
    if (g_multi == 4 && (g_panelTab == 3 || g_panelTab == 6 || g_panelTab == 8) && g_rv.active && (eF4 || eNo || eMulti || eOk))
    {
        // プロフィールから、一覧へ。見ていた人の行（とそのページ）に戻る。見ている間に並びが変わっても、同じ人を探す
        const std::string backId = g_rv.id;
        const int backSel = g_rv.backSel;
        g_rv = RankView();
        g_subSel = backSel;
        static const std::vector<ranked::LeaderRow> kNone;
        const std::vector<ranked::LeaderRow>& rows = g_panelTab == 3 ? g_snap.leaders : g_panelTab == 6 ? g_snap.players : kNone;
        for (size_t i = 0; i < rows.size() && i < kListMax; ++i) { if (rows[i].id == backId) { g_subSel = static_cast<int>(i); break; } }
        g_panelFocusBack = false;
        return false;
    }
    if (g_multi == 4 && g_panelTab == 4 && g_rs.level == 1 && (eF4 || eNo || eMulti || (g_panelFocusBack && eOk)))
    {
        g_rs.level = 0;                 // 本の一覧から、試合の一覧へ
        g_subSel = g_rs.matchSel;
        g_panelFocusBack = false;
        return false;
    }
    if ((g_multi == 2 || g_multi == 4) && (eF4 || (eNo && !(g_multi == 2 && g_titleEditing)) || eMulti || (g_panelFocusBack && eOk)))
    {
        g_multi = (g_multi == 4) ? 3 : 1;   // 戻る: ランキング・リプレイからは、EFZ Network へ。プロフィールからは、マルチメニューのタイルへ
        g_panelFocusBack = false;
        g_panelFocusTabs = false;
        return false;
    }
    // タブの並び: マッチング(0) → コントローラー(1)
    constexpr int kTabOrder[2] = {0, 1};
    constexpr int kTabCount = 2;
    auto tabPos = [&]() { for (int i = 0; i < kTabCount; ++i) { if (kTabOrder[i] == g_panelTab) { return i; } } return 0; };
    auto nextTab = [&]() { g_panelTab = kTabOrder[(tabPos() + 1) % kTabCount]; };
    auto prevTab = [&]() { g_panelTab = kTabOrder[(tabPos() + kTabCount - 1) % kTabCount]; };
    // EFZ Network（マルチメニューの中）の、ランキング / リプレイの切り替え
    {
        static bool s_pRename = false;
        const bool renameNow = fg && (key('R') || pad.y);
        if (renameNow && !s_pRename && g_multi == 2 && g_panelTab == 2 && g_snap.registered && g_snap.phase == Phase::Ready) { BeginRename(); }
        s_pRename = renameNow;
        static bool s_pClaim = false;
        const bool claimNow = fg && (key('H') || pad.x);
        if (claimNow && !s_pClaim && g_multi == 2 && g_panelTab == 2 && g_snap.registered && g_snap.phase == Phase::Ready && !g_claimBusy) { BeginClaim(); }
        s_pClaim = claimNow;
    }
    auto netTab = [&](int dir) { if (g_multi == 2 && g_panelTab >= 3) { g_panelTab = dir < 0 ? 3 : 4; } };
    if (g_multi == 0 && !g_chatOnly && (eTab || ePgD)) { nextTab(); }          // チャットの画面・マルチメニューの中は、タブを切り替えない
    else if (g_multi == 0 && !g_chatOnly && ePgU) { prevTab(); }
    else if (g_multi == 2 && g_panelTab >= 3 && (eTab || ePgD || ePgU)) { g_panelTab = (g_panelTab == 3) ? 4 : 3; }
    else if (g_multi == 2 && g_panelTab == 2 && !g_panelFocusBack && !g_panelFocusTabs && g_snap.haveMe && !g_snap.me.titles.empty() && ranked::GetTitleCatalog())
    {
        // プロフィール: 称号の行。上下で、称号の行と、〇〇の行（キャラ・年数）。左右で選び、決定で保存。一番下で下へ行くと「戻る」へ
        InitTitleEditLocked();
        const std::vector<std::string> ch = TitleChoicesLocked();
        const int n = static_cast<int>(ch.size());
        if (g_titleIdx >= n) { g_titleIdx = 0; g_titleParam = 0; }
        const std::string kind = n > 0 ? TitleParamKind(ch[static_cast<size_t>(g_titleIdx)]) : std::string();
        const int pc = TitleParamCount(kind);
        if (g_titleRow > 0 && pc <= 0) { g_titleRow = 0; }
        const bool okT = eOk && !g_titleSkipOk;   // プロフィールを開いた、そのときの決定は、数えない
        if (!g_titleEditing)
        {
            // 見るだけ: 左右・上では、何も変わらない。決定で、変更モードに入る。下で「戻る」
            if (eDown) { g_panelFocusBack = true; }
            else if (okT && n > 0) { g_titleEditing = true; g_titleBackIdx = g_titleIdx; g_titleBackParam = g_titleParam; g_titleRow = 0; }
        }
        else if (eNo)
        {
            if (g_titleRow > 0) { g_titleRow = 0; noConsumed = true; }   // キャラ・年数の一覧から: 称号の一覧へ戻る
            else { g_titleIdx = g_titleBackIdx; g_titleParam = g_titleBackParam; g_titleRow = 0; g_titleEditing = false; noConsumed = true; }   // やめる: 元に戻す
        }
        else if (okT)
        {
            // 一覧で決定: キャラ・年数を取る称号は、次の段（その一覧）へ。そうでなければ、保存して閉じる
            if (g_titleRow == 0 && pc > 0) { g_titleRow = 1; }
            else { SaveTitleLocked(); g_titleEditing = false; g_titleRow = 0; }
        }
        else if (eUp || eDown || eLeft || eRight)
        {
            // 上下で 1 つ、左右で 6 つ（ページ送り。端で止まる）
            const int cnt = g_titleRow == 0 ? n : pc;
            int& cur = g_titleRow == 0 ? g_titleIdx : g_titleParam;
            const int before = cur;
            if (eUp) { cur = (cur - 1 + cnt) % cnt; }
            else if (eDown) { cur = (cur + 1) % cnt; }
            else if (eLeft) { cur = (std::max)(0, cur - 6); }
            else { cur = (std::min)(cnt - 1, cur + 6); }
            if (g_titleRow == 0 && cur != before) { g_titleParam = 0; }
        }
    }
    else if (g_multi == 4 && g_panelTab == 4 && !g_panelFocusBack)
    {
        // リプレイ: 絞り込みの行（左右で選び、決定で切り替え）/ 試合の一覧（上下で選び、左右でページ、決定で開く）/ 本の一覧（決定で保存、右で動画）
        g_panelFocusTabs = false;
        if (g_rs.filterFocus)
        {
            if (eLeft) { if (g_rs.filterSel > 0) { --g_rs.filterSel; } }
            else if (eRight) { if (g_rs.filterSel < 2) { ++g_rs.filterSel; } }
            else if (eDown) { g_rs.filterFocus = false; }
            else if (eOk)
            {
                if (g_rs.filterSel == 0) { g_rs.mode = (g_rs.mode + 1) % 3; }
                else if (g_rs.filterSel == 1) { g_rs.mine = !g_rs.mine; }
                else { g_rs.video = !g_rs.video; }
                g_rs.offset = 0; g_rs.nextSel = -1; g_subSel = 0;
                ReplaySearchLocked();
            }
        }
        else if (g_rs.level == 0)
        {
            // 上下は 1 行、左右は 1 ページ（同じ段のまま。最後のページで段が足りなければ、いちばん下）。読んである分の端では、続きを読む
            const int row = g_rs.shown + g_subSel, lastPage = (std::max)(0, g_rs.total - 1) / kReplayPageRows;
            if (eUp) { if (row > 0) { ReplayGoLocked(row - 1); } else { g_rs.filterFocus = true; } }
            else if (eDown) { if (row + 1 < g_rs.total) { ReplayGoLocked(row + 1); } else { g_panelFocusBack = true; } }
            else if (eRight) { if (row / kReplayPageRows < lastPage) { ReplayGoLocked((std::min)(row + kReplayPageRows, g_rs.total - 1)); } }
            else if (eLeft) { if (row >= kReplayPageRows) { ReplayGoLocked(row - kReplayPageRows); } }
            else if (eOk && !g_rs.busy && !g_rs.items.empty() && g_subSel < static_cast<int>(g_rs.items.size())) { g_rs.matchSel = g_subSel; g_rs.level = 1; g_subSel = 0; g_rs.col = 0; }
        }
        else
        {
            if (eUp) { if (g_subSel > 0) { --g_subSel; } }
            else if (eDown) { if (g_subSel + 1 < g_subCount) { ++g_subSel; } else { g_panelFocusBack = true; } }
            else if (eLeft) { g_rs.col = 0; }
            else if (eRight) { g_rs.col = 1; }
            else if (eOk) { if (g_rs.col == 0) { ReplaySaveGameLocked(); } else { ReplayVideoLocked(); } }
        }
    }
    else if (g_multi == 4 && g_panelTab == 8 && !g_rv.active && !g_panelFocusBack)
    {
        if (g_fr.loaded && (eUp || eDown || eLeft || eRight || eOk))
        {
            const ranked::FriendKey k = eOk ? ranked::FriendKey::Ok : eUp ? ranked::FriendKey::Up : eDown ? ranked::FriendKey::Down
                : eLeft ? ranked::FriendKey::Left : ranked::FriendKey::Right;
            const ranked::FriendCommand cmd = ranked::FriendScreenKey(g_frCur, k, g_fr.f, g_fr.blocks);
            if (cmd.kind == ranked::FriendCommand::ToBack) { g_panelFocusBack = true; }
            else if (cmd.kind == ranked::FriendCommand::OpenProfile) { OpenRankViewLocked(cmd.id); }
            else if (cmd.kind == ranked::FriendCommand::Act) { FriendsActLocked(cmd.action, cmd.id); }
        }
        else if (eDown) { g_panelFocusBack = true; }
        g_panelFocusTabs = false;
    }
    else if (g_multi == 4 && !g_panelFocusBack)
    {
        // ランキング・リプレイ: 上下で行を選ぶ。一番下で下へ行くと、「戻る」へ
        if (eUp) { if (g_subSel > 0) { --g_subSel; } }
        else if (eDown) { if (g_subSel + 1 < g_subCount) { ++g_subSel; } else { g_panelFocusBack = true; } }
        else if (!g_rv.active && (g_panelTab == 3 || g_panelTab == 6) && (eLeft || eRight))
        {
            // 左右でページ送り（同じ段のまま。最後のページで段が足りなければ、いちばん下）。端のページでは、動かない
            const int page = g_subSel / kRankPageRows, last = (std::max)(0, g_subCount - 1) / kRankPageRows;
            if (eRight && page < last) { g_subSel = (std::min)(g_subSel + kRankPageRows, g_subCount - 1); }
            else if (eLeft && page > 0) { g_subSel -= kRankPageRows; }
        }
        else if (eOk && g_panelTab == 3 && !g_rv.active && g_subSel >= 0 && g_subSel < static_cast<int>(g_snap.leaders.size())) { OpenRankViewLocked(g_snap.leaders[static_cast<size_t>(g_subSel)].id); }
        else if (eOk && g_panelTab == 6 && !g_rv.active && g_subSel >= 0 && g_subSel < static_cast<int>(g_snap.players.size())) { OpenRankViewLocked(g_snap.players[static_cast<size_t>(g_subSel)].id); }
        g_panelFocusTabs = false;
    }
    else if (g_panelFocusTabs)
    {
        // タブの行にいる: 左右でタブを切り替え、下（か決定）で、中身に戻る。キーボードがなくても、タブに行ける
        if (eLeft) { if (g_multi == 2) { netTab(-1); } else { prevTab(); } }
        else if (eRight) { if (g_multi == 2) { netTab(+1); } else { nextTab(); } }
        else if (eDown || eOk) { g_panelFocusTabs = false; }
    }
    else if (g_panelFocusBack)
    {
        // 「戻る」にいる: 決定で閉じる（下の `eF4 || eNo || backOk`）。上で、中身に戻る
        if (eUp) { g_panelFocusBack = false; if (g_panelTab == 0) { g_panelSel = ranked::kPanelRows - 1; } }
    }
    else if (g_panelTab == 1)
    {
        // コントローラー: 左のメニュー（プレイヤー・設定変更・元に戻す）と、右の一覧（8つの割り当て）
        EnsureKeyCfgLoaded();
        if (g_ctrlListSel >= 0)
        {
            if (eUp) { if (g_ctrlListSel == 0) { g_ctrlListSel = -1; g_ctrlMenuSel = 1; } else { --g_ctrlListSel; } }
            else if (eDown) { if (g_ctrlListSel < 7) { ++g_ctrlListSel; } else { g_panelFocusBack = true; } }
            else if (eLeft || eNo) { g_ctrlListSel = -1; g_ctrlMenuSel = 1; noConsumed = eNo; }
            else if (eOk || eRight)
            {
                if (g_keyCfgOk) { g_ctrlCapturing = true; netplay::key_ini::PrimeCapture(&g_ctrlCap); g_pBackspace = key(VK_BACK); g_pBackPad = pad.back; g_pStartPad = pad.start; }
            }
        }
        else
        {
            if (eUp) { if (g_ctrlMenuSel == 0) { g_panelFocusTabs = true; } else { --g_ctrlMenuSel; } }
            else if (eDown) { if (g_ctrlMenuSel < 2) { ++g_ctrlMenuSel; } else { g_panelFocusBack = true; } }
            else if (g_ctrlMenuSel == 0) { if (eLeft || eRight || eOk) { g_ctrlPlayer ^= 1; } }
            else if (g_ctrlMenuSel == 1)
            {
                if (eOk)
                {
                    // 「設定変更」: 上から順に、続けて割り当てる（SF6 と同じ）
                    if (g_keyCfgOk)
                    {
                        g_ctrlListSel = 0; g_ctrlAuto = true; g_ctrlCapturing = true;
                        g_ctrlIgnoreUntilMs = NowMs() + 500; g_ctrlLastBind = netplay::key_ini::Binding();
                        netplay::key_ini::PrimeCapture(&g_ctrlCap); g_pBackspace = key(VK_BACK); g_pBackPad = pad.back; g_pStartPad = pad.start;
                    }
                }
                else if (eRight) { if (g_keyCfgOk) { g_ctrlListSel = 0; } }   // 1つずつ、選んで変える
                else if (eLeft) { prevTab(); }
            }
            else
            {
                if (eOk)
                {
                    g_keyCfg = g_keyCfgOpened;
                    g_padMap = g_padMapOpened;
                    netplay::key_ini::SetActivePadMap(g_padMap);
                    const bool saved = g_keyCfgOk && netplay::key_ini::Save(g_keyCfg) && netplay::key_ini::SavePadMap(g_padMap);
                    SetCtrlNote(netplay::i18n::Tr(saved ? "Reverted" : "KEY.ini was not found"));
                }
                else if (eLeft) { prevTab(); }
                else if (eRight) { nextTab(); }
            }
        }
    }
    else if (g_panelTab == 5)
    {
        // チャット: 左に分類、右に、その分類の定型文。決定で送る（全員へ）。分類にいるときは、左右で、タブを移る代わりに、右の一覧へ入る
        if (!g_chatPicker)
        {
            // メッセージ一覧: 決定（か右）で、定型文の箱を開く。下で「戻る」へ
            if (eOk || eRight) { g_chatPicker = true; g_chatItem = 0; }
            else if (eDown) { g_panelFocusBack = true; }
        }
        else
        {
            const auto chatCat = ranked::GetChatCatalog();
            const int nCat = static_cast<int>(chatCat->cats.size());
            if (g_chatItem < 0) { g_chatItem = 0; }
            std::vector<const ranked::ChatPhrase*> items = ChatItemsOf(*chatCat, g_chatCat);
            // 左右: 分類を切り替える（箱の上の横並び）。上下: 定型文を選ぶ。決定: 送って、一覧へ戻る（全員へ）
            if ((eLeft || eRight) && nCat > 0)
            {
                g_chatCat = (g_chatCat + (eRight ? 1 : nCat - 1)) % nCat;
                g_chatItem = 0;
            }
            else if (eUp) { if (g_chatItem > 0) { --g_chatItem; } }
            else if (eDown) { if (g_chatItem + 1 < static_cast<int>(items.size())) { ++g_chatItem; } else { g_panelFocusBack = true; } }
            else if (eOk && g_chatItem < static_cast<int>(items.size()))
            {
                const uint64_t now = NowMs();
                if (!ChatConnected()) { g_chatNote = netplay::i18n::Tr("Not connected to the server yet"); }
                else if (now - g_chatLastSendMs < 1500) { g_chatNote = netplay::i18n::Tr("Wait a moment before the next one"); }
                else { g_chatLastSendMs = now; g_session.SayPhrase(items[static_cast<size_t>(g_chatItem)]->id); g_chatNote = netplay::i18n::Tr("Sent"); g_chatPicker = false; }
                g_chatNoteUntilMs = now + 2500;
            }
        }
    }
    else if (g_panelTab != 0)
    {
        // マッチング以外のタブ: 上でタブの行へ、下で「戻る」へ。左右で、前後のタブに移る
        if (eUp && (g_multi == 0 || g_panelTab >= 3)) { g_panelFocusTabs = true; }
        else if (eDown) { g_panelFocusBack = true; }
        else if (eLeft) { if (g_multi == 0) { prevTab(); } else { netTab(-1); } }
        else if (eRight) { if (g_multi == 0) { nextTab(); } else { netTab(+1); } }
    }
    else
    {
        // マッチング: 上下で行を選び、左右・決定で、ON/OFF。一番上の行から上へ行くと、タブの行へ。一番下の行から下へ行くと、「戻る」へ
        if (eUp) { if (g_panelSel == 0) { g_panelFocusTabs = true; } else { --g_panelSel; } }
        else if (eDown) { if (g_panelSel < ranked::kPanelRows - 1) { ++g_panelSel; } else { g_panelFocusBack = true; } }
        if (eLeft || eRight || eOk)
        {
            if (g_panelSel <= 1) { ToggleModeLocked(g_panelSel == 0 ? "ranked" : "free"); }
            else if (g_panelSel == 2) { g_autoAccept = !g_autoAccept; SaveSettings(); mod::Log("ranked_menu: auto accept -> %d", g_autoAccept ? 1 : 0); }
            else if (g_panelSel == 4)
            {
                g_returnTraining = !g_returnTraining;
                netplay::origin_return::SetEnabled(g_returnTraining);
                SaveSettings();
                mod::Log("ranked_menu: return to training -> %d", g_returnTraining ? 1 : 0);
            }
            else { g_uploadReplays = !g_uploadReplays; SaveSettings(); mod::Log("ranked_menu: upload replays -> %d", g_uploadReplays ? 1 : 0); }
        }
    }
    const bool backOk = g_panelFocusBack && eOk;
    if (g_chatOnly && g_chatPicker && !g_panelFocusBack && (escPressed || eNo))
    {
        g_chatPicker = false;     // 定型文の箱が開いているときの Esc・キャンセルは、箱を閉じるだけ（画面は閉じない）
        return false;
    }
    if (eF4 || (g_chatOnly && eChat) || (eNo && !noConsumed) || backOk)
    {
        if (g_fromMulti)
        {
            // マルチメニューのタイルから開いた画面（チャット・バトル設定）: 戻るで、マルチメニューへ戻る
            g_fromMulti = false;
            g_chatOnly = false;
            g_chatPicker = false;
            g_multi = 1;
            g_panelTab = 2;
            g_panelFocusBack = false;
            g_panelFocusTabs = false;
            return false;
        }
        g_chatOnly = false;
        g_panelOpen = false;        // 閉じたときに、設定を反映する（ON なら探し始める、OFF なら探すのをやめる）
        LeaveMenuLocked();
    }
    return false;
}
}

bool ChatScreenOpen()
{
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    static bool s_last = false;   // ロックが取れないフレームは、前の値
    if (lock.owns_lock()) { s_last = g_pageOpen && g_chatOnly; }
    return s_last;
}

std::string ChatKeyLabel()
{
    return netplay::options::keybinds::FormatBindingValue(g_chatHotkey);
}

bool GetMainCardsInfo(MainCardsInfo* out)
{
    if (out == nullptr) { return false; }
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) { return false; }
    MainCardsInfo info;
    const ranked::SessionView v = g_session.View(NowMs());
    info.wantRanked = g_wantRanked;
    info.wantFree = g_wantFree;
    if (v.phase == ranked::SessionPhase::Queued)
    {
        info.searchingRanked = v.searchMode == "ranked" || v.searchMode == "both";
        info.searchingFree = v.searchMode == "free" || v.searchMode == "both";
        info.queuedSeconds = v.queuedSeconds;
        info.noticeShown = !v.carriedNotice.empty();
    }
    info.offerPending = v.phase == ranked::SessionPhase::Found || v.phase == ranked::SessionPhase::Accepted
        || v.phase == ranked::SessionPhase::Starting;
    info.name = g_snap.haveMe ? g_snap.me.name : g_playerName;
    if (v.myRankKnown)   // 対戦のあとは、サーバーから届いた結果が、いちばん新しい
    {
        ranked::RankInfo r = g_snap.me.rank;
        r.placement = v.myPlacement;
        r.hasRank = !v.myPlacement;
        r.tier = v.myTier;
        r.tierName = v.myRankName;
        r.points = v.myPoints;
        if (!r.placement) { info.rank = TierText(r); }
    }
    if (info.rank.empty())
    {
        if (g_snap.haveMe && g_snap.me.rank.placement)
        {
            char buf[96] = {};
            std::snprintf(buf, sizeof(buf), netplay::i18n::Tr("Placement: %d left"), g_snap.me.rank.placementGamesLeft);
            info.rank = buf;
        }
        else if (g_snap.haveMe) { info.rank = g_snap.me.rank.hasRank ? TierText(g_snap.me.rank) : std::string(netplay::i18n::Tr("No rank yet")); }
        else if (g_snap.phase == Phase::Ready && !g_snap.registered) { info.rank = netplay::i18n::Tr("Not registered"); }
        else if (g_snap.phase == Phase::Ready || g_snap.phase == Phase::Failed) { info.rank = netplay::i18n::Tr("Server unreachable"); }
    }
    *out = std::move(info);
    return true;
}

void RefreshForMainCards()
{
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock() || g_snap.phase == Phase::Loading) { return; }
    const bool first = g_snap.phase != Phase::Ready || !g_snap.haveMe;
    if (g_snap.phase != Phase::Idle && NowMs() - g_lastFetchMs.load() < (first ? 10000u : 60000u)) { return; }
    if (g_snap.phase != Phase::Ready) { StartFetchLocked(); return; }
    if (g_quietBusy.load()) { return; }
    g_quietBusy = true;   // 表示を「読み込み中」に戻さずに、取り直す
    std::thread(FetchWorker, g_generation.load(), true).detach();
}

void OpenSettings(int row)
{
    bool startFetch = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        startFetch = OpenPanelLocked(true);
        if (row == 1 || row == 0)
        {
            g_panelSel = row;
            const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
            const bool busy = ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted
                || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing;
            if (!busy && !RefuseWhilePausedLocked("menu row")) { (row == 0 ? g_wantRanked : g_wantFree) = true; }   // 押した行（ランク / フリー）を、あらかじめ ON にして開く
            CheckRegistrationOnOpenLocked();
        }
    }
    if (startFetch) { StartFetch(); }
}

// Esc を受け取る相手。画面・成立の帯・確認のダイアログが出ている間は、Esc をゲームに渡さない（渡すと、ゲームが終了してしまう）
namespace
{
// タイトルの上に、NETPLAY の画面が出ている（対戦中・キャラ選択は含まない）
bool NetplayUp() { return netplay::hooks::IsNetplayMenuActive() && ReadScreenIndex() == 0; }

ranked::EscGuard::Top EscTop()
{
    using Top = ranked::EscGuard::Top;
    return netplay::name_prompt::Typing() ? Top::Typing
        : g_panelOpen ? Top::Panel
        : (trial::commands::MenuOpen() || trial::runtime::MenuOpen()) ? Top::Trial
        : g_dialogUp.load() ? Top::Dialog
        : NetplayUp() ? Top::Netplay : Top::None;
}

// NETPLAY の画面が Esc を読むたびに呼ばれる
bool FilterNetplayEsc(bool physical)
{
    const uint64_t now = NowMs();
    if (NetplayUp()) { g_escGuard.Seen(now); g_escKey.Seen(now); }   // NETPLAY を離れた直後の Esc も、ゲームに渡さない
    physical = physical || netplay::key_ini::TestEscDown();
    if (netplay::key_ini::TestEscOff()) { return physical; }
    const ranked::EscGuard::Top top = EscTop();
    const bool covered = top != ranked::EscGuard::Top::None && top != ranked::EscGuard::Top::Netplay;
    const bool down = g_netplayEsc.Down(now, physical, covered);
    static bool s_physical = false;
    if (physical && !s_physical) { mod::Log("ranked_menu: Esc on the NETPLAY screen: %s (top=%d)", down ? "used by NETPLAY" : "ignored, a mod screen had it", static_cast<int>(top)); }
    s_physical = physical;
    return down;
}

// ゲームがキーボードを読むたびに呼ばれる。ゲームは Esc をここから読むので、止めるのも、「戻る」を伝えるのも、ここ。
// 上にあるものが 1 つ戻る（取り消す）。消えた直後と、押しっぱなしの間も、渡さない（EscKey）
void FilterGameEsc(uint8_t* keys)
{
    static bool s_down = false, s_kept = false;
    const bool down = (keys[1] & 0x80) != 0;
    if (!down && !s_down) { return; }
    const ranked::EscGuard::Top top = EscTop();
    bool back = false;
    const bool kept = g_escKey.Apply(keys, NowMs(), top, &back);
    if (back) { (top == ranked::EscGuard::Top::Dialog ? g_escDialog : g_escRequested) = true; }
    if (down && (!s_down || kept != s_kept))   // 1 回の押下で 1 行
    {
        mod::Log("ranked_menu: Esc %s (top=%d, screen=%d)", !kept ? "passed to the game" : back ? "kept from the game: back" : "kept from the game: held or just closed", static_cast<int>(top), ReadScreenIndex());
    }
    s_down = down; s_kept = kept;
}
}

// 窓のメッセージの Esc。ゲームは見ていないが、ほかの MOD や窓に渡さない。「戻る」を伝えるのは、ゲームの読み取りの側（二重に数えない）
bool CaptureEscKey(bool keyDown, bool keyUp)
{
    using Guard = ranked::EscGuard;
    return g_escGuard.Route(NowMs(), EscTop(), keyDown ? Guard::Msg::Down : keyUp ? Guard::Msg::Up : Guard::Msg::Char) != Guard::Act::Pass;
}

bool NetplayCancelKeyPressed()
{
    static ranked::CancelKey s_key;
    const ranked::EscGuard::Top top = EscTop();
    const bool down = (GetAsyncKeyState('X') & 0x8000) != 0 && netplay::key_ini::BoundKeyboardSlot(0x2D) < 0;   // 0x2D = X の走査コード
    return s_key.Pressed(NowMs(), down, top != ranked::EscGuard::Top::None && top != ranked::EscGuard::Top::Netplay);
}

// 観戦の見張りのスレッドから（ほかのスレッドの値は、g_spectatorEsc の atomic だけを読む）
bool SpectatorEscPressed(bool physical)
{
    static bool s_physical = false;
    physical = physical || netplay::key_ini::TestEscDown();
    const bool leave = g_spectatorEsc.Pressed(NowMs(), physical);
    if (physical && !s_physical) { mod::Log("ranked_menu: Esc while spectating: %s", leave ? "stop spectating" : "ignored, a mod screen had it"); }
    s_physical = physical;
    return leave;
}

void SpectatorEscIdle() { g_spectatorEsc.Idle(NowMs()); }

void RenderTick()
{
    TickFromGameLoop();
    const ranked::EscGuard::Top top = EscTop();
    g_spectatorEsc.Publish(NowMs(), !netplay::key_ini::TestEscOff() && top != ranked::EscGuard::Top::None && top != ranked::EscGuard::Top::Netplay);
}

void PostFrameTick()
{
    EnsureInputHook();   // ゲームの入力フック（F4 のパネルを、トレーニングなど、どの画面でも動かすために、早めに入れる）
    if (!g_exitRecoveryPending.load()) { return; }
    if (!g_mutex.try_lock()) { return; }
    g_mutex.unlock();
    if (netplay::bridge::takeover::IsGameplayExitRecoveryInsideFrameTick()) { return; }   // まだ、更新の中
    {
        // ゲーム側の後始末（相手の退出・切断を受けた復帰）が、すでにメニューへ戻している最中、または、戻し終えた: こちらからは、もう一度、戻さない
        // （2回走ると、メニューに入り直して、BGM や画面が、やり直しになる）
        namespace fr = netplay::bridge::frontend_return;
        const fr::ScreenId sc = fr::CaptureFrontendContext().screen;
        const bool inMatchScreen = sc == fr::ScreenId::CharacterSelect || sc == fr::ScreenId::Loading || sc == fr::ScreenId::Battle || sc == fr::ScreenId::Result;
        const bool underway = netplay::bridge::recovery::IsGameplayExitRecoveryInProgress() || netplay::bridge::recovery::HasPendingGameplayExitMenuEntry() || fr::IsReturningToFrontend();
        const netplay::bridge::NetbridgePhase phase = static_cast<netplay::bridge::NetbridgePhase>(netplay::bridge::GetStatus().phase);
        const bool sessionLive = phase != netplay::bridge::NetbridgePhase::Idle && phase != netplay::bridge::NetbridgePhase::SessionEnded;
        const ranked::AfterMatch what = ranked::DecideAfterMatch(inMatchScreen, underway, sessionLive);
        if (what != ranked::AfterMatch::StartReturn)
        {
            mod::Log("ranked_menu: match over - the game is already returning to the menu (underway=%d screen=%d): not starting a second return", underway ? 1 : 0, static_cast<int>(sc));
            g_exitRecoveryPending = false;
            if (what == ranked::AfterMatch::CancelSession)
            {
                mod::Log("ranked_menu: match over - the connection is still open (phase=%d) - closing it", static_cast<int>(phase));
                netplay::bridge::CancelSession("ranked_match_end_no_return");
            }
            return;
        }
    }
    const bool started = netplay::bridge::recovery::BeginGameplayExitRecovery(netplay::bridge::recovery::GameplayExitOrigin::QuitRing);
    ++g_exitRecoveryTries;
    mod::Log("ranked_menu: match over - gameplay exit recovery started=%d tries=%d", started ? 1 : 0, g_exitRecoveryTries);
    if (started || g_exitRecoveryTries >= 5)
    {
        g_exitRecoveryPending = false;
        if (!started)
        {
            netplay::bridge::CancelSession("ranked_match_end_fallback");   // 復帰を始められなかった: 接続だけは、後始末する
        }
    }
}

// After the mod updated itself, the new DLL is used only from the next start: restart the game by itself, but only when
// nothing is going on (title screen, no match / search / menu open) for a few seconds, and only once per update.
// When the player is looking for a match on the title screen or the NETPLAY menu, do not wait for a quiet moment: the search is held,
// a notice is shown for a few seconds, and the new game goes on searching with the same setting. An old version never gets matched that way.
void MaybeRestartForUpdate()
{
    static ranked::autorestart::Gate gate;
    static ranked::autorestart::Gate searchGate;
    static bool s_done = false;
    g_restartHold = false;
    if (s_done || !netplay::update_check::IsUpdateInstalled()) { return; }
    if (LauncherOwned())
    {
        // The launcher started this game and watches it: a game that ends and comes back would look like the end of a match there.
        s_done = true;
        mod::Log("auto-restart: this game was started by the launcher; not restarting (start the game again by hand to use the new mod)");
        return;
    }
    namespace fr2 = netplay::bridge::frontend_return;
    const std::string tag = netplay::update_check::InstalledVersion();
    wchar_t envBuf[64] = {};
    const DWORD envLen = GetEnvironmentVariableW(L"EFZ_RANK_RESTARTED", envBuf, 64);
    if (envLen > 0 && envLen < 64)
    {
        std::wstring prev = envBuf;
        if (std::string(prev.begin(), prev.end()) == tag)
        {
            // Already restarted once for this version and it is still not the running one: do not loop.
            s_done = true;
            mod::Log("auto-restart: already restarted once for %s; not again", tag.c_str());
            return;
        }
    }
    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    const bool sessionIdle = ph == ranked::SessionPhase::Offline || ph == ranked::SessionPhase::Connecting
        || ph == ranked::SessionPhase::Connected || ph == ranked::SessionPhase::Failed;
    bool inviting = false;
    { std::lock_guard<std::mutex> lock(g_mutex); inviting = InviteBusyLocked(); }
    const bool safe = sessionIdle && !inviting && !g_pageOpen && !g_matchBusy.load() && TrialAllowed()
        && !netplay::ranked_match::Active() && netplay::ranked_match::ResultsPosted()
        && !fr2::IsReturningToFrontend() && fr2::CaptureFrontendContext().screen == fr2::ScreenId::Title
        && !netplay::hooks::IsNetplayMenuActive() && !netplay::hooks::IsInLobby()
        && !netplay::key_ini::AnyInputActive();   // a key or pad button is held: someone is using the game right now
    {
        // While an update waits for a quiet moment, say every 15 s what is in the way (a field diagnosis, and the way to see it work).
        static DWORD s_lastWhy = 0;
        const DWORD tn = GetTickCount();
        if (!safe && tn - s_lastWhy >= 15000u)
        {
            s_lastWhy = tn;
            mod::Log("auto-restart: waiting - session=%d page=%d busy=%d trial=%d matchActive=%d posted=%d returning=%d screen=%d netMenu=%d lobby=%d input=0x%X",
                static_cast<int>(ph), g_pageOpen ? 1 : 0, g_matchBusy.load() ? 1 : 0, TrialAllowed() ? 1 : 0,
                netplay::ranked_match::Active() ? 1 : 0, netplay::ranked_match::ResultsPosted() ? 1 : 0,
                fr2::IsReturningToFrontend() ? 1 : 0, static_cast<int>(fr2::CaptureFrontendContext().screen),
                netplay::hooks::IsNetplayMenuActive() ? 1 : 0, netplay::hooks::IsInLobby() ? 1 : 0, netplay::key_ini::AnyInputSource());
        }
    }
    // Searching (or about to): the same conditions, except that the NETPLAY menu may be open, keys may be pressed and the search may be on.
    std::string searchMode;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const ranked::SessionPhase now = g_session.View(NowMs()).phase;
        const bool noMatch = now == ranked::SessionPhase::Offline || now == ranked::SessionPhase::Connecting || now == ranked::SessionPhase::Connected
            || now == ranked::SessionPhase::Failed || now == ranked::SessionPhase::Queued;
        const bool canRestart = noMatch && !InviteBusyLocked() && !g_matchBusy.load() && TrialAllowed() && !g_exitRecoveryPending.load()
            && !netplay::ranked_match::Active() && netplay::ranked_match::ResultsPosted()
            && !fr2::IsReturningToFrontend() && fr2::CaptureFrontendContext().screen == fr2::ScreenId::Title && !netplay::hooks::IsInLobby();
        g_restartHold = canRestart;
        if (canRestart && !g_pageOpen && !g_panelOpen) { searchMode = WantMode(); }
        if (!searchMode.empty())
        {
            if (searchGate.since == 0) { mod::Log("auto-restart: mod %s is installed and a search is on (%s) - restarting before searching", tag.c_str(), searchMode.c_str()); }
            if (now == ranked::SessionPhase::Queued) { g_session.Cancel(); g_pendingMode = searchMode; }   // leave the queue first: nobody is matched with a game that is about to close
            g_localNotice = netplay::i18n::Tr("Restarting to use the new version...");
            g_localNoticeUntilMs = NowMs() + 1000;
        }
    }
    const bool forSearch = searchGate.Tick(!searchMode.empty(), GetTickCount(), ranked::autorestart::kSearchNoticeMs);
    if (!gate.Tick(safe && searchMode.empty(), GetTickCount(), ranked::autorestart::kGraceMs) && !forSearch) { return; }

    wchar_t exe[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2 - 1);
    if (n == 0) { s_done = true; mod::Log("auto-restart: cannot find the game exe; not restarting"); return; }
    std::wstring cmd = ranked::autorestart::BuildRelaunchCommand(std::wstring(exe, n), GetCommandLineW());
    SetEnvironmentVariableW(L"EFZ_RANK_RESTARTED", std::wstring(tag.begin(), tag.end()).c_str());   // inherited by the new game
    SetEnvironmentVariableW(L"EFZ_RANK_RESUME_SEARCH", forSearch ? std::wstring(searchMode.begin(), searchMode.end()).c_str() : nullptr);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    s_done = true;   // one try per run
    g_restartHold = false;   // if the new game cannot be started, search with this one
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    {
        mod::Log("auto-restart: could not start the new game (error %lu); staying open", static_cast<unsigned long>(GetLastError()));
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    mod::Log("auto-restart: mod %s installed; restarting the game now%s", tag.c_str(), forSearch ? " (the search goes on after it)" : "");
    TerminateProcess(GetCurrentProcess(), 0);
}

// The game was restarted for an update while a match was being looked for: go on searching with the same setting, once, from the title screen.
void ResumeSearchAfterRestart()
{
    static bool s_checked = false;
    static std::string s_mode;
    static ranked::autorestart::Gate gate;
    if (!s_checked)
    {
        s_checked = true;
        char mode[16] = {}, restarted[64] = {};
        const DWORD a = GetEnvironmentVariableA("EFZ_RANK_RESUME_SEARCH", mode, static_cast<DWORD>(sizeof(mode)));
        const DWORD b = GetEnvironmentVariableA("EFZ_RANK_RESTARTED", restarted, static_cast<DWORD>(sizeof(restarted)));
        SetEnvironmentVariableA("EFZ_RANK_RESUME_SEARCH", nullptr);
        if (a > 0 && a < sizeof(mode) && b > 0 && b < sizeof(restarted) && !LauncherOwned())
        {
            s_mode = ranked::autorestart::ResumeMode(mode, restarted, netplay::build_info::kVersion);
        }
    }
    if (s_mode.empty()) { return; }
    namespace fr2 = netplay::bridge::frontend_return;
    if (!gate.Tick(fr2::CaptureFrontendContext().screen == fr2::ScreenId::Title, GetTickCount(), 1500)) { return; }
    bool go = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_pageOpen && !g_panelOpen && WantMode().empty() && g_pendingMode.empty())   // the player has not begun to set it by hand
        {
            SetWantFromMode(s_mode);
            g_applyAfterFetch = true;
            go = true;
        }
    }
    mod::Log("auto-restart: search after the restart (%s) %s", s_mode.c_str(), go ? "resumed" : "left to the player");
    s_mode.clear();
    if (go) { StartFetch(); }
}

void BackgroundTick()
{
    g_lastBackgroundTickMs = NowMs();
    EnsureInputHook();   // 入力のフック（パッド→キーの足し合わせ）は、つながっていなくても、起動直後から入れる。以前は、接続したあと（または別の経路の呼び出し）まで、入らなかった
    netplay::update_check::Tick(!TrialAllowed());      // looks for a newer mod now and then (not from the moment a match is found until it is over) and installs it for the next start
    MaybeRestartForUpdate();
    ResumeSearchAfterRestart();
    MaybeQuietRefresh();
    netplay::ranked_match::RestoreIniWhenIdle();   // 前回の対戦で書き換えた EfzRevival.ini の Port / Address が残っていたら戻す
    {
        // NETPLAY のロビー（LOBBY BROWSER）に入ったとき、設定（サーバー・トークン）を、まだ読んでいなければ、一度だけ読む（ランクのメニューを開かなくても、人数を知らせられるように）
        static bool s_lobbyFetchStarted = false;
        if (netplay::hooks::IsInLobby())
        {
            bool go = false;
            unsigned gen = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (!g_configChecked && !s_lobbyFetchStarted) { s_lobbyFetchStarted = true; gen = g_generation.load(); go = true; }
            }
            if (go) { std::thread(FetchWorker, gen, true).detach(); }
        }
        else { s_lobbyFetchStarted = false; }
    }
    bool startFetch = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        startFetch = HandlePanelKeysLocked();
    }
    if (startFetch) { StartFetch(); }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_applyAfterFetch && g_configChecked)
    {
        g_applyAfterFetch = false;   // 主メニューのスイッチ: 設定を読み終えたので、探し始める（または、やめる）
        ApplyWantedModeLocked();
    }
    if (g_client == nullptr && g_bridge == nullptr && !netplay::ranked_match::Active() && !g_panelOpen && !g_previewOffer && g_previewBetween == 0 && !g_previewLeave && !netplay::hooks::IsInLobby() && NowMs() >= g_localNoticeUntilMs && !g_pauseNotice.On())
    {
        g_hasDialog = false;
        g_dialogUp = false;
        g_inputBlocked = false;
        return;
    }
    EnsureInputHook();
    const bool blockedAtStart = g_inputBlocked.load();
    HandleDialogKeysLocked();
    PumpSessionLocked();
    DriveInviteLocked();
    UpdateDialogLocked();
    if (g_hasDialog.load())
    {
        (void)netplay::battle_log::EnsureGameplayOverlayHook();   // タイトル画面などでも、描画できるように（入っていれば、すぐ戻る）
    }
    if (blockedAtStart || g_inputBlocked.load())
    {
        g_blockHoldUntilMs = NowMs() + 400;
    }
    const bool blockNow = blockedAtStart || g_inputBlocked.load() || NowMs() < g_blockHoldUntilMs.load();
    if (blockNow) { ZeroGameMenuInputs(); }
    {
        // ページを閉じていて、探してもいない・対戦もしていない（取り消した・断られた・つながらなかった）: 少し表示してから、接続を閉じる
        const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
        {
            // 対戦が終わった直後は、10秒、探し直さない。すぐ次が成立すると、成立中・対戦中は設定の窓を開けないので、探索を切る隙が無くなるため。
            // 待っている間に、マルチメニュー・対戦設定を開けば（g_panelOpen）、探し直しは止まったままで、スイッチを切れる。
            static bool s_wasInMatch = false;
            const bool inMatch = ph == ranked::SessionPhase::Playing || netplay::ranked_match::Active();
            if (s_wasInMatch && !inMatch)
            {
                constexpr uint64_t kPostMatchWaitMs = 10000;
                const uint64_t nowMs = NowMs();
                if (g_nextResearchMs < nowMs + kPostMatchWaitMs) { g_nextResearchMs = nowMs + kPostMatchWaitMs; }
                mod::Log("ranked_menu: match ended - waiting 10 s before searching again (switch %s)", WantMode().empty() ? "off" : "on");
            }
            s_wasInMatch = inMatch;
        }
        // スイッチが ON の間は、サーバーとの接続が切れない限り、探索を続ける（辞退・相手の辞退・応答なし・試合のあと、いずれも）。
        // 探していなければ、探し直す。メンテナンス中は、しない。連打しないよう、3秒は空ける。
        if (ph == ranked::SessionPhase::Connected && !InviteBusyLocked() && !g_pageOpen && !g_panelOpen && g_pendingMode.empty()
            && !netplay::ranked_match::Active() && !WantMode().empty() && !g_exitRecoveryPending.load()
            && !netplay::bridge::recovery::IsGameplayExitRecoveryInProgress() && !netplay::bridge::recovery::HasPendingGameplayExitMenuEntry()
            && !netplay::bridge::frontend_return::IsReturningToFrontend()   // 画面を戻している間は、探し直さない
            && !g_session.View(NowMs()).maintenance && NowMs() >= g_nextResearchMs)
        {
            EnsureBridgeLocked();   // 試合のあとは、橋（UDP）を壊してある。作り直さないと、次の成立が、接続中に中断される
            g_pendingMode = WantMode();
            mod::Log("ranked_menu: switch is ON and the connection is up - searching again (%s)", g_pendingMode.c_str());
        }
        if (!g_pageOpen && !InviteBusyLocked() && !netplay::ranked_match::FinalOpen() && !netplay::hooks::IsInLobby() && (ph == ranked::SessionPhase::Connected || ph == ranked::SessionPhase::Failed)   // ロビーにいる間は、人数を知らせるために、つないでおく
            && g_pendingMode.empty() && NowMs() >= g_noticeUntilMs
            && !(ph == ranked::SessionPhase::Connected && !WantMode().empty() && NowMs() < g_nextResearchMs))   // 対戦後の待ちの間は、つないだまま（閉じると、探し直せない）
        {
            CloseSessionLocked();
        }
    }
}

void ReportNewsScrollMax(int maxScroll) { g_newsScrollMax = maxScroll < 0 ? 0 : maxScroll; }
bool HasDialog()
{
#if EFZ_LOBBY_DEMO
    if (netplay::lobby::demo::Scenario().rfind("dlg_", 0) == 0) { return true; }
#endif
    return g_hasDialog.load();
}

// 対戦の更新を止めている間は、ゲームの入力処理（更新の中で呼ばれる）も止まるので、ゲームのキー設定どおりの入力（gi）が、更新されない。
// そこで、止めている間は、ここから、入力フックを直接呼んで、入力バイトを更新する（控える値は更新され、ゲームに渡す値は、0 にされる）。
void PumpInputWhileFrozen()
{
    if (g_origProcessInput == nullptr) { return; }
    uintptr_t gs = 0;
    __try { gs = *reinterpret_cast<const volatile uintptr_t*>(0x0079010C); }
    __except (EXCEPTION_EXECUTE_HANDLER) { gs = 0; }
    if (gs == 0) { return; }
    HookedProcessInput(reinterpret_cast<int*>(gs), nullptr);
}

// 試験用（EFZ_PREVIEW_FREEZE）: 見本のカードが出ている間、ゲームの更新を止めて、自前の入力と描画に切り替える
bool PreviewFreezeHold()
{
    static uint64_t s_since = 0;
    if (g_previewFreeze == 0 || g_previewBetween == 0 || !netplay::ranked_match::ResultHeld() || netplay::ranked_match::PreviewReleased()) { s_since = 0; return false; }
    const uint64_t now = NowMs();
    if (s_since == 0) { s_since = now; }
    if (now - s_since < 1500) { return false; }
    static bool s_logged = false;
    if (!s_logged) { s_logged = true; mod::Log("ranked_menu: preview - the game update is frozen"); }
    g_frozenPump = true;
    PumpInputWhileFrozen();
    g_frozenPump = false;
    Sleep(netplay::battle_log::RenderFrozenFrame() ? 8 : 16);
    return true;
}

// フレームのフックから: 相手のゲームが居なくなった（退出・切断）。リザルト画面で、まだ「対戦をやめる」を押していなければ、
// ゲームの後始末（メニューへ戻す）を止めて、画面を残す。止めている間は、ゲームの更新も描画も来ないので、入力の読み取りと描画を、ここで回す。
bool HoldResultAfterPeerGone(int signals)   // signals: 見えた合図（記録用）
{
    static bool s_holding = false;
    if (!netplay::ranked_match::HoldResultScreen() || g_leaveRequested.load())
    {
        // 「対戦をやめる」を押した直後: 対戦の後始末（End）が済むまでは、ゲームの更新へ戻さない（相手が黙ったままだと、更新が、相手待ちで固まる）。
        // 後始末が済んだら、フレームのフックが、ゲームの更新より先に、メニューへ戻す処理を始める（ExitRecoveryPending / PostFrameTick）
        if (!s_holding || !netplay::ranked_match::Active()) { s_holding = false; return false; }
        g_frozenPump = true;
        PumpInputWhileFrozen();
        g_frozenPump = false;
        Sleep(netplay::battle_log::RenderFrozenFrame() ? 8 : 16);
        return true;
    }
    s_holding = true;
    netplay::ranked_match::NotePeerGone(signals);
    g_frozenPump = true;
    PumpInputWhileFrozen();
    g_frozenPump = false;
    Sleep(netplay::battle_log::RenderFrozenFrame() ? 8 : 16);
    return true;
}

bool SoloFreezeWanted() { return netplay::ranked_match::SoloFreezeNow(); }

// フレームのフックから、毎回: 対戦中は、ゲームの更新が来なくても（相手待ちで止まっても）、ランクマの進行（サーバーの知らせの処理・確認画面のキー）を動かす。
// ふだんは、ゲームの入力の更新（HookedProcessInput）が動かしているので、ここは、それが 0.15 秒来ていないときだけ働く
void FrameHookTick()
{
    if (!netplay::ranked_match::Active() || NowMs() - g_lastBackgroundTickMs.load() < 150) { return; }
    if (g_mutex.try_lock()) { g_mutex.unlock(); BackgroundTick(); }
}
bool ExitRecoveryPending() { return g_exitRecoveryPending.load(); }

bool IsBattleFrozen()
{
    // コンボトライアルのメニューを、対戦画面で開いている間も、対戦を止める（メニューの操作で、キャラが動かないように）
    return g_battleFrozen.load() || (trial::runtime::MenuOpen() && ReadScreenIndex() == 3);
}

MenuKeys ReadMenuKeys()
{
    MenuKeys r;
    const bool fg = ForegroundIsThisProcess();
    auto key = [&](int vk) { return fg && (GetAsyncKeyState(vk) & 0x8000) != 0; };
    const GameMenuInput gi = ReadGameMenuInput();
    const PadState pad = ReadPad();
    r.up = key(VK_UP) || gi.up || pad.up;
    r.down = key(VK_DOWN) || gi.down || pad.down;
    r.left = key(VK_LEFT) || gi.left || pad.left;
    r.right = key(VK_RIGHT) || gi.right || pad.right;
    r.ok = key(VK_RETURN) || gi.ok || pad.a;
    r.no = key('X') || pad.b;
    r.lb = pad.lb;
    r.rb = pad.rb;
    r.back = pad.back;   // コンボトライアル: 位置とゲージを戻す
    r.y = pad.y;         // コンボトライアルの一覧: お手本を再生
    r.pad = pad.raw;     // コンボトライアルの対戦中: 前へ・次へ・リセットのボタン（ini で変えられる）
    return r;
}

void RequestMultiMenu(int tile)
{
    g_trialWantsTile = tile;
    g_trialWantsMulti = true;
}

bool TrialAllowed()
{
    if (netplay::ranked_match::Active()) { return false; }
    if (g_matchBusy.load()) { return false; }   // 試合が見つかってから握手が始まるまで
    const netplay::bridge::NetbridgePhase phase = static_cast<netplay::bridge::NetbridgePhase>(netplay::bridge::GetStatus().phase);
    return phase == netplay::bridge::NetbridgePhase::Idle || phase == netplay::bridge::NetbridgePhase::SessionEnded;
}

bool InputBlocked()
{
    // コンボトライアルの一覧が開いている間も、裏のゲーム（タイトルのメニューなど）の入力を止める
    return g_inputBlocked.load() || NowMs() < g_blockHoldUntilMs.load() || trial::runtime::BlocksGameInput() || trial::commands::BlocksGameInput() || netplay::name_prompt::Typing();
}

bool GetDialog(DialogInfo* out)
{
#if EFZ_LOBBY_DEMO
    if (out != nullptr)   // 試験用: 承諾の帯・窓を、値だけで出す（押しても何も起きない）
    {
        const std::string scene = netplay::lobby::demo::Scenario();
        if (scene == "dlg_offer" || scene == "dlg_banner")
        {
            DialogInfo d;
            d.title = netplay::i18n::Tr("A ranked opponent was found. Join the match?");
            d.detail = "Hanako_sample";
            d.modeTag = "Ranked Match";
            d.modeRanked = true;
            d.urgent = true;
            d.countdown = 12;
            if (scene == "dlg_offer") { d.buttons[0] = netplay::i18n::Tr("Join"); d.buttons[1] = netplay::i18n::Tr("Cancel"); d.buttonCount = 2; }
            else { d.banner = true; }
            *out = d;
            return true;
        }
    }
#endif
    if (out == nullptr || !g_hasDialog.load()) { return false; }
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) { return false; }
    *out = g_dialog;
    return true;
}

namespace
{
// ランチャー（ConcertoRank*.exe）が、動いているか。数秒おきに、見る（プロセスの一覧は、軽くない）
bool LauncherRunning()
{
    static uint64_t s_checkedMs = 0;
    static bool s_running = false;
    if (std::getenv("EFZ_RANK_TEST_IGNORE_LAUNCHER") != nullptr) { return false; }   // 試験用: ランチャーが動いている PC でも、mod の接続を試せるように
    const uint64_t now = NowMs();
    if (s_checkedMs != 0 && now - s_checkedMs < 5000) { return s_running; }
    s_checkedMs = now;
    s_running = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { return false; }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    {
        if (_wcsnicmp(pe.szExeFile, L"ConcertoRank", 12) == 0) { s_running = true; break; }
    }
    CloseHandle(snap);
    return s_running;
}

// つなぐ直前に、config.json のトークンを、読み直す（ランチャーの引き継ぎで、替わっていることがある）。読めなければ、いまの値のまま
void RefreshTokenFromConfig()
{
    ranked::RankConfig cfg;
    if (!ranked::LoadRankConfig(&cfg, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv()) || cfg.token.empty()) { return; }
    if (cfg.token != g_token) { mod::Log("ranked_menu: the token in config.json changed - using the new one"); g_token = cfg.token; g_session.ClearPause(); }
}

// チャットのために、サーバーへつなぐ（探索はしない）。つながっている・つなぎ中なら、何もしない。失敗は、数秒おきにやり直す
void EnsureChatConnectionLocked()
{
    static uint64_t s_lastTryMs = 0;
    if (!g_configChecked || !g_queueAllowed) { return; }
    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    if (ph != ranked::SessionPhase::Offline && ph != ranked::SessionPhase::Failed) { return; }
    if (LauncherOwned()) { return; }                 // ランチャーから起動したゲーム: 通信は、ランチャーが行う（チャットのための接続も、mod はしない）
    if (g_yielded)                                   // ほかの接続（ランチャーなど）に、譲った。探索を押すまで、つなぎ直さない
    {
        // ただし、引き継ぎ（4003）・401 のあと、ランチャーなどが config.json のトークンを替えたら、新しいトークンで、またつなぐ
        static uint64_t s_cfgCheckMs = 0;
        if (g_yieldedBadToken && NowMs() - s_cfgCheckMs >= 2000)
        {
            s_cfgCheckMs = NowMs();
            ranked::RankConfig cfg;
            if (ranked::LoadRankConfig(&cfg, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv()) && !cfg.token.empty() && cfg.token != g_token)
            {
                mod::Log("ranked_menu: the token in config.json changed after the handover - reconnecting with it");
                g_token = cfg.token;
                g_yielded = false;
                g_yieldedBadToken = false;
                StartFetchLocked();   // 名前・ID・戦績も、読み直す
            }
        }
        if (g_yielded) { return; }
    }
    if (NowMs() - s_lastTryMs < 3000) { return; }
    if (LauncherRunning()) { return; }               // ランチャーが開いている間は、チャットのためだけに、つないで、ランチャーの探索を切らない
    s_lastTryMs = NowMs();
    if (g_client == nullptr) { g_client = new ranked::RankClient(); }
    if (ph == ranked::SessionPhase::Failed) { g_client->Stop(); g_session.Reset(); }
    RefreshTokenFromConfig();
    mod::Log("ranked_menu: connecting to the server (chat / lobby headcount)");
    g_session.OnConnecting();
    if (!g_client->Start(g_serverUrl, g_token)) { g_session.OnClosed(0, "start failed"); }
}

void SetNotice(const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_sessionMessage = text;
    g_localNotice = text;
    g_localNoticeUntilMs = NowMs() + 5000;
}

// 自動で登録（名前は EfzRevival.ini から）→ config.json に保存 → 読み直し。ゲームを止めないよう、別のスレッドで行う。
void RegistrationWorker()
{
    // 初めての登録: 名前を、自分で決めてもらう。EfzRevival.ini の名前が、初期値のまま（EFZplayer・空）なら、空の欄で出す（同じ名前の人が増えるため）。
    // 初期値のままでない名前（本人が Revival に入れた名前）は、入力欄に入れておく。
    const std::string iniName = netplay::name_prompt::AutoName();
    std::string name;
    if (!netplay::name_prompt::AskNew(&name, ranked::IsDefaultPlayerName(iniName) ? std::string() : iniName))
    {
        mod::Log("ranked_menu: registration cancelled (no name given)");
        SetNotice("REGISTRATION CANCELLED - OPEN THE MENU AGAIN TO ENTER A NAME");
        g_registerBusy = false;
        return;
    }
    const bool dev = ranked::UseDevConfig();
    const std::wstring dir = ranked::ConfigDirOverrideFromEnv();
    ranked::RankConfig cfg;
    if (!ranked::LoadRankConfig(&cfg, dev, dir) || cfg.serverUrl.empty()) { ranked::ApplyDefaultConfig(&cfg, dev); }
    std::string token, err;
    if (!ranked::RegisterPlayer(cfg.serverUrl, name, &token, &err))
    {
        mod::Log("ranked_menu: registration failed (%s)", err.c_str());
        SetNotice("REGISTRATION FAILED - TRY AGAIN LATER");
        g_registerBusy = false;
        return;
    }
    if (!ranked::SaveRegistration(name, token, dev, dir))
    {
        mod::Log("ranked_menu: registration done but config.json could not be written");
        SetNotice("COULD NOT SAVE THE REGISTRATION");
        g_registerBusy = false;
        return;
    }
    mod::Log("ranked_menu: registered (name length %d)", static_cast<int>(name.size()));
    if (name != iniName) { netplay::hooks::internal::SaveNetplayNicknameToIni(name); }   // EfzRevival.ini の Name も同じ名前にする（ロビーの名前もこれになる）
    SetNotice("REGISTERED - YOU CAN CHANGE THE NAME IN THE PROFILE");
    g_registerBusy = false;
    StartFetch();   // 読み直す（登録済みの表示に変わり、探せるようになる）
}

std::atomic<bool> g_renameBusy{false};

// プロフィールから、名前を変える: 入力窓（いまの名前が入っている）→ サーバー（PATCH /me）→ config.json の名前も更新 → 読み直し
void RenameWorker()
{
    std::string url, token, current;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        url = g_serverUrl; token = g_token;
        current = g_snap.haveMe ? g_snap.me.name : g_playerName;
    }
    std::string name;
    if (!netplay::name_prompt::Ask(&name, current)) { g_renameBusy = false; return; }
    if (name == current) { g_renameBusy = false; return; }
    std::string err;
    if (!ranked::RenamePlayer(url, token, name, &err))
    {
        mod::Log("ranked_menu: rename failed (%s)", err.c_str());
        SetNotice(err == "http 409" ? "CANNOT CHANGE THE NAME WHILE SEARCHING OR IN A MATCH" : "COULD NOT CHANGE THE NAME");
        g_renameBusy = false;
        return;
    }
    if (!ranked::SaveRegistration(name, token, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv())) { mod::Log("ranked_menu: renamed on the server, but config.json could not be written"); }
    mod::Log("ranked_menu: renamed (name length %d)", static_cast<int>(name.size()));
    netplay::hooks::internal::SaveNetplayNicknameToIni(name);   // EfzRevival.ini の Name も同じ名前にする（ロビーの名前もこれになる）
    SetNotice("NAME CHANGED");
    g_renameBusy = false;
    StartFetch();
}

// ---- 引き継ぎ（トークンの再発行）: 自分のプロフィールから。コードを出す／入力する。トークンとコードは、ログに出さない
std::wstring WideOf(const std::string& u8)
{
    if (u8.empty()) { return std::wstring(); }
    const int n = MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) { MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), &w[0], n); }
    return w;
}

int ClaimBox(const std::string& text, UINT type)
{
    const std::wstring t = WideOf(text), cap = WideOf(netplay::i18n::Tr("Handover"));
    const netplay::name_prompt::OpenScope open;   // この小窓の矢印・Enter を、後ろのメニューに渡さない
    return MessageBoxW(nullptr, t.c_str(), cap.c_str(), type | MB_TOPMOST | MB_SETFOREGROUND | MB_TASKMODAL);
}

std::string ClaimFailText(const std::string& err, const char* genericKey)
{
    using netplay::i18n::Tr;
    if (err == "invalid_code") { return Tr("The code is wrong or has expired."); }
    if (err == "rate_limited") { return Tr("Too many attempts. Please try again later."); }
    char buf[160] = {};
    std::snprintf(buf, sizeof(buf), Tr(genericKey), err.c_str());
    return buf;
}

void ClaimWorker()
{
    using netplay::i18n::Tr;
    std::string url, token;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        url = g_serverUrl; token = g_token;
    }
    const int pick = ClaimBox(Tr("This is a handover code to move your account to another PC.\n\nYes: show a code (enter it on the new PC)\nNo: enter a code (take over an account on this PC)\nCancel: close"), MB_YESNOCANCEL | MB_ICONQUESTION);
    if (pick == IDYES)
    {
        if (ClaimBox(Tr("Show a handover code?\nIf you enter it on a new PC, this PC can no longer be used."), MB_YESNO | MB_ICONWARNING) != IDYES) { g_claimBusy = false; return; }
        std::string code, err;
        long long expMs = 0;
        if (!ranked::IssueClaimCode(url, token, &code, &expMs, &err))
        {
            mod::Log("ranked_menu: handover code was not issued (%s)", err.c_str());
            ClaimBox(ClaimFailText(err, "Could not show the code: %s"), MB_OK | MB_ICONERROR);
            g_claimBusy = false;
            return;
        }
        char when[64] = {};
        if (expMs > 0)
        {
            const time_t tt = static_cast<time_t>(expMs / 1000);
            tm lt = {};
            if (localtime_s(&lt, &tt) == 0) { std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &lt); }
        }
        char buf[512] = {};
        std::snprintf(buf, sizeof(buf), "%s\n\n        %s\n\n%s\n%s\n(%s)", Tr("Handover code (valid for 24 hours, one use)"), code.c_str(),
            (std::string(Tr("Expires: ")) + when).c_str(), Tr("If you enter it on a new PC, this PC can no longer be used."), Tr("Ctrl+C copies this text"));
        mod::Log("ranked_menu: handover code issued (not logged)");
        ClaimBox(buf, MB_OK | MB_ICONINFORMATION);
    }
    else if (pick == IDNO)
    {
        std::string code;
        if (!netplay::name_prompt::AskCode(&code)) { g_claimBusy = false; return; }
        if (ClaimBox(Tr("Your current token will be replaced and this account will no longer be usable on this PC.\nYour record becomes that of the account that issued the code.\nContinue?"), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) { g_claimBusy = false; return; }
        ranked::ClaimResult r;
        std::string err;
        if (!ranked::RedeemClaimCode(url, code, &r, &err))
        {
            mod::Log("ranked_menu: handover code was not accepted (%s)", err.c_str());
            ClaimBox(ClaimFailText(err, "Failed: %s"), MB_OK | MB_ICONERROR);
            g_claimBusy = false;
            return;
        }
        if (!ranked::SaveRegistration(r.name, r.token, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv()))
        {
            mod::Log("ranked_menu: handover done on the server, but config.json could not be written");
            ClaimBox(Tr("Handed over on the server, but config.json could not be saved. The code is already used; please contact support."), MB_OK | MB_ICONERROR);
            g_claimBusy = false;
            return;
        }
        mod::Log("ranked_menu: handover done (name length %d)", static_cast<int>(r.name.size()));
        netplay::hooks::internal::SaveNetplayNicknameToIni(r.name);
        SetNotice("HANDED OVER");
        char buf[160] = {};
        std::snprintf(buf, sizeof(buf), Tr("Handed over: %s"), r.name.c_str());
        ClaimBox(buf, MB_OK | MB_ICONINFORMATION);
        StartFetch();   // 新しいトークンで読み直す（名前・ID・戦績も替わる）
    }
    g_claimBusy = false;
}

void BeginClaim()
{
    bool expected = false;
    if (!g_claimBusy.compare_exchange_strong(expected, true)) { return; }
    std::thread(ClaimWorker).detach();
}

void BeginRename()
{
    bool expected = false;
    if (!g_renameBusy.compare_exchange_strong(expected, true)) { return; }
    std::thread(RenameWorker).detach();
}

void BeginRegistration()
{
    bool expected = false;
    if (!g_registerBusy.compare_exchange_strong(expected, true)) { return; }   // 窓は、1つだけ
    std::thread(RegistrationWorker).detach();
}

// プロフィールで「申し込む」を押した。つないで、自分の宛先が分かったら、DriveInviteLocked が送る
void StartInviteLocked(const std::string& id, const std::string& name)
{
    if (id.empty() || InviteBusyLocked()) { return; }
    const char* why = nullptr;
    if (LauncherOwned()) { why = "Please use the launcher"; }
    else if (!g_configChecked || !g_queueAllowed || g_udpHost.empty() || g_udpPort <= 0) { why = "The custom match could not be started"; }
    else if (ranked::LeaveScreenStuck(static_cast<int>(netplay::bridge::frontend_return::CaptureFrontendContext().rawScreen))) { why = "Leave this screen first, then invite again"; }
    if (why != nullptr) { ShowInviteMessageLocked(netplay::i18n::Tr(why)); return; }
    g_inviteMsg.clear();
    g_yielded = false;
    g_yieldedBadToken = false;
    RefreshTokenFromConfig();
    if (g_client == nullptr) { g_client = new ranked::RankClient(); }
    EnsureBridgeLocked();
    if (g_session.View(NowMs()).phase == ranked::SessionPhase::Failed) { g_client->Stop(); g_session.Reset(); }
    if (g_session.View(NowMs()).phase == ranked::SessionPhase::Offline)
    {
        g_session.OnConnecting();
        if (!g_client->Start(g_serverUrl, g_token)) { g_session.OnClosed(0, "start failed"); }
    }
    g_inviteAsk = InviteAsk();
    g_inviteAsk.on = true; g_inviteAsk.id = id; g_inviteAsk.name = name; g_inviteAsk.sinceMs = NowMs();
    g_inviteGate.Reset(NowMs());
    g_inviteGate.OpenNow(NowMs());
    mod::Log("ranked_menu: custom invite - asking (id %s)", id.substr(0, 8).c_str());
}

// 招待の進行。PumpSessionLocked（届いた知らせを読む）のあとで呼ぶ
void DriveInviteLocked()
{
    const uint64_t now = NowMs();
    const ranked::SessionView v = g_session.View(now);
    const bool matchFirst = v.phase == ranked::SessionPhase::Found || v.phase == ranked::SessionPhase::Accepted || v.phase == ranked::SessionPhase::Starting
        || v.phase == ranked::SessionPhase::Playing || netplay::ranked_match::Active();
    if (v.invite.state != ranked::InviteState::Incoming) { g_inviteAcceptWait = false; }
    if (v.invite.state == ranked::InviteState::Incoming)
    {
        const int raw = static_cast<int>(netplay::bridge::frontend_return::CaptureFrontendContext().rawScreen);
        const char* refuse = LauncherOwned() ? "launcher" : (g_netplayHold.Holding() || ranked::HoldsSearch(NetplaySessionNow())) ? "netplay session"
            : g_exitRecoveryPending.load() || netplay::ranked_match::Active() ? "match" : ranked::LeaveScreenStuck(raw) ? "settings / replay select screen" : nullptr;
        if (refuse != nullptr)
        {
            (void)g_session.TakeInviteAlert();
            mod::Log("ranked_menu: custom invite - refused without asking (%s)", refuse);
            g_session.RespondInvite(false, now);
            return;
        }
        if (g_session.TakeInviteAlert()) { g_inviteScreening.Arrive(now); g_inviteShown = false; }
        if (g_inviteScreening.Checking())
        {
            using V = ranked::InviteScreening::Verdict;
            ranked::InviteScreening::Lists l;
            l.support = g_fr.token == g_token ? g_fr.support : ranked::FriendSupport::Unknown;
            l.loading = g_fr.loading;
            l.startedMs = static_cast<uint64_t>(g_fr.startedAt);
            l.ok = g_fr.loaded && !g_fr.failed;
            l.relation = ranked::RelationOf(g_fr.f, g_fr.blocks, v.invite.id);
            const V verdict = g_inviteScreening.Update(l, now);
            if (verdict == V::Check) { FriendsEnsureLocked(0); return; }   // 届いてから読んだ一覧で決める
            if (verdict == V::Refuse)
            {
                mod::Log("ranked_menu: custom invite - refused without asking (not a friend, id %s)", v.invite.id.substr(0, 8).c_str());
                g_session.RespondInvite(false, now);
                g_inviteScreening.End();
                return;
            }
            g_inviteShown = true;
            const int screen = ReadScreenIndex();
            g_inviteSel = 1;
            g_inviteMsg.clear();
            g_inviteGate.Reset(now);
            if (g_panelOpen || (screen != 1 && screen != 2 && screen != 3)) { g_inviteGate.OpenNow(now); }   // キャラ選択・読み込み・対戦画面では、まず帯で知らせる
            NotifyOfferArrived();
            EnsureBridgeLocked();   // 受けたときに伝える、自分の宛先
            mod::Log("ranked_menu: custom invite - arrived (screen=%d panel=%d)", screen, g_panelOpen ? 1 : 0);
        }
        if (g_inviteAcceptWait && g_endpointState.load() != 1)
        {
            g_inviteAcceptWait = false;
            if (g_endpointState.load() == 2) { g_session.SetEndpoint(g_endpoint.host, g_endpoint.port); } else { g_session.SetEndpoint(std::string(), 0); }
            g_session.RespondInvite(true, now);
        }
    }
    if (g_inviteAsk.on)
    {
        const bool ready = v.phase == ranked::SessionPhase::Connected || v.phase == ranked::SessionPhase::Queued;
        if (matchFirst || v.invite.state != ranked::InviteState::None)
        {
            g_inviteAsk = InviteAsk();   // 先に、成立・別の招待が来た
        }
        else if (ready && g_endpointState.load() != 1)
        {
            if (g_endpointState.load() == 2) { g_session.SetEndpoint(g_endpoint.host, g_endpoint.port); } else { g_session.SetEndpoint(std::string(), 0); }
            const InviteAsk ask = g_inviteAsk;
            g_inviteAsk = InviteAsk();
            if (!g_session.Invite(ask.id, ask.name, now)) { ShowInviteMessageLocked(netplay::i18n::Tr("The custom match could not be started")); }
        }
        else if (v.phase == ranked::SessionPhase::Failed || now - g_inviteAsk.sinceMs > 10000)
        {
            mod::Log("ranked_menu: custom invite - not connected (phase=%d endpoint=%d)", static_cast<int>(v.phase), g_endpointState.load());
            g_inviteAsk = InviteAsk();
            ShowInviteMessageLocked(netplay::i18n::Tr("The custom match could not be started"));
        }
    }
    ranked::InviteOutcome outcome = ranked::InviteOutcome::None;
    std::string who;
    if (g_session.TakeInviteOutcome(&outcome, &who))
    {
        mod::Log("ranked_menu: custom invite - ended without a match (%d)", static_cast<int>(outcome));
        const std::string text = InviteText(ranked::OutcomeText(outcome), who);
        if (outcome == ranked::InviteOutcome::Cancelled && !g_inviteShown) {}   // 画面に出していない申し込み: 取り消されたことも、出さない
        else if (outcome == ranked::InviteOutcome::Cancelled) { g_inviteToast = text; g_inviteToastUntilMs = now + 5000; }   // 受ける側: 帯で知らせるだけ
        else if (!matchFirst) { ShowInviteMessageLocked(text); }
    }
    if (g_session.View(now).invite.state != ranked::InviteState::Incoming && g_session.View(now).invite.state != ranked::InviteState::Answered) { g_inviteShown = false; g_inviteScreening.End(); }
    if (!g_inviteMsg.empty() && (matchFirst || now >= g_inviteMsgUntilMs)) { g_inviteMsg.clear(); }
}

void StartSearchLocked(const char* mode)
{
    if (LauncherOwned())
    {
        g_wantRanked = false;
        g_wantFree = false;
        g_pendingMode.clear();
        g_localNotice = netplay::i18n::Tr("Please use the launcher");
        g_localNoticeUntilMs = NowMs() + 5000;
        return;
    }
    if (RefuseWhilePausedLocked("start")) { return; }
    if (!g_configChecked || !g_queueAllowed)
    {
        g_sessionMessage = g_snap.registered ? "NOT AVAILABLE YET" : RegisterHint();
        g_localNotice = g_sessionMessage;
        g_localNoticeUntilMs = NowMs() + 4000;
        return;
    }
    if (g_udpHost.empty() || g_udpPort <= 0)
    {
        g_sessionMessage = "NO UDP SERVER IN CONFIG";
        g_localNotice = g_sessionMessage;
        g_localNoticeUntilMs = NowMs() + 4000;
        return;
    }
    g_sessionMessage.clear();
    g_yieldedBadToken = false;
    g_yielded = false;     // 探索を押した: こちらを使う（後勝ち。ランチャーなど、ほかの接続は、切れる）
    if (LauncherRunning()) { mod::Log("ranked_menu: the launcher is running - this connection will take over (the launcher's connection is closed by the server)"); }
    RefreshTokenFromConfig();
    if (g_client == nullptr)
    {
        g_client = new ranked::RankClient();
    }
    EnsureBridgeLocked();
    const ranked::SessionPhase phase = g_session.View(NowMs()).phase;
    if (phase == ranked::SessionPhase::Failed)
    {
        g_client->Stop();
        g_session.Reset();
    }
    if (g_session.View(NowMs()).phase == ranked::SessionPhase::Connected)
    {
        g_pendingMode = mode;
        TrySearchLocked();
        return;
    }
    if (g_session.View(NowMs()).phase == ranked::SessionPhase::Offline)
    {
        g_pendingMode = mode;
        g_session.OnConnecting();
        if (!g_client->Start(g_serverUrl, g_token))
        {
            g_session.OnClosed(0, "start failed");
            g_pendingMode.clear();
        }
    }
}
}

// スイッチ（Ranked Match / Free Match）の切り替え。両方 ON なら、サーバーの "both"（同時に探す）で探す。
bool ModeIsOnLocked(const char* mode, const ranked::SessionView& /*v*/)
{
    return std::string(mode) == "ranked" ? g_wantRanked : g_wantFree;
}

// スイッチを切り替えるだけ。探し始める・やめるのは、画面を出たとき（ApplyWantedModeLocked）。
void ToggleModeLocked(const char* mode)
{
    if (LauncherOwned())
    {
        g_localNotice = netplay::i18n::Tr("Please use the launcher");
        g_localNoticeUntilMs = NowMs() + 5000;
        mod::Log("ranked_menu: toggle %s ignored - this game was started by the launcher", mode);
        return;
    }
    const ranked::SessionPhase ph = g_session.View(NowMs()).phase;
    if (ph == ranked::SessionPhase::Found || ph == ranked::SessionPhase::Accepted
        || ph == ranked::SessionPhase::Starting || ph == ranked::SessionPhase::Playing)
    {
        mod::Log("ranked_menu: toggle ignored phase=%d", static_cast<int>(ph));
        return;   // 成立・承諾待ち・接続中・対戦中は、切り替えない（答えは、ダイアログで）
    }
    bool& flag = (std::string(mode) == "ranked") ? g_wantRanked : g_wantFree;
    if (!flag && RefuseWhilePausedLocked("switch")) { return; }
    flag = !flag;
    mod::Log("ranked_menu: toggle %s -> want='%s' phase=%d", mode, WantMode().c_str(), static_cast<int>(ph));
}

std::string LobbyName(const std::string& fallback)
{
    // ロビーの表示名は、ランクの登録名に合わせる（登録前・config が読めないときは、これまでどおり fallback）
    ranked::RankConfig cfg;
    if (ranked::LoadRankConfig(&cfg, ranked::UseDevConfig(), ranked::ConfigDirOverrideFromEnv()) && cfg.registered())
    {
        return cfg.playerName;
    }
    return fallback;
}

bool QuickModeOn(bool ranked)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return ranked ? g_wantRanked : g_wantFree;
}

void QuickToggleMode(bool ranked)
{
    bool needFetch = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        PumpSessionLocked();
        ToggleModeLocked(ranked ? "ranked" : "free");
        if (g_configChecked) { ApplyWantedModeLocked(); }
        else { g_applyAfterFetch = true; needFetch = true; }   // 設定（サーバー・トークン）を、まだ読んでいない: 読み終えたら、探し始める
    }
    if (needFetch) { StartFetch(); }
}

bool ExecuteAction(NetplayMenuAction action)
{
    if (action == NetplayMenuAction::RankedSearchRanked || action == NetplayMenuAction::RankedSearchFree)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        PumpSessionLocked();
        ToggleModeLocked(action == NetplayMenuAction::RankedSearchRanked ? "ranked" : "free");
        PumpSessionLocked();   // 送るものを、すぐ送る
        return true;
    }
    return action >= NetplayMenuAction::RankedInfo0 && action <= NetplayMenuAction::RankedInfo5;
}

bool HandleInput(uint32_t screenContext, const uint8_t* inputBytes, uint32_t* inactivityCounter)
{
    if (inputBytes == nullptr) { return false; }
    static int8_t s_lastHorizontal[2] = {0, 0};
    auto* const selectionPtr = reinterpret_cast<int8_t*>(screenContext + netplay::constants::kOffsetMenuSelection);
    for (int player = 0; player < 2; ++player)
    {
        const int8_t horizontal = static_cast<int8_t>(inputBytes[player + 12]);
        if (horizontal == 0) { s_lastHorizontal[player] = 0; continue; }
        if (horizontal == s_lastHorizontal[player]) { continue; }
        s_lastHorizontal[player] = horizontal;
        const int selection = static_cast<int>(*selectionPtr);
        if (selection < 0 || selection >= static_cast<int>(kEntries.size())) { return false; }
        const NetplayMenuAction action = kEntries[static_cast<size_t>(selection)].action;
        if (action != NetplayMenuAction::RankedSearchRanked && action != NetplayMenuAction::RankedSearchFree) { return false; }
        if (inactivityCounter != nullptr) { *inactivityCounter = 0; }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            PumpSessionLocked();
            ToggleModeLocked(action == NetplayMenuAction::RankedSearchRanked ? "ranked" : "free");
            PumpSessionLocked();
        }
        return false;   // 見た目の更新・効果音などは、通常の処理に任せる
    }
    return false;
}

namespace
{
using ranked::SessionPhase;

std::string Clip(const std::string& s, size_t max)
{
    return s.size() <= max ? s : s.substr(0, max);
}

bool Active(SessionPhase p)
{
    return p == SessionPhase::Queued || p == SessionPhase::Found || p == SessionPhase::Accepted
        || p == SessionPhase::Starting || p == SessionPhase::Playing;
}
}

std::string BuildRowPrimaryText(NetplayMenuAction action)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    PumpSessionLocked();
    const ranked::SessionView v = g_session.View(NowMs());
    const bool active = Active(v.phase);
    switch (action)
    {
    case NetplayMenuAction::RankedInfo0:
        return g_snap.haveMe ? ("YOU: " + g_snap.me.name) : (g_playerName.empty() ? std::string("YOU") : ("YOU: " + g_playerName));
    case NetplayMenuAction::RankedInfo1:
    {
        const std::string actual = (v.phase == SessionPhase::Queued) ? v.searchMode : g_pendingMode;
        const std::string wantNow = WantMode();
        if (g_pageOpen && v.phase != SessionPhase::Found && v.phase != SessionPhase::Accepted && v.phase != SessionPhase::Starting
            && v.phase != SessionPhase::Playing && actual != wantNow)
        {
            return wantNow.empty() ? "SEARCH STOPS WHEN YOU LEAVE" : "SEARCH STARTS WHEN YOU LEAVE";
        }
    }
        if (v.phase == SessionPhase::Queued) { return ranked::SearchingKey(v.searchMode); }
        if (v.phase == SessionPhase::Starting) { return "CONNECTING..."; }
        if (v.phase == SessionPhase::Playing) { return "PLAYING"; }
        if (v.phase == SessionPhase::Found || v.phase == SessionPhase::Accepted) { return std::string(); }   // ダイアログで見せる
        if (v.phase == SessionPhase::Connecting) { return "CONNECTING..."; }
        if (!v.notice.empty()) { return v.notice; }
        if (v.maintenance) { return "MAINTENANCE"; }
        if (!g_sessionMessage.empty()) { return g_sessionMessage; }
        return std::string();
    case NetplayMenuAction::RankedSearchRanked:
        return "Ranked Match";
    case NetplayMenuAction::RankedSearchFree:
        return "Free Match";
    case NetplayMenuAction::BackToMain:
        return "BACK";
    default:
        return "";
    }
}

std::string BuildRowSecondaryText(NetplayMenuAction action)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    PumpSessionLocked();
    const ranked::SessionView v = g_session.View(NowMs());
    const bool active = Active(v.phase);

    switch (action)
    {
    case NetplayMenuAction::RankedInfo0:
        if (g_snap.phase == Phase::Loading || g_snap.phase == Phase::Idle) { return "..."; }
        if (g_snap.phase == Phase::Failed) { return "ERROR: " + g_snap.error; }
        if (!g_snap.registered) { return "NOT REGISTERED"; }
        return g_snap.haveMe ? TierText(g_snap.me.rank) : "-";
    case NetplayMenuAction::RankedInfo1:
        if (v.phase == SessionPhase::Queued)
        {
            char buf[24] = {};
            std::snprintf(buf, sizeof(buf), "%d:%02d", v.queuedSeconds / 60, v.queuedSeconds % 60);
            return buf;
        }
        if (v.maintenance && (active || v.notice.empty())) { return Clip(v.maintenanceMessage, 30); }
        return "";
    case NetplayMenuAction::RankedSearchRanked:
    case NetplayMenuAction::RankedSearchFree:
    {
        if (!active && v.phase != SessionPhase::Connecting && g_snap.phase == Phase::Ready && !g_queueAllowed)
        {
            return "SOON";
        }
        if (v.phase == SessionPhase::Found || v.phase == SessionPhase::Accepted || v.phase == SessionPhase::Starting || v.phase == SessionPhase::Playing)
        {
            return "";
        }
        const bool on = ModeIsOnLocked(action == NetplayMenuAction::RankedSearchRanked ? "ranked" : "free", v);
        return on ? "<  ON  >" : "<  OFF  >";
    }
    default:
        return "";
    }
}

std::string BuildFooterText(NetplayMenuAction selectedAction)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    PumpSessionLocked();
    const ranked::SessionView v = g_session.View(NowMs());
    switch (selectedAction)
    {
    case NetplayMenuAction::RankedSearchRanked:
    case NetplayMenuAction::RankedSearchFree:
    {
        const bool first = (selectedAction == NetplayMenuAction::RankedSearchRanked);
        if (v.phase == SessionPhase::Found)
        {
            char buf[96] = {};
            std::snprintf(buf, sizeof(buf), "Match found: Tab or OK button to confirm (%d s left).", v.acceptSecondsLeft);
            return buf;
        }
        if (v.phase == SessionPhase::Accepted)
        {
            return "Accepted. Waiting for your opponent.";
        }
        if (!g_queueAllowed)
        {
            return "Searching is not available yet in this build.";
        }
        return first ? "ON: search for ranked opponents when you leave." : "ON: search for free opponents when you leave.";
    }
    case NetplayMenuAction::BackToMain:
        return v.phase == SessionPhase::Queued ? "Keep searching in the background and return."
                                               : "Return to the NETPLAY menu.";
    default:
        return "RANKED MATCH. Search for an opponent online.";
    }
}
}
