#pragma once
// 通信対戦（ランク）の接続中の守り（純粋な判定。ゲームに依存しない。試験: ranked_tests）。
//  1. ランクの試合の接続中は、NETPLAY メニューの、セッションを始める操作（ホスト・参加・部屋・ロビー）を受け付けない。
//     （受け付けると、ゲーム自身のセッションと、ランクのセッションが、ぶつかる: "Session already active"）
//  2. ランクの host は、自分のポート（10800）の待ち受けだけを、自分のものとして認める。
//  3. セッションの開始が、いまの開始のあとで失敗したときは、待たずに中断する。
#include <atomic>
#include <cstdint>
#include <string>
#include <cctype>

#include "netplay/core/menu_model.h"

namespace ranked
{
inline bool BlocksDuringRanked(netplay::menu::NetplayMenuAction a)
{
    using A = netplay::menu::NetplayMenuAction;
    switch (a)
    {
    case A::OpenHost:
    case A::OpenJoin:
    case A::OpenPlayerRooms:
    case A::OpenLobby:
    case A::HostStart:
    case A::JoinConnect:
    case A::PlayerRoomsOpenJoin:
    case A::PlayerRoomsOpenCreate:
    case A::PlayerRoomsJoin:
    case A::PlayerRoomsCreate:
    case A::LobbySlot0:
    case A::LobbySlot1:
    case A::LobbySlot2:
    case A::LobbySlot3:
    case A::LobbySlot4:
    case A::LobbySlot5:
    case A::LobbyPlaying0:
        return true;
    default:
        return false;
    }
}

// host の待ち受け: 見えている待ち受けが、自分のポートのものか
inline bool HostListenerIsOurs(bool available, bool processMatches, bool portMatches, uint16_t observedPort, uint16_t ourPort)
{
    return available && processMatches && portMatches && observedPort == ourPort;
}

// host の待ち受けが、自分のゲームのものなのに、頼んだポート以外で開いている（例: 10800 を頼んだのに 22223）。
// 原因は環境しだい（未特定）だが、待ち受け自体は使える: 橋の渡し先を、見えたポートへ向け直して、そのまま進める。
// 見えてから、この時間だけ同じポートで安定していたら、採用する。
constexpr uint32_t kOtherPortSettleMs = 1000u;
inline bool HostListenerOnOtherPort(bool available, bool processMatches, uint16_t observedPort, uint16_t ourPort)
{
    return available && processMatches && observedPort != 0 && observedPort != ourPort;
}

// 対戦が終わったあと、画面の復帰と、接続の片付けを、どうするか。
// 復帰を始めるときは、片付けも復帰に任せる。復帰が要らないのに接続が残っている（握手の途中で相手が抜けた。画面は NETPLAY のまま）ときは、接続だけを片付ける
enum class AfterMatch { StartReturn, Nothing, CancelSession };
inline AfterMatch DecideAfterMatch(bool inMatchScreen, bool underway, bool sessionLive)
{
    if (underway) { return AfterMatch::Nothing; }
    if (inMatchScreen) { return AfterMatch::StartReturn; }
    return sessionLive ? AfterMatch::CancelSession : AfterMatch::Nothing;
}

// 対戦が成立したとき、ゲームが、設定（6）・リプレイ選択（8）の画面にいるか。この2つは、「戻る」を頼んでも、NETPLAY メニューへ入る続きが回らず、
// 20 秒待っても着けない（実機で再現: 2026-12-27）。待たずに、すぐ中断して、相手を待たせない。
inline bool LeaveScreenStuck(int rawScreen)
{
    return rawScreen == 6 || rawScreen == 8;
}

// 初めての登録の名前: 初期値のままの名前（Revival の初期値 "EFZplayer"、空）か。そうなら、入力欄を空にして、自分で決めてもらう
// （この名前の人が増えると、ランキングや対戦相手の表示で見分けがつかない。2026-12-27: 登録71件のうち16件）。大文字・小文字は区別しない。
inline bool IsDefaultPlayerName(const std::string& name)
{
    size_t b = 0, e = name.size();
    while (b < e && (name[b] == ' ' || name[b] == '\t')) { ++b; }
    while (e > b && (name[e - 1] == ' ' || name[e - 1] == '\t')) { --e; }
    if (b == e) { return true; }
    static const char kDefault[] = "efzplayer";
    if (e - b != sizeof(kDefault) - 1) { return false; }
    for (size_t i = 0; i < e - b; ++i)
    {
        if (std::tolower(static_cast<unsigned char>(name[b + i])) != kDefault[i]) { return false; }
    }
    return true;
}

// host の待ち受けが、ヘルパー（今回のプロセス）のものなのに、10800 以外のポートで開いたとき:
//  - サーバーへ送る理由に、見えたポートを入れる（host_listener_port_mismatch_10801。40字以内、小文字・数字・_ だけ）
//  - それが 5 秒続いたら、30 秒待たずに中断する（待っても、10800 には変わらない。相手を待たせない）
constexpr uint32_t kPortMismatchGiveUpMs = 5000u;
inline std::string HostPortMismatchDetail(uint16_t observedPort)
{
    return "host_listener_port_mismatch_" + std::to_string(static_cast<unsigned>(observedPort));
}
// 成立したのに、20 秒たってもゲームの画面からメニューへ出られなかったとき、サーバーへ送る理由。どこで止まったかを、本人のログがなくても分かるようにする。
//   leave_game_screen_timeout_<始めの画面>_<いまの画面>_<戻りの段階 = ReturnState の番号><印>   （40字以内、小文字・数字・_ だけ）
//   印: r = 戻っている途中、p = 戻りの依頼が残っている、m = NETPLAY メニューにいる、t = コンボトライアルが画面を動かしている
inline std::string LeaveTimeoutDetail(unsigned startScreen, unsigned nowScreen, int returnState, bool returning, bool pending, bool netplayMenu, bool trialBusy)
{
    const auto screen = [](unsigned v) { return std::to_string(v > 255u ? 255u : v); };
    const int state = returnState < 0 || returnState > 99 ? 0 : returnState;
    return "leave_game_screen_timeout_" + screen(startScreen) + "_" + screen(nowScreen) + "_" + std::to_string(state)
        + (returning ? "r" : "") + (pending ? "p" : "") + (netplayMenu ? "m" : "") + (trialBusy ? "t" : "");
}

inline bool PortMismatchGivesUp(uint32_t sinceMs)
{
    return sinceMs >= kPortMismatchGiveUpMs;
}

// セッションの開始の失敗: Failed になっていて、その印（phaseTick）が、開始を呼んだあとのものであること（前の試合の Failed を、拾わない）
inline bool StartFailedAfter(int phase, uint32_t phaseTick, uint32_t startTick)
{
    constexpr int kFailed = 4;
    return phase == kFailed && static_cast<int32_t>(phaseTick - startTick) >= -50;
}

// 開始できなかった理由を、サーバーへ送る短い符号にする（start_session_failed_already_active など。40字以内、小文字・数字・_ だけ）。
//  - failedNow: 今回の開始で Failed になったか（StartFailedAfter）。false なら、状態を変えずに断られた（トレーニング MOD からの切り替えが済んでいない、など）= not_ready
//  - fromConsole: Revival の画面に出たエラーの文か。文の中身は送らない（アドレスなどが入ることがあるため）= console_error
//  - systemError: 補助プロセスを起動できなかったときの、Windows のエラー番号（0 = 不明）。ほかの理由には、つけない
//  - 知らない文は other。文そのものは、どの場合も送らない（ログには残る）
inline std::string StartFailDetail(bool failedNow, const char* error, bool fromConsole, uint32_t systemError = 0)
{
    struct Known { const char* part; const char* code; };
    static const Known kKnown[] = {
        {"Session already active", "already_active"},
        {"session start already in progress", "start_running"},
        {"start canceled", "canceled"},
        {"Could not start the netplay worker", "worker"},
        {"launcher is still exiting", "launcher_exiting"},
        {"Tournament cleanup", "tournament"},
        {"Protocol setup failed", "protocol"},
        {"IPC setup failed", "ipc"},
        {"EfzRevival.dll unavailable", "dll_missing"},
        {"Unsupported EfzRevival.dll", "dll_unsupported"},
        {"EfzRevival.ini write failed", "ini_write"},
        {"failed to get self module path", "module_path"},
        {"CreateProcess(EfzRevival.exe) failed", "create_process"},
        {"injection failed", "inject"},
        {"IAT patch failed", "iat_patch"},
        {"console capture worker", "helper_capture"},
        {"Failed to resume", "helper_resume"},
        {"process-exit watcher", "helper_watch"},
        {"process ended during", "helper_exited"},
        {"Invalid Revival netplay session address", "bad_address"},
    };
    std::string code = "other";
    if (!failedNow) { code = "not_ready"; }
    else if (fromConsole) { code = "console_error"; }
    else
    {
        const std::string text = error != nullptr ? error : "";
        for (const Known& k : kKnown) { if (text.find(k.part) != std::string::npos) { code = k.code; break; } }
    }
    // 補助プロセスを起動できなかったときは、Windows のエラー番号をつける（create_5 など。create_process_5 では、番号が 5 桁のとき 40 字を超える）
    if (code == "create_process" && systemError != 0) { code = "create_" + std::to_string(systemError); }
    return "start_session_failed_" + code;
}

// ゲストは、開始の失敗を「接続中」になってから知る。開始の失敗とはっきり分かる理由だけをそのまま送り、ほかは、これまでどおり handshake_failed。
inline std::string HandshakeFailDetail(bool failedNow, const char* error, bool fromConsole, uint32_t systemError)
{
    const std::string detail = StartFailDetail(failedNow, error, fromConsole, systemError);
    for (const char* vague : {"start_session_failed_other", "start_session_failed_not_ready", "start_session_failed_console_error"})
    {
        if (detail == vague) { return "handshake_failed"; }
    }
    return detail;
}

// 2 つのボタンの窓（参加する／やめる、受ける／断る）の、選択の切り替え。1 回押したら、1 回だけ動く。
// 同じキーが、矢印キーとしても、ゲームの入力（1P・2P）としても届き、読み取りが数フレームずれる。別々に数えると、2 回動いて元に戻ってしまう。
// 全部を 1 つの入力とみなし、全部が少しの間離れてから、次の 1 回を受け付ける
class ToggleKey
{
public:
    static constexpr uint64_t kReleaseMs = 60;
    bool Update(uint64_t nowMs, bool anyDown)
    {
        const bool edge = anyDown && !m_held;
        if (anyDown) { m_held = true; m_downMs = nowMs; }
        else if (m_held && nowMs - m_downMs >= kReleaseMs) { m_held = false; }
        return edge;
    }

private:
    bool m_held = false;
    uint64_t m_downMs = 0;
};

// 成立の知らせ（「確認する」設定）の、帯 → 確認の窓 → 参加する／やめる の進み方。
// 帯は、Tab のほか、決定ボタンでも開く（パッドには、Tab に当たるボタンが無いことがある）。
// 決定で開いたときは、連打がそのまま「参加する」「やめる」にならないよう、ボタンが少しの間、離されてから、答えを受け付ける。
class OfferGate
{
public:
    enum class Act { None, Open, Ok, No };
    static constexpr uint64_t kBannerGraceMs = 500;   // 帯が出た直後の決定は、直前の操作の続きとみなして、使わない
    static constexpr uint64_t kQuietMs = 700;         // 決定で開いたあと、答えを受け付けるまでに、ボタンが離れている時間
    void Reset(uint64_t nowMs)
    {
        m_shownMs = nowMs; m_quietMs = nowMs; m_opened = false; m_ready = false; m_ok = true; m_no = true;   // 押しっぱなしは、離すまで数えない
    }
    // 帯を出さずに、すぐ窓を開く。答えは、ボタンが離れてから（Reset のあとで呼ぶ）
    void OpenNow(uint64_t nowMs) { m_opened = true; m_quietMs = nowMs; }
    bool Opened() const { return m_opened; }
    bool Ready() const { return m_ready; }
    Act Update(uint64_t nowMs, bool tabEdge, bool escEdge, bool okDown, bool noDown)
    {
        const bool okEdge = okDown && !m_ok, noEdge = noDown && !m_no;
        m_ok = okDown; m_no = noDown;
        if (!m_opened)
        {
            if (tabEdge) { m_opened = true; m_ready = true; return Act::Open; }
            if (okEdge && nowMs - m_shownMs >= kBannerGraceMs) { m_opened = true; m_quietMs = nowMs; return Act::Open; }
            return Act::None;
        }
        if (escEdge) { return Act::No; }   // Esc は、連打で押すキーではない
        if (!m_ready)
        {
            if (okDown || noDown) { m_quietMs = nowMs; }
            else if (nowMs - m_quietMs >= kQuietMs) { m_ready = true; }
            return Act::None;
        }
        return okEdge ? Act::Ok : (noEdge ? Act::No : Act::None);
    }
private:
    uint64_t m_shownMs = 0, m_quietMs = 0;
    bool m_opened = false, m_ready = false, m_ok = true, m_no = true;
};

// 相手がランチャーのカスタムマッチ: リザルト画面で「続ける／やめる」を聞けないので、キャラ選択の画面から、やめられるようにする。
// 開くのは Tab（パッドは Back）だけ。はじめは「続ける」を選んでおく。開いている間と、閉じてからボタンが離れるまでは、
// この PC の入力をゲームに渡さない（Masks）。相手との同期に関わるので、ゲームの入力欄は触らず、通信に乗る前で止めること
class LeaveBox
{
public:
    enum class Act { None, Open, Close, Quit };
    Act Update(uint64_t nowMs, bool available, bool openDown, bool escEdge, bool moveDown, bool okDown, bool noDown)
    {
        const bool openEdge = openDown && !m_open, okEdge = okDown && !m_ok, noEdge = noDown && !m_no;
        const bool moveEdge = m_move.Update(nowMs, moveDown);
        m_open = openDown; m_ok = okDown; m_no = noDown;
        if (m_state == State::Quitting)
        {
            if (available) { return Act::None; }
            m_state = State::Closing;
        }
        if (m_state == State::Closing && !openDown && !moveDown && !okDown && !noDown) { m_state = State::Closed; }
        if (m_state == State::Open)
        {
            if (!available || openEdge || escEdge || noEdge) { m_state = State::Closing; return Act::Close; }
            if (moveEdge) { m_sel = 1 - m_sel; }
            if (!okEdge) { return Act::None; }
            m_state = m_sel == 1 ? State::Quitting : State::Closing;
            return m_sel == 1 ? Act::Quit : Act::Close;
        }
        if (available && openEdge) { m_state = State::Open; m_sel = 0; return Act::Open; }
        return Act::None;
    }
    bool Opened() const { return m_state == State::Open; }
    bool Masks() const { return m_state != State::Closed; }
    int Selected() const { return m_sel; }   // 0 = 続ける、1 = やめる

private:
    enum class State { Closed, Open, Closing, Quitting };
    State m_state = State::Closed;
    int m_sel = 0;
    ToggleKey m_move;
    bool m_open = true, m_ok = true, m_no = true;   // はじめから押されているボタンは、離すまで数えない
};

// 承諾したあと、相手の返事を待つ間の、取り消し。
// 自動承諾では、本人は何も答えていないので、ゲームの操作や連打を、取り消しと取り違えない: 取り消すのは Esc だけ。
// 自分で承諾したときは、ボタンでも取り消せる。ただし、承諾したときの押しっぱなし・連打を使わないよう、
// 0.7 秒離れてからの、押し直しだけ。対戦画面（トレーニングなど）では操作が続いているので、このときも Esc だけ（buttonsUsable=false）。
class WaitGate
{
public:
    enum class Act { None, Esc, Button };
    static constexpr uint64_t kQuietMs = 700;
    static constexpr uint64_t kHintMs = 1500;   // 取り消し方の案内は、待ちが続いたときだけ（すぐ決まるときに、ちらつかせない）
    void Reset(uint64_t nowMs, bool automatic)
    {
        m_startMs = nowMs; m_quietMs = nowMs; m_auto = automatic; m_ready = false; m_down = true;   // 押しっぱなしは、離すまで数えない
    }
    bool Automatic() const { return m_auto; }
    uint64_t WaitedMs(uint64_t nowMs) const { return nowMs - m_startMs; }
    bool ShowHint(uint64_t nowMs) const { return WaitedMs(nowMs) >= kHintMs; }
    Act Update(uint64_t nowMs, bool escEdge, bool buttonDown, bool buttonsUsable)
    {
        const bool edge = buttonDown && !m_down;
        m_down = buttonDown;
        if (escEdge && (!m_auto || ShowHint(nowMs))) { return Act::Esc; }   // 自動承諾では、案内を出してから（ほかの画面の「戻る」のつもりの Esc で、取り消さない）
        if (m_auto) { return Act::None; }
        if (!buttonsUsable) { m_ready = false; m_quietMs = nowMs; return Act::None; }
        if (!m_ready)
        {
            if (buttonDown) { m_quietMs = nowMs; }
            else if (nowMs - m_quietMs >= kQuietMs) { m_ready = true; }
            return Act::None;
        }
        return edge ? Act::Button : Act::None;
    }
private:
    uint64_t m_startMs = 0, m_quietMs = 0;
    bool m_auto = true, m_ready = false, m_down = true;
};

// Esc をゲームに渡すと、ゲームが終了する。成立の帯・窓が出ている間に加えて、
// 消えた直後（待ちが終わった瞬間に押した）と、取り消したあとの押しっぱなしの繰り返しも、渡さない。
class EscGuard
{
public:
    enum class Act { Pass, Swallow, Cancel };
    enum class Msg { Down, Up, Char };   // Char は、押している間、押下のたびに届く。離したことにはしない
    static constexpr uint64_t kAfterMs = 1500;
    void Seen(uint64_t nowMs) { m_seenMs = nowMs; }   // 帯・窓が出ている間、呼び続ける
    Act Key(uint64_t nowMs, bool dialogUp, Msg msg)
    {
        if (dialogUp) { m_seenMs = nowMs; }
        const uint64_t seen = m_seenMs.load();
        const bool recent = seen != 0 && nowMs - seen < kAfterMs;
        const bool repeat = m_held && nowMs - m_keyMs < kAfterMs;   // 前の押下が続いている（離した知らせを取りこぼしても、いつまでも止めない）
        if (msg != Msg::Down)
        {
            const bool mine = m_held || dialogUp || recent;
            if (msg == Msg::Up)
            {
                if (m_held) { m_seenMs = nowMs; }   // 離した直後の、押し直しも、渡さない
                m_held = false;
            }
            return mine ? Act::Swallow : Act::Pass;
        }
        if (!dialogUp && !recent && !repeat) { m_held = false; return Act::Pass; }
        m_held = true; m_keyMs = nowMs;
        return dialogUp ? Act::Cancel : Act::Swallow;
    }
    // Esc を受け取る相手（上にあるもの）。Panel: マルチメニューなど、Trial: コマンドリスト・お題の一覧、
    // Typing: 名前の入力窓（Esc は窓が自分で受ける。閉じたあとの押しっぱなしが、ゲームの窓に届く）、Dialog: 成立の帯・確認の窓
    // Netplay: NETPLAY の画面（Esc は、NETPLAY が自分で読む。ゲームに渡さないだけ）
    enum class Top { None, Panel, Trial, Typing, Dialog, Netplay };
    // Cancel = 上にあるものへ「戻る／取り消し」を伝える（ゲームには渡さない）
    Act Route(uint64_t nowMs, Top top, Msg msg)
    {
        const bool repeat = m_held && nowMs - m_keyMs < kAfterMs;   // 押しっぱなしの繰り返し。1 回の押しで戻るのは、1 つだけ
        const Act act = Key(nowMs, top != Top::None, msg);
        return act == Act::Cancel && (repeat || top == Top::Typing || top == Top::Netplay) ? Act::Swallow : act;
    }
private:
    std::atomic<uint64_t> m_seenMs{0};
    uint64_t m_keyMs = 0;
    bool m_held = false;
};

// ゲームは、Esc を窓のメッセージではなく、キーボードの状態（256 バイト、Esc は keys[1]）から読む。
// タイトルでは、これが立っていると、ゲームを終了する。ゲームに返す前に、ここを通す
class EscKey
{
public:
    void Seen(uint64_t nowMs) { m_guard.Seen(nowMs); }
    // 消したら true。*back = 新しく押された: 上にあるものへ「戻る／取り消し」を、1 回だけ伝える
    bool Apply(uint8_t* keys, uint64_t nowMs, EscGuard::Top top, bool* back)
    {
        *back = false;
        const bool down = (keys[1] & 0x80) != 0;
        if (!down)
        {
            if (m_down) { m_guard.Route(nowMs, top, EscGuard::Msg::Up); }
            m_down = m_eaten = false;
            return false;
        }
        const bool fresh = !m_down;
        m_down = true;
        const EscGuard::Act act = m_guard.Route(nowMs, top, EscGuard::Msg::Down);
        if (act == EscGuard::Act::Pass && !m_eaten) { return false; }
        m_eaten = true;
        *back = fresh && act == EscGuard::Act::Cancel;
        keys[1] = 0;
        return true;
    }
private:
    EscGuard m_guard;
    bool m_down = false;    // 前の読み取りで、押されていた
    bool m_eaten = false;   // その押下は、ゲームに渡していない
};

// NETPLAY の画面は、Esc を GetAsyncKeyState で自分で読む。上にある mod の画面・窓が受け取った Esc を、NETPLAY の「戻る」に数えない
class NetplayEsc
{
public:
    static constexpr uint64_t kAfterMs = 300;    // 閉じた直後。ここから先の押し直しは、NETPLAY への Esc（ゲームは終了しないので、短くてよい）
    static constexpr uint64_t kStaleMs = 500;    // これより長く見ていなければ、前の押下の続きとみなさない
    void Seen(uint64_t nowMs) { m_seenMs = nowMs; }   // mod の画面・窓が上にある間、呼び続ける
    // NETPLAY から見て、Esc が押されているか。covered = いま、上に mod の画面・窓がある
    bool Down(uint64_t nowMs, bool physical, bool covered)
    {
        if (covered) { m_seenMs = nowMs; }
        const uint64_t seen = m_seenMs.load();
        const bool held = m_down && nowMs - m_lastMs < kStaleMs;
        m_lastMs = nowMs;
        m_down = physical;
        if (!physical) { m_eaten = false; return false; }
        if (!held) { m_eaten = covered || (seen != 0 && nowMs - seen < kAfterMs); }
        return !m_eaten;
    }
private:
    std::atomic<uint64_t> m_seenMs{0};
    uint64_t m_lastMs = 0;
    bool m_down = false;
    bool m_eaten = false;
};

// NETPLAY の画面の取り消しに使う、キーボードの X（マルチメニューと同じキー）。押した瞬間だけ true。
// 見ていなかった間（文字の入力中など）や、上に mod の画面があった間に押されたものは、放すまで数えない
class CancelKey
{
public:
    static constexpr uint64_t kStaleMs = 200;
    static constexpr uint64_t kAfterMs = 300;    // 上の画面が閉じた直後（閉じた 1 回の押下を、続けて数えない）
    bool Pressed(uint64_t nowMs, bool down, bool blocked)
    {
        const bool watched = m_lastMs != 0 && nowMs - m_lastMs < kStaleMs;
        if (blocked) { m_blockedMs = nowMs; }
        const bool clear = m_blockedMs == 0 || nowMs - m_blockedMs >= kAfterMs;
        const bool edge = down && !m_down && watched && clear;
        m_lastMs = nowMs;
        m_down = down;
        return edge;
    }
private:
    uint64_t m_lastMs = 0;
    uint64_t m_blockedMs = 0;
    bool m_down = false;
};

// 観戦をやめる Esc の見張り（別のスレッド）。上に mod の画面・窓があるかは、ゲームのスレッドが Publish で知らせる
class SpectatorEsc
{
public:
    static constexpr uint64_t kStaleMs = 1000;   // 知らせがこれより古ければ（ゲームのスレッドが止まっている）、上には何も無いとみなす
    // ゲームのスレッドから、毎フレーム
    void Publish(uint64_t nowMs, bool covered) { m_atMs = nowMs; m_covered = covered; }
    // 見張りのスレッドから、押されていなくても毎回。true = 観戦をやめる（1 回の押下で 1 回）
    bool Pressed(uint64_t nowMs, bool physical)
    {
        const bool covered = m_covered.load() && nowMs - m_atMs.load() < kStaleMs;
        const bool down = m_esc.Down(nowMs, physical, covered);
        const bool edge = down && !m_was;
        m_was = down;
        return edge;
    }
    // 見張りのスレッドから、観戦していない間
    void Idle(uint64_t nowMs) { m_was = false; m_esc.Down(nowMs, false, false); }
private:
    std::atomic<uint64_t> m_atMs{0};
    std::atomic<bool> m_covered{false};
    NetplayEsc m_esc;     // 見張りのスレッドだけが触る
    bool m_was = false;   // 同じ
};

// キャラ選択の最初の状態では、「中」では戻れず、Esc でしか戻れない。A / B の押下で階層を数え、最初の状態の B を、Esc として足す
class SelectBack
{
public:
    // blocked = mod の画面が上にあって、ゲームに入力が届かない。true を返す間、Esc を立てる
    bool Tick(uint32_t now, uint8_t screen, bool a, bool b, bool blocked, bool* pressed)
    {
        *pressed = false;
        if (screen != m_screen) { m_depth = 0; m_screen = screen; m_at = m_until = 0; m_a = m_b = false; }
        if (screen == 1 && !blocked)
        {
            if (a && !m_a && m_depth < 3) { ++m_depth; }
            if (b && !m_b)
            {
                if (m_depth > 0) { --m_depth; }
                else { m_at = now + 90; m_until = now + 90 + 120; *pressed = true; }
            }
        }
        m_a = a; m_b = b;
        return screen == 1 && m_at != 0 && now >= m_at && now < m_until;
    }
private:
    int m_depth = 0;
    uint8_t m_screen = 0xFF;
    bool m_a = false, m_b = false;
    uint32_t m_at = 0, m_until = 0;
};
}
