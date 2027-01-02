#pragma once
// 対戦中に接続が終わったとき、サーバーへ送る理由（detail）。勝敗や画面の動きには使わない（調べるための記録）。
#include <cstdint>
#include <string>

namespace ranked
{
// 終わりの合図（フレームのフックが見たもの。複数のことがある）
enum SessionEndSignal : int { kEndExit = 1, kEndHelper = 2, kEndConsole = 4, kEndQuit = 8 };

struct SessionEndInfo
{
    bool held = false;          // リザルト画面を残して、5 秒待ってから送った
    int screen = -1;            // 切れる前にいた画面（1 = キャラ選択、3 = 対戦、5 = リザルト）
    int signals = 0;            // SessionEndSignal の和
    std::string origin;         // ゲーム側の後始末を始めた理由（gameplay_exit_recovery。無ければ空）
    std::string text;           // Revival のエラー表示（種類を見分けるだけで、文そのものは送らない）
    int64_t heardAgoMs = -1;    // 切れたと分かったとき、相手の MOD から最後に届いてから何 ms か（-1 = 一度も届いていない）
    int64_t heardAgoEndMs = -1; // 5 秒待ったあとの、同じ値（held のときだけ使う）
    int round = 0;              // 「続ける／やめる」を聞いた本（0 = まだ聞いていない）
    int mine = 0, peer = -1;    // 答え（BetweenChoice）
};

// session_ended_<h|n>_s<画面>_<合図>_r<秒の 10 倍>[_<5 秒待ったあと>]_c<自分><相手>
//   h = リザルト画面で 5 秒待ってから、n = すぐに。r・c の x = 分からない（届いていない・聞いていない）。c: 0 = 選んでいる途中、1 = 続ける、2 = やめる
//   合図: quit = 終了の合図、peer = 「相手が終了したか時間切れ」の表示、desync = 同期ずれの表示、cons = ほかのエラー表示、
//         helper = Revival の補助プロセスが終わった、exit = Revival が終了しようとした、stall = ゲームの更新が止まった、none = 合図なし
inline const char* SessionEndSignalCode(int signals, const std::string& origin, const std::string& text)
{
    std::string low;
    for (char c : text) { low += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
    const auto has = [&low](const char* part) { return low.find(part) != std::string::npos; };
    if ((signals & kEndQuit) != 0 || origin == "quit_ring") { return "quit"; }
    if ((signals & kEndConsole) != 0 || (signals == 0 && !text.empty()) || origin == "console_error_disconnect" || origin == "bypass_stall_console_error")
    {
        if (has("desync") || has("header crc mismatch") || has("state not recoverable")) { return "desync"; }
        return has("quit or timed out") ? "peer" : "cons";
    }
    if ((signals & kEndHelper) != 0 || origin == "helper_death_watchdog") { return "helper"; }
    if ((signals & kEndExit) != 0 || origin == "tick_exitprocess" || origin == "frame_exitprocess") { return "exit"; }
    return origin.compare(0, 12, "bypass_stall") == 0 ? "stall" : "none";
}

inline std::string SessionEndDetail(const SessionEndInfo& e)
{
    const auto tenths = [](int64_t ms) { return ms < 0 ? std::string("x") : std::to_string(ms / 100 > 999 ? 999 : ms / 100); };
    const auto answer = [&e](int v) { return e.round < 1 || v < 0 || v > 2 ? std::string("x") : std::to_string(v); };
    std::string d = e.held ? "session_ended_h_s" : "session_ended_n_s";
    d += e.screen < 0 ? std::string("x") : std::to_string(e.screen > 99 ? 99 : e.screen);
    d += std::string("_") + SessionEndSignalCode(e.signals, e.origin, e.text) + "_r" + tenths(e.heardAgoMs);
    if (e.held) { d += "_" + tenths(e.heardAgoEndMs); }
    return d + "_c" + answer(e.mine) + answer(e.peer);   // いちばん長くて 39 字
}
}
