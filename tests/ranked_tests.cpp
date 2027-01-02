// ランク機能のオフライン試験（通信なし）。JSON の読み取りと、サーバー応答の解析、設定の読み取り。
#include "ranked/auto_restart.h"
#include "ranked/mod_updater.h"
#include "ranked/update_schedule.h"
#include "ranked/json_lite.h"
#include "ranked/rank_api.h"
#include "ranked/titles.h"
#include "ranked/rank_config.h"
#include "ranked/ws_client.h"
#include "mod_version.h"
#include "ranked/ranked_session.h"
#include "ranked/result_gate.h"
#include "ranked/exit_safe_thread.h"
#include "ranked/between_sync.h"
#include "ranked/custom_invite.h"
#include "ranked/sync_check.h"
#include "ranked/session_end.h"
#include "ranked/ranked_guard.h"
#include "netplay/core/main_menu_cards.h"
#include "netplay/core/i18n.h"
#include "ranked/netplay_hold.h"
#include "ranked/news.h"
#include "ranked/friends.h"
#include "ranked/profile_layout.h"
#include "ranked/udp_bridge.h"
#include "netplay/core/tls_http_client.h"

#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "netplay/core/lobby_list.h"   // lobby_client.h reads windows.h
#include "netplay/core/rooms_list.h"
#include "netplay/core/options_cursor.h"
#include "netplay/core/log_list.h"
#include "netplay/core/options_help.h"
#include "ranked/origin_return.h"
#include "ranked/return_mute.h"
#include "netplay/bridge/safe_region_scan.h"   // reads windows.h: has to come after winsock2.h
#include "ranked/ini_restore.h"

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++g_fail; } } while (0)

using namespace ranked;

static void TestJson()
{
    json::Value v;
    CHECK(json::Parse("{\"a\":1,\"b\":[true,false,null],\"c\":\"x\\u3042\\n\",\"d\":{\"e\":-2.5e1}}", &v));
    CHECK(v.IsObject());
    CHECK(v.NumberOr("a") == 1.0);
    CHECK(v.StringOr("c") == "x\xE3\x81\x82\n");          // あ（\u3042）
    CHECK(v.Find("b") != nullptr && v.Find("b")->array.size() == 3);
    CHECK(v.Find("b")->array[0].boolean && !v.Find("b")->array[1].boolean);
    CHECK(v.Find("d")->NumberOr("e") == -25.0);
    CHECK(v.StringOr("missing", "fb") == "fb");
    CHECK(json::Parse("\xEF\xBB\xBF{\"k\":\"v\"}", &v) && v.StringOr("k") == "v");   // BOM
    CHECK(json::Parse("\"\\ud83d\\ude00\"", &v) && v.string == "\xF0\x9F\x98\x80");   // 代用対
    CHECK(json::Parse("  [ ]  ", &v) && v.IsArray() && v.array.empty());

    // 不正な入力は、失敗する（落ちない）
    const char* bad[] = {"", "{", "{\"a\"}", "{\"a\":}", "[1,]", "{\"a\":1,}", "\"\\x\"", "\"\\ud800\"", "tru", "01x", "{\"a\":1} x", "\"abc", "-", "[", "nul"};
    for (const char* b : bad) { json::Value t; CHECK(!json::Parse(b, &t)); }
    // 深すぎる入れ子は拒否（スタックを使い果たさない）
    std::string deep(200, '[');
    json::Value t;
    CHECK(!json::Parse(deep, &t));
    deep += std::string(200, ']');
    CHECK(!json::Parse(deep, &t));
}

static void TestStats()
{
    ServerStats s;
    CHECK(ParseStats("{\"online\":3,\"queue\":{\"ranked\":1,\"free\":2},\"matches\":4,\"lobby\":{\"users\":5,\"global\":5},"
                     "\"maintenance\":null,\"notice\":null,\"totals\":{\"players\":27,\"matches\":130,\"played\":55,\"games\":134,\"done24h\":19}}", &s));
    CHECK(s.ok && s.online == 3 && s.queueRanked == 1 && s.queueFree == 2 && s.matches == 4 && s.lobbyUsers == 5);
    CHECK(s.playersTotal == 27 && s.done24h == 19 && !s.maintenance && s.notice.empty());
    CHECK(ParseStats("{\"online\":0,\"queue\":{\"ranked\":0,\"free\":0},\"matches\":0,\"maintenance\":{\"on\":true,\"message\":\"M\"},\"notice\":{\"message\":\"N\"}}", &s));
    CHECK(s.maintenance && s.maintenanceMessage == "M" && s.notice == "N");
    CHECK(!ParseStats("[]", &s));
    CHECK(!ParseStats("not json", &s));
}

static void TestLeaderboardAndProfile()
{
    std::vector<LeaderRow> rows;
    const std::string body =
        "[{\"position\":1,\"id\":\"i1\",\"name\":\"\xE3\x83\x99\xE3\x83\x86\",\"placement\":false,\"placementGamesLeft\":0,"
        "\"rank\":{\"tier\":11,\"name\":\"\xE4\xBA\x8C\xE6\xAE\xB5\",\"points\":81},\"games\":25,\"free\":{\"games\":13,\"wins\":13},\"bannedUntil\":null},"
        "{\"position\":2,\"id\":\"i2\",\"name\":\"new\",\"placement\":true,\"placementGamesLeft\":3,\"rank\":null,\"games\":2,\"free\":{\"games\":0,\"wins\":0},\"bannedUntil\":null}]";
    CHECK(ParseLeaderboard(body, &rows));
    CHECK(rows.size() == 2);
    CHECK(rows[0].position == 1 && rows[0].rank.hasRank && rows[0].rank.tier == 11 && rows[0].rank.points == 81);
    CHECK(rows[0].rank.tierName == "\xE4\xBA\x8C\xE6\xAE\xB5" && rows[0].rank.freeWins == 13);
    CHECK(rows[1].rank.placement && !rows[1].rank.hasRank && rows[1].rank.placementGamesLeft == 3);
    CHECK(rows.size() == 2 && rows[0].title.id.empty());                     // title is optional (old servers)
    CHECK(ParseLeaderboard("[{\"position\":1,\"name\":\"a\",\"presence\":\"online\",\"rank\":null},{\"position\":2,\"name\":\"b\",\"rank\":null}]", &rows) && rows.size() == 2 && rows[0].presence == "online" && rows[1].presence.empty());   // players list: presence
    CHECK(ParseLeaderboard("[{\"position\":1,\"name\":\"a\",\"title\":\"dan1\",\"rank\":null}]", &rows) && rows[0].title.id == "dan1");
    CHECK(ParseLeaderboard("[{\"position\":1,\"name\":\"a\",\"title\":\"veteran_char\",\"titleChar\":\"Akane\",\"titleYears\":0,\"rank\":null},{\"position\":2,\"name\":\"b\",\"title\":\"years_warrior\",\"titleYears\":12,\"rank\":null}]", &rows)
          && rows[0].title.chr == "Akane" && rows[1].title.years == 12);
    {
        // Title catalog from the server: parse, names by language, parameters, and the English fallback when the font cannot draw it.
        const char* body = "{\"version\":\"v1\",\"maxYears\":30,\"titles\":["
            "{\"id\":\"dan1\",\"param\":null,\"name\":{\"ja\":\"\u521d\u6bb5\",\"en\":\"1st Dan\"}},"
            "{\"id\":\"veteran_char\",\"param\":\"char\",\"name\":{\"ja\":\"\u6b74\u6226\u306e%s\u4f7f\u3044\",\"en\":\"Veteran %s Player\"}},"
            "{\"id\":\"years_warrior\",\"param\":\"years\",\"name\":{\"ja\":\"%s\u5e74\u6226\u58eb\",\"en\":\"%s-Year Veteran\"}}],"
            "\"characters\":[{\"id\":\"Akane\",\"name\":{\"ja\":\"\u831c\",\"en\":\"Akane\"}}]}";
        TitleCatalog cat;
        CHECK(ParseTitleCatalog(body, &cat) && cat.titles.size() == 3 && cat.chars.size() == 1 && cat.version == "v1");
        const auto yes = [](const std::string&) { return true; };
        const auto no = [](const std::string&) { return false; };
        CHECK(CatalogTitleText(cat, "dan1", false, "", 0, yes) == "1st Dan");
        CHECK(CatalogTitleText(cat, "dan1", true, "", 0, yes) == "\xE5\x88\x9D\xE6\xAE\xB5");                 // Japanese when the font can draw it
        CHECK(CatalogTitleText(cat, "dan1", true, "", 0, no).empty());                                            // not drawable: not a title
        CHECK(CatalogTitleText(cat, "veteran_char", false, "Akane", 0, yes) == "Veteran Akane Player");
        CHECK(CatalogTitleText(cat, "veteran_char", true, "Akane", 0, no).empty());
        CHECK(CatalogTitleText(cat, "veteran_char", true, "Nobody", 0, yes).empty());                              // unknown character: not shown
        CHECK(CatalogTitleText(cat, "years_warrior", false, "", 12, yes) == "12-Year Veteran");
        CHECK(CatalogTitleText(cat, "years_warrior", true, "", 12, yes) == "12\xE5\xB9\xB4\xE6\x88\xA6\xE5\xA3\xAB");
        CHECK(CatalogTitleText(cat, "years_warrior", true, "", 0, yes).empty());
        CHECK(CatalogTitleText(cat, "unknown_id", true, "", 0, yes).empty());
        CHECK(!ParseTitleCatalog("{\"titles\":[]}", &cat) && !ParseTitleCatalog("not json", &cat));
        CHECK(FillParam("%s love", "Mai") == "Mai love" && FillParam("no param", "x") == "no param");
        {
            // Plate images: file ids per language and per parameter, the address template, and the fallbacks.
            CHECK(cat.images.empty() && cat.imageUrl.empty());   // the catalog above has no images: same as before
            const char* img = "{\"version\":\"v2\",\"imageUrl\":\"https://drive.usercontent.google.com/download?id={fileId}&export=download&confirm=t\",\"titles\":["
                "{\"id\":\"dan1\",\"param\":null,\"name\":{\"ja\":\"a\",\"en\":\"1st Dan\"},\"image\":{\"ja\":\"1AAAAAAAAAAAAAAAAAAAA-_ja\",\"en\":\"1AAAAAAAAAAAAAAAAAAAA-_en\"}},"
                "{\"id\":\"dan5\",\"param\":null,\"name\":{\"ja\":\"b\",\"en\":\"5th Dan\"},\"image\":{\"ja\":\"1BBBBBBBBBBBBBBBBBBBBBBBB\"}},"
                "{\"id\":\"rookie\",\"param\":null,\"name\":{\"ja\":\"c\",\"en\":\"Rookie\"},\"image\":{\"ja\":\"../evil\"}},"
                "{\"id\":\"char_love\",\"param\":\"char\",\"name\":{\"ja\":\"%slove\",\"en\":\"%s love\"},\"images\":{\"ja\":{\"Akane\":\"1CCCCCCCCCCCCCCCCCCCCCCCC\"},\"en\":{\"Akane\":\"1DDDDDDDDDDDDDDDDDDDDDDDD\"}}},"
                "{\"id\":\"years_warrior\",\"param\":\"years\",\"name\":{\"ja\":\"%s\",\"en\":\"%s\"},\"images\":{\"ja\":{\"12\":\"1EEEEEEEEEEEEEEEEEEEEEEEE\"}}}]}";
            TitleCatalog ic;
            CHECK(ParseTitleCatalog(img, &ic) && ic.images.size() == 4 && !ic.imageUrl.empty());
            TitleRef r; r.id = "dan1";
            CHECK(TitleImageId(ic, r, true) == "1AAAAAAAAAAAAAAAAAAAA-_ja" && TitleImageId(ic, r, false) == "1AAAAAAAAAAAAAAAAAAAA-_en");
            r.id = "dan5"; CHECK(TitleImageId(ic, r, false) == "1BBBBBBBBBBBBBBBBBBBBBBBB");            // no English plate: the Japanese one
            r.id = "rookie"; CHECK(TitleImageId(ic, r, true).empty());                                    // an id that is not a file id is dropped
            r.id = "char_love"; r.chr = "Akane";
            CHECK(TitleImageId(ic, r, true) == "1CCCCCCCCCCCCCCCCCCCCCCCC" && TitleImageId(ic, r, false) == "1DDDDDDDDDDDDDDDDDDDDDDDD");
            r.chr = "Mai"; CHECK(TitleImageId(ic, r, true).empty());
            r.chr.clear(); CHECK(TitleImageId(ic, r, true).empty());                                     // no character chosen and no image of its own: text
            ic.images["char_love"].ja = "1GGGGGGGGGGGGGGGGGGGGGGGG";
            CHECK(TitleImageId(ic, r, true) == "1GGGGGGGGGGGGGGGGGGGGGGGG" && TitleImageId(ic, r, false) == "1GGGGGGGGGGGGGGGGGGGGGGGG");   // the title's own plate ("__ love")
            r.chr = "Akane"; CHECK(TitleImageId(ic, r, true) == "1CCCCCCCCCCCCCCCCCCCCCCCC");
            r.chr = "Mai";
            r = TitleRef(); r.id = "years_warrior"; r.years = 12;
            CHECK(TitleImageId(ic, r, false) == "1EEEEEEEEEEEEEEEEEEEEEEEE");
            r.years = 3; CHECK(TitleImageId(ic, r, true).empty());
            CHECK(TitleImageAddress(ic, "1BBBBBBBBBBBBBBBBBBBBBBBB") == "https://drive.usercontent.google.com/download?id=1BBBBBBBBBBBBBBBBBBBBBBBB&export=download&confirm=t");
            CHECK(TitleImageAddress(ic, "a b").empty());
            CHECK(TitleCharOk("Nayuki (Awake)") && TitleCharOk("Nayuki (Sleepy)") && TitleCharOk("Akane") && TitleCharOk(""));
            CHECK(!TitleCharOk("a\"b") && !TitleCharOk("a\\b") && !TitleCharOk("a\nb") && !TitleCharOk(std::string(65, 'a')));
            CHECK(!ImageUrlOk("https://example.com/download?id={fileId}") && !ImageUrlOk("https://drive.usercontent.google.com/download?id=x"));
            // An address on another host: all images are ignored, the names still work.
            std::string other = img; other.replace(other.find("drive.usercontent.google.com"), 28, "evil.example.com/drive.user.x");
            TitleCatalog oc;
            CHECK(ParseTitleCatalog(other, &oc) && oc.images.empty() && oc.imageUrl.empty() && oc.titles.size() == 5);
        }
    }
    CHECK(std::string(TitleEnglish("dan1")) == "1st Dan" && std::string(TitleEnglish("zzz")).empty());
    CHECK(ParseLeaderboard("[]", &rows) && rows.empty());
    CHECK(!ParseLeaderboard("{}", &rows));
    CHECK(!ParseLeaderboard("[1]", &rows));

    {
        // Images of the ranks themselves: only above 10 dan, the ja image stands in for a missing language, bad ids are dropped, no ranks = text
        const std::string head = "{\"titles\":[{\"id\":\"a\",\"name\":{\"ja\":\"a\",\"en\":\"a\"}}],";
        const std::string ranks = "\"ranks\":[{\"tier\":19,\"image\":{\"ja\":\"id_of_tier_19\"}},{\"tier\":20,\"image\":{\"ja\":\"id_of_tier_20\"}},{\"tier\":21,\"image\":{\"ja\":\"id_of_tier_21\",\"en\":\"id_of_tier_21e\"}},{\"tier\":22,\"image\":{\"ja\":\"../bad\"}},{\"tier\":\"x\"},5]";
        const std::string url = ",\"imageUrl\":\"https://drive.usercontent.google.com/download?id={fileId}\"";
        TitleCatalog rc;
        CHECK(ParseTitleCatalog(head + ranks + url + "}", &rc));
        CHECK(RankImageId(rc, 20, true) == "id_of_tier_20" && RankImageId(rc, 20, false) == "id_of_tier_20");
        CHECK(RankImageId(rc, 21, true) == "id_of_tier_21" && RankImageId(rc, 21, false) == "id_of_tier_21e");
        CHECK(RankImageId(rc, 19, true).empty() && RankImageId(rc, 22, true).empty() && RankImageId(rc, -1, true).empty());
        TitleCatalog none, noUrl;
        CHECK(ParseTitleCatalog(head + "\"x\":1" + url + "}", &none) && RankImageId(none, 20, true).empty());
        CHECK(ParseTitleCatalog(head + ranks + "}", &noUrl) && RankImageId(noUrl, 20, true).empty());
    }
    {
        // Replay list: both players' titles (optional: older servers do not send them, and a deleted player has null)
        ReplaySearch rs;
        CHECK(ParseReplaySearch("{\"total\":2,\"items\":[{\"matchId\":\"m1\",\"host\":\"a\",\"guest\":\"b\",\"hostTitle\":{\"title\":\"veteran_char\",\"titleChar\":\"Mai\",\"titleYears\":null},\"guestTitle\":null,\"games\":[{\"gameNo\":1,\"winner\":\"host\"}]},"
            "{\"matchId\":\"m2\",\"host\":\"a\",\"guest\":\"b\",\"games\":[{\"gameNo\":1,\"winner\":\"guest\"}]}]}", &rs) && rs.items.size() == 2 && rs.total == 2);
        CHECK(rs.items[0].hostTitle.id == "veteran_char" && rs.items[0].hostTitle.chr == "Mai" && rs.items[0].guestTitle.id.empty() && rs.items[1].hostTitle.id.empty());
    }

    Profile p;
    CHECK(ParseProfile("{\"id\":\"x\",\"name\":\"me\",\"placement\":false,\"placementGamesLeft\":0,\"rank\":{\"tier\":3,\"name\":\"1\xE7\xB4\x9A\",\"points\":10},\"games\":9,\"free\":{\"games\":1,\"wins\":0}}", &p));
    CHECK(p.ok && p.name == "me" && p.rank.hasRank && p.rank.points == 10 && p.rank.games == 9);
    CHECK(!ParseProfile("[]", &p));
}

static void TestUrlGuard()
{
    ServerStats s;
    CHECK(!FetchStats("http://example.invalid", &s) && !s.error.empty());          // http は拒否（通信しない）
    std::vector<LeaderRow> rows; std::string err;
    CHECK(!FetchLeaderboard("http://example.invalid", 0, &rows, &err));
    Profile p;
    CHECK(!FetchMe("https://example.invalid", "", &p) && p.error == "not registered");
    CHECK(!FetchMe("http://example.invalid", "tok", &p));
}

static void TestProfileDetail()
{
    using namespace ranked;
    ProfileDetail d;
    const char* body = "{\"name\":\"a\",\"games\":7,\"rating\":1234,"
        "\"record\":{\"ranked\":{\"wins\":3,\"losses\":2,\"draws\":1},\"free\":{\"wins\":1,\"losses\":0,\"draws\":0},\"custom\":{\"wins\":0,\"losses\":0,\"draws\":0}},"
        "\"characters\":[],\"recent\":[{\"matchId\":\"m\",\"at\":1,\"mode\":\"ranked\",\"opponent\":\"b\",\"result\":\"win\","
        "\"score\":{\"me\":2,\"opp\":1},\"ratingDelta\":12},{\"mode\":\"free\",\"opponent\":\"c\",\"result\":\"lose\",\"score\":{\"me\":0,\"opp\":2},\"ratingDelta\":null}]}";
    CHECK(ParseProfileDetail(body, &d));
    CHECK(d.ok && d.games == 7 && d.hasRating && d.rating == 1234);
    CHECK(d.rankedRecord.wins == 3 && d.rankedRecord.losses == 2 && d.rankedRecord.draws == 1 && d.freeRecord.wins == 1);
    CHECK(d.recent.size() == 2 && d.recent[0].opponent == "b" && d.recent[0].scoreMe == 2 && d.recent[0].hasDelta && d.recent[0].delta == 12);
    CHECK(d.recent[1].result == "lose" && !d.recent[1].hasDelta);
    ProfileDetail bad;
    CHECK(!ParseProfileDetail("[1,2]", &bad));
    CHECK(!ParseProfileDetail("not json", &bad));
    ProfileDetail unrated;
    CHECK(ParseProfileDetail("{\"games\":0,\"rating\":null,\"record\":{},\"recent\":[]}", &unrated) && !unrated.hasRating && unrated.recent.empty());
}

static void TestMyReplays()
{
    using namespace ranked;
    std::vector<ReplayRow> rows;
    const char* body = "[{\"matchId\":\"m1\",\"mode\":\"ranked\",\"at\":1700000000000,\"role\":\"host\",\"opponent\":\"b\",\"won\":true,"
        "\"games\":[{\"gameNo\":1,\"winner\":\"host\",\"replayId\":\"r1\",\"size\":10,\"video\":true},{\"gameNo\":2,\"winner\":\"guest\",\"replayId\":null,\"size\":null,\"video\":false}]},"
        "{\"matchId\":\"m2\",\"mode\":\"free\",\"at\":1,\"role\":\"guest\",\"opponent\":\"c\",\"won\":null,\"games\":[]}]";
    CHECK(ParseMyReplays(body, &rows));
    CHECK(rows.size() == 2);
    CHECK(rows[0].mode == "ranked" && rows[0].opponent == "b" && rows[0].result == 1 && rows[0].games == 2 && rows[0].replays == 1 && rows[0].videos == 1);
    CHECK(rows[1].result == -1 && rows[1].games == 0);
    std::vector<ReplayRow> bad;
    CHECK(!ParseMyReplays("{}", &bad));
    CHECK(ParseMyReplays("[]", &bad) && bad.empty());
}

static void TestConfig()
{
    // 一時フォルダに、Concerto 版と同じ形のファイルを作って読む
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"ranked_cfg_test_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    auto write = [&](const wchar_t* name, const std::string& text) {
        const HANDLE h = CreateFileW((dir + L"\\" + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD n = 0; WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &n, nullptr); CloseHandle(h);
    };
    write(L"config.json", "{\"server_url\":\"https://prod.example/\",\"player_name\":\"\xE3\x83\x86\",\"token\":\"tok_abc-1.2\",\"upload_replays\":true}");
    write(L"config_dev.json", "{\"server_url\":\"http://127.0.0.1:28080\",\"player_name\":\"\",\"token\":\"\"}");
    RankConfig c;
    CHECK(LoadRankConfig(&c, false, dir) && c.loaded && c.serverUrl == "https://prod.example" && c.registered() && c.token == "tok_abc-1.2");
    CHECK(c.uploadReplays && c.autoAccept);                                    // 初期値は、Concerto 版の設定（config.json）から。auto_accept が書いていなければ、承諾する（既定は ON）
    write(L"config.json", "{\"server_url\":\"https://prod.example/\",\"player_name\":\"x\",\"token\":\"t\",\"auto_accept\":false}");
    CHECK(LoadRankConfig(&c, false, dir) && c.autoAccept);                     // ランチャーは、選んでいなくても false を書く。引き継ぐと、Tab を押すまで承諾されず、時間切れになる: 見ない
    write(L"config.json", "{\"server_url\":\"https://prod.example/\",\"player_name\":\"\xE3\x83\x86\",\"token\":\"tok_abc-1.2\",\"upload_replays\":true}");
    CHECK(LoadRankConfig(&c, true, dir) && c.loaded && !c.registered());
    // mod 版だけの設定（config.json には書かない）
    {
        bool aa = false, ur = false;
        CHECK(!LoadModSettings(&aa, &ur, false, dir));                          // ファイルが無い
        CHECK(SaveModSettings(true, false, false, dir));
        CHECK(LoadModSettings(&aa, &ur, false, dir) && aa && !ur);
        CHECK(SaveModSettings(false, true, true, dir));                         // 開発用は、別のファイル
        CHECK(LoadModSettings(&aa, &ur, true, dir) && !aa && ur);
        CHECK(LoadModSettings(&aa, &ur, false, dir) && aa && !ur);              // 本番用は、変わらない
        CHECK(LoadRankConfig(&c, false, dir) && c.token == "tok_abc-1.2");      // config.json は、そのまま
        // 0.1.38 までに保存された「確認する」（印なし）は、一度だけ、自動承諾に戻す。ほかの設定は変えない
        const auto text = [&](const wchar_t* name) {
            std::string t; FILE* f = _wfopen((dir + L"\\" + name).c_str(), L"rb");
            if (f != nullptr) { char b[512]; const size_t n = std::fread(b, 1, sizeof(b), f); t.assign(b, n); std::fclose(f); }
            return t;
        };
        const auto marked = [&](const wchar_t* name) { return text(name).find("\"settings_version\":2") != std::string::npos; };
        for (int d = 0; d < 2; ++d)   // 本番用と開発用
        {
            const bool dev = d == 1;
            const wchar_t* const name = dev ? L"mod_settings_dev.json" : L"mod_settings.json";
            ModSettingsMigration mg = ModSettingsMigration::None;
            std::string ck;
            write(name, "{\"auto_accept\":false,\"upload_replays\":true,\"character\":\"akane\"}\n");
            CHECK(LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && aa && ur && ck == "akane" && mg == ModSettingsMigration::Reset);
            CHECK(marked(name));
            aa = false; ur = false; ck.clear();
            CHECK(LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && aa && ur && ck == "akane" && mg == ModSettingsMigration::None);
            CHECK(SaveModSettings(false, ur, dev, dir, ck) && marked(name));        // そのあと、本人が ON にした「確認する」は残る
            CHECK(LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && !aa && ur && ck == "akane" && mg == ModSettingsMigration::None);
            write(name, "{\"auto_accept\":true,\"upload_replays\":false,\"character\":\"none\"}\n");
            CHECK(LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && aa && !ur && ck == "none" && mg == ModSettingsMigration::Marked && marked(name));
            // 保存できない（読み取り専用）: この回は自動承諾。ファイルはそのままで、次の起動で、もう一度試す
            const std::string old = "{\"auto_accept\":false,\"upload_replays\":true}\n";
            write(name, old.c_str());
            const std::wstring full = dir + L"\\" + name;
            SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_READONLY);
            CHECK(LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && aa && ur && mg == ModSettingsMigration::SaveFailed);
            CHECK(text(name) == old && GetFileAttributesW((full + L".tmp").c_str()) == INVALID_FILE_ATTRIBUTES);
            SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
            CHECK(LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && aa && ur && mg == ModSettingsMigration::Reset && marked(name));
            write(name, "{broken");
            aa = false;
            CHECK(!LoadModSettings(&aa, &ur, dev, dir, &ck, &mg) && !aa && text(name) == "{broken");   // 壊れたファイルは、いままでどおり、触らない
        }
        // 対戦のあと、元のトレーニングに戻る: 書いていないファイル（いままでの版）は ON。OFF は残り、ほかの設定と混ざらない
        {
            ModSettingsMigration mg = ModSettingsMigration::None;
            std::string ck;
            bool rt = false;
            write(L"mod_settings.json", "{\"settings_version\":2,\"auto_accept\":false,\"upload_replays\":true,\"character\":\"akane\"}\n");
            CHECK(LoadModSettings(&aa, &ur, false, dir, &ck, &mg, &rt) && rt && !aa && ur && ck == "akane");
            CHECK(SaveModSettings(false, true, false, dir, "akane", false));
            rt = true;
            CHECK(LoadModSettings(&aa, &ur, false, dir, &ck, &mg, &rt) && !rt && !aa && ur && ck == "akane" && mg == ModSettingsMigration::None);
            CHECK(SaveModSettings(true, false, false, dir, "none", true));
            CHECK(LoadModSettings(&aa, &ur, false, dir, &ck, &mg, &rt) && rt && aa && !ur && ck == "none");
            write(L"mod_settings.json", "{\"auto_accept\":true,\"upload_replays\":false,\"return_training\":false}\n");   // 印を付け直すときも、消さない
            CHECK(LoadModSettings(&aa, &ur, false, dir, &ck, &mg, &rt) && !rt && mg == ModSettingsMigration::Marked);
            rt = true;
            CHECK(LoadModSettings(&aa, &ur, false, dir, &ck, &mg, &rt) && !rt);
        }
        DeleteFileW((dir + L"\\mod_settings.json").c_str());
        DeleteFileW((dir + L"\\mod_settings_dev.json").c_str());
    }
    CHECK(!LoadRankConfig(&c, false, dir + L"_none") && !c.loaded);
    write(L"config.json", "{broken");
    CHECK(!LoadRankConfig(&c, false, dir) && !c.loaded);
    DeleteFileW((dir + L"\\config.json").c_str());
    DeleteFileW((dir + L"\\config_dev.json").c_str());
    RemoveDirectoryW(dir.c_str());
}

static void TestWebSocket()
{
    using namespace ranked;
    // RFC 6455 section 1.3 / 5.7 の例
    CHECK(WebSocketAcceptKey("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    const uint8_t mask[4] = {0x37, 0xfa, 0x21, 0x3d};
    const std::string masked = BuildClientFrame(0x1, "Hello", mask);
    const unsigned char expectMasked[] = {0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58};
    CHECK(masked.size() == sizeof(expectMasked) && std::memcmp(masked.data(), expectMasked, sizeof(expectMasked)) == 0);
    // 126 バイト以上は、2 バイトの長さ
    const std::string big(300, 'x');
    const std::string bigFrame = BuildClientFrame(0x1, big, mask);
    CHECK(static_cast<uint8_t>(bigFrame[1]) == (0x80 | 126) && static_cast<uint8_t>(bigFrame[2]) == 0x01 && static_cast<uint8_t>(bigFrame[3]) == 0x2C);
    CHECK(bigFrame.size() == 4 + 4 + 300);

    // サーバーから来る枠（マスクなし）。2回に分けて届いても、組み立てられる
    WsFrameParser p;
    WsFrame f;
    const unsigned char hello[] = {0x81, 0x05, 0x48, 0x65, 0x6c, 0x6c, 0x6f};
    p.Feed(hello, 3);
    CHECK(!p.Next(&f));
    p.Feed(hello + 3, sizeof(hello) - 3);
    CHECK(p.Next(&f) && f.opcode == 0x1 && f.fin && f.payload == "Hello");
    CHECK(!p.Next(&f));
    // 続けて2枠
    std::string two;
    two.append(reinterpret_cast<const char*>(hello), sizeof(hello));
    const unsigned char ping[] = {0x89, 0x00};
    two.append(reinterpret_cast<const char*>(ping), sizeof(ping));
    p.Feed(reinterpret_cast<const uint8_t*>(two.data()), two.size());
    CHECK(p.Next(&f) && f.payload == "Hello");
    CHECK(p.Next(&f) && f.opcode == 0x9 && f.payload.empty());
    // 126 の長さ
    std::string longFrame;
    longFrame.push_back(static_cast<char>(0x81)); longFrame.push_back(126); longFrame.push_back(0x01); longFrame.push_back(0x2C);
    longFrame += std::string(300, 'y');
    p.Feed(reinterpret_cast<const uint8_t*>(longFrame.data()), longFrame.size());
    CHECK(p.Next(&f) && f.payload.size() == 300 && !p.failed());
    // サーバーの枠にマスクが付いていたら、プロトコル違反
    WsFrameParser bad1;
    const unsigned char masked1[] = {0x81, 0x85, 1, 2, 3, 4, 0, 0, 0, 0, 0};
    bad1.Feed(masked1, sizeof(masked1));
    CHECK(!bad1.Next(&f) && bad1.failed());
    // 予約ビット
    WsFrameParser bad2;
    const unsigned char rsv[] = {0xC1, 0x00};
    bad2.Feed(rsv, sizeof(rsv));
    CHECK(!bad2.Next(&f) && bad2.failed());
    // 大きすぎる枠は、受け取らない（メモリを守る）
    WsFrameParser bad3;
    const unsigned char huge[] = {0x81, 127, 0, 0, 0, 0, 0, 0x10, 0x00, 0x00};   // 1 MiB
    bad3.Feed(huge, sizeof(huge));
    CHECK(!bad3.Next(&f) && bad3.failed());

    // 平文は、手元（ループバック）以外には、つながない
    netplay::tls::SecureSocket sock;
    std::string err;
    CHECK(!sock.Connect("example.com", "80", false, 1000, &err) && err.find("loopback") != std::string::npos);
    // 不正なトークン・URL は、始める前に断る
    RankClient c;
    CHECK(!c.Start("https://example.com", "bad token!"));
    CHECK(!c.Start("ftp://example.com", "tok"));
}

// 接続の要求に、版と経路（ver / src）が付くこと。手元（ループバック）の受け口で、最初の行を読む
static void TestWsRequestCarriesVersion()
{
    using namespace ranked;
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = 0; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    CHECK(bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(ls, 1) == 0);
    int alen = sizeof(a); getsockname(ls, reinterpret_cast<sockaddr*>(&a), &alen);
    const int port = ntohs(a.sin_port);
    RankClient c;
    CHECK(c.Start("http://127.0.0.1:" + std::to_string(port), "tok123"));
    fd_set rd; FD_ZERO(&rd); FD_SET(ls, &rd);
    timeval tv{5, 0};
    std::string req;
    if (select(0, &rd, nullptr, nullptr, &tv) > 0)
    {
        SOCKET cs = accept(ls, nullptr, nullptr);
        char buf[2048]; const int n = recv(cs, buf, sizeof(buf) - 1, 0);
        if (n > 0) { req.assign(buf, static_cast<size_t>(n)); }
        closesocket(cs);
    }
    c.Stop();
    closesocket(ls);
    const std::string want = std::string("GET /ws?token=tok123&ver=") + netplay::build_info::kVersion + "&src=mod HTTP/1.1";
    if (req.compare(0, want.size(), want) != 0) { std::printf("ws request was: %.80s\n", req.c_str()); }
    CHECK(req.compare(0, want.size(), want) == 0);
}

static void TestFriendsParse()
{
    using namespace ranked;
    const std::string body = R"({"friends":[
        {"id":"aaaa-1","name":"A","rank":{"tier":10,"name":"5dan","points":12},"title":"t1","titleChar":"Ayu","titleYears":3,"presence":"online","since":1000},
        {"id":"bad id!","name":"X","rank":null,"presence":"offline","since":1},
        {"id":"bbbb-2","name":"B","rank":null,"title":null,"presence":"something-very-long-that-is-not-a-state","since":2}],
        "incoming":[{"id":"cccc-3","name":"C","rank":null,"at":30}],"outgoing":[{"id":"dddd-4","name":"D","rank":null,"at":40}],
        "limits":{"friends":150,"outgoing":20}})";
    FriendList f;
    CHECK(ParseFriends(body, &f));
    CHECK(f.friends.size() == 2 && f.incoming.size() == 1 && f.outgoing.size() == 1);
    if (f.friends.size() == 2 && f.incoming.size() == 1)
    {
        CHECK(f.friends[0].id == "aaaa-1" && f.friends[0].name == "A" && f.friends[0].presence == "online" && f.friends[0].at == 1000);
        CHECK(f.friends[0].rank.hasRank && f.friends[0].rank.tier == 10 && f.friends[0].rank.tierName == "5dan" && f.friends[0].rank.points == 12);
        CHECK(f.friends[0].title.id == "t1" && f.friends[0].title.chr == "Ayu" && f.friends[0].title.years == 3);
        CHECK(!f.friends[1].rank.hasRank && f.friends[1].title.id.empty() && f.friends[1].presence.empty());
        CHECK(f.incoming[0].id == "cccc-3" && f.incoming[0].at == 30);
    }
    CHECK(f.maxFriends == 150 && f.maxOutgoing == 20);
    CHECK(!ParseFriends("[]", &f) && !ParseFriends("{\"friends\":{}}", &f) && !ParseFriends("nope", &f));

    std::vector<Person> b;
    CHECK(ParseBlocks(R"({"blocks":[{"id":"eeee-5","name":"E","rank":null,"at":5}]})", &b) && b.size() == 1 && b[0].id == "eeee-5" && b[0].at == 5);
    CHECK(!ParseBlocks("{}", &b));
}

static void TestFriendsRules()
{
    using namespace ranked;
    FriendList f; std::vector<Person> blocks;
    auto person = [](const char* id) { Person p; p.id = id; return p; };
    f.friends.push_back(person("f")); f.incoming.push_back(person("i")); f.outgoing.push_back(person("o")); blocks.push_back(person("b"));
    CHECK(RelationOf(f, blocks, "f") == Relation::Friend);
    CHECK(RelationOf(f, blocks, "i") == Relation::Incoming);
    CHECK(RelationOf(f, blocks, "o") == Relation::Outgoing);
    CHECK(RelationOf(f, blocks, "b") == Relation::Blocked);
    CHECK(RelationOf(f, blocks, "zz") == Relation::None && RelationOf(f, blocks, "") == Relation::None);

    using A = FriendAction;
    CHECK((ActionsFor(Relation::None) == std::vector<A>{A::Request, A::Block}));
    CHECK((ActionsFor(Relation::Friend) == std::vector<A>{A::Remove, A::Block}));
    CHECK((ActionsFor(Relation::Incoming) == std::vector<A>{A::Accept, A::Reject, A::Block}));
    CHECK((ActionsFor(Relation::Outgoing) == std::vector<A>{A::Cancel, A::Block}));
    CHECK((ActionsFor(Relation::Blocked) == std::vector<A>{A::Unblock}));

    CHECK(std::string(FriendErrorText("request_limit")) == "Too many requests are waiting for an answer");
    CHECK(std::string(FriendErrorText("friend_limit")) == "The friend list is full");
    CHECK(std::string(FriendErrorText("blocked")) == "Unblock this player first");
    CHECK(std::string(FriendErrorText("not_found")) == "Player not found");
    CHECK(std::string(FriendErrorText("")) == "Could not update. Try again later");

    // the entry is shown only when the server has the API: 404 = no, 200 = yes, anything else keeps what was known
    CHECK(NextSupport(FriendSupport::Unknown, 200) == FriendSupport::Yes);
    CHECK(NextSupport(FriendSupport::Yes, 404) == FriendSupport::No);
    CHECK(NextSupport(FriendSupport::Yes, 0) == FriendSupport::Yes);
    CHECK(NextSupport(FriendSupport::Unknown, 500) == FriendSupport::Unknown);
}

// Answers one request on a loopback port and returns what was sent.
static std::string ServeOnce(const std::string& response, const std::function<void(const std::string&)>& call)
{
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = 0; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)); listen(ls, 1);
    int alen = sizeof(a); getsockname(ls, reinterpret_cast<sockaddr*>(&a), &alen);
    std::string req;
    std::thread server([&]() {
        fd_set rd; FD_ZERO(&rd); FD_SET(ls, &rd);
        timeval tv{5, 0};
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) { return; }
        SOCKET cs = accept(ls, nullptr, nullptr);
        char buf[2048]; const int n = recv(cs, buf, sizeof(buf), 0);
        if (n > 0) { req.assign(buf, static_cast<size_t>(n)); }
        send(cs, response.data(), static_cast<int>(response.size()), 0);
        shutdown(cs, SD_SEND); closesocket(cs);
    });
    call("http://127.0.0.1:" + std::to_string(ntohs(a.sin_port)));
    server.join();
    closesocket(ls);
    return req;
}

static void TestFriendsRequests()
{
    using namespace ranked;
    ApiResult r;
    std::string req = ServeOnce("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n{\"state\":\"friends\"}", [&](const std::string& url) { r = PutFriend(url, "tok", "aaaa-1"); });
    CHECK(req.compare(0, 36, "PUT /me/friends/aaaa-1 HTTP/1.1\r\nHos") == 0);
    CHECK(req.find("Authorization: Bearer tok\r\n") != std::string::npos);
    CHECK(r.ok && r.status == 200 && r.state == "friends");

    req = ServeOnce("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n{\"error\":\"request_limit\",\"message\":\"m\"}", [&](const std::string& url) { r = PutFriend(url, "tok", "aaaa-1"); });
    CHECK(!r.ok && r.status == 400 && r.code == "request_limit");

    req = ServeOnce("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n{\"ok\":true}", [&](const std::string& url) { r = DeleteBlock(url, "tok", "bbbb-2"); });
    CHECK(req.compare(0, 33, "DELETE /me/blocks/bbbb-2 HTTP/1.1") == 0 && r.ok);

    FriendList f; int status = 0;
    req = ServeOnce("HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n{\"error\":\"not_found\"}", [&](const std::string& url) { CHECK(!FetchFriends(url, "tok", &f, &status)); });
    CHECK(req.compare(0, 24, "GET /me/friends HTTP/1.1") == 0 && status == 404);

    // nothing is sent for an id that is not an id, or without a token
    CHECK(!PutBlock("http://127.0.0.1:1", "tok", "../x").ok && PutBlock("http://127.0.0.1:1", "tok", "../x").status == 0);
    CHECK(!DeleteFriend("http://127.0.0.1:1", "", "aaaa-1").ok);
}

static void TestFriendsChanged()
{
    using namespace ranked;
    Session s;
    CHECK(!s.TakeFriendsChanged());
    s.OnConnected();
    s.OnMessage("{\"type\":\"friends.changed\"}", 1);
    CHECK(s.TakeFriendsChanged());
    CHECK(!s.TakeFriendsChanged());
}

void TestFriendNote()
{
    using namespace ranked;
    CHECK(std::string(FriendNoteKey(true, "x", true, true)) == "...");
    CHECK(std::string(FriendNoteKey(false, "x", true, true)) == "x");
    // the lists on screen are old: say that the reload failed
    CHECK(std::string(FriendNoteKey(false, "", true, true)) == "Could not load the list");
    CHECK(std::string(FriendNoteKey(false, "", true, false)).empty());   // nothing shown yet: the empty text already says it
    CHECK(std::string(FriendNoteKey(false, "", false, true)).empty());
}

static void TestFriendScreen()
{
    using namespace ranked;
    using K = FriendKey; using C = FriendCommand; using A = FriendAction;
    FriendList f; std::vector<Person> blocks;
    auto person = [](const char* id) { Person p; p.id = id; return p; };
    f.friends = {person("f1"), person("f2")}; f.incoming = {person("i1")};
    CHECK((RowActions(FriendSection::Friends) == std::vector<A>{A::Remove}));
    CHECK((RowActions(FriendSection::Incoming) == std::vector<A>{A::Accept, A::Reject}));
    CHECK((RowActions(FriendSection::Outgoing) == std::vector<A>{A::Cancel}));
    CHECK((RowActions(FriendSection::Blocked) == std::vector<A>{A::Unblock}));

    FriendCursor c;   // first row, on the name: Enter opens the profile, never a button
    C cmd = FriendScreenKey(c, K::Ok, f, blocks);
    CHECK(cmd.kind == C::OpenProfile && cmd.id == "f1");
    CHECK(FriendScreenKey(c, K::Right, f, blocks).kind == C::None && c.col == 1);
    FriendScreenKey(c, K::Right, f, blocks); CHECK(c.col == 1);   // no further than the last button
    cmd = FriendScreenKey(c, K::Ok, f, blocks);
    CHECK(cmd.kind == C::Act && cmd.action == A::Remove && cmd.id == "f1");
    FriendScreenKey(c, K::Down, f, blocks); CHECK(c.row == 1 && c.col == 0);
    CHECK(FriendScreenKey(c, K::Down, f, blocks).kind == C::ToBack && c.row == 1);
    FriendScreenKey(c, K::Up, f, blocks); FriendScreenKey(c, K::Up, f, blocks); CHECK(c.onHeads);
    FriendScreenKey(c, K::Right, f, blocks); CHECK(c.section == 1 && c.row == 0);
    FriendScreenKey(c, K::Down, f, blocks); CHECK(!c.onHeads);
    FriendScreenKey(c, K::Right, f, blocks); FriendScreenKey(c, K::Right, f, blocks);
    cmd = FriendScreenKey(c, K::Ok, f, blocks);
    CHECK(cmd.kind == C::Act && cmd.action == A::Reject && cmd.id == "i1");
    // an empty section: the cursor stays on the headings, Down goes to Back
    c = FriendCursor(); c.onHeads = true; c.section = 3;
    CHECK(FriendScreenKey(c, K::Down, f, blocks).kind == C::ToBack && c.onHeads);
    CHECK(FriendScreenKey(c, K::Ok, f, blocks).kind == C::None);
    FriendScreenKey(c, K::Right, f, blocks); CHECK(c.section == 0);   // wraps
    FriendScreenKey(c, K::Left, f, blocks); CHECK(c.section == 3);
    // the list shrank under the cursor (after an action): stays in range
    c = FriendCursor(); c.row = 5; c.col = 1; ClampCursor(c, f, blocks); CHECK(c.row == 1);
    f.friends.clear(); ClampCursor(c, f, blocks); CHECK(c.onHeads && c.row == 0 && c.col == 0);
}

// プロフィール: 小さい画面でも、名前・称号・ID・戦績の行が重ならない。下の行も、ボタンや「最近の対戦」の場所にはみ出さない
static void TestProfileLayout()
{
    using namespace ranked;
    const float base = 22.0f;
    for (const float H : {480.0f, 600.0f, 720.0f, 768.0f, 960.0f, 1080.0f, 1440.0f})
    for (const BannerTitle t : {BannerTitle::None, BannerTitle::Text, BannerTitle::Plate})
    for (const bool own : {false, true})
    for (const bool rows : {false, true})
    {
        if (rows && (!own || t != BannerTitle::None)) { continue; }   // 称号の行は、自分だけ。そのときは、箱の中には出さない
        BannerSizes s;
        s.H = H; s.base = base; s.titleRows = rows; s.title = t;
        s.name = base * 1.35f; s.titleText = t == BannerTitle::Text ? base * 0.8f : 0.0f; s.stats = base * 0.85f; s.userId = own ? base * 0.74f : 0.0f;
        const BannerLayout b = LayoutBanner(s);
        const ProfileSpacing g = SpacingBelow(s, b);
        float y = b.nameY + s.name;
        bool ok = b.nameY >= 4.0f;
        if (t != BannerTitle::None) { ok = ok && b.titleY >= y + 2.0f; y = b.titleY + b.titleH; }
        if (own) { ok = ok && b.idY >= y + 2.0f; y = b.idY + s.userId; }
        ok = ok && b.statsY >= y + 2.0f && b.statsY + s.stats <= b.height - 4.0f;
        if (!ok) { std::printf("  H=%.0f title=%d own=%d rows=%d height=%.1f\n", H, static_cast<int>(t), own, rows, b.height); }
        CHECK(ok);
        // 大きい画面の見た目は、これまでのまま
        const float before = (own ? H * 0.02f : 0.0f) + (rows ? H * 0.125f : t == BannerTitle::None ? H * 0.12f : H * 0.165f) + (t == BannerTitle::Plate ? base * 0.6f : 0.0f);
        if (H >= 960.0f) { CHECK(b.height == before && g.linePitch == 1.25f && g.afterBanner == H * 0.014f); }
        CHECK(b.height >= before);
        // 下: キャラ → 戦績 3 行 → 最近の対戦の見出しと 1 行。相手のプロフィールでは、ボタン（H の 0.815）より上
        y = H * 0.03f + base * 1.4f + 8.0f + H * (rows ? 0.018f : 0.025f) + b.height + g.afterBanner;
        if (rows) { y += H * 0.078f + H * 0.006f + H * 0.004f; }
        const float R = g.donutR, R0 = H * 0.058f, chr = base * 0.82f + 2.0f + base * 1.1f + 6.0f, blockTop = y;
        y += (chr > R * 2.0f + 10.0f ? chr : R * 2.0f + 10.0f) + g.section;
        if (H >= 960.0f) { CHECK(R == R0); }
        CHECK(blockTop + 4.0f + 3.0f * base + 2.0f * 3.0f <= y + base * 0.85f + 3.0f);   // 使用キャラの上位 3 人が、「戦績」の下の線にかからない
        y += base * 0.85f + 7.0f + 3.0f * base * 0.92f * g.linePitch + g.section;
        // 箱が伸びても、下の行は、これまでの場所から動かない（最近の対戦の行数が減らない）
        const float old = H * 0.03f + base * 1.4f + 8.0f + H * (rows ? 0.018f : 0.025f) + before + H * 0.014f + (rows ? H * 0.078f + H * 0.006f + H * 0.004f : 0.0f)
            + (chr > R0 * 2.0f + 10.0f ? chr : R0 * 2.0f + 10.0f) + H * (rows ? 0.004f : 0.008f) * 2.0f + base * 0.85f + 7.0f + 3.0f * base * 0.92f * 1.25f;
        if (y > old + 0.5f) { std::printf("  moved down H=%.0f title=%d own=%d rows=%d by %.1f\n", H, static_cast<int>(t), own, rows, y - old); }
        CHECK(y <= old + 0.5f);
        const bool recentShown = y < H * 0.76f;
        const float end = y + base * 0.85f + 7.0f + base * 0.88f;
        if (!(recentShown && end <= H * (own ? 0.86f : 0.813f))) { std::printf("  below H=%.0f title=%d own=%d rows=%d: record ends %.1f, first recent ends %.1f\n", H, static_cast<int>(t), own, rows, y, end); }
        CHECK(recentShown && end <= H * (own ? 0.86f : 0.813f));
    }
}

static void TestProfileBar()
{
    using namespace ranked;
    using K = FriendKey; using C = FriendCommand; using A = FriendAction;
    ProfileBar b;
    CHECK(!b.focused && !b.confirm);
    b.focused = true;
    C cmd = ProfileBarKey(b, K::Ok, Relation::None);               // a friend request asks first too, on "cancel"
    CHECK(cmd.kind == C::None && b.confirm && !b.confirmYes && b.asking == A::Request);
    cmd = ProfileBarKey(b, K::Ok, Relation::None);
    CHECK(cmd.kind == C::None && !b.confirm);
    ProfileBarKey(b, K::Ok, Relation::None); ProfileBarKey(b, K::Left, Relation::None); CHECK(b.confirmYes);
    cmd = ProfileBarKey(b, K::Ok, Relation::None);
    CHECK(cmd.kind == C::Act && cmd.action == A::Request && !b.confirm);
    // the relation changed while the question was open (their request arrived): the old answer does nothing
    ProfileBarKey(b, K::Ok, Relation::None); ProfileBarKey(b, K::Right, Relation::None);
    cmd = ProfileBarKey(b, K::Ok, Relation::Incoming);
    CHECK(cmd.kind == C::None && !b.confirm && !b.confirmYes);
    b.sel = 0; cmd = ProfileBarKey(b, K::Ok, Relation::Incoming);  // accepting needs no question
    CHECK(cmd.kind == C::Act && cmd.action == A::Accept && !b.confirm);
    ProfileBarKey(b, K::Right, Relation::None); CHECK(b.sel == 1);
    cmd = ProfileBarKey(b, K::Ok, Relation::None);                 // Block asks first, on "cancel"
    CHECK(cmd.kind == C::None && b.confirm && !b.confirmYes && b.asking == A::Block);
    cmd = ProfileBarKey(b, K::Ok, Relation::None);
    CHECK(cmd.kind == C::None && !b.confirm);
    ProfileBarKey(b, K::Ok, Relation::None); ProfileBarKey(b, K::Left, Relation::None); CHECK(b.confirmYes);
    cmd = ProfileBarKey(b, K::Ok, Relation::None);
    CHECK(cmd.kind == C::Act && cmd.action == A::Block && !b.confirm);
    CHECK(ProfileBarKey(b, K::Down, Relation::None).kind == C::ToBack && !b.focused);
    b.focused = true; b.sel = 2; cmd = ProfileBarKey(b, K::Ok, Relation::Blocked);   // fewer buttons than before
    CHECK(cmd.kind == C::Act && cmd.action == A::Unblock && b.sel == 0);

    // the headings are names only: no counts (new requests are shown by the red badge)
    CHECK(std::string(SectionLabel(0)) == "Friends" && std::string(SectionLabel(1)) == "Requests");
    CHECK(std::string(SectionLabel(2)) == "Pending" && std::string(SectionLabel(3)) == "Blocked");
    CHECK(std::string(ActionLabel(A::Request, false)) == "Send friend request");
    CHECK(std::string(ActionLabel(A::Remove, false)) == "Remove friend");
    CHECK(std::string(ActionLabel(A::Remove, true)) == "Remove");
    CHECK(std::string(ActionLabel(A::Cancel, true)) == "Cancel request");
}

static void TestRecentOpponentId()
{
    using namespace ranked;
    ProfileDetail d;
    CHECK(ParseProfileDetail(R"({"recent":[{"mode":"ranked","opponent":"A","opponentId":"aaaa-1","result":"win","score":{"me":2,"opp":0}},{"mode":"free","opponent":"B","opponentId":"../x","result":"lose","score":{"me":0,"opp":2}}]})", &d));
    CHECK(d.recent.size() == 2);
    if (d.recent.size() == 2) { CHECK(d.recent[0].opponentId == "aaaa-1" && d.recent[1].opponentId.empty()); }
}

static bool Has(const std::vector<std::string>& v, const char* needle)
{
    for (const std::string& m : v) { if (m.find(needle) != std::string::npos) { return true; } }
    return false;
}

static void TestSession()
{
    using namespace ranked;
    Session s;
    CHECK(!s.Search("ranked", 0));                       // つながる前は、探せない
    s.OnConnecting();
    CHECK(s.View(0).phase == SessionPhase::Connecting && !s.Search("ranked", 0));
    s.OnConnected();
    CHECK(s.View(0).phase == SessionPhase::Connected);
    CHECK(!s.Search("bogus", 0));
    CHECK(s.Search("ranked", 1000));
    auto out = s.TakeOutbox();
    CHECK(out.size() == 1 && out[0] == "{\"type\":\"queue.join\",\"mode\":\"ranked\",\"replayConsent\":false}");
    CHECK(s.TakeOutbox().empty());
    CHECK(s.View(13500).phase == SessionPhase::Queued && s.View(13500).queuedSeconds == 12);
    CHECK(!s.Search("free", 2000));                       // 探している間は、重ねて探せない

    // 両方 ON（ランクとフリーを、同時に探す）
    {
        Session b; b.OnConnecting(); b.OnConnected();
        CHECK(b.Search("both", 0));
        auto o = b.TakeOutbox();
        CHECK(o.size() == 1 && o[0] == "{\"type\":\"queue.join\",\"mode\":\"both\",\"replayConsent\":false}");
        CHECK(b.View(0).searchMode == "both");
    }

    // リプレイ送信に同意している: queue.join で申告する（両者が同意した試合だけ、サーバーに残る）
    {
        Session c; c.OnConnecting(); c.OnConnected();
        c.SetReplayConsent(true);
        CHECK(c.Search("ranked", 0));
        auto o = c.TakeOutbox();
        CHECK(o.size() == 1 && o[0] == "{\"type\":\"queue.join\",\"mode\":\"ranked\",\"replayConsent\":true}");
    }

    // 成立
    const char* found = "{\"type\":\"match.found\",\"matchId\":\"m-1\",\"role\":\"host\",\"mode\":\"ranked\",\"replayBoth\":true,"
                        "\"opponent\":{\"name\":\"\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\",\"rank\":\"2\xE7\xB4\x9A\"},\"acceptWithinMs\":20000}";
    s.OnMessage(found, 5000);
    SessionView v = s.View(5000);
    CHECK(v.phase == SessionPhase::Found && v.offer.matchId == "m-1" && v.offer.role == "host" && v.offer.replayBoth);
    CHECK(v.offer.opponentName == "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88" && v.offer.opponentRank == "2\xE7\xB4\x9A");
    CHECK(v.acceptSecondsLeft == 20 && s.View(10000).acceptSecondsLeft == 15 && s.View(30000).acceptSecondsLeft == 0);
    CHECK(s.TakeAlert() && !s.TakeAlert());               // 通知音は、1回だけ
    // 承諾
    CHECK(s.Accept());
    out = s.TakeOutbox();
    CHECK(out.size() == 1 && out[0] == "{\"type\":\"match.accept\",\"matchId\":\"m-1\"}");
    CHECK(s.View(6000).phase == SessionPhase::Accepted && !s.Accept());
    // 開始（段階3 は、まだ接続しないので、丁寧に取りやめる）
    s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m-1\",\"role\":\"host\"}", 7000);
    out = s.TakeOutbox();
    CHECK(Has(out, "match.abort") && Has(out, "\"reason\":\"quit\"") && Has(out, "m-1"));
    CHECK(s.View(7000).phase == SessionPhase::Connected && s.View(7000).matchReady);
    s.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"m-1\",\"reason\":\"opponent_disconnected\"}", 7100);   // 取りやめた試合の知らせ
    CHECK(s.View(7100).notice == "MATCH READY (NOT CONNECTED YET)");

    // 相手の辞退
    CHECK(s.Search("free", 8000));
    s.TakeOutbox();
    s.OnMessage(found, 9000);
    s.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"m-1\",\"reason\":\"opponent_declined\"}", 9500);
    CHECK(s.View(9500).phase == SessionPhase::Connected && s.View(9500).notice == "OPPONENT DECLINED");
    // 相手のせいで消えた成立の知らせは、すぐに探し直しても、4 秒は残す（探し直しと同時に消えて、読めなかった）
    CHECK(s.View(9500).carriedNotice.empty());   // まだ探し直していない: notice のほうで出る
    CHECK(s.Search("free", 9510));
    s.TakeOutbox();
    CHECK(s.View(9520).phase == SessionPhase::Queued && s.View(9520).carriedNotice == "OPPONENT DECLINED" && s.View(9520).notice.empty());
    CHECK(s.View(13499).carriedNotice == "OPPONENT DECLINED" && s.View(13500).carriedNotice.empty());
    s.OnMessage(found, 9550);
    CHECK(s.View(9560).carriedNotice.empty());   // 次の成立が来たら、出さない
    s.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"m-1\",\"reason\":\"opponent_timeout\"}", 9570);
    CHECK(s.Search("free", 9575) && s.View(9580).carriedNotice == "OPPONENT DID NOT ANSWER");
    CHECK(s.Cancel());
    CHECK(s.Search("free", 9585) && s.View(9590).carriedNotice.empty());   // 自分で探索をやめたら、残さない
    CHECK(s.Cancel());
    s.TakeOutbox();
    // 答えないまま期限が切れた（サーバーは、辞退と同じ 'declined' を送る）
    CHECK(s.Search("ranked", 9600));
    s.TakeOutbox();
    s.OnMessage(found, 9700);
    s.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"m-1\",\"reason\":\"declined\"}", 9800);
    CHECK(s.View(9800).phase == SessionPhase::Connected && s.View(9800).notice == "TIMED OUT");
    CHECK(s.Search("ranked", 9810) && s.View(9820).carriedNotice.empty());   // 自分の側の理由は、持ち越さない
    CHECK(s.Cancel());
    s.TakeOutbox();
    // 自分の辞退
    CHECK(s.Search("ranked", 10000));
    s.TakeOutbox();
    s.OnMessage(found, 10500);
    CHECK(s.Decline());
    out = s.TakeOutbox();
    CHECK(out.size() == 1 && Has(out, "match.decline") && s.View(10600).phase == SessionPhase::Connected);
    // 取り消し
    CHECK(s.Search("ranked", 11000) && s.Cancel());
    out = s.TakeOutbox();
    CHECK(Has(out, "queue.join") && Has(out, "queue.leave") && s.View(11100).phase == SessionPhase::Connected);
    CHECK(!s.Cancel());
    // サーバーが断った（ペナルティ中など）
    CHECK(s.Search("ranked", 12000));
    s.TakeOutbox();
    s.OnMessage("{\"type\":\"error\",\"code\":\"banned\",\"message\":\"x\"}", 12100);
    CHECK(s.View(12100).phase == SessionPhase::Connected && s.View(12100).notice == "ERROR: banned");
    // 期限切れの知らせが届かなくても、固まらない
    CHECK(s.Search("ranked", 13000));
    s.TakeOutbox();
    s.OnMessage(found, 13500);
    s.Tick(13500 + 20000 + 3999);
    CHECK(s.View(40000).phase == SessionPhase::Found);
    s.Tick(13500 + 20000 + 4000);
    CHECK(s.View(40000).phase == SessionPhase::Connected && s.View(40000).notice == "TIMED OUT");
    // メンテナンスの知らせ
    s.OnMessage("{\"type\":\"maintenance\",\"on\":true,\"message\":\"M\",\"etaAt\":1}", 41000);
    CHECK(s.View(41000).maintenance && s.View(41000).maintenanceMessage == "M");
    s.OnMessage("{\"type\":\"maintenance\",\"on\":false}", 42000);
    CHECK(!s.View(42000).maintenance && s.View(42000).maintenanceMessage.empty());
    // 不正な知らせは、無視する
    s.OnMessage("not json", 43000);
    s.OnMessage("{\"type\":\"match.found\"}", 43000);        // matchId が無い
    s.OnMessage("[]", 43000);
    CHECK(s.View(43000).phase == SessionPhase::Connected);
    // 切断（ほかの場所で接続）
    s.OnClosed(4001, "");
    CHECK(s.View(44000).phase == SessionPhase::Failed && s.View(44000).notice == "SIGNED IN ELSEWHERE (LAUNCHER?)");
    s.Reset();
    // 引き継ぎで、トークンが替わった（4003）/ 別の経路で対戦中（4002）
    s.OnConnecting(); s.OnConnected();
    s.OnClosed(4003, "");
    CHECK(s.View(45000).phase == SessionPhase::Failed && s.View(45000).notice == "TOKEN REPLACED");
    s.Reset();
    s.OnConnecting(); s.OnConnected();
    s.OnClosed(4002, "");
    CHECK(s.View(46000).phase == SessionPhase::Failed && s.View(46000).notice == "IN A MATCH ELSEWHERE");
    s.Reset();
    CHECK(s.View(0).phase == SessionPhase::Offline);
}

// ---- Session 段階4: 接続・対戦・結果 ----
// カスタムマッチの決まり: 本数制限なし・申し込めない理由
static void TestCustomRules()
{
    using namespace ranked;
    using R = InviteRefusal; using P = SessionPhase;
    const MatchRules bo3 = MatchRules::For(false, 2), endless = MatchRules::For(true, 2);
    CHECK(!bo3.Decided(1, 1) && bo3.Decided(2, 0) && bo3.Decided(1, 2) && bo3.CanReport(2) && !bo3.CanReport(3));
    CHECK(MatchRules::For(false, 1).Decided(1, 0));
    CHECK(!endless.Decided(2, 0) && !endless.Decided(50, 49) && endless.CanReport(3) && endless.CanReport(998) && !endless.CanReport(999));
    CHECK(RefuseInvite(false, Relation::Friend, "online", P::Connected, false) == R::None && RefuseInvite(false, Relation::Friend, "searching", P::Queued, false) == R::None);
    CHECK(RefuseInvite(false, Relation::Friend, "", P::Offline, false) == R::None);          // つながっていない: 申し込むときにつなぐ
    CHECK(RefuseInvite(true, Relation::None, "online", P::Connected, false) == R::Hidden);
    // 申し込めるのは、フレンドだけ（申請中・届いているだけでは、まだ）。理由は、相手の状態より先に出す
    for (Relation r : {Relation::None, Relation::Incoming, Relation::Outgoing}) { CHECK(RefuseInvite(false, r, "online", P::Connected, false) == R::NotFriend && RefuseInvite(false, r, "offline", P::Connected, false) == R::NotFriend); }
    CHECK(RefusalText(R::NotFriend)[0] != '\0');
    CHECK(RefuseInvite(false, Relation::Blocked, "online", P::Connected, false) == R::Blocking);
    CHECK(RefuseInvite(false, Relation::Friend, "offline", P::Connected, false) == R::Offline && RefuseInvite(false, Relation::Friend, "in_match", P::Connected, false) == R::OpponentBusy);
    CHECK(RefuseInvite(false, Relation::Friend, "online", P::Found, false) == R::SelfBusy && RefuseInvite(false, Relation::Friend, "online", P::Playing, false) == R::SelfBusy);
    CHECK(RefuseInvite(false, Relation::Friend, "online", P::Connected, true) == R::SelfBusy);
}

// プロフィールの「カスタムマッチを申し込む」（1 段目）と、フレンド・ブロック（2 段目）
static void TestInviteButton()
{
    using namespace ranked;
    using K = FriendKey; using C = FriendCommand;
    ProfileBar b; b.focused = true;
    CHECK(ProfileBarKey(b, K::Up, Relation::None, true, true).kind == C::None && b.onInvite);
    CHECK(ProfileBarKey(b, K::Ok, Relation::None, true, true).kind == C::None && b.confirm && b.askInvite && !b.confirmYes);   // まず確認。最初は「キャンセル」
    CHECK(ProfileBarKey(b, K::Ok, Relation::None, true, true).kind == C::None && !b.confirm);
    ProfileBarKey(b, K::Ok, Relation::None, true, true); ProfileBarKey(b, K::Left, Relation::None, true, true);
    CHECK(ProfileBarKey(b, K::Ok, Relation::None, true, true).kind == C::Invite && !b.confirm);
    ProfileBarKey(b, K::Ok, Relation::None, true, true); ProfileBarKey(b, K::Left, Relation::None, true, true);
    CHECK(ProfileBarKey(b, K::Ok, Relation::None, true, false).kind == C::None && !b.confirm);        // 確認の間に、申し込めなくなった
    CHECK(ProfileBarKey(b, K::Ok, Relation::None, true, false).kind == C::None && !b.confirm);        // 押せないとき: 確認も出ない
    CHECK(ProfileBarKey(b, K::Right, Relation::None, true, true).kind == C::None && b.onInvite);
    CHECK(ProfileBarKey(b, K::Down, Relation::None, true, true).kind == C::None && !b.onInvite && b.focused);
    CHECK(ProfileBarKey(b, K::Ok, Relation::None, true, true).kind == C::None && b.confirm && !b.askInvite && b.asking == FriendAction::Request);
    ProfileBarKey(b, K::Ok, Relation::None, true, true);
    CHECK(ProfileBarKey(b, K::Down, Relation::None, true, true).kind == C::ToBack && !b.focused);
    ProfileBar x; x.focused = true; x.onInvite = true;                                              // 申し込みの確認を X で閉じたあとの、ブロックの確認
    ProfileBarKey(x, K::Ok, Relation::Friend, true, true); x.confirm = false; ProfileBarKey(x, K::Down, Relation::Friend, true, true);
    ProfileBarKey(x, K::Right, Relation::Friend, true, true); ProfileBarKey(x, K::Ok, Relation::Friend, true, true);
    CHECK(x.confirm && !x.askInvite && x.asking == FriendAction::Block);
    ProfileBar n; n.focused = true; ProfileBarKey(n, K::Up, Relation::None); CHECK(!n.onInvite);     // ボタンが無いとき
    // すぐ開く窓: 出たときに押していたボタン・連打は、答えにしない
    OfferGate g; g.Reset(0); g.OpenNow(0);
    CHECK(g.Opened() && !g.Ready());
    CHECK(g.Update(100, false, false, true, false) == OfferGate::Act::None && g.Update(300, false, false, false, false) == OfferGate::Act::None);
    CHECK(g.Update(500, false, false, true, false) == OfferGate::Act::None);
    g.Update(600, false, false, false, false); g.Update(1400, false, false, false, false);
    CHECK(g.Ready() && g.Update(1500, false, false, true, false) == OfferGate::Act::Ok);
    // 文: 相手にブロックされているときも、「返事がない」としか出ない
    CHECK(std::string(OutcomeText(InviteOutcome::TimedOut)) == "No answer from %s");
    for (int i = 1; i <= static_cast<int>(InviteOutcome::Failed); ++i) { CHECK(OutcomeText(static_cast<InviteOutcome>(i))[0] != '\0'); }
    CHECK(RefusalText(InviteRefusal::None)[0] == '\0' && RefusalText(InviteRefusal::OpponentBusy)[0] != '\0');
}

// 招待の返事をする前に、探していたランクマッチが成立した: 成立を優先して、招待は断る（成立が流れたあとに、古い招待の窓を出さない）
// 2 つのボタンの窓: 1 回押したら、1 回だけ動く
static void TestToggleKey()
{
    using ranked::ToggleKey;
    // 矢印キー（arrow）と、ゲームの入力（game）が、同じ 1 回の押しで、ずれて届く
    const auto presses = [](uint64_t arrowDown, uint64_t arrowUp, uint64_t gameDown, uint64_t gameUp) {
        ToggleKey t; int n = 0;
        for (uint64_t ms = 1000; ms < 1600; ms += 10) { n += t.Update(ms, (ms >= arrowDown && ms < arrowUp) || (ms >= gameDown && ms < gameUp)) ? 1 : 0; }
        return n;
    };
    CHECK(presses(1100, 1200, 9999, 9999) == 1);   // 矢印だけ
    CHECK(presses(9999, 9999, 1100, 1200) == 1);   // ゲームの入力だけ
    CHECK(presses(1100, 1200, 1100, 1200) == 1);   // 同時
    CHECK(presses(1100, 1200, 1120, 1220) == 1);   // ゲームの入力が、あとから届く
    CHECK(presses(1120, 1220, 1100, 1200) == 1);   // 先に届く
    CHECK(presses(1100, 1120, 1140, 1160) == 1);   // ごく短い押し: 重ならずに届く
    ToggleKey t;                                    // 押し直しは、次の 1 回
    CHECK(t.Update(1000, true) && !t.Update(1050, true) && !t.Update(5000, true));   // 押しっぱなしでは、動かない
    CHECK(!t.Update(5010, false) && !t.Update(5080, false) && t.Update(5090, true));
}

// 相手がランチャーのカスタムマッチ: キャラ選択の画面から、やめる
static void TestLeaveBox()
{
    using ranked::LeaveBox;
    using Act = LeaveBox::Act;
    enum { kOpen = 1, kEsc = 2, kMove = 4, kOk = 8, kNo = 16 };
    struct Rig
    {
        LeaveBox b; uint64_t t = 1000; bool avail = true;
        Rig() { Step(0); }   // 実際と同じく、何も押していないフレームから始まる（はじめから押されているボタンは、数えない）
        Act Step(int k) { t += 100; return b.Update(t, avail, (k & kOpen) != 0, (k & kEsc) != 0, (k & kMove) != 0, (k & kOk) != 0, (k & kNo) != 0); }
        Act Tap(int k) { const Act a = Step(k); Step(0); return a; }
    };
    {
        Rig r;   // 開いていない間は、決定・移動・取り消しを使わない（ゲームの操作のまま）
        CHECK(r.Tap(kOk) == Act::None && r.Tap(kMove) == Act::None && r.Tap(kNo) == Act::None && r.Tap(kEsc) == Act::None && !r.b.Masks());
        CHECK(r.Tap(kOpen) == Act::Open && r.b.Opened() && r.b.Masks() && r.b.Selected() == 0);   // はじめは「続ける」
        CHECK(r.Step(kOk) == Act::Close && !r.b.Opened() && r.b.Masks());   // 決定のボタンが離れるまで、ゲームに渡さない（キャラが決まってしまう）
        CHECK(r.Step(kOk) == Act::None && r.b.Masks());
        CHECK(r.Step(0) == Act::None && !r.b.Masks());
    }
    {
        Rig r;   // やめる
        r.Tap(kOpen); r.Tap(kMove);
        CHECK(r.b.Selected() == 1);
        CHECK(r.Tap(kOk) == Act::Quit && !r.b.Opened() && r.b.Masks());
        CHECK(r.Tap(kOk) == Act::None && r.Tap(kOpen) == Act::None && r.b.Masks());   // 終わるまで、もう一度は送らない
        r.avail = false; r.Step(0);
        CHECK(!r.b.Masks());
        r.avail = true;
        CHECK(r.Tap(kOpen) == Act::Open && r.b.Selected() == 0);   // 次の対戦では、また使える。前の選択は残さない
    }
    {
        Rig r;   // 取り消し・Esc・もう一度 Tab で、閉じる
        for (int k : {kNo, kEsc, kOpen}) { r.Tap(kOpen); CHECK(r.b.Opened()); CHECK(r.Tap(k) == Act::Close && !r.b.Opened() && !r.b.Masks()); }
    }
    {
        Rig r;   // 開いたときに押していた決定・方向は、答えにしない
        CHECK(r.Step(kOpen | kOk | kMove) == Act::Open);
        CHECK(r.Step(kOk | kMove) == Act::None && r.b.Opened() && r.b.Selected() == 0);
        r.Step(0);
        CHECK(r.Tap(kOk) == Act::Close);
    }
    {
        Rig r;   // キャラ選択を出たら（2人とも決まった）、閉じる。押しているボタンが離れるまでは、渡さない
        r.Tap(kOpen); r.avail = false;
        CHECK(r.Step(kMove) == Act::Close && !r.b.Opened() && r.b.Masks());
        r.Step(0);
        CHECK(!r.b.Masks());
        CHECK(r.Tap(kOpen) == Act::None && !r.b.Opened());   // 使えない画面では、開かない
    }
}

// 届いた申し込み: フレンド以外は、画面に出さずに断る
static void TestInviteScreening()
{
    using namespace ranked;
    using S = InviteScreening; using V = S::Verdict;
    const auto lists = [](FriendSupport sup, bool loading, uint64_t started, bool ok, Relation r) { S::Lists l; l.support = sup; l.loading = loading; l.startedMs = started; l.ok = ok; l.relation = r; return l; };
    const FriendSupport Y = FriendSupport::Yes, N = FriendSupport::No, U = FriendSupport::Unknown;
    {   // フレンド: 出す
        S s; s.Arrive(1000);
        CHECK(s.Checking());
        CHECK(s.Update(lists(Y, true, 1000, true, Relation::Friend), 1010) == V::Check && s.Checking());   // 読んでいる間は、まだ出さない
        CHECK(s.Update(lists(Y, false, 1000, true, Relation::Friend), 1200) == V::Ask && !s.Checking());
        CHECK(s.Update(lists(Y, false, 9000, true, Relation::None), 9100) == V::Ask);                      // 出したあとは、変えない
    }
    for (Relation r : {Relation::None, Relation::Incoming, Relation::Outgoing, Relation::Blocked})   // フレンド以外（申請中を含む）: 断る
    {
        S s; s.Arrive(1000);
        CHECK(s.Update(lists(Y, false, 1000, true, r), 1200) == V::Refuse && !s.Checking());
    }
    {   // 前に読んだ一覧では、フレンドでない → すぐには断らない。読み直したら、フレンドになっていた（承認の直後）
        S s; s.Arrive(50000);
        CHECK(s.Update(lists(Y, false, 49000, true, Relation::None), 50000) == V::Check);
        CHECK(s.Update(lists(Y, true, 49999, true, Relation::None), 50050) == V::Check);
        CHECK(s.Update(lists(Y, false, 49999, true, Relation::None), 50100) == V::Check);   // 届く前に読み始めた一覧も、使わない
        CHECK(s.Update(lists(Y, false, 50100, true, Relation::Friend), 50300) == V::Ask);
    }
    {   // 前に読んだ一覧ではフレンド、でも、いまは解除されている → 断る
        S s; s.Arrive(50000);
        CHECK(s.Update(lists(Y, false, 30000, true, Relation::Friend), 50000) == V::Check);
        CHECK(s.Update(lists(Y, false, 50001, true, Relation::None), 50200) == V::Refuse);
    }
    {   // まだ一度も読めていない → 読む。失敗したら、出す
        S s; s.Arrive(1000);
        CHECK(s.Update(lists(U, false, 0, false, Relation::None), 1000) == V::Check);
        CHECK(s.Update(lists(U, false, 1000, false, Relation::None), 1500) == V::Ask);
    }
    {   // 読むのに時間がかかる → 3 秒で、出す
        S s; s.Arrive(1000);
        CHECK(s.Update(lists(Y, true, 1000, true, Relation::None), 3999) == V::Check);
        CHECK(s.Update(lists(Y, true, 1000, true, Relation::None), 4000) == V::Ask);
    }
    {   // 古いサーバー（404）: これまでどおり、すぐに出す
        S s; s.Arrive(1000);
        CHECK(s.Update(lists(N, false, 0, false, Relation::None), 1000) == V::Ask);
    }
    {   // 終わったあとの次の申し込みは、はじめから
        S s; s.Arrive(1000);
        CHECK(s.Update(lists(Y, false, 1000, true, Relation::Friend), 1100) == V::Ask);
        s.End();
        CHECK(!s.Checking());
        s.Arrive(5000);
        CHECK(s.Checking() && s.Update(lists(Y, false, 1000, true, Relation::Friend), 5000) == V::Check);
    }
}

static void TestInviteThenFound()
{
    using namespace ranked;
    Session s;
    s.OnConnecting(); s.OnConnected();
    s.OnMessage("{\"type\":\"custom.invited\",\"fromId\":\"p2\",\"from\":\"Bob\",\"withinMs\":30000}", 0);
    CHECK(s.View(0).invite.state == InviteState::Incoming && s.View(0).invite.id == "p2");
    s.TakeOutbox();
    s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"acceptWithinMs\":20000,\"opponent\":{\"name\":\"C\"}}", 100);
    CHECK(s.View(100).phase == SessionPhase::Found && s.View(100).invite.state == InviteState::None);
    bool refused = false;
    for (const std::string& o : s.TakeOutbox()) { refused = refused || (o.find("custom.respond") != std::string::npos && o.find("\"accept\":false") != std::string::npos); }
    CHECK(refused);
    InviteOutcome oc; std::string who;
    CHECK(!s.TakeInviteOutcome(&oc, &who) && !s.TakeInviteAlert());
}

// カスタムマッチの招待（プロフィールから申し込む・申し込まれる）: 通信だけ
static void TestCustomInvite()
{
    using namespace ranked;
    using IS = InviteState; using IO = InviteOutcome;
    auto fresh = [](Session& s) { s.SetAbortOnStart(false); s.OnConnecting(); s.OnConnected(); s.SetEndpoint("203.0.113.5", 4567); };
    const std::string start = "{\"type\":\"match.start\",\"matchId\":\"c1\",\"role\":\"host\",\"mode\":\"free\",\"custom\":true,\"relayKey\":\"k\"}";
    const std::string startGuest = "{\"type\":\"match.start\",\"matchId\":\"c1\",\"role\":\"guest\",\"mode\":\"free\",\"custom\":true,\"relayKey\":\"k\"}";
    const std::string invited = "{\"type\":\"custom.invited\",\"fromId\":\"p2\",\"from\":\"Bob\",\"withinMs\":30000}";

    // 申し込む → 承諾されて始まる（申し込んだ人がホスト）。本数制限なし = perGame:true
    {
        Session s; fresh(s);
        CHECK(!s.Invite("", "Bob", 0));
        CHECK(s.Invite("p2", "Bob", 1000));
        std::vector<std::string> out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"custom.invite\",\"targetId\":\"p2\",\"endpoint\":{\"host\":\"203.0.113.5\",\"port\":4567}}");
        CHECK(s.View(1000).invite.state == IS::Waiting && s.View(1000).invite.name == "Bob" && s.View(1000).invite.secondsLeft == 30);
        CHECK(!s.Invite("p3", "Eve", 1500) && !s.Search("ranked", 1500));       // 返事を待つ間は、別の申し込み・探索をしない
        s.OnMessage(start, 2000);
        MatchStart st;
        CHECK(s.View(2000).phase == SessionPhase::Starting && s.View(2000).invite.state == IS::None && s.View(2000).offer.opponentName == "Bob");
        CHECK(s.View(2000).custom);
        CHECK(s.TakeStart(&st) && st.custom && st.role == "host" && st.matchId == "c1");
        CHECK(s.MatchConnected());
        out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0].find("\"perGame\":true") != std::string::npos);
        CHECK(s.MatchLeave());                                                     // 1 本も終わっていなくても、やめられる
        out = s.TakeOutbox(); CHECK(out.size() == 1 && out[0].find("match.leave") != std::string::npos);
    }
    // 探している途中で申し込む: サーバーが列から外すので、こちらも、探していない状態にする
    {
        Session s; fresh(s); s.Search("both", 0); s.TakeOutbox();
        CHECK(s.Invite("p2", "Bob", 100) && s.View(100).phase == SessionPhase::Connected);
    }
    // 断られた・時間切れ・取り込み中・オフライン・メンテナンス
    {
        const struct { const char* reason; IO want; } k[] = {{"declined", IO::Declined}, {"timeout", IO::TimedOut}, {"busy", IO::Busy}, {"offline", IO::Offline}, {"maintenance", IO::Maintenance}, {"zzz", IO::Failed}};
        for (const auto& c : k)
        {
            Session s; fresh(s); s.Invite("p2", "Bob", 0);
            s.OnMessage(std::string("{\"type\":\"custom.declined\",\"reason\":\"") + c.reason + "\",\"name\":\"Bob\"}", 10);
            IO o = IO::None; std::string who;
            CHECK(s.TakeInviteOutcome(&o, &who) && o == c.want && who == "Bob");
            CHECK(!s.TakeInviteOutcome(&o, &who) && s.View(10).invite.state == IS::None);
        }
        // サーバーが受け付けなかった（error）。招待と関係のない error では、返事待ちを終えない
        const struct { const char* code; IO want; } e[] = {{"offline", IO::Offline}, {"busy", IO::Busy}, {"blocked", IO::Blocked}, {"maintenance", IO::Maintenance}, {"in_match", IO::InMatch}, {"not_found", IO::Failed}, {"invalid", IO::Failed}};
        for (const auto& c : e)
        {
            Session s; fresh(s); s.Invite("p2", "Bob", 0);
            s.OnMessage("{\"type\":\"error\",\"code\":\"bad_request\"}", 5);
            CHECK(s.View(5).invite.state == IS::Waiting);
            s.OnMessage(std::string("{\"type\":\"error\",\"code\":\"") + c.code + "\"}", 10);
            IO o = IO::None;
            CHECK(s.TakeInviteOutcome(&o, nullptr) && o == c.want && s.View(10).invite.state == IS::None);
        }
    }
    // 取り消し。サーバーの知らせが来なくても、時間切れで終わる
    {
        Session s; fresh(s); s.Invite("p2", "Bob", 0); s.TakeOutbox();
        CHECK(s.CancelInvite() && !s.CancelInvite());
        std::vector<std::string> out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"custom.cancel\"}" && s.View(0).invite.state == IS::None);
        // 取り消しと行き違いに承諾されていた: 始めずに、相手をすぐ放す
        s.OnMessage(start, 100);
        out = s.TakeOutbox();
        CHECK(!s.StartPending() && out.size() == 1 && out[0].find("match.abort") != std::string::npos && out[0].find("\"c1\"") != std::string::npos && out[0].find("\"quit\"") != std::string::npos);
        s.Invite("p2", "Bob", 1000); s.TakeOutbox();
        s.Tick(1000 + 33000); CHECK(s.View(34000).invite.state == IS::Waiting && s.View(34000).invite.secondsLeft == 0);
        s.Tick(1000 + 35000); IO o = IO::None;
        CHECK(s.TakeInviteOutcome(&o, nullptr) && o == IO::TimedOut && s.View(36000).invite.state == IS::None);
        out = s.TakeOutbox(); CHECK(out.size() == 1 && out[0] == "{\"type\":\"custom.cancel\"}");
    }
    // 受ける: 受諾 → ゲストとして始まる
    {
        Session s; fresh(s); s.Search("ranked", 0); s.TakeOutbox();
        s.OnMessage(invited, 1000);
        CHECK(s.View(1000).invite.state == IS::Incoming && s.View(1000).invite.name == "Bob" && s.View(1000).invite.secondsLeft == 30 && s.View(1000).phase == SessionPhase::Queued);
        CHECK(s.TakeInviteAlert() && !s.TakeInviteAlert());
        CHECK(!s.Invite("p3", "Eve", 1100));                                      // 先に、返事をする
        CHECK(s.RespondInvite(true, 2000) && !s.RespondInvite(true, 2000));
        std::vector<std::string> out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"custom.respond\",\"fromId\":\"p2\",\"accept\":true,\"endpoint\":{\"host\":\"203.0.113.5\",\"port\":4567}}");
        CHECK(s.View(2000).invite.state == IS::Answered);
        s.OnMessage(startGuest, 2100);
        MatchStart st; CHECK(s.TakeStart(&st) && st.custom && st.role == "guest" && s.View(2100).offer.opponentName == "Bob");
        // 相手が先にやめた
        s.MatchConnected();
        s.OnMessage("{\"type\":\"match.result\",\"matchId\":\"c1\",\"won\":null,\"score\":{\"host\":2,\"guest\":2},\"ended\":\"left\",\"leftBy\":\"opponent\"}", 9000);
        CHECK(s.EndedByResult() == 2 && s.View(9000).resultLine == "MATCH ENDED 2-2");   // 引き分けを「負け」と出さない
    }
    // 断る（探索は、そのまま続く）
    {
        Session s; fresh(s); s.Search("ranked", 0); s.TakeOutbox(); s.OnMessage(invited, 0);
        CHECK(s.RespondInvite(false, 10));
        std::vector<std::string> out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"custom.respond\",\"fromId\":\"p2\",\"accept\":false}");
        IO o = IO::None;
        CHECK(s.View(10).invite.state == IS::None && s.View(10).phase == SessionPhase::Queued && !s.TakeInviteOutcome(&o, nullptr));
    }
    // 相手が取り消した・別の人の取り消しでは消えない・受けたあとで始まらなかった
    {
        Session s; fresh(s); s.OnMessage(invited, 0);
        s.OnMessage("{\"type\":\"custom.cancelled\",\"fromId\":\"p9\"}", 1); CHECK(s.View(1).invite.state == IS::Incoming);
        s.OnMessage("{\"type\":\"custom.cancelled\",\"fromId\":\"p2\"}", 2);
        IO o = IO::None; CHECK(s.View(2).invite.state == IS::None && s.TakeInviteOutcome(&o, nullptr) && o == IO::Cancelled);
        s.OnMessage(invited, 100); s.Tick(100 + 34500); CHECK(s.View(34600).invite.state == IS::None);   // 取り消しの知らせが来なくても、窓は残らない
        s.TakeInviteOutcome(&o, nullptr); s.TakeOutbox();
        s.OnMessage(invited, 40000); s.RespondInvite(true, 41000); s.Tick(41000 + 11000);
        CHECK(s.View(52000).invite.state == IS::None && s.TakeInviteOutcome(&o, nullptr) && o == IO::Failed);
    }
    // ランクマが先に成立して始まったら、届いていた招待は断る。招待なしの custom の開始は受けない
    {
        Session s; fresh(s); s.Search("ranked", 0); s.OnMessage(invited, 0); s.TakeOutbox();
        s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"opponent\":{\"name\":\"X\"}}", 1);
        std::vector<std::string> out = s.TakeOutbox();   // 断るのは、成立した時点で 1 回だけ
        CHECK(out.size() == 1 && out[0].find("\"accept\":false") != std::string::npos && s.View(1).invite.state == IS::None);
        s.Accept(); s.TakeOutbox();
        s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"relayKey\":\"k\"}", 2);
        CHECK(s.TakeOutbox().empty() && s.View(2).invite.state == IS::None && s.View(2).phase == SessionPhase::Starting);
        s.OnMessage(invited, 3);                                                  // 試合中に届いた: 窓を出さず、すぐ断る
        out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0].find("\"accept\":false") != std::string::npos && s.View(3).invite.state == IS::None && !s.TakeInviteAlert());
        Session q; fresh(q); q.OnMessage(start, 0);
        CHECK(!q.StartPending() && q.View(0).phase == SessionPhase::Connected);
    }
    // 互いに申し込んだ: そのまま始める。別の人からの招待は、返事待ちの間は断る
    {
        Session s; fresh(s); s.Invite("p2", "Bob", 0); s.TakeOutbox();
        s.OnMessage("{\"type\":\"custom.invited\",\"fromId\":\"p7\",\"from\":\"Eve\",\"withinMs\":30000}", 1);
        std::vector<std::string> out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"custom.respond\",\"fromId\":\"p7\",\"accept\":false}" && s.View(1).invite.name == "Bob");
        s.OnMessage(invited, 2);
        out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0].find("\"fromId\":\"p2\",\"accept\":true") != std::string::npos && s.View(2).invite.state == IS::Waiting);
        s.OnMessage(startGuest, 3); CHECK(s.StartPending());
        s.OnMessage("{\"type\":\"custom.cancelled\",\"fromId\":\"p2\"}", 4);
        IO o = IO::None; CHECK(!s.TakeInviteOutcome(&o, nullptr) && s.View(4).phase == SessionPhase::Starting);
    }
    // 接続が切れた: 返事待ちも、届いた招待も消える
    {
        Session s; fresh(s); s.Invite("p2", "Bob", 0); s.OnClosed(1006, "");
        IO o = IO::None; CHECK(s.View(0).invite.state == IS::None && s.TakeInviteOutcome(&o, nullptr) && o == IO::Failed);
        Session q; q.SetAbortOnStart(false); CHECK(!q.Invite("p2", "Bob", 0));     // つながっていない
    }
}

static void TestSessionStage4()
{
    using namespace ranked;
    Session s;
    s.SetAbortOnStart(false);
    s.OnConnecting(); s.OnConnected();
    s.SetEndpoint("203.0.113.5", 4567);
    CHECK(s.Search("free", 1000));
    std::vector<std::string> out = s.TakeOutbox();
    CHECK(out.size() == 1 && out[0] == "{\"type\":\"queue.join\",\"mode\":\"free\",\"endpoint\":{\"host\":\"203.0.113.5\",\"port\":4567},\"replayConsent\":false}");
    s.SetEndpoint("bad host\"", 4567);                                   // 不正なアドレスは、送らない
    s.Cancel(); s.TakeOutbox();
    CHECK(s.Search("ranked", 1000));
    out = s.TakeOutbox();
    CHECK(out.size() == 1 && out[0].find("endpoint") == std::string::npos);
    s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"acceptWithinMs\":20000,\"opponent\":{\"name\":\"X\",\"rank\":\"1級\"}}", 2000);
    CHECK(s.Accept()); s.TakeOutbox();
    s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"custom\":false,\"peer\":{\"host\":\"198.51.100.7\",\"port\":5555},\"relayKey\":\"abc\"}", 3000);
    CHECK(s.View(3000).phase == SessionPhase::Starting && s.View(3000).matchActive);
    MatchStart st;
    CHECK(s.TakeStart(&st) && st.role == "host" && st.peerHost == "198.51.100.7" && st.peerPort == 5555 && st.relayKey == "abc");
    CHECK(!s.TakeStart(&st));                                            // 1回だけ
    CHECK(s.MatchConnected());
    out = s.TakeOutbox();
    CHECK(out.size() == 1 && out[0].find("match.connected") != std::string::npos && out[0].find("\"perGame\":false") != std::string::npos);
    CHECK(s.View(3000).phase == SessionPhase::Playing);
    s.OnMessage("{\"type\":\"match.result\",\"matchId\":\"m1\",\"won\":true,\"score\":{\"host\":2,\"guest\":1}}", 4000);
    CHECK(s.TakeMatchEnded() && s.View(4000).phase == SessionPhase::Connected && s.View(4000).resultLine == "YOU WON 2-1");
    CHECK(!s.TakeMatchEnded());

    // 遊んでいる最中に、ほかの接続（ランチャーなど）に 4001 で切られても、試合は止めない。ほかの理由の切断は、止める
    {
        Session k; k.SetAbortOnStart(false); k.OnConnecting(); k.OnConnected(); k.Search("free", 0); k.TakeOutbox();
        k.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m8\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Y\",\"rank\":\"top\",\"rankTier\":22}}", 0);
        CHECK(k.View(0).offer.opponentTier == 22);
        k.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m9\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
        CHECK(k.View(0).offer.opponentTier == -1);
        k.Accept(); k.TakeOutbox();
        k.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m9\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
        k.OnClosed(4001, "");
        CHECK(!k.TakeMatchEnded());
        Session q; q.SetAbortOnStart(false); q.OnConnecting(); q.OnConnected(); q.Search("free", 0); q.TakeOutbox();
        q.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m8\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
        q.Accept(); q.TakeOutbox();
        q.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m8\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
        q.OnClosed(1006, "");
        CHECK(q.TakeMatchEnded());
    }

    // 1本ごとの「やめる」: 確定した本の数を覚え、match.leave を送る。相手がやめたときは、そのことを知らせる
    {
        auto playing = [](Session& k) {
            k.SetAbortOnStart(false); k.OnConnecting(); k.OnConnected(); k.Search("free", 0);
            k.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m7\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
            k.Accept();
            k.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m7\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
            k.MatchConnected(); k.TakeOutbox();
        };
        Session k; playing(k);
        CHECK(k.GamesSettled() == 0);
        k.OnMessage("{\"type\":\"game.result\",\"matchId\":\"other\",\"gameNo\":1}", 0);
        CHECK(k.GamesSettled() == 0);
        k.OnMessage("{\"type\":\"game.result\",\"matchId\":\"m7\",\"gameNo\":1}", 0);
        CHECK(k.GamesSettled() == 1);
        CHECK(k.MatchLeave() && !k.MatchLeave() && k.TakeMatchEnded());
        out = k.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"match.leave\",\"matchId\":\"m7\"}");
        Session q; playing(q);
        q.OnMessage("{\"type\":\"match.result\",\"matchId\":\"m7\",\"won\":true,\"score\":{\"host\":1,\"guest\":0},\"ended\":\"left\",\"leftBy\":\"opponent\"}", 0);
        CHECK(q.EndedByResult() == 2);
        CHECK(q.TakeMatchEnded() && q.View(0).notice == "OPPONENT LEFT" && q.View(0).resultLine == "YOU WON 1-0");
    }

    // ゲスト側の見え方、別の試合IDの結果は、無視する
    Session g; g.SetAbortOnStart(false); g.OnConnecting(); g.OnConnected(); g.Search("free", 0); g.TakeOutbox();
    g.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m2\",\"role\":\"guest\",\"mode\":\"free\",\"opponent\":{\"name\":\"Y\"}}", 0);
    g.Accept(); g.TakeOutbox();
    g.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m2\",\"role\":\"guest\",\"mode\":\"free\",\"peer\":null,\"relayKey\":\"k\"}", 0);
    CHECK(g.TakeStart(&st) && st.role == "guest" && st.peerHost.empty());
    g.OnMessage("{\"type\":\"match.result\",\"matchId\":\"other\",\"won\":true}", 0);
    CHECK(g.View(0).phase == SessionPhase::Starting);
    g.OnMessage("{\"type\":\"match.result\",\"matchId\":\"m2\",\"won\":false,\"score\":{\"host\":2,\"guest\":0}}", 0);
    CHECK(g.View(0).resultLine == "YOU LOST 0-2");

    // 中断: match.abort を送って、Connected に戻る。接続中の切断も、終了として扱う
    Session a; a.SetAbortOnStart(false); a.OnConnecting(); a.OnConnected(); a.Search("free", 0); a.TakeOutbox();
    a.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m3\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
    a.Accept(); a.TakeOutbox();
    a.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m3\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
    CHECK(a.MatchAbort("self"));
    out = a.TakeOutbox();
    CHECK(out.size() == 1 && out[0].find("match.abort") != std::string::npos && out[0].find("\"self\"") != std::string::npos);
    CHECK(a.TakeMatchEnded() && a.View(0).phase == SessionPhase::Connected);
    a.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"m3\",\"reason\":\"opponent_disconnected\"}", 0);   // 自分が取りやめた後の知らせは、表示を上書きしない
    CHECK(a.View(0).notice == "MATCH ABORTED");
    // サーバーに取り消された
    Session c; c.SetAbortOnStart(false); c.OnConnecting(); c.OnConnected(); c.Search("free", 0); c.TakeOutbox();
    c.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m4\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
    c.Accept(); c.TakeOutbox();
    c.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m4\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
    c.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"m4\",\"reason\":\"opponent_disconnected\"}", 0);
    CHECK(c.TakeMatchEnded() && c.View(0).notice == "OPPONENT LEFT");
    Session d; d.SetAbortOnStart(false); d.OnConnecting(); d.OnConnected(); d.Search("free", 0); d.TakeOutbox();
    d.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m5\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
    d.Accept(); d.TakeOutbox();
    d.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m5\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
    d.OnClosed(1006, "lost");
    CHECK(d.TakeMatchEnded());
    // 既定（段階3）の動きは、変わらない
    Session e; e.OnConnecting(); e.OnConnected(); e.Search("free", 0); e.TakeOutbox();
    e.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m6\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
    e.Accept(); e.TakeOutbox();
    e.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m6\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
    CHECK(e.View(0).phase == SessionPhase::Connected && e.TakeOutbox().size() == 1);
}

// ---- UdpBridge: ループバック上の、偽のサーバー・偽の Revival を使った試験 ----
static SOCKET TestSocket(uint16_t* port)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    int len = sizeof(sa);
    getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len);
    *port = ntohs(sa.sin_port);
    DWORD tv = 1500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    return s;
}

static void SendLoop(SOCKET s, uint16_t port, const std::string& data, const char* host = "127.0.0.1")
{
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    InetPtonA(AF_INET, host, &to.sin_addr);
    to.sin_port = htons(port);
    sendto(s, data.data(), static_cast<int>(data.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
}

static std::string RecvStr(SOCKET s, sockaddr_in* from = nullptr)
{
    char buf[2048];
    sockaddr_in f = {};
    int fl = sizeof(f);
    const int n = recvfrom(s, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&f), &fl);
    if (from) { *from = f; }
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

static void TestUdpBridge()
{
    using namespace ranked;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    // 制御パケット
    const std::string pkt = BuildControlPacket('P', "xy");
    char kind = 0; std::string payload;
    CHECK(pkt.size() == 7 && ParseControlPacket(reinterpret_cast<const uint8_t*>(pkt.data()), pkt.size(), &kind, &payload) && kind == 'P' && payload == "xy");
    CHECK(!ParseControlPacket(reinterpret_cast<const uint8_t*>("hello"), 5, &kind, &payload));
    CHECK(!ParseControlPacket(reinterpret_cast<const uint8_t*>(pkt.data()), 4, &kind, &payload));

    // STUN: 偽のサーバーが、W に、I で答える
    uint16_t serverPort = 0;
    SOCKET server = TestSocket(&serverPort);
    std::atomic<bool> stopServer{false};
    std::thread serverThread([&]()
    {
        // 中継の役もする: R で登録 → K。登録済みの2者の間で、ゲームのデータを転送
        sockaddr_in regs[2] = {};
        int regCount = 0;
        while (!stopServer)
        {
            sockaddr_in from = {};
            const std::string m = RecvStr(server, &from);
            if (m.empty()) { continue; }
            char k = 0; std::string pl;
            const uint16_t fp = ntohs(from.sin_port);
            if (ParseControlPacket(reinterpret_cast<const uint8_t*>(m.data()), m.size(), &k, &pl))
            {
                if (k == 'W') { SendLoop(server, fp, BuildControlPacket('I', "{\"host\":\"127.0.0.1\",\"port\":" + std::to_string(fp) + "}")); }
                else if (k == 'R' && pl == "key-ok")
                {
                    bool known = false;
                    for (int i = 0; i < regCount; ++i) { if (regs[i].sin_port == from.sin_port) { known = true; } }
                    if (!known && regCount < 2) { regs[regCount++] = from; }
                    SendLoop(server, fp, BuildControlPacket('K', std::string()));
                }
                else if (k == 'Y' && regCount == 2)   // 本物のサーバーと同じ: 合図は、中身ごと、相手へ転送する
                {
                    for (int i = 0; i < 2; ++i) { if (regs[i].sin_port == from.sin_port) { SendLoop(server, ntohs(regs[1 - i].sin_port), m); } }
                }
                continue;
            }
            for (int i = 0; i < regCount; ++i)
            {
                if (regs[i].sin_port == from.sin_port && regCount == 2)
                {
                    SendLoop(server, ntohs(regs[1 - i].sin_port), m);
                }
            }
        }
    });
    const UdpAddr serverAddr{"127.0.0.1", serverPort};

    {
        UdpBridge a, b;
        std::string err;
        CHECK(a.StartRemote(&err) && b.StartRemote(&err));
        UdpAddr seen;
        CHECK(a.Discover(serverAddr, 3000, &seen) && seen.host == "127.0.0.1" && seen.port == a.RemotePort());
        CHECK(!a.Discover(UdpAddr{"127.0.0.1", 1}, 600, &seen));          // 答えが無ければ、失敗
        {
            // サーバーの宛先が、IP ではなくホスト名（config.json の udp_host が空だと、server_url のホスト名になる）でも、探索できる
            std::string ip;
            CHECK(ResolveHost("1.2.3.4", &ip) && ip == "1.2.3.4");                      // 数字は、そのまま
            CHECK(!ResolveHostCached("localhost", &ip) || ip == "127.0.0.1");
            CHECK(ResolveHost("localhost", &ip) && ip == "127.0.0.1");
            CHECK(ResolveHostCached("localhost", &ip) && ip == "127.0.0.1");            // 引いたあとは、待たずに分かる
            CHECK(!ResolveHost("no-such-host.invalid", &ip));
            CHECK(!ResolveHostCached("no-such-host.invalid", &ip));
            UdpAddr seenByName;
            CHECK(b.Discover(UdpAddr{"localhost", serverPort}, 3000, &seenByName) && seenByName.host == "127.0.0.1" && seenByName.port == b.RemotePort());
            CHECK(!b.Discover(UdpAddr{"no-such-host.invalid", serverPort}, 600, &seenByName));   // 引けなければ、失敗
        }

        // 直結: 同時にパンチ → 両方が「直結」
        const UdpAddr pa{"127.0.0.1", a.RemotePort()}, pb{"127.0.0.1", b.RemotePort()};
        RouteKind ra = RouteKind::Failed, rb = RouteKind::Failed;
        std::thread tb([&]() { rb = b.ConnectPeer(&pa, serverAddr, "key-b", 3000, false); });
        ra = a.ConnectPeer(&pb, serverAddr, "key-a", 3000, false);
        tb.join();
        CHECK(ra == RouteKind::Direct && rb == RouteKind::Direct);
        {
            // link diagnosis in the stats line: counts of the control packets received by kind, packets sent while linking, and when
            const std::string da = a.DescribeStats();
            CHECK(da.find("link rx P=") != std::string::npos && da.find("queueDrop=") != std::string::npos && da.find("link tx P=") != std::string::npos);
            CHECK(da.find("firstK=-1ms") != std::string::npos && da.find("relayStart=-1ms") != std::string::npos);   // a direct route never used the relay
            CHECK(da.find("link tx P=0 ") == std::string::npos);                                                       // it did send punches
        }

        // 本物の Revival の代わり: ホスト側は待ち受け、ゲスト側は、ブリッジに接続する
        uint16_t revivalPort = 0;
        SOCKET revival = TestSocket(&revivalPort);
        uint16_t hostBridge = 0, guestBridge = 0;
        CHECK(a.StartLocal(true, revivalPort, 0, &hostBridge, &err));
        CHECK(b.StartLocal(false, 0, 0, &guestBridge, &err) && guestBridge != 0);
        uint16_t clientPort = 0;
        SOCKET client = TestSocket(&clientPort);
        SendLoop(client, guestBridge, "ping-from-guest", kGuestBridgeHost);                    // ゲストの Revival → ブリッジ → ホストの Revival
        CHECK(RecvStr(revival) == "ping-from-guest");
        sockaddr_in rfrom = {};
        SendLoop(revival, hostBridge, "pong-from-host");                      // ホストの Revival → ブリッジ → ゲストの Revival（最初の送信元を覚えている）
        (void)rfrom;
        CHECK(RecvStr(client) == "pong-from-host");
        // 制御パケットは、Revival に渡さない。READY は、相手に、フラグとして届く
        a.SendReady();
        CHECK(b.WaitReady(2000));
        // 相手の MOD から最後に届いてからの時間（切れたときの記録用）。READY とゲームのデータでは、動かない
        CHECK(b.PeerModAgoMs() == -1);
        {
            a.SendHello(false);
            int64_t ago = -1;
            for (int i = 0; i < 100 && ago < 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); ago = b.PeerModAgoMs(); }
            CHECK(ago >= 0 && ago < 2000);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            a.SendReady();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            CHECK(b.PeerModAgoMs() >= 300);
        }
        // 「続ける／やめる」が、相手に届く（直結）。古い・重複した知らせでは、戻らない
        {
            auto peerIs = [](UdpBridge& br, int round, int choice) {
                int r = 0, ch = 0;
                for (int i = 0; i < 100; ++i) { br.PeerChoice(&r, &ch); if (r == round && ch == choice) { return true; } std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
                return false;
            };
            auto helloIs = [](UdpBridge& br, int want) { for (int i = 0; i < 100; ++i) { if (br.PeerHello() == want) { return true; } std::this_thread::sleep_for(std::chrono::milliseconds(20)); } return false; };
            CHECK(a.PeerHello() == 0);
            a.SendHello(false); CHECK(helloIs(b, 1));
            b.SendHello(true); CHECK(helloIs(a, 2));
            a.SendChoice(1, 0); CHECK(peerIs(b, 1, 0));
            a.SendChoice(1, 1); CHECK(peerIs(b, 1, 1));
            b.SendChoice(1, 2); CHECK(peerIs(a, 1, 2));
            a.SendChoice(1, 0); a.SendChoice(2, 0); CHECK(peerIs(b, 2, 0));
            a.SendChoice(1, 2); std::this_thread::sleep_for(std::chrono::milliseconds(200)); CHECK(peerIs(b, 2, 0));
        }
        SendLoop(client, guestBridge, BuildControlPacket('Z', "ignored"), kGuestBridgeHost);     // 未知の制御は、Revival へも、相手へも、行かない
        SendLoop(client, guestBridge, "after-ctrl", kGuestBridgeHost);
        CHECK(RecvStr(revival) == "after-ctrl");
        closesocket(revival);
        closesocket(client);
    }
    {
        // 回帰: 本物の Revival（ゲスト）は、ini のポート P を、自分のソケットの番号にも使う（127.0.0.1:P から P へ送る）。
        // 橋が 127.0.0.1:P を取ると、ゲームの送信元＝橋の宛先になり、橋が、相手のパケットを、自分へ送って、相手へ反射する
        // （ゲームには何も届かず、握手が進まない）。橋は 127.0.0.2:P に置く。ゲームのソケットは、同じ番号 P で、先に取る。
        UdpBridge a, b;
        std::string err;
        CHECK(a.StartRemote(&err) && b.StartRemote(&err));
        const UdpAddr pa{"127.0.0.1", a.RemotePort()}, pb{"127.0.0.1", b.RemotePort()};
        RouteKind ra = RouteKind::Failed, rb = RouteKind::Failed;
        std::thread tb([&]() { rb = b.ConnectPeer(&pa, serverAddr, "key-b", 3000, false); });
        ra = a.ConnectPeer(&pb, serverAddr, "key-a", 3000, false);
        tb.join();
        CHECK(ra == RouteKind::Direct && rb == RouteKind::Direct);
        uint16_t revivalPort = 0, hostBridge = 0, guestBridge = 0, P = 0;
        SOCKET revival = TestSocket(&revivalPort);
        { SOCKET t = TestSocket(&P); closesocket(t); }
        SOCKET game = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        BOOL one = TRUE;
        setsockopt(game, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
        sockaddr_in gsa = {};
        gsa.sin_family = AF_INET;
        gsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        gsa.sin_port = htons(P);
        CHECK(bind(game, reinterpret_cast<sockaddr*>(&gsa), sizeof(gsa)) == 0);
        DWORD tv = 1500;
        setsockopt(game, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        CHECK(a.StartLocal(true, revivalPort, 0, &hostBridge, &err));
        CHECK(b.StartLocal(false, 0, P, &guestBridge, &err) && guestBridge == P);
        SendLoop(game, P, "g2h", kGuestBridgeHost);
        CHECK(RecvStr(revival) == "g2h");                                   // ゲーム → 橋 → ホスト
        SendLoop(revival, hostBridge, "h2g");
        CHECK(RecvStr(game) == "h2g");                                      // ホスト → 橋 → ゲーム（自分へ反射せず、ゲームに届く）
        DWORD shortTv = 400;
        setsockopt(revival, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&shortTv), sizeof(shortTv));
        CHECK(RecvStr(revival).empty());                                    // 反射した「h2g」は、ホストへ戻ってこない
        closesocket(revival);
        closesocket(game);
    }
    {
        // 中継: 直結を使わない（forceRelay）。偽のサーバーが、登録した2者の間で、データを転送する
        UdpBridge a, b;
        std::string err;
        CHECK(a.StartRemote(&err) && b.StartRemote(&err));
        RouteKind ra = RouteKind::Failed, rb = RouteKind::Failed;
        std::thread tb([&]() { rb = b.ConnectPeer(nullptr, serverAddr, "key-ok", 3000, true); });
        ra = a.ConnectPeer(nullptr, serverAddr, "key-ok", 3000, true);
        tb.join();
        CHECK(ra == RouteKind::Relay && rb == RouteKind::Relay);
        uint16_t revivalPort = 0, hostBridge = 0, guestBridge = 0, clientPort = 0;
        SOCKET revival = TestSocket(&revivalPort);
        SOCKET client = TestSocket(&clientPort);
        CHECK(a.StartLocal(true, revivalPort, 0, &hostBridge, &err) && b.StartLocal(false, 0, 0, &guestBridge, &err));
        SendLoop(client, guestBridge, "via-relay", kGuestBridgeHost);
        CHECK(RecvStr(revival) == "via-relay");
        {
            // host のゲームが、別のポートで待ち受けた: 橋の渡し先を向け直すと、そちらへ届く（外の経路は、そのまま）
            uint16_t otherPort = 0;
            SOCKET other = TestSocket(&otherPort);
            a.SetHostGamePort(otherPort);
            SendLoop(client, guestBridge, "to-other-port", kGuestBridgeHost);
            CHECK(RecvStr(other) == "to-other-port");
            a.SetHostGamePort(revivalPort);
            closesocket(other);
        }
        // 「続ける／やめる」が、相手に届く（中継）。古い・重複した知らせでは、戻らない
        {
            auto peerIs = [](UdpBridge& br, int round, int choice) {
                int r = 0, ch = 0;
                for (int i = 0; i < 100; ++i) { br.PeerChoice(&r, &ch); if (r == round && ch == choice) { return true; } std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
                return false;
            };
            auto helloIs = [](UdpBridge& br, int want) { for (int i = 0; i < 100; ++i) { if (br.PeerHello() == want) { return true; } std::this_thread::sleep_for(std::chrono::milliseconds(20)); } return false; };
            CHECK(a.PeerHello() == 0);
            a.SendHello(false); CHECK(helloIs(b, 1));
            b.SendHello(true); CHECK(helloIs(a, 2));
            a.SendChoice(1, 0); CHECK(peerIs(b, 1, 0));
            a.SendChoice(1, 1); CHECK(peerIs(b, 1, 1));
            b.SendChoice(1, 2); CHECK(peerIs(a, 1, 2));
            a.SendChoice(1, 0); a.SendChoice(2, 0); CHECK(peerIs(b, 2, 0));
            a.SendChoice(1, 2); std::this_thread::sleep_for(std::chrono::milliseconds(200)); CHECK(peerIs(b, 2, 0));
        }
        closesocket(revival);
        closesocket(client);
        // 登録に失敗（キー違い）→ 失敗
        UdpBridge c;
        CHECK(c.StartRemote(&err));
        CHECK(c.ConnectPeer(nullptr, serverAddr, "wrong-key", 600, true) == RouteKind::Failed);
    }
    {
        // 長く探したあと（10 秒ごとの W に、サーバーが I を返し続ける）でも、中継の登録（K）を受け取れる。
        // 以前は、読まれない I が受信の列（64 個）を埋めて、あとから来る A・K が捨てられ、直結も中継も必ず失敗した（link_failed_*）。
        UdpBridge d;
        std::string err;
        CHECK(d.StartRemote(&err));
        for (int i = 0; i < 80; ++i) { d.SendKeepalive(serverAddr); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(d.ConnectPeer(nullptr, serverAddr, "key-ok", 600, true) == RouteKind::Relay);
    }
    stopServer = true;
    serverThread.join();
    closesocket(server);
}

void TestSessionPoints()
{
    using namespace ranked;
    Session s;
    s.SetAbortOnStart(false);
    s.OnConnecting(); s.OnConnected();
    s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"opponent\":{\"name\":\"B\",\"rank\":\"3dan\"}}", 0);
    s.Accept();
    s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m1\",\"role\":\"host\",\"mode\":\"ranked\",\"relayKey\":\"k\"}", 0);
    CHECK(!s.View(0).myRankKnown && !s.View(0).pointsDeltaKnown);
    const char* g1 = "{\"type\":\"game.result\",\"matchId\":\"m1\",\"gameNo\":1,\"profile\":{\"placement\":false,\"rank\":{\"tier\":12,\"name\":\"2dan\",\"points\":57}},\"change\":{\"pointsDelta\":12}}";
    s.OnMessage(g1, 0);
    s.OnMessage(g1, 0);   // 同じ知らせが2回: 足すのは1回
    SessionView v = s.View(0);
    CHECK(v.myTier == 12 && v.offer.opponentTier == -1);   // rankTier is optional (older servers)
    CHECK(v.myRankKnown && !v.myPlacement && v.myRankName == "2dan" && v.myPoints == 57 && v.pointsDeltaKnown && v.pointsDelta == 12 && v.offer.opponentRank == "3dan");
    {
        // 新しい称号（サーバーは1度しか知らせない）: ためておいて、取り出すと空になる。同じ id は1つにまとめる
        s.OnMessage("{\"type\":\"game.result\",\"matchId\":\"m1\",\"gameNo\":2,\"newTitles\":[\"rank_2dan\",\"veteran_char\"]}", 0);
        s.OnMessage("{\"type\":\"game.result\",\"matchId\":\"m1\",\"gameNo\":2,\"newTitles\":[\"rank_2dan\",7,\"\"]}", 0);
        const std::vector<std::string> nt = s.TakeNewTitles();
        CHECK(nt.size() == 2 && nt[0] == "rank_2dan" && nt[1] == "veteran_char");
        CHECK(s.TakeNewTitles().empty());
    }
    s.OnMessage("{\"type\":\"match.result\",\"matchId\":\"m1\",\"won\":false,\"score\":{\"host\":1,\"guest\":2},\"profile\":{\"placement\":false,\"rank\":{\"tier\":12,\"name\":\"2dan\",\"points\":39}},"
                "\"gameResults\":[{\"gameNo\":1,\"change\":{\"pointsDelta\":12}},{\"gameNo\":2,\"change\":{\"pointsDelta\":-9}},{\"gameNo\":3,\"change\":{\"pointsDelta\":-9}}]}", 0);
    v = s.View(0);
    CHECK(v.myPoints == 39 && v.pointsDeltaKnown && v.pointsDelta == -6);
    CHECK(s.EndedByResult() == 1 && s.TakeMatchEnded() && s.EndedByResult() == 0 && s.LastEndKind() == 1);
    {
        // 自分がやめた（時間切れを含む）: 結果を待たずに終わるが、「やめた」と分かる（画面を残すかどうかを、決められる）
        Session q;
        q.SetAbortOnStart(false);
        q.OnConnecting(); q.OnConnected();
        q.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m9\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"B\"}}", 0);
        q.Accept();
        q.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m9\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
        q.MatchConnected();
        CHECK(q.MatchLeave() && q.EndedByResult() == 3 && q.TakeMatchEnded() && q.LastEndKind() == 3);
    }
    // フリー・認定戦: 増減なし
    s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m2\",\"role\":\"guest\",\"mode\":\"free\",\"opponent\":{\"name\":\"B\"}}", 0);
    s.Accept();
    s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m2\",\"role\":\"guest\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
    CHECK(!s.View(0).myRankKnown && !s.View(0).pointsDeltaKnown && s.View(0).pointsDelta == 0);
    s.OnMessage("{\"type\":\"game.result\",\"matchId\":\"m2\",\"gameNo\":1,\"profile\":{\"placement\":true,\"rank\":null}}", 0);
    CHECK(s.View(0).myRankKnown && s.View(0).myPlacement && !s.View(0).pointsDeltaKnown);
}

// 待っていないスレッドを持ったまま壊しても、強制終了にならない（std::thread のままだと、ここで abort する）
void TestExitSafeThread()
{
    {
        ranked::ExitSafeThread t;
        CHECK(!t.joinable());
        t = std::thread([]() {});
        CHECK(t.joinable());
    }
    {
        ranked::ExitSafeThread t;
        t = std::thread([]() {});
        t.join();
        CHECK(!t.joinable());
    }
}

void TestResultGate()
{
    using namespace ranked;
    ResultGate a, b;
    // 対応していない相手: 何も消さない
    CHECK(!a.OnFrame(3, false) && !a.OnFrame(5, false) && !a.Held());
    CHECK(!a.OnFrame(5, true) && !a.Held());      // 途中で対応が分かっても、その回は、残さない（2台で食い違わないように）
    CHECK(!a.OnFrame(1, true));
    a.Reset();
    // 2台が、同じ画面の並びで、同じフレームだけ消す（分かった時刻が違っていても）
    int cleared = 0;
    for (int i = 0; i < 400; ++i)
    {
        const int screen = i < 50 ? 3 : i < 250 ? 5 : 1;
        const bool ca = a.OnFrame(screen, i >= 10), cb = b.OnFrame(screen, i >= 40);
        CHECK(ca == cb);
        if (ca) { ++cleared; }
        if (i == 50) { CHECK(a.Held() && a.InGuard()); }
        if (i == 200) { CHECK(a.Held() && !a.InGuard() && !ca); }
    }
    CHECK(cleared == ResultGate::kGuardFrames + ResultGate::kAfterFrames && !a.Held());
}

// When the mod looks for a new version while the game is running.
void TestUpdateSchedule()
{
    using namespace ranked::updateschedule;
    const uint32_t kMin = 60u * 1000u, kHour = 60u * kMin;
    // starts at launch, one at a time, then once an hour
    {
        Schedule s;
        CHECK(s.TryStart(1000, false));
        CHECK(!s.TryStart(1000, false) && !s.TryStart(1000 + 5 * kHour, false));      // still running, however long it takes
        s.Finish(Result::UpToDate, 5000);
        CHECK(!s.TryStart(5001, false) && !s.TryStart(5000 + kHour - 1, false));
        CHECK(s.TryStart(5000 + kHour, false));
        s.Finish(Result::UpToDate, 6000 + kHour);
        CHECK(!s.TryStart(6000 + 2 * kHour - 1, false) && s.TryStart(6000 + 2 * kHour, false));
    }
    // never during a match, also not the first one; right after it when it was due meanwhile
    {
        Schedule s;
        CHECK(!s.TryStart(0, true) && !s.TryStart(kHour, true) && s.TryStart(kHour + 1, false));
        s.Finish(Result::UpToDate, 2 * kHour);
        CHECK(!s.TryStart(3 * kHour, true) && !s.TryStart(4 * kHour, true) && s.TryStart(4 * kHour + 1, false));
    }
    // installed: no more checks in this run
    {
        Schedule s;
        CHECK(s.TryStart(1, false));
        s.Finish(Result::Installed, 2);
        CHECK(!s.TryStart(2 + kHour, false) && !s.TryStart(2 + 30 * kHour, false));
    }
    // no answer: again after 1, 5 and 15 minutes, then hourly; an answer starts the count again
    {
        Schedule s;
        uint32_t t = 100;
        CHECK(s.TryStart(t, false));
        for (const uint32_t wait : {kMin, 5 * kMin, 15 * kMin, kHour, kHour})
        {
            s.Finish(Result::CheckFailed, t);
            CHECK(!s.TryStart(t + wait - 1, false) && s.TryStart(t + wait, false));
            t += wait;
        }
        s.Finish(Result::UpToDate, t);
        CHECK(!s.TryStart(t + kHour - 1, false) && s.TryStart(t + kHour, false));
        t += kHour;
        s.Finish(Result::CheckFailed, t);
        CHECK(!s.TryStart(t + kMin - 1, false) && s.TryStart(t + kMin, false));
    }
    // a version that cannot be installed is not downloaded (24 MB) every hour for ever
    {
        Schedule s;
        uint32_t t = 100;
        CHECK(s.TryStart(t, false));
        for (const uint32_t wait : {kMin, 5 * kMin, 15 * kMin, kHour, 6 * kHour, 6 * kHour})
        {
            s.Finish(Result::InstallFailed, t);
            CHECK(!s.TryStart(t + wait - 1, false) && s.TryStart(t + wait, false));
            t += wait;
        }
    }
    // given up for a match: again after it, but not more often than every 3 minutes (matches that are declined one after another)
    {
        Schedule s;
        CHECK(s.TryStart(100, false));
        s.Finish(Result::Postponed, 1000);
        CHECK(!s.TryStart(1000 + 3 * kMin - 1, false) && !s.TryStart(1000 + 10 * kMin, true) && s.TryStart(1000 + 10 * kMin, false));
        s.Finish(Result::Postponed, 2000 + 10 * kMin);
        CHECK(s.TryStart(2000 + 13 * kMin, false));
    }
    // GetTickCount goes back to 0 after 49.7 days
    {
        Schedule s;
        const uint32_t t = 0xFFFFFFFFu - kMin;
        CHECK(s.TryStart(t, false));
        s.Finish(Result::UpToDate, t);
        CHECK(!s.TryStart(0xFFFFFFFFu, false) && !s.TryStart(0, false) && !s.TryStart(t + kHour - 1, false) && s.TryStart(t + kHour, false));
        s.Finish(Result::UpToDate, 0);                                                // finishing exactly at 0 is an ordinary time
        CHECK(!s.TryStart(kHour - 1, false) && s.TryStart(kHour, false));
        s.Finish(Result::UpToDate, 0);
        CHECK(s.TryStart(0x80000000u + kHour, false));                                // more than half of the range later (a very long match)
    }
    // the worst hour stays far below GitHub's 60 requests per hour and address (a check without an answer sends 2 requests)
    for (const Result r : {Result::UpToDate, Result::CheckFailed, Result::InstallFailed, Result::Postponed})
    {
        Schedule s;
        int checks = 0;
        for (uint32_t t = 0; t < kHour; t += 1000) { if (s.TryStart(t, false)) { ++checks; s.Finish(r, t); } }
        CHECK(checks >= 1 && checks <= 20);
    }
}

// The scan of the helper's memory: a region that disappears after VirtualQuery must not end the process.
void TestSafeRegionScan()
{
    namespace ss = netplay::bridge::safe_scan;
    const DWORD kValue = 0x5AFE1234u;
    const size_t kSize = 1024u * 1024u;
    const auto count = [&](const ss::Buffer& b, uintptr_t base, size_t* skipped) {
        size_t n = 0;
        ss::ForEachDword(b, base, base + kSize, kValue, skipped, [&](uintptr_t) { ++n; return true; });
        return n;
    };
    ss::Buffer buf;
    CHECK(buf.get() != nullptr);
    auto* mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    CHECK(mem != nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(mem);
    for (size_t off : {size_t{0}, size_t{8192}, ss::kChunk - 4u, ss::kChunk, kSize - 4u}) { std::memcpy(mem + off, &kValue, 4); }
    size_t skipped = 0;
    CHECK(count(buf, base, &skipped) == 5 && skipped == 0);
    size_t stopped = 0;
    ss::ForEachDword(buf, base, base + kSize, kValue, nullptr, [&](uintptr_t) { ++stopped; return false; });
    CHECK(stopped == 1);
    MEMORY_BASIC_INFORMATION mbi = {};
    CHECK(VirtualQuery(buf.get(), &mbi, sizeof(mbi)) == sizeof(mbi) && buf.Owns(mbi));
    CHECK(VirtualQuery(mem, &mbi, sizeof(mbi)) == sizeof(mbi) && !buf.Owns(mbi));
    VirtualFree(mem + 4096, 4096, MEM_DECOMMIT);                      // one page is gone: the hits around it are still found
    CHECK(count(buf, base, &skipped) == 5 && skipped == 1);
    DWORD old = 0;
    VirtualProtect(mem + 8192, 4096, PAGE_NOACCESS, &old);            // the page with a hit cannot be read any more
    skipped = 0;
    CHECK(count(buf, base, &skipped) == 4 && skipped == 2);
    VirtualFree(mem, 0, MEM_RELEASE);                                 // everything is gone after it was queried
    skipped = 0;
    CHECK(count(buf, base, &skipped) == 0 && skipped == kSize / 4096u);

    // the same with another thread taking pages away and giving them back all the time
    mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    std::memcpy(mem, &kValue, 4);
    std::atomic<bool> stop{false};
    std::thread other([&] {
        while (!stop.load())
        {
            VirtualFree(mem + 65536, kSize - 65536, MEM_DECOMMIT);
            VirtualAlloc(mem + 65536, kSize - 65536, MEM_COMMIT, PAGE_READWRITE);
        }
    });
    size_t runs = 0, bad = 0, gone = 0;
    const DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < 1500)
    {
        if (count(buf, reinterpret_cast<uintptr_t>(mem), &gone) != 1) { ++bad; }
        ++runs;
    }
    stop = true;
    other.join();
    VirtualFree(mem, 0, MEM_RELEASE);
    CHECK(bad == 0 && runs > 20 && gone > 0);                         // gone > 0: the pages really went away during the scans
}

void TestAutoRestart()
{
    using namespace ranked::autorestart;
    Gate g;
    CHECK(!g.Tick(true, 1000, 8000));            // 条件が成り立ち始めた
    CHECK(!g.Tick(true, 8999, 8000));            // まだ 8 秒たっていない
    CHECK(g.Tick(true, 9000, 8000));             // 8 秒続いた
    CHECK(!g.Tick(false, 9500, 8000));           // 途切れたら、数え直す
    CHECK(!g.Tick(true, 10000, 8000));
    CHECK(!g.Tick(true, 17999, 8000));
    CHECK(g.Tick(true, 18000, 8000));
    Gate w;                                      // GetTickCount が一周する境目
    CHECK(!w.Tick(true, 0xFFFFFFF0u, 8000));
    CHECK(!w.Tick(true, 0x00000100u, 8000));     // 一周後、0x110 ms しかたっていない
    CHECK(w.Tick(true, 0xFFFFFFF0u + 8000u, 8000));
    CHECK(ResumeMode("ranked", "0.1.36", "0.1.36") == "ranked" && ResumeMode("both", "0.1.36", "0.1.36") == "both" && ResumeMode("free", "0.1.36", "0.1.36") == "free");
    CHECK(ResumeMode("ranked", "0.1.36", "0.1.35").empty());   // 入れ替わっていない
    CHECK(ResumeMode("ranked", "", "").empty() && ResumeMode("x", "0.1.36", "0.1.36").empty() && ResumeMode("", "0.1.36", "0.1.36").empty());
    CHECK(StripProgramToken(L"\"C:\\Games\\EFZ\\efz.exe\" -w --x 1") == L"-w --x 1");
    CHECK(StripProgramToken(L"C:\\EFZ\\efz.exe") == L"");
    CHECK(StripProgramToken(L"  efz.exe   a b ") == L"a b ");
    CHECK(DirectoryOf(L"C:\\Games\\EFZ\\efz.exe") == L"C:\\Games\\EFZ");
    const std::wstring cmd = BuildRelaunchCommand(L"C:\\Games\\EFZ\\efz.exe", L"\"C:\\Games\\EFZ\\efz.exe\" -w");
    CHECK(cmd.find(L"cmd.exe /d /s /c \"") == 0);
    CHECK(cmd.find(L"start \"\" /d \"C:\\Games\\EFZ\" \"C:\\Games\\EFZ\\efz.exe\" -w\"") != std::wstring::npos);
    CHECK(BuildRelaunchCommand(L"C:\\a\\efz.exe", L"efz.exe").find(L"efz.exe\"\"") != std::wstring::npos);   // 引数なし
}

// NETPLAY 側の対戦の間は、探索を休み、終わったら探し直す
void TestNetplayHold()
{
    using P = SessionPhase;
    using Act = NetplayHold::Act;
    const auto sess = [](int phase) { NetplaySession s; s.phase = phase; return s; };
    const NetplaySession none, joining = sess(1), delay = sess(2), playing = sess(3);
    NetplaySession hostWait = sess(1); hostWait.hostRole = true; hostWait.hostWaiting = true;
    NetplaySession challenge = hostWait; challenge.lobbyChallenge = true;
    NetplaySession hostPeer = hostWait; hostPeer.hostWaiting = false;
    NetplaySession own = playing; own.ranked = true;

    // どの状態で休むか
    CHECK(HoldsSearch(joining) && HoldsSearch(delay) && HoldsSearch(playing));
    CHECK(HoldsSearch(challenge) && HoldsSearch(hostPeer));
    CHECK(!HoldsSearch(none) && !HoldsSearch(sess(4)) && !HoldsSearch(sess(5)));
    CHECK(!HoldsSearch(hostWait));   // HOST で待っているだけ
    CHECK(!HoldsSearch(own));        // ランクマの対戦自身のセッション
    hostWait.phase = 2; CHECK(HoldsSearch(hostWait)); hostWait.phase = 1;

    {   // 対戦が始まったら列を抜け、終わって 10 秒で再開。戻る途中の時間は数えない
        NetplayHold h;
        CHECK(h.Update(1000, none, P::Queued, false, false) == Act::None && !h.Holding());
        CHECK(h.Update(1100, joining, P::Queued, false, false) == Act::LeaveQueue && h.Holding());
        CHECK(h.Update(1200, joining, P::Connected, false, false) == Act::None);
        CHECK(h.Update(2000, playing, P::Connected, false, false) == Act::None);
        CHECK(h.Update(60000, sess(5), P::Connected, false, true) == Act::None);
        CHECK(h.Update(69999, sess(5), P::Connected, false, false) == Act::None && h.Holding());
        CHECK(h.Update(70000, sess(5), P::Connected, false, false) == Act::Resume && !h.Holding());
        CHECK(h.Update(70100, none, P::Queued, false, false) == Act::None);
    }
    {   // つながらなかった・取り消した: 3 秒で再開。その間にやり直したら、休んだまま
        NetplayHold h;
        CHECK(h.Update(1000, challenge, P::Queued, false, false) == Act::LeaveQueue);
        CHECK(h.Update(2000, sess(4), P::Connected, false, false) == Act::None);
        CHECK(h.Update(3000, joining, P::Connected, false, false) == Act::None);
        CHECK(h.Update(5999, none, P::Connected, false, false) == Act::None && h.Holding());
        CHECK(h.Update(6000, none, P::Connected, false, false) == Act::Resume);
    }
    {   // 行き違いで届いた成立は辞退。両者の承諾まで進んでいたら、やめる
        NetplayHold h;
        CHECK(h.Update(1000, none, P::Queued, false, false) == Act::None);
        CHECK(h.Update(1100, joining, P::Found, false, false) == Act::Decline && h.Holding());
        CHECK(h.Update(1200, joining, P::Starting, false, false) == Act::Abort);
        CHECK(h.Update(1300, playing, P::Found, false, false) == Act::Decline);
        CHECK(h.Update(1400, sess(5), P::Found, false, false) == Act::Decline);   // 落ち着くまでの間も
    }
    {   // 成立が先: あとから HOST に相手が来ても、ランクマを優先する。成立が流れたら、休む
        NetplayHold h;
        CHECK(h.Update(1000, hostWait, P::Found, false, false) == Act::None);
        CHECK(h.Update(1100, hostPeer, P::Accepted, false, false) == Act::None && !h.Holding());
        CHECK(h.Update(1200, hostPeer, P::Connected, false, false) == Act::LeaveQueue && h.Holding());
    }
    {   // ランクマの対戦中は、何もしない。そのあとも、残りを引きずらない
        NetplayHold h;
        CHECK(h.Update(1000, own, P::Playing, true, false) == Act::None && !h.Holding());
        CHECK(h.Update(1100, hostPeer, P::Playing, true, false) == Act::None && !h.Holding());
        CHECK(h.Update(1200, none, P::Connected, false, false) == Act::None && !h.Holding());
    }
    {   // 列を抜ける知らせは、Connected のときも出せる（サーバーが列へ戻していることがある）
        Session s;
        CHECK(!s.LeaveQueue());
        s.OnConnecting(); s.OnConnected();
        CHECK(s.LeaveQueue());
        const auto out = s.TakeOutbox();
        CHECK(out.size() == 1 && out[0] == "{\"type\":\"queue.leave\"}");
        CHECK(s.Search("free", 1000)); s.TakeOutbox();
        CHECK(s.LeaveQueue() && s.View(1000).phase == P::Connected && s.TakeOutbox().size() == 1);
        // 休んでいる間も、フレンドの知らせは届く（バッジの更新）。探索の状態は変わらない
        CHECK(!s.TakeFriendsChanged());
        s.OnMessage("{\"type\":\"friends.changed\"}", 1100);
        CHECK(s.TakeFriendsChanged() && !s.TakeFriendsChanged());
        CHECK(s.View(1100).phase == P::Connected && s.TakeOutbox().empty());
    }
}

void TestRankedGuard()
{
    using A = netplay::menu::NetplayMenuAction;
    // actions that start a session (or lead to one) are blocked while a ranked match is on
    for (A a : {A::OpenHost, A::OpenJoin, A::OpenPlayerRooms, A::OpenLobby, A::HostStart, A::JoinConnect, A::PlayerRoomsOpenJoin, A::PlayerRoomsOpenCreate,
                A::PlayerRoomsJoin, A::PlayerRoomsCreate, A::LobbySlot0, A::LobbySlot3, A::LobbySlot5, A::LobbyPlaying0})
    {
        CHECK(BlocksDuringRanked(a));
    }
    // screens the game cannot be led back from while a match is found: settings (6) and replay select (8) only
    CHECK(LeaveScreenStuck(6) && LeaveScreenStuck(8));
    for (int sc : {0, 1, 2, 3, 4, 5, 7, 255}) { CHECK(!LeaveScreenStuck(sc)); }
    // first-registration name: the untouched defaults are blank-initialised so the person has to choose
    CHECK(IsDefaultPlayerName("") && IsDefaultPlayerName("  ") && IsDefaultPlayerName("EFZplayer") && IsDefaultPlayerName("EfzPlayer") && IsDefaultPlayerName("efzplayer ") && IsDefaultPlayerName(" EFZPLAYER"));
    CHECK(!IsDefaultPlayerName("EFZplayer2") && !IsDefaultPlayerName("Efz Player") && !IsDefaultPlayerName("taro") && !IsDefaultPlayerName("\xE3\x81\xB2\xE3\x82\x85\xE3\x81\xAA"));
    // host listener on the wrong port: the detail carries the port (<= 40 chars, [a-z0-9_]); give up after 5 s, not before
    CHECK(HostPortMismatchDetail(10801) == "host_listener_port_mismatch_10801");
    CHECK(HostPortMismatchDetail(65535).size() <= 40);
    // sync mismatch: the detail carries both sides' values (mine first: game, p1, p2), "r" when both claim the same role
    CHECK(SyncMismatchDetail(1, 'g', 5, 12, 1, 'h', 12, 5) == "sync_mismatch_1_5_12_1_12_5");
    CHECK(SyncMismatchDetail(2, 'h', 0, 255, 1, 'h', 3, 4) == "sync_mismatch_2_0_255_1_3_4r");
    CHECK(SyncMismatchDetail(1000, 'h', 999, -1, -3, 0, 70000, 255) == "sync_mismatch_99_255_255_0_255_255");
    CHECK(SyncMismatchDetail(99, 'h', 255, 255, 99, 'h', 255, 255).size() <= 40);
    // the session ended during a match: where, by which signal, how long the opponent's mod had been silent, and the two answers (server: ^[a-z0-9_]{1,40}$)
    {
        SessionEndInfo e;
        e.held = true; e.screen = 5; e.signals = kEndConsole; e.text = "Opponent quit or timed out."; e.heardAgoMs = 420; e.heardAgoEndMs = 5440; e.round = 1; e.mine = 0; e.peer = 0;
        CHECK(SessionEndDetail(e) == "session_ended_h_s5_peer_r4_54_c00");
        e.signals = kEndQuit | kEndConsole | kEndExit; e.peer = 2; e.mine = 1;
        CHECK(SessionEndDetail(e) == "session_ended_h_s5_quit_r4_54_c12");
        e.signals = kEndHelper | kEndExit; e.peer = -1;
        CHECK(SessionEndDetail(e) == "session_ended_h_s5_helper_r4_54_c1x");
        e.signals = kEndExit;
        CHECK(SessionEndDetail(e) == "session_ended_h_s5_exit_r4_54_c1x");
        SessionEndInfo n;   // not on the result screen: sent at once; never heard, never asked
        n.screen = 3;
        CHECK(SessionEndDetail(n) == "session_ended_n_s3_none_rx_cxx");
        const auto sig = [&n](const char* origin, const char* text) { n.origin = origin; n.text = text; const std::string d = SessionEndDetail(n); return d.size() > 19 ? d.substr(19, d.find("_rx") - 19) : d; };
        CHECK(sig("quit_ring", "Opponent quit or timed out.") == "quit");
        CHECK(sig("console_error_disconnect", "Opponent quit or timed out.") == "peer" && sig("bypass_stall_console_error", "") == "cons");
        CHECK(sig("console_error_disconnect", "DESYNC detected") == "desync" && sig("", "State not recoverable") == "desync" && sig("", "Something else") == "cons");
        CHECK(sig("tick_exitprocess", "") == "exit" && sig("frame_exitprocess", "") == "exit" && sig("helper_death_watchdog", "") == "helper");
        CHECK(sig("bypass_stall_syncframe_stalled", "") == "stall" && sig("bypass_stall_wall_timeout", "") == "stall" && sig("unknown", "") == "none");
        // the longest one still fits, and nothing but [a-z0-9_] ever gets in
        SessionEndInfo w;
        w.held = true; w.screen = 100000; w.signals = kEndHelper; w.heardAgoMs = w.heardAgoEndMs = 99999999999LL; w.round = 3; w.mine = 77; w.peer = -5; w.text = "10.0.0.1 NAME";
        const std::string longest = SessionEndDetail(w);
        CHECK(longest == "session_ended_h_s99_helper_r999_999_cxx" && longest.size() <= 40);
        for (const char* text : {"", "10.0.0.1 NAME", "desync!", "Opponent quit or timed out."})
        {
            w.signals = kEndConsole; w.text = text;
            const std::string d = SessionEndDetail(w);
            CHECK(d.size() <= 40 && d.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos);
        }
        CHECK(std::string(AbortNotice("self", SessionEndDetail(e))) == "MATCH ABORTED");
    }
    // could not leave the game screen in time: the detail says where it started, where it is now, and how far the return got (server: ^[a-z0-9_]{1,40}$)
    CHECK(LeaveTimeoutDetail(3, 3, 7, true, true, false, false) == "leave_game_screen_timeout_3_3_7rp");
    CHECK(LeaveTimeoutDetail(1, 0, 10, false, false, true, true) == "leave_game_screen_timeout_1_0_10mt");
    CHECK(LeaveTimeoutDetail(255, 255, 12, false, false, false, false) == "leave_game_screen_timeout_255_255_12");
    CHECK(LeaveTimeoutDetail(255, 255, 12, true, true, true, true).size() <= 40);
    CHECK(LeaveTimeoutDetail(70000, 4000000000u, -5, true, true, true, true) == "leave_game_screen_timeout_255_255_0rpmt");
    // 自分のゲームの待ち受けが、別のポートで開いた: 採用の対象。ほかのプロセスのもの・同じポート・見えていないものは、対象外
    CHECK(HostListenerOnOtherPort(true, true, 22223, 10800));
    CHECK(!HostListenerOnOtherPort(true, false, 22223, 10800) && !HostListenerOnOtherPort(true, true, 10800, 10800));
    CHECK(!HostListenerOnOtherPort(false, true, 22223, 10800) && !HostListenerOnOtherPort(true, true, 0, 10800));
    CHECK(!PortMismatchGivesUp(0) && !PortMismatchGivesUp(4999) && PortMismatchGivesUp(5000) && PortMismatchGivesUp(30000));
    // the rest (options, battle log, going back, editing a field, leaving) keeps working
    for (A a : {A::OpenBattleLog, A::OpenOptions, A::LeaveNetplay, A::BackToMain, A::HostEditPort, A::JoinEditAddress, A::JoinEditPort, A::NicknameEdit,
                A::PlayerRoomsRefresh, A::OptionRow0, A::BattleLogBrowseMine})
    {
        CHECK(!BlocksDuringRanked(a));
    }
    // the host's listener: only our port counts
    CHECK(HostListenerIsOurs(true, true, true, 10800, 10800));
    CHECK(!HostListenerIsOurs(true, true, true, 10801, 10800));   // the NETPLAY menu's host (10801)
    CHECK(!HostListenerIsOurs(false, true, true, 10800, 10800));
    CHECK(!HostListenerIsOurs(true, false, true, 10800, 10800));
    CHECK(!HostListenerIsOurs(true, true, false, 10800, 10800));
    // a failed start counts only when it happened after we asked for it
    CHECK(StartFailedAfter(4, 5000, 5000));
    CHECK(StartFailedAfter(4, 5100, 5000));
    CHECK(!StartFailedAfter(4, 4000, 5000));    // the Failed of an earlier match
    CHECK(!StartFailedAfter(1, 6000, 5000));    // connecting: fine
    CHECK(!StartFailedAfter(5, 6000, 5000));    // the ended session of the last match: not a failure of this start
    CHECK(StartFailedAfter(4, 10, 0xFFFFFF00u + 0x10));   // the tick counter wraps
    // why the start failed, as a short code for the server log: never the text itself, always accepted by the server ([a-z0-9_], 1-40 chars)
    CHECK(StartFailDetail(true, "Session already active", false) == "start_session_failed_already_active");
    CHECK(StartFailDetail(true, "session start already in progress", false) == "start_session_failed_start_running");
    CHECK(StartFailDetail(true, "[Wine] CreateProcess(EfzRevival.exe) failed", false) == "start_session_failed_create_process");
    CHECK(StartFailDetail(true, "Self injection failed", false) == "start_session_failed_inject");
    CHECK(StartFailDetail(true, "connect to 192.0.2.1 failed", true) == "start_session_failed_console_error");
    CHECK(StartFailDetail(true, "C:\\Users\\someone", false) == "start_session_failed_other" && StartFailDetail(true, nullptr, false) == "start_session_failed_other");
    CHECK(StartFailDetail(false, "Session already active", false) == "start_session_failed_not_ready");   // left over from an earlier start
    // the helper could not be started: the Windows error number tells why (2 = no file, 5 = denied, 225 = blocked as a virus). The number only fits this reason
    CHECK(StartFailDetail(true, "CreateProcess(EfzRevival.exe) failed", false, 5) == "start_session_failed_create_5");
    CHECK(StartFailDetail(true, "[Wine] CreateProcess(EfzRevival.exe) failed", false, 225) == "start_session_failed_create_225");
    CHECK(StartFailDetail(true, "CreateProcess(EfzRevival.exe) failed", false, 0) == "start_session_failed_create_process");
    CHECK(StartFailDetail(true, "CreateProcess(EfzRevival.exe) failed", false, 0xFFFFFFFFu).size() <= 40);
    CHECK(StartFailDetail(true, "Self injection failed", false, 5) == "start_session_failed_inject");
    CHECK(StartFailDetail(true, "CreateProcess(EfzRevival.exe) failed", true, 5) == "start_session_failed_console_error");
    CHECK(StartFailDetail(false, "CreateProcess(EfzRevival.exe) failed", false, 5) == "start_session_failed_not_ready");
    // the guest learns of a failed start only while connecting: a known start failure keeps its reason, everything else stays handshake_failed
    CHECK(HandshakeFailDetail(true, "CreateProcess(EfzRevival.exe) failed", false, 2) == "start_session_failed_create_2");
    CHECK(HandshakeFailDetail(true, "Self injection failed", false, 0) == "start_session_failed_inject");
    CHECK(HandshakeFailDetail(true, "connect to 192.0.2.1 failed", true, 2) == "handshake_failed");
    CHECK(HandshakeFailDetail(true, "something new", false, 2) == "handshake_failed" && HandshakeFailDetail(true, nullptr, false, 2) == "handshake_failed");
    CHECK(HandshakeFailDetail(false, "CreateProcess(EfzRevival.exe) failed", false, 2) == "handshake_failed");   // left over, or the session ended
    for (const char* t : {"Session already active", "session start already in progress", "start canceled", "Could not start the netplay worker. Please try again.",
                          "Previous external Revival launcher is still exiting; try again shortly.", "Tournament cleanup is still in progress; try again after returning to title.",
                          "Revival netplay session Protocol setup failed.", "IPC setup failed", "EfzRevival.dll unavailable", "Unsupported EfzRevival.dll profile", "EfzRevival.ini write failed",
                          "[Wine] failed to get self module path", "CreateProcess(EfzRevival.exe) failed", "[Wine] DLL injection failed", "IAT patch failed",
                          "Helper console capture worker unavailable", "Failed to resume EfzRevival helper main thread", "Helper process-exit watcher unavailable",
                          "EfzRevival process ended during connect", "Invalid Revival netplay session address or port."})
    {
        const std::string d = StartFailDetail(true, t, false);
        CHECK(d != "start_session_failed_other" && d.size() <= 40 && d.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos);
    }
}

void TestSyncCheck()
{
    using V = SyncCheck::Verdict;
    // payload
    int n = 0, a = 0, b = 0; char r = 0;
    CHECK(ParseGamePayload(BuildGamePayload(2, 'g', 6, 17), &n, &r, &a, &b) && n == 2 && r == 'g' && a == 6 && b == 17);
    CHECK(ParseGamePayload("G1:h:255,255", &n, &r, &a, &b) && a == 255 && b == 255);
    for (const char* bad : {"", "G", "G1:h:1", "G0:h:1,2", "G1:x:1,2", "G1:h:1,2,3", "G1:h:256,1", "G1:h:1,", "H1", "C1:1", "G1:h:1,2 ", "G100:h:1,2", "G1h:1,2"}) { CHECK(!ParseGamePayload(bad, &n, &r, &a, &b)); }

    // matching values: Match, never Mismatch
    SyncCheck m;
    m.OnPeer(1, 'g', 6, 4, 1000);
    CHECK(m.Step(1100, 1, 'h', 6, 4, true) == V::Match && m.ConfirmedGame() == 1);
    // same character on both sides is fine
    SyncCheck same;
    same.OnPeer(1, 'g', 6, 6, 1000);
    CHECK(same.Step(1100, 1, 'h', 6, 6, true) == V::Match);

    // nothing from the opponent (older version / launcher): waits forever, never aborts
    SyncCheck silent;
    for (uint32_t t = 1000; t < 60000; t += 500) { CHECK(silent.Step(t, 1, 'h', 6, 4, true) == V::Waiting); }
    CHECK(!silent.Heard());

    // mismatch: needs 3 evaluations and 5 s of the same values
    SyncCheck bad;
    uint32_t t = 1000;
    bad.OnPeer(1, 'g', 6, 5, t);
    CHECK(bad.Step(t, 1, 'h', 6, 4, true) == V::Waiting);
    bool got = false;
    for (int i = 0; i < 30 && !got; ++i)
    {
        t += 500;
        bad.OnPeer(1, 'g', 6, 5, t);   // the opponent keeps reporting the same value
        const V v = bad.Step(t, 1, 'h', 6, 4, true);
        if (v == V::Mismatch) { got = true; CHECK(t - 1000 >= SyncCheck::kPersistMs); }
    }
    CHECK(got && bad.Mismatched());
    CHECK(bad.Step(t + 100, 1, 'h', 6, 4, true) == V::Mismatch);   // it stays

    // a value that changes before the time is up starts the count again (character select not finished on one side)
    SyncCheck flip;
    t = 1000;
    flip.OnPeer(1, 'g', 6, 5, t);
    for (int i = 0; i < 8; ++i)   // 4 s of mismatch
    {
        t += 500; flip.OnPeer(1, 'g', 6, 5, t);
        CHECK(flip.Step(t, 1, 'h', 6, 4, true) != V::Mismatch);
    }
    t += 500; flip.OnPeer(1, 'g', 6, 4, t);   // the opponent's value now agrees
    CHECK(flip.Step(t, 1, 'h', 6, 4, true) == V::Match);
    t += 500; flip.OnPeer(1, 'g', 6, 5, t);   // disagrees again: the count starts over
    CHECK(flip.Step(t, 1, 'h', 6, 4, true) == V::Waiting);
    for (int i = 0; i < 8; ++i) { t += 500; flip.OnPeer(1, 'g', 6, 5, t); CHECK(flip.Step(t, 1, 'h', 6, 4, true) != V::Mismatch || i >= 7); }

    // not on the battle screen, unknown values, stale or unknown reports: no decision
    SyncCheck w;
    w.OnPeer(1, 'g', 6, 5, 1000);
    for (uint32_t k = 1000; k < 20000; k += 500) { CHECK(w.Step(k, 1, 'h', 6, 4, false) == V::Waiting); }
    for (uint32_t k = 20000; k < 40000; k += 500) { CHECK(w.Step(k, 1, 'h', 255, 4, true) == V::Waiting); }
    SyncCheck stale;
    stale.OnPeer(1, 'g', 6, 5, 1000);
    for (uint32_t k = 6000; k < 40000; k += 500) { CHECK(stale.Step(k, 1, 'h', 6, 4, true) == V::Waiting); }   // the report is older than kFreshMs
    SyncCheck unk;
    for (uint32_t k = 1000; k < 30000; k += 500) { unk.OnPeer(1, 'g', 255, 4, k); CHECK(unk.Step(k, 1, 'h', 6, 4, true) == V::Waiting); }

    // a late packet of an earlier game never counts for the current one
    SyncCheck late;
    late.OnPeer(1, 'g', 6, 4, 1000);
    CHECK(late.Step(1100, 1, 'h', 6, 4, true) == V::Match);
    late.OnPeer(2, 'g', 9, 9, 5000);   // game 2 reported by the opponent (characters changed)
    for (uint32_t k = 5000; k < 20000; k += 500) { late.OnPeer(1, 'g', 6, 4, k); late.OnPeer(2, 'g', 9, 9, k); CHECK(late.Step(k, 2, 'h', 9, 9, true) != V::Mismatch); }
    // the opponent is still on game 1 while this side is on game 2: waits (no report for game 2 yet)
    SyncCheck behind;
    for (uint32_t k = 1000; k < 20000; k += 500) { behind.OnPeer(1, 'g', 6, 4, k); CHECK(behind.Step(k, 2, 'h', 9, 9, true) == V::Waiting); }

    // both claim the same role: a mismatch even when the characters agree
    SyncCheck role;
    t = 1000;
    bool roleBad = false;
    for (int i = 0; i < 30 && !roleBad; ++i) { t += 500; role.OnPeer(1, 'h', 6, 4, t); roleBad = role.Step(t, 1, 'h', 6, 4, true) == V::Mismatch; }
    CHECK(roleBad);

    // the game number changes: the count restarts
    SyncCheck g2;
    t = 1000;
    for (int i = 0; i < 8; ++i) { t += 500; g2.OnPeer(1, 'g', 6, 5, t); CHECK(g2.Step(t, 1, 'h', 6, 4, true) != V::Mismatch); }
    t += 500; g2.OnPeer(2, 'g', 6, 4, t);
    CHECK(g2.Step(t, 2, 'h', 6, 4, true) == V::Match);

    // wire: a report is carried as a 'Y' control packet that an older version treats like "ready" (no crash, nothing else happens)
    CHECK(BuildGamePayload(1, 'h', 6, 4) == "G1:h:6,4");

    // the notice of a void match
    Session s; s.SetAbortOnStart(false); s.OnConnecting(); s.OnConnected(); s.Search("free", 0); s.TakeOutbox();
    s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"mv\",\"role\":\"host\",\"mode\":\"free\",\"opponent\":{\"name\":\"Z\"}}", 0);
    s.Accept(); s.TakeOutbox();
    s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"mv\",\"role\":\"host\",\"mode\":\"free\",\"relayKey\":\"k\"}", 0);
    CHECK(s.MatchAbort("self", "sync_mismatch"));
    const auto ob = s.TakeOutbox();
    CHECK(ob.size() == 1 && ob[0].find("\"detail\":\"sync_mismatch\"") != std::string::npos && ob[0].find("\"self\"") != std::string::npos);
    CHECK(s.View(0).notice == "MATCH VOID - THE SCREENS DIFFERED");
    // the same notice when the detail also carries the values (what ranked_match really sends)
    CHECK(std::string(AbortNotice("self", SyncMismatchDetail(1, 'g', 5, 12, 1, 'h', 12, 5))) == "MATCH VOID - THE SCREENS DIFFERED");
    CHECK(std::string(AbortNotice("self", LeaveTimeoutDetail(3, 3, 7, true, true, false, false))) == "MATCH ABORTED");
    CHECK(std::string(AbortNotice("self", "")) == "MATCH ABORTED" && std::string(AbortNotice("quit", "sync_mismatch_1_1_1_1_1_1")) == "MATCH ENDED");
}

void TestBetween()
{
    using namespace ranked;
    int r = 0, ch = 0;
    CHECK(ParseChoicePayload(BuildChoicePayload(12, 2), &r, &ch) && r == 12 && ch == 2);
    for (const char* bad : {"", "C", "C:1", "C0:1", "C1:3", "C1:", "C1:11", "Cx:1", "C1234:1", "D1:1"}) { CHECK(!ParseChoicePayload(bad, &r, &ch)); }

    BetweenSync s;
    CHECK(!s.IsOpen() && !s.TakeSend(100));
    s.Open(1, 1000);
    CHECK(s.IsOpen() && s.TakeSend(1000) && !s.TakeSend(1050) && s.TakeSend(1150) && s.SecondsLeft(1000) == 20 && s.SecondsLeft(21000) == 0);
    s.Step(2000, 1, kBetweenContinue);                 // 相手だけ「続ける」: 自分が選ぶまで、閉じない
    CHECK(s.IsOpen() && s.Peer() == kBetweenContinue);
    s.Choose(kBetweenContinue, 3000);
    s.Choose(kBetweenQuit, 3010);                      // 答えは、最初の1回だけ
    CHECK(s.Mine() == kBetweenContinue);
    s.Step(3020, 1, kBetweenContinue);
    CHECK(!s.IsOpen() && s.TakeSend(3200) && !s.TakeSend(9000));   // 閉じたあとも、しばらく伝え続ける

    s.Open(1, 1000); s.Choose(kBetweenContinue, 2000);
    s.Step(15000, 1, kBetweenChoosing); CHECK(s.IsOpen());         // 相手が選んでいる間は、待つ
    s.Step(16000, 1, kBetweenQuit); CHECK(s.IsOpen() && s.Peer() == kBetweenQuit);
    s.Open(1, 1000); s.Choose(kBetweenContinue, 2000);
    s.Step(4000, 0, 0); CHECK(s.IsOpen());
    s.Step(5000, 0, 0); CHECK(!s.IsOpen());                        // 何も届かない（古い版）: 待ち続けない
    s.Open(2, 1000); s.Choose(kBetweenContinue, 1100);
    s.Step(1200, 1, kBetweenContinue); CHECK(s.IsOpen() && s.Peer() == kBetweenUnknown);   // 前の回の答えは、使わない
    s.Open(1, 1000); s.Step(1100, 2, kBetweenChoosing); CHECK(s.Peer() == kBetweenContinue);
}

// 対戦のあと、元のトレーニングへ戻す: 控えの条件、進める・待つ・あきらめる、選び直しの入力
void TestReturnMute()
{
    // 隠している間だけ、音を消す。着いた・次の対戦が始まった・あきらめた、のどれでも、すぐ戻す
    ranked::MuteHold h;
    CHECK(!h.Want(1000, false) && h.Want(2000, true) && h.Want(9000, true) && !h.Want(9016, false));
    CHECK(h.Want(20000, true) && !h.Want(20016, false));
    // 隠すのが終わらなくても、消したままにしない
    CHECK(h.Want(30000, true) && h.Want(30000 + ranked::kMuteLimitMs - 1, true) && !h.Want(30000 + ranked::kMuteLimitMs, true));
    CHECK(!h.Want(30000 + ranked::kMuteLimitMs + 5000, true));            // 時間切れのあと、同じ回では、消し直さない
    CHECK(!h.Want(99000, false) && h.Want(99100, true));

    // 利用者が、前から消していた音は、触らない・戻さない
    ranked::MuteLedger l;
    CHECK(l.Take("game", false) && l.Owns("game"));
    CHECK(!l.Take("game", true) && l.Owns("game"));                     // こちらが消したもの: そのまま
    CHECK(l.Take("game", false));                                        // 音の出口が作り直されて、消音が外れた: もう一度消す
    CHECK(!l.Take("other", true) && !l.Owns("other"));
    // 途中で落ちたときの控え: 次の起動で、こちらが消したものだけを戻す
    ranked::MuteLedger n;
    n.Load(l.Save());
    CHECK(n.Owns("game") && !n.Owns("other") && !n.Empty());
    n.Release("game");
    CHECK(n.Empty() && n.Save().empty());
    n.Load("a\r\n\nb\n");
    CHECK(n.Owns("a") && n.Owns("b") && !n.Owns(""));
}

void TestOriginReturn()
{
    using namespace ranked;
    OriginSnapshot s;
    CHECK(!OriginRestorable(s));
    s.valid = true; s.screen = 3; s.mode = 1;
    s.col[0] = 2; s.row[0] = 1; s.color[0] = 3; s.col[1] = 0; s.row[1] = 4; s.color[1] = 1; s.stage = 20;
    CHECK(OriginRestorable(s));
    { OriginSnapshot t = s; t.mode = 4; CHECK(!OriginRestorable(t)); }       // 対人戦は戻さない
    { OriginSnapshot t = s; t.screen = 1; CHECK(!OriginRestorable(t)); }     // キャラクター選択の途中は戻さない
    { OriginSnapshot t = s; t.col[1] = -1; CHECK(!OriginRestorable(t)); }    // 相手のキャラが分からない
    { OriginSnapshot t = s; t.color[0] = -1; CHECK(OriginRestorable(t)); }   // カラーだけ分からない: 戻す

    OriginContext c;
    CHECK(DecideOrigin(s, c) == OriginStep::Idle);
    c.requested = true;
    CHECK(DecideOrigin(s, c) == OriginStep::Drive);
    CHECK(DecideOrigin(OriginSnapshot(), c) == OriginStep::GiveUp);
    { OriginContext d = c; d.returning = true; CHECK(DecideOrigin(s, d) == OriginStep::Wait); }
    { OriginContext d = c; d.sessionBusy = true; CHECK(DecideOrigin(s, d) == OriginStep::Wait); }
    { OriginContext d = c; d.sessionBusy = true; d.elapsedMs = kOriginLimitMs + 1; CHECK(DecideOrigin(s, d) == OriginStep::GiveUp); }
    { OriginContext d = c; d.matchActive = true; d.elapsedMs = kOriginLimitMs + 1; CHECK(DecideOrigin(s, d) == OriginStep::Wait); }   // 次の対戦中は、時間切れにしない

    { OriginContext d = c; d.enabled = false; CHECK(DecideOrigin(s, d) == OriginStep::GiveUp); }   // 途中で OFF にした: 隠したままにしない
    { OriginContext d = c; d.enabled = false; d.matchActive = true; CHECK(DecideOrigin(s, d) == OriginStep::GiveUp); }

    // 成立したとき: 戻る途中なら、控えたものを、次の対戦のあとまで持ち越す。いまの画面（タイトル・キャラクター選択）で上書きしない
    CHECK(OriginOnMatchStart(true, false, true) == OriginStart::Capture);
    CHECK(OriginOnMatchStart(true, false, false) == OriginStart::Drop);      // メニューから探した: 前の控えを残さない
    CHECK(OriginOnMatchStart(true, true, true) == OriginStart::Keep);
    CHECK(OriginOnMatchStart(true, true, false) == OriginStart::Keep);       // 戻る途中の NETPLAY メニュー・タイトルで成立
    CHECK(OriginOnMatchStart(false, false, true) == OriginStart::Drop);
    CHECK(OriginOnMatchStart(false, true, true) == OriginStart::Drop);       // OFF

    // 対戦のあと: 握手の途中で相手が抜けたとき（画面は NETPLAY のまま）、接続を残さない。残すと、次の対戦も、トレーニングへの戻りも、始められない
    CHECK(DecideAfterMatch(true, false, true) == AfterMatch::StartReturn);
    CHECK(DecideAfterMatch(true, false, false) == AfterMatch::StartReturn);
    CHECK(DecideAfterMatch(true, true, true) == AfterMatch::Nothing);        // もう戻っている最中: 片付けも任せる
    CHECK(DecideAfterMatch(false, true, true) == AfterMatch::Nothing);
    CHECK(DecideAfterMatch(false, false, true) == AfterMatch::CancelSession);
    CHECK(DecideAfterMatch(false, false, false) == AfterMatch::Nothing);     // ゲームの後始末が済んで、メニューに戻り終えた

    // 対戦設定の行: 5 行にしても、下の説明（画面の高さの 0.80）との間に、休止の知らせが入る
    CHECK(kPanelRows == 5);
    CHECK(PanelRowsHeight() <= 0.43f && kPanelRowH >= 0.07f);

    CHECK(NextTitlePress(-1, 3) == 0); CHECK(NextTitlePress(0, 3) == 1); CHECK(NextTitlePress(5, 3) == -1); CHECK(NextTitlePress(3, 3) == 2);

    // ゲームの代わり: 押した入力でカーソルと段階が進む。どの位置から始めても、控えたキャラとカラーで始まる
    for (int start = 0; start < 6; ++start)
    {
        SelectView v; v.stage = 0;
        v.col[0] = start % 3; v.row[0] = start; v.col[1] = 2 - start % 3; v.row[1] = 6 - start; v.color[0] = start; v.color[1] = 5 - start; v.background = start * 4;
        int presses = 0, colorPresses = 0; bool started = false;
        while (!started && presses < 100)
        {
            ++presses;
            const SelectPress p = NextSelectPress(s, v, colorPresses);
            CHECK(!(p.ok && p.h[0] != 0));   // 動かしながら決定しない
            if (v.stage == 0 || v.stage == 1) { v.col[1] += p.h[1]; v.row[1] += p.v[1]; }
            // 実機のログ（2026-12-31）どおり: 1・7 は決めたあとの演出で、入力に関係なく進む。カラーは 3（自分）と 4（相手）
            if (v.stage == 0) { if (p.ok) { v.stage = 1; } else { v.col[0] += p.h[0]; v.row[0] += p.v[0]; } }
            else if (v.stage == 1) { v.stage = 3; colorPresses = 0; }
            else if (v.stage == 3) { if (p.ok) { v.stage = 6; } else { v.color[0] += p.h[0]; ++colorPresses; } }
            // 6 = 相手のキャラ。決めると、6 のまま相手のカラー。4 = 背景（右で 1 つ減り、0 の次は 22）
            else if (v.stage == 6 && !v.opponentPicked) { if (p.ok) { v.opponentPicked = true; colorPresses = 0; } else { v.col[1] += p.h[0]; v.row[1] += p.v[0]; } }
            else if (v.stage == 6) { if (p.ok) { v.stage = 7; } else { v.color[1] += p.h[0]; ++colorPresses; } }
            else if (v.stage == 7) { v.stage = 4; colorPresses = 0; }
            else if (v.stage == 4) { if (p.ok) { started = true; } else { v.background = (v.background + 23 - p.h[0]) % 23; ++colorPresses; } }
        }
        CHECK(started);
        CHECK(v.background == 20);
        CHECK(v.col[0] == 2 && v.row[0] == 1 && v.color[0] == 3 && v.col[1] == 0 && v.row[1] == 4 && v.color[1] == 1);
    }
    { SelectView v; v.stage = 4; v.background = 2; CHECK(NextSelectPress(s, v, 0).h[0] == 1); v.background = 15; CHECK(NextSelectPress(s, v, 0).h[0] == -1); }   // 近いほうへ回る
    { OriginSnapshot t = s; t.stage = -1; SelectView v; v.stage = 4; v.background = 2; CHECK(NextSelectPress(t, v, 0).ok); }                                  // 背景が分からない: そのまま始める
    { SelectView v; v.stage = 10; CHECK(!NextSelectPress(s, v, 0).ok); }                                                                                     // 背景の一覧が動いている間: 待つ
    { SelectView v; v.stage = 5; const SelectPress p = NextSelectPress(s, v, 0); CHECK(!p.ok && p.h[0] == 0 && p.v[0] == 0); }   // 画面が出るところ: 待つ
    { SelectView v; v.stage = 3; v.color[0] = 0; CHECK(!NextSelectPress(s, v, 0).ok); CHECK(NextSelectPress(s, v, kOriginColorPresses).ok); }   // 合わせられない: そのまま決定
    { OriginSnapshot t = s; t.color[0] = -1; SelectView v; v.stage = 3; CHECK(NextSelectPress(t, v, 0).ok); }
}

void TestNews()
{
    using namespace ranked;
    NewsDoc d;
    // Google ドキュメントをテキストで取り出した形: 先頭に BOM、行末は CRLF、段落の間に空行
    const std::string doc = "\xEF\xBB\xBF// 書く人向けの説明\r\n// もう1行\r\n\r\n\r\n\xE2\x96\xA0 2026-12-25 見出し\r\n本文の1行目\r\n\r\n\r\n本文の2行目  \r\n\r\n";
    CHECK(ParseNews(doc, &d));
    CHECK(d.lines.size() == 4);
    CHECK(d.lines.size() == 4 && d.lines[0].heading && d.lines[0].text == "2026-12-25 見出し");
    CHECK(d.lines.size() == 4 && !d.lines[1].heading && d.lines[1].text == "本文の1行目");
    CHECK(d.lines.size() == 4 && d.lines[2].text.empty());                       // 続いた空行は、1行に
    CHECK(d.lines.size() == 4 && d.lines[3].text == "本文の2行目");                // 行末の空白は取る。末尾の空行は捨てる
    CHECK(d.hash != 0);
    const uint64_t h1 = d.hash;
    // 説明の行だけを書き換えても、指紋は変わらない（NEW の印を出し直さない）。本文が変われば、変わる
    NewsDoc e;
    CHECK(ParseNews("// 別の説明\n\xE2\x96\xA0 2026-12-25 見出し\n本文の1行目\n\n本文の2行目\n", &e) && e.hash == h1);
    CHECK(ParseNews("\xE2\x96\xA0 2026-12-25 見出し\n本文の1行目\n\n本文の2行目!\n", &e) && e.hash != h1 && e.hash != 0);
    // 出す内容が無い: 読めた扱いで、行なし・指紋 0
    CHECK(ParseNews("", &e) && e.lines.empty() && e.hash == 0);
    CHECK(ParseNews("// 説明だけ\n\n   \n", &e) && e.lines.empty() && e.hash == 0);
    // 文書ではないもの（HTML・大きすぎるもの）は、使わない
    CHECK(!ParseNews("<!DOCTYPE html><html><body>Sign in</body></html>", &e));
    CHECK(!ParseNews("\r\n  <html>", &e));
    CHECK(!ParseNews(std::string(kNewsMaxBytes + 1, 'a'), &e));
    CHECK(!ParseNews("x", nullptr));
    // 長い行は、文字の途中で切らない（「あ」= 3 バイト）
    std::string longLine;
    for (int i = 0; i < 400; ++i) { longLine += "\xE3\x81\x82"; }
    CHECK(ParseNews(longLine, &e) && e.lines.size() == 1 && e.lines[0].text.size() == kNewsMaxLineBytes && e.lines[0].text.size() % 3 == 0);
    // 見出しの印だけの行は、出さない。全角の空白も、前後から取る
    CHECK(ParseNews("\xE2\x96\xA0\n\xE3\x80\x80本文\xE3\x80\x80\n", &e) && e.lines.size() == 1 && !e.lines[0].heading && e.lines[0].text == "本文");
    // 行が多すぎるときは、上限で止める
    std::string many;
    for (int i = 0; i < 1000; ++i) { many += "a\n"; }
    CHECK(ParseNews(many, &e) && e.lines.size() == kNewsMaxLines);
}

void TestModUpdater()
{
    using namespace ranked::modupdate;
    CHECK(CompareVersions("0.1.1", "0.1.0") > 0);
    CHECK(CompareVersions("0.10.0", "0.9.9") > 0);
    CHECK(CompareVersions("1.0", "1.0.0") == 0);
    CHECK(CompareVersions("0.1.0", "0.1.1") < 0);

    const std::string prefix = AllowedPrefix("");
    CHECK(prefix == "https://github.com/aikatsu-oji/efz-rank-alpha/releases/download/");
    const std::string dll = prefix + "mod-v0.1.2/efz_rank_mod.dll", sha = prefix + "mod-v0.1.2/efz_rank_mod.dll.sha256";
    auto rel = [&](const std::string& tag, const std::string& dllUrl, const std::string& shaUrl, const std::string& extra = "") {
        return std::string("{\"tag_name\":\"") + tag + "\"," + extra + "\"assets\":[{\"name\":\"efz_rank_mod.dll\",\"browser_download_url\":\"" + dllUrl
            + "\"},{\"name\":\"efz_rank_mod.dll.sha256\",\"browser_download_url\":\"" + shaUrl + "\"}]}";
    };
    Release r;
    // 新しい版を選ぶ（古い版・ランチャーのリリース・下書き・許可されていない URL・アセット不足は、飛ばす）
    const std::string list = "[" + rel("mod-v0.1.2", dll, sha) + "," + rel("mod-v0.1.1", prefix + "mod-v0.1.1/efz_rank_mod.dll", prefix + "mod-v0.1.1/efz_rank_mod.dll.sha256")
        + "," + rel("v0.3.9", prefix + "v0.3.9/efz_rank_mod.dll", prefix + "v0.3.9/efz_rank_mod.dll.sha256")
        + "," + rel("mod-v0.9.0", "https://evil.example/efz_rank_mod.dll", sha)
        + "," + rel("mod-v0.8.0", dll, sha, "\"draft\":true,")
        + ",{\"tag_name\":\"mod-v0.7.0\",\"assets\":[{\"name\":\"efz_rank_mod.dll\",\"browser_download_url\":\"" + dll + "\"}]}]";
    CHECK(FindUpdate(list, "0.1.0", prefix, &r));
    CHECK(r.version == "0.1.2" && r.dllUrl == dll && r.shaUrl == sha);
    CHECK(!FindUpdate(list, "0.1.2", prefix, &r));        // もう最新
    CHECK(!FindUpdate("not json", "0.1.0", prefix, &r));
    CHECK(!FindUpdate("{}", "0.1.0", prefix, &r));

    std::string hex;
    const std::string h64(64, 'A');
    CHECK(ParseSha256(h64 + "  efz_rank_mod.dll\n", &hex) && hex == std::string(64, 'a'));
    CHECK(!ParseSha256("zz", &hex));
    CHECK(!ParseSha256(std::string(63, 'a'), &hex));
    CHECK(Sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // 入れ替え: 元を「.old」に退避して、新しいものを置く。残りは、起動時に消える
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"efz_modupdate_test_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = dir + L"\\efz_rank_mod.dll";
    auto writeFile = [](const std::wstring& p, const std::string& d) { HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); DWORD n = 0; WriteFile(f, d.data(), static_cast<DWORD>(d.size()), &n, nullptr); CloseHandle(f); };
    auto readFile = [](const std::wstring& p) { std::string out; HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr); if (f == INVALID_HANDLE_VALUE) { return std::string("<missing>"); } char b[256]; DWORD n = 0; while (ReadFile(f, b, sizeof(b), &n, nullptr) && n > 0) { out.append(b, n); } CloseHandle(f); return out; };
    writeFile(path, "MZ-old");
    const std::string newDll = "MZ-new-dll-bytes";
    const std::string newSha = Sha256Hex(newDll);
    Release rr; rr.version = "0.1.2"; rr.dllUrl = dll; rr.shaUrl = sha;
    std::string err;
    Fetcher good = [&](const std::string& url, std::string* body) { if (url == sha) { *body = newSha + "  efz_rank_mod.dll\n"; return true; } if (url == dll) { *body = newDll; return true; } return false; };
    CHECK(Install(good, rr, path, &err));
    CHECK(readFile(path) == newDll);
    CHECK(readFile(path + L".old") == "MZ-old");
    // 対戦の開始（補助プロセスが DLL を読んでいる間）と重なったら、少し待ってから入れ替える
    {
        HANDLE held = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(held != INVALID_HANDLE_VALUE);
        std::thread release([held] { Sleep(700); CloseHandle(held); });
        CHECK(Install(good, rr, path, &err));
        release.join();
        CHECK(readFile(path) == newDll && readFile(path + L".new") == "<missing>");
    }
    // ハッシュが違えば、入れ替えない
    Fetcher bad = [&](const std::string& url, std::string* body) { if (url == sha) { *body = std::string(64, '0'); return true; } if (url == dll) { *body = "MZ-tampered"; return true; } return false; };
    CHECK(!Install(bad, rr, path, &err) && err == "hash mismatch");
    CHECK(readFile(path) == newDll);
    // 取れなければ、入れ替えない
    Fetcher none = [](const std::string&, std::string*) { return false; };
    CHECK(!Install(none, rr, path, &err));
    CHECK(readFile(path) == newDll);
    // Check: 通信が失敗なら false、成功で新しい版なし/ありを返す
    bool newer = true;
    CHECK(!Check(none, "0.1.0", "", &newer, &rr, &err) && !newer);
    Fetcher listFetch = [&](const std::string& url, std::string* body) { if (url == ReleasesUrl("")) { *body = list; return true; } return false; };
    CHECK(Check(listFetch, "0.1.0", "", &newer, &rr, &err) && newer && rr.version == "0.1.2");
    CHECK(Check(listFetch, "0.1.2", "", &newer, &rr, &err) && !newer);
    // An answer that is not the list of releases is a failed check, not "up to date": GitHub answers a JSON object when its
    // hourly limit is used up (0.1.41 then waited an hour before looking again).
    const auto answers = [](const std::string& text) { return Fetcher([text](const std::string&, std::string* b) { *b = text; return true; }); };
    err.clear(); newer = true;
    CHECK(!Check(answers("{\"message\":\"API rate limit exceeded for 192.0.2.1. (See the documentation.)\"}"), "0.1.0", "", &newer, &rr, &err));
    CHECK(!newer && err.find("rate limit") != std::string::npos);
    CHECK(err.find("192.0.2.1") == std::string::npos);          // the log must not show the user's address
    err.clear();
    CHECK(!Check(answers("{\"message\":\"Not Found\"}"), "0.1.0", "", &newer, &rr, &err) && err == "not a list of releases");
    err.clear();
    CHECK(!Check(answers("<html>502</html>"), "0.1.0", "", &newer, &rr, &err) && err == "not a list of releases");
    err.clear();
    CHECK(Check(answers("[]"), "0.1.0", "", &newer, &rr, &err) && !newer && err.empty());      // an empty list is an answer
    CleanupLeftovers(path);
    CHECK(readFile(path + L".old") == "<missing>");
    DeleteFileW(path.c_str());
    RemoveDirectoryW(dir.c_str());
}

void TestIniRestore()
{
    namespace ir = ranked::ini_restore;
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring ini = std::wstring(tmp) + L"efz_ini_restore_test_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    const std::wstring side = std::wstring(tmp) + L"efz_ini_restore_test_side_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    auto reset = [&](const wchar_t* port, const wchar_t* addr) {
        DeleteFileW(ini.c_str()); DeleteFileW(side.c_str());
        WritePrivateProfileStringW(L"Network", L"Name", L"x", ini.c_str());
        if (port) { WritePrivateProfileStringW(L"Network", L"Port", port, ini.c_str()); }
        if (addr) { WritePrivateProfileStringW(L"Network", L"Address", addr, ini.c_str()); }
    };
    auto get = [&](const wchar_t* k) { return ir::ReadKey(ini, L"Network", k); };
    auto set = [&](const wchar_t* k, const wchar_t* v) { WritePrivateProfileStringW(L"Network", k, v, ini.c_str()); };

    // ゲスト: Port と Address を書き換えて、戻す
    reset(L"10800", L"203.0.113.5");
    CHECK(ir::Restore(ini, side) == 0);
    CHECK(ir::Save(ini, side, L"10801", L"127.0.0.2"));
    set(L"Port", L"10801"); set(L"Address", L"127.0.0.2");
    CHECK(ir::Restore(ini, side) == 1);
    CHECK(get(L"Port") == L"10800" && get(L"Address") == L"203.0.113.5");
    CHECK(!ir::Pending(side));

    // ホスト: Address には触らない
    reset(L"22223", L"198.51.100.7");
    CHECK(ir::Save(ini, side, L"10800", nullptr));
    set(L"Port", L"10800");
    CHECK(ir::Restore(ini, side) == 1);
    CHECK(get(L"Port") == L"22223" && get(L"Address") == L"198.51.100.7");

    // 鍵が無かったら、消して戻す
    reset(nullptr, nullptr);
    CHECK(ir::Save(ini, side, L"10801", L"127.0.0.2"));
    set(L"Port", L"10801"); set(L"Address", L"127.0.0.2");
    CHECK(ir::Restore(ini, side) == 1);
    CHECK(get(L"Port") == ir::kNone && get(L"Address") == ir::kNone && get(L"Name") == L"x");

    // 利用者がそのあいだに変えた値は、触らない
    reset(L"10800", L"");
    CHECK(ir::Save(ini, side, L"10801", L"127.0.0.2"));
    set(L"Port", L"12345"); set(L"Address", L"127.0.0.2");
    CHECK(ir::Restore(ini, side) == 1);
    CHECK(get(L"Port") == L"12345" && get(L"Address") == L"");

    // 戻す前にもう一度始まっても（異常終了のあとなど）、最初の値を覚えている
    reset(L"10800", L"203.0.113.5");
    CHECK(ir::Save(ini, side, L"10801", L"127.0.0.2"));
    set(L"Port", L"10801"); set(L"Address", L"127.0.0.2");
    CHECK(ir::Save(ini, side, L"10850", nullptr));
    set(L"Port", L"10850");
    CHECK(ir::Restore(ini, side) == 1);
    CHECK(get(L"Port") == L"10800" && get(L"Address") == L"203.0.113.5");
    DeleteFileW(ini.c_str()); DeleteFileW(side.c_str());
}

void TestOfferGate()
{
    using A = OfferGate::Act;
    OfferGate g;
    // Tab は、これまでどおり: すぐ開いて、すぐ答えられる
    g.Reset(1000);
    CHECK(g.Update(1010, true, false, false, false) == A::Open && g.Opened() && g.Ready());
    CHECK(g.Update(1020, false, false, true, false) == A::Ok);
    g.Reset(1000);
    (void)g.Update(1010, true, false, false, false);
    CHECK(g.Update(1020, false, false, false, true) == A::No);
    // 決定でも開く。離して少したつまでは、答えにならない
    g.Reset(1000);
    CHECK(g.Update(1100, false, false, false, false) == A::None);
    CHECK(g.Update(1600, false, false, true, false) == A::Open && g.Opened() && !g.Ready());
    CHECK(g.Update(1700, false, false, false, false) == A::None);
    CHECK(g.Update(1800, false, false, true, false) == A::None);
    CHECK(g.Update(1850, false, false, false, false) == A::None);
    CHECK(g.Update(2450, false, false, false, false) == A::None && !g.Ready());   // 連打の、短い途切れでは、受け付けない
    CHECK(g.Update(2510, false, false, false, false) == A::None && g.Ready());
    CHECK(g.Update(2600, false, false, true, false) == A::Ok);
    // 帯が出る前から押しっぱなし・出た直後の決定では、開かない
    g.Reset(1000);
    CHECK(g.Update(1700, false, false, true, false) == A::None && !g.Opened());
    g.Reset(1000);
    (void)g.Update(1010, false, false, false, false);
    CHECK(g.Update(1200, false, false, true, false) == A::None && !g.Opened());
    // 取り消しのボタンだけでは、開きも、辞退もしない
    CHECK(g.Update(1700, false, false, false, true) == A::None && !g.Opened());
    // 連打（0.2 秒ごとに、決定と取り消し）では、参加にも辞退にもならない
    g.Reset(0);
    int opens = 0, answers = 0;
    for (uint64_t t = 10; t < 15000; t += 10)
    {
        const A a = g.Update(t, false, false, t % 200 < 80, t % 200 >= 100 && t % 200 < 160);
        if (a == A::Open) { ++opens; }
        else if (a != A::None) { ++answers; }
    }
    CHECK(opens == 1 && answers == 0);
    CHECK(g.Update(15010, false, true, false, false) == A::No);   // Esc は、いつでも取り消し
    // 次の成立では、帯から
    g.Reset(20000);
    CHECK(!g.Opened() && !g.Ready());
}

// NETPLAY の最初の画面（案 A）: 札の並び、上下左右の移動、戻ったときの選択、ランクの接続中の守り
static void TestMainCards()
{
    namespace mc = netplay::main_cards;
    using A = netplay::menu::NetplayMenuAction;
    // 並び: 大きな 2 枚 / PLAYER ROOMS・LOBBY / 対戦記録・オプション・タイトルへ戻る。HOST と JOIN は、入り口が無い
    const A want[] = {A::RankedSearchRanked, A::RankedSearchFree, A::OpenPlayerRooms, A::OpenLobby,
                      A::OpenBattleLog, A::OpenOptions, A::LeaveNetplay};
    CHECK(mc::kCount == 7);
    for (int i = 0; i < 7 && i < mc::kCount; ++i) { CHECK(mc::kCards[i] == want[i]); }
    for (int i = 0; i < mc::kCount; ++i) { CHECK(mc::kCards[i] != A::OpenHost && mc::kCards[i] != A::OpenJoin); }
    CHECK(mc::kCards[0] == A::RankedSearchRanked);   // 最初の選択は、並びの先頭
    // 移動: {いま, dx, dy, 行き先}
    const int moves[][4] = {
        // 横は、同じ段の中で回る
        {0, +1, 0, 1}, {1, +1, 0, 0}, {0, -1, 0, 1}, {1, -1, 0, 0},
        {2, +1, 0, 3}, {3, +1, 0, 2}, {2, -1, 0, 3}, {3, -1, 0, 2},
        {4, +1, 0, 5}, {5, +1, 0, 6}, {6, +1, 0, 4}, {4, -1, 0, 6}, {6, -1, 0, 5}, {5, -1, 0, 4},
        // 下: 上の 2 段は同じ列。3 段目へは、左 → 対戦記録、右 → タイトルへ戻る。いちばん下からは、上の段へ回る
        {0, 0, +1, 2}, {1, 0, +1, 3}, {2, 0, +1, 4}, {3, 0, +1, 6}, {4, 0, +1, 0}, {5, 0, +1, 0}, {6, 0, +1, 1},
        // 上: 3 段目の、左とまん中 → 左の札、右 → 右の札。いちばん上からは、下の段へ回る
        {2, 0, -1, 0}, {3, 0, -1, 1}, {4, 0, -1, 2}, {5, 0, -1, 2}, {6, 0, -1, 3}, {0, 0, -1, 4}, {1, 0, -1, 6},
        // 斜めは、上下を先に見る。何も押していなければ、そのまま
        {0, +1, +1, 2}, {3, 0, 0, 3},
    };
    for (const auto& m : moves)
    {
        const int got = mc::Move(m[0], m[1], m[2]);
        if (got != m[3]) { std::printf("Move(%d, %d, %d) = %d, want %d\n", m[0], m[1], m[2], got, m[3]); }
        CHECK(got == m[3]);
    }
    CHECK(mc::Move(-1, 0, 0) == 0 && mc::Move(99, 0, 0) == 0);   // 範囲の外は、先頭
    // 中の画面から戻ると、開いた札を選んでいる
    CHECK(mc::ReturnSelection(A::OpenPlayerRooms) == 2);
    CHECK(mc::ReturnSelection(A::OpenLobby) == 3);
    CHECK(mc::ReturnSelection(A::OpenBattleLog) == 4);
    CHECK(mc::ReturnSelection(A::OpenOptions) == 5);
    CHECK(mc::ReturnSelection(A::RankedSearchRanked) == 0);
    CHECK(mc::ReturnSelection(A::RankedSearchFree) == 1);
    CHECK(mc::ReturnSelection(A::OpenHost) == 0);   // 札に無い操作は、先頭
    // 窓（申し込み中・参加中など）は、札の上に重ねて描くので、札は消さない。
    // 裏に回した募集・申し込み（hosting のまま、窓は閉じている）でも、札のまま
    CHECK(mc::ShowCards({}));
    CHECK(mc::ShowCards({false, false, true, false, false}));
    CHECK(mc::ShowCards({true, false, true, false, false}));
    CHECK(mc::ShowCards({false, true, false, true, true}));
    // 下の帯: 最初の画面では、帯の上の札（Ranked Match など）が下段のカードに重なるので、帯の中の先頭に入れる
    CHECK(mc::SlimBanner(true, "Ranked Match", "found").title == "Ranked Match    found");
    CHECK(!mc::SlimBanner(true, "Ranked Match", "found").tagAbove);
    CHECK(mc::SlimBanner(true, "", "found").title == "found");
    CHECK(mc::SlimBanner(false, "Ranked Match", "found").title == "found");   // ほかの画面は、いままでどおり
    CHECK(mc::SlimBanner(false, "Ranked Match", "found").tagAbove);
    // チャットの画面の後ろは、地の色だけ
    CHECK(mc::BackdropOnly(true) && !mc::BackdropOnly(false));
    // 裏で待っている間は、何を待っているかと戻り方を出す
    CHECK(std::string(mc::WaitingText({})).empty());
    CHECK(std::string(mc::WaitingText({true, false, false, true})) == "Waiting for an answer to your challenge. Open LOBBY to go back.");
    CHECK(std::string(mc::WaitingText({true, true, false, true})) == "The opponent did not answer. Open LOBBY to go back.");
    CHECK(std::string(mc::WaitingText({true, false, true, true})) == "Opponent found! Open LOBBY to start.");
    CHECK(std::string(mc::WaitingText({false, false, false, true})) == "Your room is still open. Open LOBBY to go back.");
    // ランクの試合の接続中は、部屋とロビーを断る。ほかの札は、そのまま使える
    CHECK(BlocksDuringRanked(A::OpenPlayerRooms) && BlocksDuringRanked(A::OpenLobby));
    CHECK(!BlocksDuringRanked(A::RankedSearchRanked) && !BlocksDuringRanked(A::RankedSearchFree));
    CHECK(!BlocksDuringRanked(A::OpenBattleLog) && !BlocksDuringRanked(A::OpenOptions) && !BlocksDuringRanked(A::LeaveNetplay));
}

static netplay::lobby::LobbyDisplayEntry LE(const char* name, int id, bool challenge = false, bool self = false, bool playing = false, const char* spectate = "")
{
    netplay::lobby::LobbyDisplayEntry e;
    e.name = name; e.playerId = id; e.isChallenge = challenge; e.isSelf = self; e.isPlaying = playing; e.spectateIp = spectate;
    return e;
}

namespace netplay::i18n { extern const Entry kJapanese[]; extern const std::size_t kJapaneseCount; }

// 知らせの文は、どれも日本語の訳がある（訳が無いと、日本語の画面に英語のまま出る）
static void TestNoticesTranslated()
{
    CHECK(std::string(ranked::SearchingKey("ranked")) == "SEARCHING (RANKED)" && std::string(ranked::SearchingKey("free")) == "SEARCHING (FREE)");
    CHECK(std::string(ranked::SearchingKey("both")) == "SEARCHING (RANKED + FREE)");
    const char* const keys[] = {"SEARCHING (RANKED)", "SEARCHING (FREE)", "SEARCHING (RANKED + FREE)", "DECLINED", "TIMED OUT", "OPPONENT DECLINED", "OPPONENT DID NOT ANSWER", "OPPONENT LEFT", "MATCH CANCELLED",
        "MATCH ENDED", "MATCH ABORTED", "MATCH VOID - THE SCREENS DIFFERED", "SEARCH CANCELLED", "CONNECTING", "CONNECTING...", "PLEASE WAIT", "MATCH READY (NOT CONNECTED YET)",
        "SIGNED IN ELSEWHERE (LAUNCHER?)", "IN A MATCH ELSEWHERE", "TOKEN REPLACED", "ACCOUNT DISABLED", "DISCONNECTED",
        "That player is now in a match.\nUse Up/Down to choose again.", "Set the delay and confirm.\nThe match starts after that."};
    for (const char* k : keys)
    {
        bool found = false;
        for (std::size_t i = 0; i < netplay::i18n::kJapaneseCount && !found; ++i) { found = std::strcmp(netplay::i18n::kJapanese[i].english, k) == 0; }
        if (!found) { std::printf("no translation: %s\n", k); }
        CHECK(found);
    }
}

// 成立の帯: NETPLAY の画面では、下の案内の欄に重ね、札は帯の中に入れる（札が、下の段のボタンに重ならない）
static void TestFoundBand()
{
    namespace mc = netplay::main_cards;
    const mc::FoundBand on = mc::PlaceFoundBand(true, 480.0f, 60.0f, 20.0f), off = mc::PlaceFoundBand(false, 480.0f, 60.0f, 20.0f);
    CHECK(on.tagInside && !off.tagInside);
    CHECK(on.bottom <= 480.0f && on.bottom - on.top >= 80.0f);
    CHECK(on.top >= 394.0f);                                       // 下の段のボタンは 394 まで
    // 残り秒数の大きな数字は、札の行も含めた高さに入れる（その分、帯を低くする）
    CHECK(mc::FoundBandContent(true, 41.0f, 48.0f, 20.0f) == 41.0f && mc::FoundBandContent(true, 20.0f, 48.0f, 20.0f) == 28.0f);
    CHECK(mc::FoundBandContent(false, 41.0f, 48.0f, 20.0f) == 48.0f);
    // 細い知らせ: NETPLAY の画面では、2 行でも、下の段のボタン（82.5%）より下に置く。1 行なら、説明欄（87%）の上
    CHECK(mc::SlimBannerBottom(true, 480.0f, 38.0f) - 38.0f >= 480.0f * 0.825f);
    CHECK(mc::SlimBannerBottom(true, 480.0f, 20.0f) >= 480.0f * 0.87f && mc::SlimBannerBottom(true, 480.0f, 20.0f) < 480.0f * 0.875f);
    CHECK(mc::SlimBannerBottom(true, 480.0f, 38.0f) <= 480.0f * 0.9875f);
    CHECK(mc::SlimBannerBottom(false, 480.0f, 38.0f) == 480.0f * 0.91f);
    CHECK(off.bottom > 436.0f && off.bottom < 437.0f && off.bottom - off.top == 60.0f);   // ほかの画面は、いままでどおり
}

// NETPLAY の画面の取り消し: キーボードの X でも戻る（ゲームのキーに割り当てていないとき）
static void TestCancelKey()
{
    ranked::CancelKey k;
    CHECK(!k.Pressed(1000, false, false));
    CHECK(k.Pressed(1016, true, false));                           // 押した瞬間だけ
    CHECK(!k.Pressed(1032, true, false));
    CHECK(!k.Pressed(1048, false, false) && k.Pressed(1064, true, false));
    // マルチメニューを X で閉じた。押したままでも、放してすぐの押し直しでもなければ、NETPLAY は戻らない
    ranked::CancelKey c;
    CHECK(!c.Pressed(1000, false, true) && !c.Pressed(1016, true, true));
    CHECK(!c.Pressed(1032, true, false) && !c.Pressed(1500, true, false));
    CHECK(!c.Pressed(1516, false, false) && c.Pressed(1532, true, false));
    // メニューは、X を押したその場で閉じる: NETPLAY が次に見たときには、もう上に何も無い
    ranked::CancelKey e;
    CHECK(!e.Pressed(1000, false, true) && !e.Pressed(1016, true, false) && !e.Pressed(1032, true, false));
    CHECK(!e.Pressed(1048, false, false) && !e.Pressed(1064, true, false));   // 閉じてすぐの押し直しも、数えない
    CHECK(!e.Pressed(1080, false, false) && !e.Pressed(1300, false, false) && !e.Pressed(1320, false, false) && e.Pressed(1336, true, false));
    // 閉じた直後に見始めたとき（覆っていた間は、見ていなかった）
    ranked::CancelKey d;
    CHECK(!d.Pressed(1000, false, false));
    CHECK(!d.Pressed(3000, true, false));                          // 文字を入れていた間は、見ていない。そのとき押したキーは数えない
    CHECK(!d.Pressed(3016, true, false) && !d.Pressed(3032, false, false) && d.Pressed(3048, true, false));
}

static void TestLobbyList()
{
    namespace ll = netplay::lobby_list;
    using E = std::vector<netplay::lobby::LobbyDisplayEntry>;
    // 行の種類と、決定の動作。自分は、何よりも先（自分が入っている対戦も「自分」）
    const E base = {LE("Hanako", 5, true), LE("Taro", 1), LE("Me", 2, false, true), LE("Jiro", 3),
                    LE("A vs B", 10, false, false, true, "192.0.2.1:1"), LE("C vs D", 12, false, false, true, "192.0.2.2:2")};
    CHECK(ll::ActionFor(base[0]) == ll::Action::Accept);
    CHECK(ll::ActionFor(base[1]) == ll::Action::Challenge);
    CHECK(ll::ActionFor(base[2]) == ll::Action::Self);
    CHECK(ll::ActionFor(base[4]) == ll::Action::Spectate);
    CHECK(ll::ActionFor(LE("Me vs B", 2, false, true, true)) == ll::Action::Self);
    // 見出し: 申し込み / 待っている人（自分も） / 対戦中
    CHECK(ll::SectionOf(base[0]) == ll::Section::Challenge);
    CHECK(ll::SectionOf(base[2]) == ll::Section::Waiting);
    CHECK(ll::SectionOf(LE("Me vs B", 2, false, true, true)) == ll::Section::Playing);
    CHECK(ll::HasHeader(base, 0, 0) && ll::HasHeader(base, 1, 0) && !ll::HasHeader(base, 2, 0) && ll::HasHeader(base, 4, 0) && !ll::HasHeader(base, 5, 0));
    CHECK(ll::HasHeader(base, 2, 2));   // 送ったときは、いちばん上の行にも見出し

    // 選んでいた人が一覧から消えた: 対戦中の組に入ったのか、部屋を出たのかで、文を変える
    {
        ll::Selection g;
        const E before = {LE("Me", 2, false, true), LE("Guest", 7)};
        ll::Sync(g, before, true);
        ll::Move(g, before, 1);
        const E fighting = {LE("Me vs Guest", 20, false, true, true)}, other = {LE("Me", 2, false, true), LE("Guest vs Taro", 21, false, false, true)};
        const E gone = {LE("Me", 2, false, true), LE("Guest2 vs Taro", 22, false, false, true)};
        const auto text = [&](const E& v, bool delay) { ll::Selection x = g; ll::Sync(x, v, true); return std::string(ll::LostText(x, v, delay)); };
        CHECK(text(before, false).empty());
        CHECK(text(other, false) == "That player is now in a match.\nUse Up/Down to choose again.");
        CHECK(text(gone, false) == "That player has left.\nUse Up/Down to choose again.");
        CHECK(text(fighting, false) == "That player is now in a match.\nUse Up/Down to choose again.");
        CHECK(text(fighting, true) == "Set the delay and confirm.\nThe match starts after that.");   // 遅延を決める窓が出ている間
        CHECK(text(before, true) == "Set the delay and confirm.\nThe match starts after that.");
    }

    // 最初は、先頭の行。まだ一覧が無い（接続中）の間は、決めない
    ll::Selection s;
    ll::Sync(s, E{}, false);
    CHECK(!s.hasKey && !s.lost);
    ll::Sync(s, base, true);
    CHECK(s.hasKey && s.index == 0 && ll::Target(s, base) == 0);

    // 下へ: Taro を選ぶ
    ll::Move(s, base, +1);
    CHECK(s.index == 1 && ll::Target(s, base) == 1);
    // 申し込みが上に入っても、選んだ人は変わらない
    E more = base;
    more.insert(more.begin(), LE("New", 9, true));
    ll::Sync(s, more, true);
    CHECK(s.index == 2 && ll::Target(s, more) == 2 && more[ll::Target(s, more)].playerId == 1);
    // 同期の前に一覧が変わっても、決定の相手は、選んだ人（番号ではなく ID で引く）
    CHECK(base[ll::Target(s, base)].playerId == 1);
    // 同じ名前の別の人は、別の人
    CHECK(!(ll::KeyOf(LE("Taro", 1)) == ll::KeyOf(LE("Taro", 4))));

    // 選んでいた人がいなくなる: どの行も選ばない。決定しても、だれにも申し込まない
    E gone = {LE("Me", 2, false, true), LE("Jiro", 3)};
    ll::Sync(s, gone, true);
    CHECK(s.lost && ll::Target(s, gone) == -1);
    CHECK(s.index >= 0 && s.index < 2);
    ll::Move(s, gone, +1);   // 上下を押すと、近くの行を選び直す（その場の行）
    CHECK(!s.lost && ll::Target(s, gone) == s.index);
    // 待っている人が対戦を始めた（組の行になった）ときも、「いなくなった」扱い
    ll::Selection w;
    ll::Sync(w, E{LE("Taro", 1)}, true);
    ll::Sync(w, E{LE("Taro vs Jiro", 1, false, false, true, "192.0.2.3:3")}, true);
    CHECK(w.lost && ll::Target(w, E{LE("Taro vs Jiro", 1, false, false, true)}) == -1);
    // 同じ人が申し込んできたときは、同じ人（「受ける」になる）
    ll::Selection c;
    ll::Sync(c, E{LE("Taro", 1)}, true);
    const E asked = {LE("Taro", 1, true)};
    ll::Sync(c, asked, true);
    CHECK(!c.lost && ll::Target(c, asked) == 0 && ll::ActionFor(asked[0]) == ll::Action::Accept);
    // 対戦中の 2 組目は、2 組目の相手を観戦する
    ll::Selection p;
    ll::Sync(p, base, true);
    for (int i = 0; i < 5; ++i) { ll::Move(p, base, +1); }
    CHECK(ll::Target(p, base) == 5 && base[5].spectateIp == "192.0.2.2:2");
    E onlyFirstLeft = base;
    onlyFirstLeft.erase(onlyFirstLeft.begin() + 4);
    ll::Sync(p, onlyFirstLeft, true);
    CHECK(onlyFirstLeft[ll::Target(p, onlyFirstLeft)].spectateIp == "192.0.2.2:2");

    // 送り: 見えるのは 6 行。選んでいる行が、いつも見える
    E many;
    for (int i = 0; i < 9; ++i) { many.push_back(LE(("P" + std::to_string(i)).c_str(), 100 + i)); }
    ll::Selection m;
    ll::Sync(m, many, true);
    for (int i = 0; i < 6; ++i) { ll::Move(m, many, +1); }
    CHECK(m.index == 6 && m.offset == 1 && ll::MenuSlot(m, 9) == 5);
    for (int i = 0; i < 2; ++i) { ll::Move(m, many, +1); }
    CHECK(m.index == 8 && m.offset == 3);
    ll::Move(m, many, +1);   // いちばん下の次は「戻る」
    CHECK(m.back && ll::MenuSlot(m, 9) == 6 && ll::Target(m, many) == -1);
    ll::Move(m, many, +1);   // 戻るの次は、先頭
    CHECK(!m.back && m.index == 0 && m.offset == 0);
    ll::Move(m, many, -1);
    CHECK(m.back);
    ll::Move(m, many, -1);
    CHECK(!m.back && m.index == 8 && m.offset == 3 && ll::MenuSlot(m, 9) == 5);
    // 上に人が入っても、選んだ人が見える位置に送る
    E pushed = many;
    pushed.insert(pushed.begin(), LE("New", 1, true));
    ll::Sync(m, pushed, true);
    CHECK(m.index == 9 && m.offset == 4);
    // 人が減ったら、送りを戻す
    ll::Selection r = m;
    const E few = {LE("P8", 108), LE("P0", 100)};
    ll::Sync(r, few, true);
    CHECK(r.offset == 0 && r.index == 0 && !r.lost);
    // 「戻る」を選んでいる間は、人が増えても「戻る」のまま
    ll::Selection b;
    ll::Sync(b, few, true);
    ll::Move(b, few, -1);
    ll::Sync(b, many, true);
    CHECK(b.back && ll::MenuSlot(b, 9) == 6);
    // だれもいなくなったら「戻る」
    ll::Selection z;
    ll::Sync(z, few, true);
    ll::Sync(z, E{}, true);
    CHECK(z.back && !z.lost && ll::MenuSlot(z, 0) == 0);
    // 入り直している間（一覧が取れない）は、何も変えない
    ll::Selection k;
    ll::Sync(k, many, true);
    ll::Move(k, many, +1);
    ll::Sync(k, E{}, false);
    CHECK(!k.lost && !k.back && k.index == 1);

    // 長い名前: 幅に入らなければ「…」。文字の途中で切らない。右の欄は折り返す（1 文字 = 幅 1 の試験用の測り方）
    const auto measure = [](const std::string& t) {
        float n = 0.0f;
        for (unsigned char ch : t) { if ((ch & 0xC0) != 0x80) { n += 1.0f; } }
        return n;
    };
    CHECK(ll::Trim("abc", 5.0f, measure) == "abc");
    CHECK(ll::Trim("abcdefgh", 5.0f, measure) == "abcd…");
    CHECK(ll::Trim("あいうえおか", 4.0f, measure) == "あいう…");
    const std::vector<std::string> lines = ll::Wrap("あいうえおかき", 3.0f, measure);
    CHECK(lines.size() == 3 && lines[0] == "あいう" && lines[1] == "えおか" && lines[2] == "き");
}

// プレイヤー部屋（一覧・作成・コード入力を 1 画面）の選択の決まり
static void TestRoomsList()
{
    namespace rl = netplay::rooms_list;
    using I = rl::Item;
    std::vector<std::string> none, three = {"AAA", "BBB", "CCC"};

    // 一覧が届くまでは、何も選んでいない（決定しても、何もしない）
    rl::Selection s;
    CHECK(s.item == I::Room && rl::Target(s, none) == -1);
    rl::Sync(s, three);
    CHECK(s.item == I::Room && rl::Target(s, three) == 0);   // 最初に届いたら、先頭の部屋

    // 上下: 部屋 → 作る → コード → 更新 → 戻る → 先頭の部屋
    rl::Move(s, three, 1); CHECK(rl::Target(s, three) == 1);
    rl::Move(s, three, 1); rl::Move(s, three, 1); CHECK(s.item == I::Create && rl::Target(s, three) == -1);
    rl::Move(s, three, 1); CHECK(s.item == I::Code);
    rl::Move(s, three, 1); CHECK(s.item == I::Refresh);
    rl::Move(s, three, 1); CHECK(s.item == I::Back);
    rl::Move(s, three, 1); CHECK(rl::Target(s, three) == 0);
    rl::Move(s, three, -1); CHECK(s.item == I::Back);
    rl::Move(s, three, -1); rl::Move(s, three, -1); rl::Move(s, three, -1); rl::Move(s, three, -1);
    CHECK(rl::Target(s, three) == 2);

    // 並びが変わっても、同じコードの部屋を追う
    rl::Sync(s, {"CCC", "AAA"});
    CHECK(rl::Target(s, {"CCC", "AAA"}) == 0);
    // 選んでいた部屋が消えたら、どの部屋も選ばない。上下で選び直す
    rl::Sync(s, {"AAA", "BBB"});
    CHECK(s.item == I::Room && s.lost && rl::Target(s, {"AAA", "BBB"}) == -1);
    rl::Move(s, {"AAA", "BBB"}, 1);
    CHECK(!s.lost && rl::Target(s, {"AAA", "BBB"}) == 0);

    // 部屋が無いとき: 「部屋を作る」を選ぶ。あとから部屋が増えても、選択は動かさない
    rl::Selection e;
    rl::Sync(e, none);
    CHECK(e.item == I::Create);
    rl::Sync(e, three);
    CHECK(e.item == I::Create);
    rl::Move(e, none, -1); CHECK(e.item == I::Back);
    rl::Move(e, none, 1); CHECK(e.item == I::Create);
    // 部屋を選んでいるときに、全部消えた
    rl::Selection g;
    rl::Sync(g, three);
    rl::Sync(g, none);
    CHECK(g.item == I::Create);

    // 一覧が届く前に動かしたら、届いても、選択は変えない
    rl::Selection early;
    rl::Move(early, none, 1);
    CHECK(early.item == I::Create);
    rl::Sync(early, three);
    CHECK(early.item == I::Create);

    // 画面に出るのは 5 件。選んだ部屋が見えるように、送る
    const std::vector<std::string> many = {"1", "2", "3", "4", "5", "6", "7"};
    rl::Selection m;
    rl::Sync(m, many);
    for (int i = 0; i < 6; ++i) { rl::Move(m, many, 1); }
    CHECK(rl::Target(m, many) == 6 && m.offset == 2);
    rl::Move(m, many, 1); CHECK(m.item == I::Create && m.offset == 2);
    rl::Move(m, many, 1); rl::Move(m, many, 1); rl::Move(m, many, 1); rl::Move(m, many, 1);
    CHECK(rl::Target(m, many) == 0 && m.offset == 0);

    // ゲームのメニューの番号は、項目の種類の順
    CHECK(static_cast<int>(I::Room) == 0 && static_cast<int>(I::Create) == 1 && static_cast<int>(I::Code) == 2
        && static_cast<int>(I::Refresh) == 3 && static_cast<int>(I::Back) == 4);
}

// オプション画面（上の段 = タブと戻る、下 = 見出しつきの一覧）の選択の決まり
static void TestOptionsHelp()
{
    namespace oh = netplay::options_help;
    const std::string ja = "\xE5\x90\x8D\xE5\x89\x8D";   // 名前
    // 英語の表示で、ini の説明が日本語のときは、用意した英語にする
    CHECK(oh::Pick(ja, "Network", "Name", false) == "Your handle name (up to 20 half-width characters).");
    CHECK(oh::Pick(ja, "Tournament", "P1_Name", false) == "Your handle name (up to 20 half-width characters).");
    // 日本語の表示と、英語の ini は、そのまま
    CHECK(oh::Pick(ja, "Network", "Name", true) == ja);
    CHECK(oh::Pick("Own comment.", "Network", "Name", false) == "Own comment.");
    // 用意の無いキーは、そのまま。説明が空なら、空のまま
    CHECK(oh::Pick(ja, "Network", "NoSuchKey", false) == ja);
    CHECK(oh::Pick("", "Network", "Name", false).empty());
}

static void TestLogList()
{
    namespace ll = netplay::log_list;
    // 一覧の画面: 上の操作(8) → 行 0..2 → 戻る(9)。端はつながる
    CHECK(ll::Step(0, 1, 3, 8, 9) == 1);
    CHECK(ll::Step(2, 1, 3, 8, 9) == 9);
    CHECK(ll::Step(9, 1, 3, 8, 9) == 8);
    CHECK(ll::Step(8, 1, 3, 8, 9) == 0);
    CHECK(ll::Step(0, -1, 3, 8, 9) == 8);
    // 上の操作がない画面（ゲームの結果）
    CHECK(ll::Step(0, -1, 2, -1, 9) == 9);
    CHECK(ll::Step(9, 1, 2, -1, 9) == 0);
    // 行がないときは、上の操作と戻るだけ
    CHECK(ll::Step(8, 1, 0, 8, 9) == 9);
    CHECK(ll::Step(9, 1, 0, 8, 9) == 8);
    // 選べない位置の直し方
    CHECK(ll::Clamp(1, 3, 8, 9) == 1);
    CHECK(ll::Clamp(5, 3, 8, 9) == 2);      // 送った先の行が少ない
    CHECK(ll::Clamp(6, 6, 8, 9) == 5);      // 使わなくなった前後ページの位置
    CHECK(ll::Clamp(0, 0, 8, 9) == 9);
    CHECK(ll::Clamp(8, 0, 8, 9) == 8);
    CHECK(ll::Clamp(8, 3, -1, 9) == 2);

    // どちらを自分として左に置くか
    CHECK(ll::SideOf("Me", "You", "Me") == 1);
    CHECK(ll::SideOf("You", "Me", "Me") == 2);
    CHECK(ll::SideOf("You", "Other", "Me") == 0);
    CHECK(ll::SideOf("Me", "You", "") == 0);
    CHECK(ll::Judge(2, 1) == ll::Outcome::Win);
    CHECK(ll::Judge(0, 2) == ll::Outcome::Lose);
    CHECK(ll::Judge(1, 1) == ll::Outcome::None);
}

static void TestOptionsCursor()
{
    namespace oc = netplay::options_cursor;
    using Z = oc::Zone;
    using R = oc::Result;
    // true は見出しの行
    const std::vector<bool> page = {true, false, false, true, false};

    oc::Cursor c;
    oc::Reset(c, page, 8);
    CHECK(c.zone == Z::Row && c.row == 1 && c.offset == 0);   // 先頭の見出しは飛ばす

    oc::Vertical(c, page, 8, 1); CHECK(c.row == 2);
    oc::Vertical(c, page, 8, 1); CHECK(c.row == 4);           // 途中の見出しも飛ばす
    oc::Vertical(c, page, 8, 1); CHECK(c.zone == Z::Tab);     // いちばん下の次は、上の段
    oc::Vertical(c, page, 8, -1); CHECK(c.zone == Z::Row && c.row == 4);   // 上の段から上は、いちばん下
    oc::Vertical(c, page, 8, -1); oc::Vertical(c, page, 8, -1); CHECK(c.row == 1);
    oc::Vertical(c, page, 8, -1); CHECK(c.zone == Z::Tab);
    oc::Vertical(c, page, 8, 1); CHECK(c.zone == Z::Row && c.row == 1);

    // 一覧の行の上の左右は、値を変える合図（タブは動かない）
    CHECK(oc::Horizontal(c, 4, 1) == R::Value && c.tab == 0 && c.row == 1);

    // 上の段の左右: タブ 4 つ → 戻る → 先頭のタブ
    oc::Vertical(c, page, 8, -1);
    CHECK(oc::Horizontal(c, 4, 1) == R::TabChanged && c.tab == 1 && c.zone == Z::Tab);
    oc::Horizontal(c, 4, 1); oc::Horizontal(c, 4, 1); CHECK(c.tab == 3);
    CHECK(oc::Horizontal(c, 4, 1) == R::Moved && c.zone == Z::Back && c.tab == 3);   // 一覧はそのまま
    CHECK(oc::Horizontal(c, 4, 1) == R::TabChanged && c.zone == Z::Tab && c.tab == 0);
    CHECK(oc::Horizontal(c, 4, -1) == R::Moved && c.zone == Z::Back);
    CHECK(oc::Horizontal(c, 4, -1) == R::TabChanged && c.tab == 3);
    oc::Horizontal(c, 4, 1); oc::Vertical(c, page, 8, 1); CHECK(c.zone == Z::Row && c.row == 1);   // 戻るから下

    // 長い一覧は、選んだ行（と、その見出し）が見えるように送る
    std::vector<bool> longPage(14, false);
    longPage[0] = true; longPage[9] = true;
    oc::Reset(c, longPage, 8);
    for (int i = 0; i < 7; ++i) { oc::Vertical(c, longPage, 8, 1); }
    CHECK(c.row == 8 && c.offset == 1);
    oc::Vertical(c, longPage, 8, 1); CHECK(c.row == 10 && c.offset == 3);
    for (int i = 0; i < 7; ++i) { oc::Vertical(c, longPage, 8, -1); }
    CHECK(c.row == 2 && c.offset == 2);
    oc::Vertical(c, longPage, 8, -1); CHECK(c.row == 1 && c.offset == 0);   // 見出しまで戻して見せる

    // 選べる行が無いページは、上の段にいる
    oc::Reset(c, {}, 8);
    CHECK(c.zone == Z::Tab && c.row == -1);
    oc::Vertical(c, {}, 8, 1); CHECK(c.zone == Z::Tab);
}

void TestWaitGate()
{
    using A = WaitGate::Act;
    WaitGate g;
    // 自動承諾: ボタンでは、いつ押しても、何度押しても、取り消さない
    g.Reset(1000, true);
    int cancels = 0;
    for (uint64_t t = 1000; t < 21000; t += 10) { if (g.Update(t, false, t % 900 < 80, true) != A::None) { ++cancels; } }
    CHECK(cancels == 0);
    CHECK(g.Update(21010, true, false, true) == A::Esc);   // Esc だけが、取り消し
    // 案内が出る前の Esc は、ほかの画面の「戻る」のつもりかもしれないので、使わない（自分で承諾したときは、窓に出ているので、すぐ使える）
    g.Reset(1000, true);
    CHECK(g.Update(1010, true, true, true) == A::None && g.Update(2490, true, false, true) == A::None);
    CHECK(g.Update(2500, true, false, true) == A::Esc);
    g.Reset(1000, false);
    CHECK(g.Update(1010, true, true, true) == A::Esc);
    // 自分で承諾: 承諾したときの押しっぱなしは、取り消しにならない
    g.Reset(1000, false);
    cancels = 0;
    for (uint64_t t = 1000; t < 6000; t += 10) { if (g.Update(t, false, true, true) != A::None) { ++cancels; } }
    CHECK(cancels == 0);
    // 離して 0.7 秒たつまでの押し直しも、取り消しにならない。そのあとの押し直しは、取り消す
    CHECK(g.Update(6000, false, false, true) == A::None);
    CHECK(g.Update(6300, false, true, true) == A::None);
    CHECK(g.Update(6400, false, false, true) == A::None);
    CHECK(g.Update(7110, false, false, true) == A::None);
    CHECK(g.Update(7120, false, true, true) == A::Button);
    // 連打（0.2 秒ごと）
    g.Reset(1000, false);
    cancels = 0;
    for (uint64_t t = 1000; t < 21000; t += 10) { if (g.Update(t, false, t % 200 < 80, true) != A::None) { ++cancels; } }
    CHECK(cancels == 0);
    CHECK(g.Update(21010, true, false, true) == A::Esc);
    // 対戦画面（トレーニングなど）では、ゲームの操作が続いているので、自分で承諾したときも、ボタンでは取り消さない
    g.Reset(1000, false);
    cancels = 0;
    for (uint64_t t = 1000; t < 11000; t += 10) { if (g.Update(t, false, t % 2000 < 80, false) != A::None) { ++cancels; } }
    CHECK(cancels == 0);
    CHECK(g.Update(11010, true, false, false) == A::Esc);
    // 案内は、待ちが続いたときだけ（すぐ決まるときに、ちらつかない）
    g.Reset(1000, true);
    CHECK(!g.ShowHint(1000) && !g.ShowHint(2499) && g.ShowHint(2500) && g.ShowHint(15000));
}

void TestEscGuard()
{
    using A = EscGuard::Act;
    using M = EscGuard::Msg;
    EscGuard g;
    CHECK(g.Key(1000, false, M::Down) == A::Pass);    // ふだんの Esc は、そのまま
    CHECK(g.Key(1100, false, M::Up) == A::Pass);
    CHECK(g.Key(2000, true, M::Down) == A::Cancel);
    // 取り消して窓が消えたあとも、押しっぱなしの繰り返しは、ゲームに渡さない（渡すと、終了する）
    for (uint64_t t = 2500; t < 9000; t += 30) { CHECK(g.Key(t, false, M::Down) == A::Swallow); CHECK(g.Key(t + 1, false, M::Char) == A::Swallow); }
    CHECK(g.Key(9000, false, M::Up) == A::Swallow);
    CHECK(g.Key(9100, false, M::Down) == A::Swallow);   // 離した直後の押し直しも、渡さない
    CHECK(g.Key(9150, false, M::Up) == A::Swallow);
    CHECK(g.Key(12000, false, M::Down) == A::Pass);
    // 待ちが終わって窓が消えた直後に押した Esc も、渡さない
    EscGuard h;
    h.Seen(20000);
    CHECK(h.Key(20900, false, M::Down) == A::Swallow);
    CHECK(h.Key(20950, false, M::Up) == A::Swallow);
    CHECK(h.Key(25000, false, M::Down) == A::Pass);
}

// 画面を Esc で閉じたあとの Esc が、ゲームに渡らない（渡ると、ゲームが終了する）
void TestEscRoute()
{
    using A = EscGuard::Act;
    using M = EscGuard::Msg;
    using T = EscGuard::Top;
    for (const T top : {T::Panel, T::Trial, T::Dialog})
    {
        EscGuard g;
        CHECK(g.Route(1000, top, M::Down) == A::Cancel);
        CHECK(g.Route(1001, top, M::Char) == A::Swallow);
        // 閉じた。押しっぱなしの繰り返し・離した・直後の押し直しは、渡さない
        for (uint64_t t = 1500; t < 6000; t += 30) { CHECK(g.Route(t, T::None, M::Down) == A::Swallow); CHECK(g.Route(t + 1, T::None, M::Char) == A::Swallow); }
        CHECK(g.Route(6000, T::None, M::Up) == A::Swallow);
        CHECK(g.Route(6300, T::None, M::Down) == A::Swallow);
        CHECK(g.Route(6350, T::None, M::Up) == A::Swallow);
        CHECK(g.Route(9000, T::None, M::Down) == A::Pass);   // 十分たってからの Esc は、これまでどおり
        CHECK(g.Route(9100, T::None, M::Up) == A::Pass);
    }
    {
        EscGuard g;   // 1 回の押しで戻るのは 1 つだけ: 押しっぱなしで、次々に閉じたり、あとから出た成立の窓を取り消したりしない
        CHECK(g.Route(1000, T::Panel, M::Down) == A::Cancel);
        CHECK(g.Route(1500, T::Panel, M::Down) == A::Swallow);
        CHECK(g.Route(1530, T::Dialog, M::Down) == A::Swallow);
        CHECK(g.Route(1600, T::Dialog, M::Up) == A::Swallow);
        CHECK(g.Route(1650, T::Dialog, M::Down) == A::Cancel);   // 離して押し直せば、効く
        CHECK(g.Route(1700, T::Panel, M::Up) == A::Swallow);
        CHECK(g.Route(1750, T::Panel, M::Down) == A::Cancel);
    }
    {
        EscGuard g;   // 名前の入力窓を Esc で閉じた: 押しっぱなしが、ゲームの窓に届く
        CHECK(g.Route(1000, T::Typing, M::Down) == A::Swallow);
        CHECK(g.Route(1050, T::Panel, M::Down) == A::Swallow);   // 後ろの画面も閉じない
        CHECK(g.Route(1080, T::None, M::Down) == A::Swallow);
        CHECK(g.Route(1100, T::None, M::Up) == A::Swallow);
        CHECK(g.Route(5000, T::None, M::Down) == A::Pass);
    }
    {
        EscGuard g;   // Esc 以外（B・戻る）で閉じた直後の Esc
        g.Seen(1000);
        CHECK(g.Route(1400, T::None, M::Down) == A::Swallow && g.Route(1450, T::None, M::Up) == A::Swallow && g.Route(4000, T::None, M::Down) == A::Pass);
    }
}

// ゲームが読むキーボードの状態から、Esc を消す（ゲームは、窓のメッセージの Esc を見ていない）
void TestEscKey()
{
    using T = EscGuard::Top;
    uint8_t keys[256] = {};
    bool back = false;
    const auto step = [&](EscKey& k, uint64_t t, T top, bool down) { keys[1] = down ? 0x80 : 0; keys[0x1E] = 0x80; k.Apply(keys, t, top, &back); return keys[1] != 0; };
    for (const T top : {T::Panel, T::Trial, T::Dialog})
    {
        EscKey k;
        CHECK(!step(k, 1000, top, false) && !back);
        CHECK(!step(k, 1016, top, true) && back);        // 消して、「戻る」を 1 回だけ伝える
        CHECK(!step(k, 1032, top, true) && !back);
        for (uint64_t t = 1048; t < 7000; t += 16) { CHECK(!step(k, t, T::None, true) && !back); }   // 閉じたあとの押しっぱなし
        CHECK(!step(k, 7000, T::None, false));
        CHECK(!step(k, 7300, T::None, true) && !back);   // すぐの押し直し
        CHECK(!step(k, 7400, T::None, false));
        CHECK(step(k, 10000, T::None, true) && !back);   // 十分たってからの Esc は、残る
        CHECK(step(k, 10016, T::None, true));
        CHECK(keys[0x1E] == 0x80);                       // ほかのキーは、そのまま
    }
    {
        EscKey k;   // 押し直せば、もう 1 段戻る
        CHECK(!step(k, 1000, T::Panel, true) && back);
        CHECK(!step(k, 1100, T::Panel, false) && !back);
        CHECK(!step(k, 1200, T::Panel, true) && back);
    }
    {
        EscKey k;   // ゲームに渡した押下の途中で画面が開いた: その押下では、戻らない
        CHECK(step(k, 1000, T::None, true));
        CHECK(!step(k, 1016, T::Panel, true) && !back);
    }
    {
        EscKey k;   // 読み取りが途切れても（窓が前面でない間）、渡していない押下は、離すまで渡さない
        CHECK(!step(k, 1000, T::Panel, true) && back);
        CHECK(!step(k, 9000, T::None, true) && !back);
    }
    {
        EscKey k;   // ほかのボタンで閉じた直後・名前の入力窓の Esc（窓が自分で受けている）
        k.Seen(1000);
        CHECK(!step(k, 1300, T::None, true) && !back);
        CHECK(!step(k, 1400, T::None, false));
        CHECK(step(k, 5000, T::None, true));
        EscKey n;
        CHECK(!step(n, 1000, T::Typing, true) && !back);
    }
}

// NETPLAY の画面の Esc（上の画面が受け取った押下では、NETPLAY は戻らない）
void TestNetplayEsc()
{
    {
        NetplayEsc e;   // 上に何も無い: これまでどおり
        CHECK(!e.Down(1000, false, false));
        CHECK(e.Down(1016, true, false) && e.Down(1032, true, false));
        CHECK(!e.Down(1048, false, false) && e.Down(1100, true, false));
    }
    {
        NetplayEsc e;   // 上の画面が受け取った。閉じたあとも、離すまで数えない
        CHECK(!e.Down(1000, true, true));
        for (uint64_t t = 1016; t < 6000; t += 16) { CHECK(!e.Down(t, true, t < 1100)); }
        CHECK(!e.Down(6016, false, false));
        CHECK(e.Down(6400, true, false));   // 押し直しは、NETPLAY へ
    }
    {
        NetplayEsc e;   // 上の画面が出ている間、NETPLAY が Esc を見ていなかった: 閉じた直後の最初の読み取りでも、数えない
        e.Seen(1000);
        CHECK(!e.Down(1050, true, false) && !e.Down(1400, true, false));
        CHECK(!e.Down(1450, false, false) && e.Down(1500, true, false));
    }
    {
        NetplayEsc e;   // 見ていない間に離していた: 次の押下は、新しい押下
        CHECK(!e.Down(1000, true, true));
        CHECK(e.Down(5000, true, false));
    }
    {
        NetplayEsc e;   // 押している途中で上に窓が出た（成立）: もう数えた押下。もう一度は数えない
        CHECK(e.Down(1000, true, false) && e.Down(1016, true, true) && e.Down(1032, true, false));
    }
}

// オプションの小窓は、1 回の Esc で小窓だけが閉じる
void TestOptionsModalEscape()
{
    using netplay::options_cursor::ModalEscape;
    bool was = false;
    CHECK(!ModalEscape(&was, false, true));
    CHECK(ModalEscape(&was, true, true));      // 押した瞬間に閉じる
    CHECK(was);                                // オプションの画面は、この押下を新しい押下とみなさない
    CHECK(!ModalEscape(&was, true, true));     // 押しっぱなしで開き直しても、閉じない
    CHECK(!ModalEscape(&was, false, true) && ModalEscape(&was, true, true));
    was = false;
    CHECK(!ModalEscape(&was, true, false) && was);   // ほかの窓が手前のときの Esc では、閉じない
}

// 観戦中の Esc: mod の画面を閉じる押下では、観戦をやめない
void TestSpectatorEsc()
{
    {
        SpectatorEsc s;   // 上に何も無い: これまでどおり、1 回の押下で 1 回
        s.Publish(1000, false);
        CHECK(!s.Pressed(1000, false) && s.Pressed(1016, true) && !s.Pressed(1032, true) && !s.Pressed(1048, false) && s.Pressed(1064, true));
    }
    {
        SpectatorEsc s;   // 上の画面が、押した直後に閉じる。離すまで数えない
        s.Publish(1000, true);
        CHECK(!s.Pressed(1000, false) && !s.Pressed(1016, true));
        s.Publish(1030, false);
        for (uint64_t t = 1032; t < 4000; t += 16) { s.Publish(t, false); CHECK(!s.Pressed(t, true)); }
        CHECK(!s.Pressed(4000, false) && s.Pressed(4400, true));   // 押し直しは、観戦をやめる
    }
    {
        SpectatorEsc s;   // 見張りが見る前に、上の画面がもう閉じていた
        s.Publish(1000, true);
        CHECK(!s.Pressed(1001, false));
        s.Publish(1015, false);
        CHECK(!s.Pressed(1017, true) && !s.Pressed(1033, true));
    }
    {
        SpectatorEsc s;   // ゲームのスレッドが止まったまま: 観戦から抜けられる
        s.Publish(1000, true);
        for (uint64_t t = 1000; t < 3000; t += 16) { CHECK(!s.Pressed(t, false)); }
        CHECK(s.Pressed(3000, true));
    }
    {
        SpectatorEsc s;   // 観戦が終わって、次の観戦: 前の押下を持ち越さない
        s.Publish(1000, false);
        CHECK(s.Pressed(1000, true));
        s.Idle(1008);
        s.Publish(1016, false);
        CHECK(!s.Pressed(1016, false) && s.Pressed(1032, true));
    }
}

// NETPLAY の画面にいる間と、離れた直後の Esc は、ゲームに渡さない（渡すと、タイトルに戻ったとたんに終了する）
void TestEscKeyNetplay()
{
    using T = EscGuard::Top;
    uint8_t keys[256] = {};
    bool back = false;
    const auto step = [&](EscKey& k, uint64_t t, T top, bool down) { keys[1] = down ? 0x80 : 0; k.Apply(keys, t, top, &back); return keys[1] != 0; };
    EscKey k;
    CHECK(!step(k, 1000, T::Netplay, true) && !back);   // 「戻る」は、NETPLAY が自分で読む
    for (uint64_t t = 1016; t < 5000; t += 16) { CHECK(!step(k, t, T::None, true) && !back); }
    CHECK(!step(k, 5000, T::None, false));
    CHECK(!step(k, 5300, T::None, true) && !step(k, 5400, T::None, false));
    CHECK(step(k, 8000, T::None, true));                // 十分たってからの Esc は、これまでどおり
    EscKey q;
    CHECK(!step(q, 1000, T::Panel, true) && back);      // NETPLAY の上の画面が閉じても、2 つ目は伝えない
    CHECK(!step(q, 1016, T::Netplay, true) && !back);
}

// キャラ選択の最初の状態で、パッドの B を Esc として足す
void TestSelectBack()
{
    bool pressed = false;
    SelectBack s;
    CHECK(!s.Tick(1000, 1, false, false, false, &pressed));
    CHECK(!s.Tick(1016, 1, false, true, false, &pressed) && pressed);
    CHECK(s.Tick(1120, 1, false, true, false, &pressed) && !pressed);   // 90 ms あとから、120 ms の間
    CHECK(!s.Tick(1300, 1, false, false, false, &pressed));
    CHECK(!s.Tick(1400, 1, true, false, false, &pressed) && !s.Tick(1500, 1, false, true, false, &pressed) && !pressed);   // 1 段進んだあとは、戻るだけ
    CHECK(!s.Tick(1600, 1, false, true, false, &pressed));
    SelectBack p;   // mod の画面を B で閉じた: ゲームは、その B を受け取っていない。Esc も足さない
    CHECK(!p.Tick(1000, 1, false, false, true, &pressed));
    CHECK(!p.Tick(1016, 1, false, true, true, &pressed) && !pressed);
    CHECK(!p.Tick(1120, 1, false, true, false, &pressed));
    CHECK(!p.Tick(1200, 1, false, false, false, &pressed));
    CHECK(!p.Tick(1216, 1, false, true, false, &pressed) && pressed);
    CHECK(p.Tick(1320, 1, false, false, false, &pressed));
}

void TestSearchPause()
{
    const auto tr = [](const char* t) { return std::string(t); };
    const auto parse = [](const std::string& t, uint64_t now) { json::Value v; CHECK(json::Parse(t, &v)); return ParseSearchPause(v, now); };
    const std::string msg = "{\"type\":\"queue.paused\",\"reason\":\"repeated_failures\",\"count\":3,\"retryAfterMs\":600000,\"contact\":\"X: @someone\"}";
    {
        const SearchPause p = parse(msg, 1000);
        CHECK(p.Active(1000) && p.Active(600999) && !p.Active(601000));
        CHECK(p.MinutesLeft(1000) == 10 && p.MinutesLeft(1001) == 10 && p.MinutesLeft(61000) == 9 && p.MinutesLeft(600999) == 1 && p.MinutesLeft(601000) == 0);
        const std::vector<std::string> a = PauseLines(p, 61000, PauseText::Stopped, tr);
        CHECK(a.size() == 3);
        if (a.size() == 3)
        {
            CHECK(a[0] == "Matches kept failing to start, so the search has been stopped.");
            CHECK(a[1] == "You can search again in about 9 min.");
            CHECK(a[2] == "If this keeps happening, please contact: X: @someone");
        }
        const std::vector<std::string> b = PauseLines(p, 1000, PauseText::Still, tr);
        CHECK(b.size() == 3 && b[0] == "The search is on hold for now.");
        const std::vector<std::string> c = PauseLines(p, 700000, PauseText::Stopped, tr);   // 席を外している間に、明けた
        CHECK(c.size() == 3 && c[1] == "You can search again now.");
    }
    // 知らない理由でも、止まったことは伝える。問い合わせ先が空なら、その行は出さない
    {
        const SearchPause p = parse("{\"reason\":\"new_reason\",\"retryAfterMs\":60000,\"contact\":\"\"}", 0);
        const std::vector<std::string> a = PauseLines(p, 0, PauseText::Stopped, tr);
        CHECK(a.size() == 2 && a[0] == "The server has stopped your search." && p.MinutesLeft(0) == 1);
    }
    // 値がおかしいとき: 休止は 24 時間まで。0 以下・数でない・項目なしは、すぐ探せる
    CHECK(parse("{\"retryAfterMs\":1e15}", 5).untilMs == 5 + 24ull * 3600 * 1000);
    CHECK(!parse("{\"retryAfterMs\":-1}", 5).Active(5) && !parse("{\"retryAfterMs\":\"x\"}", 5).Active(5) && !parse("{}", 5).Active(5));
    // 問い合わせ先は、1 行の短い文字だけ（制御文字を除く。日本語の途中で切らない）
    CHECK(parse("{\"contact\":\"  ab\\u0007c \\nsecond\"}", 0).contact == "abc");
    CHECK(parse("{\"contact\":5}", 0).contact.empty());
    {
        std::string longJa; for (int i = 0; i < 100; ++i) { longJa += "\xE3\x81\x82"; }
        CHECK(parse("{\"contact\":\"" + longJa + "\"}", 0).contact == longJa.substr(0, 240));
    }

    const auto online = [](Session* s) { s->SetAbortOnStart(false); s->OnConnecting(); s->OnConnected(); };
    // 待機中に受け取る: 列から抜け、探していない状態に戻る。明けるまで、どの経路からも、探さない。明けても、自動では探さない
    {
        Session s; online(&s);
        CHECK(s.Search("both", 1000)); (void)s.TakeOutbox();
        s.OnMessage(msg, 2000);
        CHECK(s.TakePaused() && !s.TakePaused());
        CHECK(s.View(2000).phase == SessionPhase::Connected && s.View(2000).notice.empty());
        std::vector<std::string> o = s.TakeOutbox();
        CHECK(o.size() == 1 && o[0] == "{\"type\":\"queue.leave\"}");
        CHECK(!s.Search("ranked", 3000) && s.TakeOutbox().empty());
        s.OnMessage("{\"type\":\"queue.resumed\"}", 4000);
        CHECK(!s.TakePaused() && s.View(4000).phase == SessionPhase::Connected && s.TakeOutbox().empty() && !s.Search("free", 4000));
        s.Reset(); online(&s);                                   // つなぎ直しても、休止は続く
        CHECK(!s.Search("ranked", 5000));
        CHECK(s.Search("ranked", 602000));
    }
    { Session s; online(&s); s.OnMessage(msg, 0); s.ClearPause(); CHECK(!s.TakePaused() && s.Search("ranked", 1)); }   // 別のアカウントにした
    // 承諾なし 3 回と同時: 知らせは、休止のほうだけ
    {
        Session s; online(&s);
        for (int i = 0; i < 3; ++i)
        {
            const std::string id = "m" + std::to_string(i);
            CHECK(s.Search("ranked", 1000));
            s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"" + id + "\",\"role\":\"host\",\"mode\":\"ranked\"}", 1000);
            s.OnMessage("{\"type\":\"match.cancelled\",\"matchId\":\"" + id + "\",\"reason\":\"declined\"}", 21000);
        }
        CHECK(s.View(21000).missedOffers == 3);
        s.OnMessage(msg, 21000);
        CHECK(s.TakePaused() && s.View(21000).missedOffers == 0 && s.View(21000).notice.empty());
    }
    // 対戦中に届いても、対戦は続ける
    {
        Session s; online(&s);
        CHECK(s.Search("ranked", 0));
        s.OnMessage("{\"type\":\"match.found\",\"matchId\":\"m\",\"role\":\"host\",\"mode\":\"ranked\"}", 0);
        CHECK(s.Accept());
        s.OnMessage("{\"type\":\"match.start\",\"matchId\":\"m\",\"role\":\"host\",\"mode\":\"ranked\",\"relayKey\":\"k\"}", 1);
        MatchStart ms; CHECK(s.TakeStart(&ms) && s.MatchConnected());
        s.OnMessage(msg, 2);
        CHECK(s.TakePaused() && s.View(2).phase == SessionPhase::Playing && !s.TakeMatchEnded());
    }

    // 知らせ: 席を外していれば、残る。戻って操作したら、少し読めるだけ待って、消す
    PauseNotice n;
    CHECK(!n.On());
    n.Show(PauseText::Stopped);
    uint64_t t = 1000;
    for (; t < 600000; t += 100) { n.Tick(t, true, false); }
    CHECK(n.On());
    n.Tick(t, true, true);
    for (uint64_t e = t + 5900; t < e; t += 100) { n.Tick(t, true, false); }
    CHECK(n.On());
    for (uint64_t e = t + 300; t < e; t += 100) { n.Tick(t, true, false); }
    CHECK(!n.On());
    // 操作し続けていても、12 秒は出す。ほかの窓を見ている間・対戦中は、出した時間に数えない
    n.Show(PauseText::Still);
    for (uint64_t e = t + 60000; t < e; t += 100) { n.Tick(t, false, true); }
    CHECK(n.On());
    for (uint64_t e = t + 11500; t < e; t += 100) { n.Tick(t, true, true); }
    CHECK(n.On());
    for (uint64_t e = t + 1000; t < e; t += 100) { n.Tick(t, true, true); }
    CHECK(!n.On());
}

int main()
{
    TestSearchPause();
    TestWaitGate();
    TestEscGuard();
    TestEscRoute();
    TestEscKey();
    TestNetplayEsc();
    TestOptionsModalEscape();
    TestSpectatorEsc();
    TestEscKeyNetplay();
    TestSelectBack();
    TestOfferGate();
    TestIniRestore();
    TestJson();
    TestModUpdater();
    TestSessionStage4();
    TestCustomInvite();
    TestCustomRules();
    TestInviteButton();
    TestInviteThenFound();
    TestInviteScreening();
    TestToggleKey();
    TestLeaveBox();
    TestUdpBridge();
    TestRankedGuard();
    TestNetplayHold();
    TestSyncCheck();
    TestBetween();
    TestAutoRestart();
    TestSafeRegionScan();
    TestUpdateSchedule();
    TestNews();
    TestOriginReturn();
    TestReturnMute();
    TestResultGate();
    TestExitSafeThread();
    TestSessionPoints();
    TestSession();
    TestWebSocket();
    TestWsRequestCarriesVersion();
    TestStats();
    TestLeaderboardAndProfile();
    TestUrlGuard();
    TestConfig();
    TestProfileDetail();
    TestMyReplays();
    TestMainCards();
    TestLobbyList();
    TestNoticesTranslated();
    TestFoundBand();
    TestCancelKey();
    TestRoomsList();
    TestOptionsCursor();
    TestLogList();
    TestOptionsHelp();
    TestFriendsParse();
    TestFriendsRules();
    TestFriendsRequests();
    TestFriendsChanged();
    TestFriendNote();
    TestFriendScreen();
    TestProfileBar();
    TestProfileLayout();
    TestRecentOpponentId();
    if (g_fail == 0) { std::printf("ranked_tests: すべて成功\n"); return 0; }
    std::printf("ranked_tests: %d 件、失敗\n", g_fail);
    return 1;
}
