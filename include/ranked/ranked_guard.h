#pragma once
// 通信対戦（ランク）の接続中の守り（純粋な判定。ゲームに依存しない。試験: ranked_tests）。
//  1. ランクの試合の接続中は、NETPLAY メニューの、セッションを始める操作（ホスト・参加・部屋・ロビー）を受け付けない。
//     （受け付けると、ゲーム自身のセッションと、ランクのセッションが、ぶつかる: "Session already active"）
//  2. ランクの host は、自分のポート（10800）の待ち受けだけを、自分のものとして認める。
//  3. セッションの開始が、いまの開始のあとで失敗したときは、待たずに中断する。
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
}
