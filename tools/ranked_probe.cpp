// 本番（または指定したサーバー）の、/stats と /leaderboard を読むだけの検証。トークンがあれば /me も読む。
// 使い方: ranked_probe.exe [https://サーバー] [config のフォルダ]
// 書き込み・登録・待機などは、一切しない。トークンは、表示しない。
#include "ranked/rank_api.h"
#include "ranked/rank_config.h"
#include "ranked/ws_client.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static std::wstring Widen(const char* s)
{
    if (s == nullptr) { return std::wstring(); }
    const int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
    if (n > 0) { MultiByteToWideChar(CP_ACP, 0, s, -1, &w[0], n); w.resize(static_cast<size_t>(n - 1)); }
    return w;
}

static void PutUtf8(const std::string& s)
{
    // コンソールなら WriteConsoleW、ファイル・パイプへの出力なら、UTF-8 のバイト列をそのまま書く
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    DWORD written = 0;
    if (GetConsoleMode(out, &mode))
    {
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
        if (n > 0) { MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n); }
        WriteConsoleW(out, w.c_str(), static_cast<DWORD>(n > 0 ? n - 1 : 0), &written, nullptr);
    }
    else
    {
        WriteFile(out, s.data(), static_cast<DWORD>(s.size()), &written, nullptr);
    }
}

int main(int argc, char** argv)
{
    using namespace ranked;
    // 旗: --ws = WebSocket の接続を試す（開発サーバーだけに使う。本番の自分のアカウントでつなぐと、Concerto 版の接続を、追い出してしまう）
    //     --dev = config_dev.json を読む
    bool wantWs = false, wantDev = false;
    std::string positional[2];
    int np = 0;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--ws") == 0) { wantWs = true; }
        else if (std::strcmp(argv[i], "--dev") == 0) { wantDev = true; }
        else if (np < 2) { positional[np++] = argv[i]; }
    }
    std::string server = positional[0];
    RankConfig cfg;
    const bool haveCfg = LoadRankConfig(&cfg, wantDev, positional[1].empty() ? std::wstring() : Widen(positional[1].c_str()));
    if (server.empty()) { server = cfg.serverUrl; }
    std::printf("config: %s / registered: %s / server: %s\n", haveCfg ? "loaded" : "none", cfg.registered() ? "yes" : "no", server.empty() ? "(none)" : server.c_str());
    if (server.empty()) { return 2; }

    int rc = 0;
    ServerStats st;
    if (FetchStats(server, &st))
    {
        std::printf("/stats: online=%d queue(ranked=%d free=%d) matches=%d lobbyUsers=%d players=%d done24h=%d maintenance=%d\n",
            st.online, st.queueRanked, st.queueFree, st.matches, st.lobbyUsers, st.playersTotal, st.done24h, st.maintenance ? 1 : 0);
    }
    else { std::printf("/stats: 失敗: %s\n", st.error.c_str()); rc = 1; }

    std::vector<LeaderRow> rows; std::string err;
    if (FetchLeaderboard(server, 0, &rows, &err))
    {
        std::printf("/leaderboard: %zu 件\n", rows.size());
        for (size_t i = 0; i < rows.size() && i < 5; ++i)
        {
            std::printf("  %d. ", rows[i].position); std::fflush(stdout);
            PutUtf8(rows[i].name);
            std::fflush(stdout);
            std::printf(" / "); std::fflush(stdout);
            PutUtf8(rows[i].rank.hasRank ? rows[i].rank.tierName : std::string("(認定中)"));
            std::fflush(stdout);
            std::printf(" %dpt\n", rows[i].rank.points);
        }
    }
    else { std::printf("/leaderboard: 失敗: %s\n", err.c_str()); rc = 1; }

    if (cfg.registered())
    {
        Profile me;
        if (FetchMe(server, cfg.token, &me))
        {
            std::printf("/me: ok / 段位あり=%d points=%d games=%d\n", me.rank.hasRank ? 1 : 0, me.rank.points, me.rank.games);
        }
        else { std::printf("/me: 失敗: %s\n", me.error.c_str()); rc = 1; }
    }
    else { std::printf("/me: 試験しない（未登録、または設定なし）\n"); }

    if (wantWs)
    {
        if (!cfg.registered()) { std::printf("ws: 試験しない（未登録）\n"); return rc | 1; }
        RankClient ws;
        if (!ws.Start(server, cfg.token)) { std::printf("ws: 始められない\n"); return rc | 1; }
        std::string err; int code = 0;
        const auto t0 = std::chrono::steady_clock::now();
        auto elapsed = [&]() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); };
        while (ws.GetState(&err, &code) == RankClient::State::Connecting && elapsed() < 10000)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (ws.GetState(&err, &code) != RankClient::State::Open)
        {
            std::printf("ws: つながらない: %s\n", err.c_str());
            return rc | 1;
        }
        std::printf("ws: つながった（%lld ms）\n", static_cast<long long>(elapsed()));
        ws.Send("{\"type\":\"ping\"}");
        bool gotPong = false;
        const auto t1 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t1 < std::chrono::seconds(5) && !gotPong)
        {
            std::string msg;
            while (ws.Poll(&msg))
            {
                std::printf("ws: 受信 %s\n", msg.size() > 100 ? (msg.substr(0, 100) + "...").c_str() : msg.c_str());
                if (msg.find("\"pong\"") != std::string::npos) { gotPong = true; }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::printf("ws: ping→pong %s\n", gotPong ? "OK" : "届かない");
        ws.Stop();
        if (!gotPong) { rc |= 1; }
    }
    return rc;
}
