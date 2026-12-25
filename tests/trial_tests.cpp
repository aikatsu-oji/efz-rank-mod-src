// コンボトライアルの判定・記録・JSON の試験（ゲームなし）。
#include "trial/combo_trial.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++g_fail; } } while (0)

using namespace trial;

namespace
{
// 試験用の、小さなゲーム。体力と、やられ中かどうかを持つ
struct Sim
{
    int hp = 10000, move = 0, stun = 0, stunKnown = 1, hitCount = -1;
    Frame Idle() { if (stun > 0) { --stun; } return Make(); }
    Frame Hit(int mv, int dmg = 100) { move = mv; hp -= dmg; stun = 20; if (hitCount >= 0) { ++hitCount; } return Make(); }
    Frame Make() const
    {
        Frame f;
        f.atkMove = move;
        f.defHp = hp;
        f.hitCount = hitCount;
        f.defStunned = stunKnown ? (stun > 0 ? 1 : 0) : -1;
        return f;
    }
};

Trial Abc()
{
    Trial t;
    t.id = "abc";
    Step a; a.moves = {200}; a.label = "5A";
    Step b; b.moves = {201}; b.label = "5B";
    Step c; c.moves = {260, 261}; c.hits = 2; c.label = "236C";
    t.steps = {a, b, c};
    return t;
}

Event Run(Judge& j, Sim& s, int idleFrames)
{
    Event last = Event::None;
    for (int i = 0; i < idleFrames; ++i) { const Event e = j.Feed(s.Idle()); if (e != Event::None) { last = e; } }
    return last;
}
}

static void TestSuccess()
{
    const Trial t = Abc();
    Judge j; j.Reset(&t);
    Sim s;
    CHECK(j.Feed(s.Make()) == Event::None);
    CHECK(j.Feed(s.Hit(200)) == Event::StepDone);
    CHECK(j.StepIndex() == 1);
    Run(j, s, 5);
    CHECK(j.Feed(s.Hit(201)) == Event::StepDone);
    Run(j, s, 5);
    CHECK(j.Feed(s.Hit(261)) == Event::Hit);          // 多段技の1回目
    CHECK(j.StepIndex() == 2 && j.StepHits() == 1);
    CHECK(j.Feed(s.Hit(261)) == Event::Success);
    CHECK(j.Succeeded() && j.SuccessCount() == 1 && j.ComboHits() == 4 && j.ComboDamage() == 400);
    CHECK(j.Feed(s.Hit(999)) == Event::None);         // 成功のあとの、おまけは数えない
    CHECK(Run(j, s, 40) == Event::None);              // コンボが終わる: 失敗にはならない
    CHECK(!j.Succeeded() && j.StepIndex() == 0 && j.SuccessCount() == 1);
    // 2回目も、同じように決まる
    j.Feed(s.Hit(200)); j.Feed(s.Hit(201)); j.Feed(s.Hit(260));
    CHECK(j.Feed(s.Hit(260)) == Event::Success);
    CHECK(j.SuccessCount() == 2);
}

static void TestFailures()
{
    const Trial t = Abc();
    Judge j; j.Reset(&t);
    Sim s;
    j.Feed(s.Make());
    // 違う技から始めた: まだ何も決めていないので、失敗として知らせない
    CHECK(j.Feed(s.Hit(300)) == Event::None);
    Run(j, s, 40);
    // 途中で違う技
    CHECK(j.Feed(s.Hit(200)) == Event::StepDone);
    CHECK(j.Feed(s.Hit(300)) == Event::Failed);
    CHECK(std::string(j.FailReason()) == "wrong_move" && j.StepIndex() == 0);
    Run(j, s, 40);
    // コンボが切れた（受ける側が動けるようになった）
    CHECK(j.Feed(s.Hit(200)) == Event::StepDone);
    CHECK(Run(j, s, 40) == Event::Failed);
    CHECK(std::string(j.FailReason()) == "dropped");
    // 切れたあとに続きを当てても、成功にならない
    CHECK(j.Feed(s.Hit(201)) == Event::None);
    CHECK(j.StepIndex() == 0);
    Run(j, s, 40);
    // 同じ技が余分に当たるのは、構わない（多段技）
    CHECK(j.Feed(s.Hit(200)) == Event::StepDone);
    CHECK(j.Feed(s.Hit(200)) == Event::Hit);
    CHECK(j.Feed(s.Hit(201)) == Event::StepDone);
    CHECK(j.StepIndex() == 2);
}

static void TestNoStunInfo()
{
    // やられ中かどうかが分からない: 一定時間、当たらなければ、切れたとみなす
    const Trial t = Abc();
    JudgeOptions o; o.dropFrames = 30;
    Judge j; j.Reset(&t, o);
    Sim s; s.stunKnown = 0;
    j.Feed(s.Make());
    CHECK(j.Feed(s.Hit(200)) == Event::StepDone);
    CHECK(Run(j, s, 29) == Event::None);
    CHECK(j.Feed(s.Hit(201)) == Event::StepDone);     // 29フレームあとは、まだ続き
    CHECK(Run(j, s, 31) == Event::Failed);
}

static void TestHitCountAndDamage()
{
    // コンボ数が分かるとき: 体力が減らなくても（最低体力）、コンボ数で「当たった」を決める
    Trial t = Abc();
    t.minDamage = 500;
    Judge j; j.Reset(&t);
    Sim s; s.hitCount = 0;
    j.Feed(s.Make());
    CHECK(j.Feed(s.Hit(200, 0)) == Event::StepDone);
    CHECK(j.Feed(s.Hit(201, 100)) == Event::StepDone);
    CHECK(j.Feed(s.Hit(260, 100)) == Event::Hit);
    CHECK(j.Feed(s.Hit(260, 100)) == Event::StepDone);   // 段は全部。ダメージは 300 で、まだ足りない
    CHECK(!j.Succeeded());
    CHECK(j.Feed(s.Hit(777, 250)) == Event::Success);    // あとの攻撃で届いた
    Run(j, s, 40);
    // 届かないまま終わる
    j.Feed(s.Hit(200, 10)); j.Feed(s.Hit(201, 10)); j.Feed(s.Hit(260, 10)); j.Feed(s.Hit(260, 10));
    CHECK(Run(j, s, 40) == Event::Failed);
    CHECK(std::string(j.FailReason()) == "damage");
}

static void TestRecorder()
{
    Recorder r; r.Start();
    Sim s;
    CHECK(!r.Feed(s.Make()));
    r.Feed(s.Hit(200)); r.Feed(s.Idle());
    r.Feed(s.Hit(201)); r.Feed(s.Hit(261)); r.Feed(s.Hit(261)); r.Feed(s.Hit(261));
    bool done = false;
    for (int i = 0; i < 40 && !done; ++i) { done = r.Feed(s.Idle()); }
    CHECK(done);
    const Trial& t = r.Result();
    CHECK(t.steps.size() == 3);
    CHECK(t.steps[0].moves == std::vector<int>{200} && t.steps[0].hits == 1);
    CHECK(t.steps[2].moves == std::vector<int>{261} && t.steps[2].hits == 3);
    // 1回当てただけは、残さない
    r.Feed(s.Hit(200));
    done = false;
    for (int i = 0; i < 40 && !done; ++i) { done = r.Feed(s.Idle()); }
    CHECK(!done);
    // 記録したものは、そのまま、お題として判定に使える
    Trial rec = t;
    Judge j; j.Reset(&rec);
    Sim s2;
    j.Feed(s2.Make());
    j.Feed(s2.Hit(200)); j.Feed(s2.Hit(201)); j.Feed(s2.Hit(261)); j.Feed(s2.Hit(261));
    CHECK(j.Feed(s2.Hit(261)) == Event::Success);
}

static void TestJson()
{
    std::vector<Trial> list;
    std::string err;
    const char* text =
        "{ \"character\": \"Akane\", \"trials\": ["
        "{ \"id\": \"a1\", \"title\": \"\\u57fa\\u672c\", \"steps\": [ {\"label\":\"5A\",\"move\":200}, {\"moves\":[260,261],\"hits\":2} ] },"
        "{ \"id\": \"a2\", \"character\": \"Ayu\", \"minDamage\": 1200, \"level\": \"advanced\", \"note\": \"n1\", \"steps\": [ {\"label\":\"any\"} ] } ] }";
    CHECK(ParseTrials(text, &list, &err));
    CHECK(list.size() == 2);
    if (list.size() == 2)
    {
        CHECK(list[0].character == "Akane" && list[0].title == "\xE5\x9F\xBA\xE6\x9C\xAC");
        CHECK(list[0].steps.size() == 2 && list[0].steps[1].moves.size() == 2 && list[0].steps[1].hits == 2);
        CHECK(list[0].steps[1].label == "move 260");
        CHECK(list[1].character == "Ayu" && list[1].minDamage == 1200 && list[1].title == "a2");
        CHECK(list[1].steps[0].moves.empty());
        CHECK(list[0].level == 1 && list[0].note.empty() && list[1].level == 3 && list[1].note == "n1");
        {
            // 難易度と説明も、書き出して読み直せる。数字の難易度は、1〜3 に丸める
            std::vector<Trial> lv;
            CHECK(ParseTrials(SerializeTrialFile(list[1]), &lv, &err) && lv.size() == 1 && lv[0].level == 3 && lv[0].note == "n1");
            CHECK(ParseTrials("{\"trials\":[{\"id\":\"x\",\"level\":2,\"steps\":[{\"move\":1}]},{\"id\":\"y\",\"level\":9,\"steps\":[{\"move\":1}]}]}", &lv, &err));
            CHECK(lv.size() == 2 && lv[0].level == 2 && lv[1].level == 3);
        }
        // 書き出して、読み直す
        std::vector<Trial> again;
        CHECK(ParseTrials(SerializeTrialFile(list[0]), &again, &err));
        CHECK(again.size() == 1 && again[0].steps.size() == 2 && again[0].steps[1].moves == list[0].steps[1].moves && again[0].title == list[0].title);
    }
    CHECK(!ParseTrials("[]", &list, &err));
    CHECK(!ParseTrials("{\"trials\":[{\"id\":\"x\",\"steps\":[]}]}", &list, &err));
    CHECK(!ParseTrials("{\"trials\":[{\"id\":\"x\",\"steps\":[{\"moves\":[\"a\"]}]}]}", &list, &err));
    CHECK(list.size() == 2);   // 失敗したときは、前の中身を壊さない
}

static void TestInfoStep()
{
    // 表示だけの段（IC など）は、当たりを待たずに通りすぎる
    std::vector<Trial> list;
    std::string err;
    CHECK(ParseTrials("{\"trials\":[{\"id\":\"i\",\"steps\":[{\"label\":\"2C\",\"move\":206},{\"label\":\"IC\",\"info\":true},{\"label\":\"D\",\"move\":230}]}]}", &list, &err));
    CHECK(list.size() == 1 && list[0].steps.size() == 3 && list[0].steps[1].info && !list[0].steps[0].info);
    if (list.size() != 1) { return; }
    {
        std::vector<Trial> again;
        CHECK(ParseTrials(SerializeTrialFile(list[0]), &again, &err) && again.size() == 1 && again[0].steps.size() == 3 && again[0].steps[1].info && again[0].steps[2].moves.size() == 1);
    }
    Judge j;
    Sim s;
    j.Reset(&list[0]);
    j.Feed(s.Make());
    CHECK(j.Feed(s.Hit(206)) == Event::StepDone);
    CHECK(j.StepIndex() == 2);                         // IC の段は、もう通りすぎている
    CHECK(j.Feed(s.Hit(206)) == Event::Hit);           // 前の技の余分な当たりは、IC をはさんでも、構わない
    CHECK(j.Feed(s.Hit(230)) == Event::Success);
    // 違う技は、失敗
    j.Reset(&list[0]);
    Sim s2;
    j.Feed(s2.Make());
    CHECK(j.Feed(s2.Hit(206)) == Event::StepDone);
    CHECK(j.Feed(s2.Hit(999)) == Event::Failed);
    // 先頭が表示だけの段でも、始められる
    CHECK(ParseTrials("{\"trials\":[{\"id\":\"k\",\"steps\":[{\"label\":\"IC\",\"info\":true},{\"move\":200}]}]}", &list, &err));
    j.Reset(&list[0]);
    Sim s3;
    j.Feed(s3.Make());
    CHECK(j.StepIndex() == 1 && j.Feed(s3.Hit(200)) == Event::Success);
}

static void TestCommands()
{
    CommandSheet sheet;
    std::string err;
    const char* text = "{\"character\":\"nagamori\",\"name_ja\":\"N\",\"sections\":["
                       "{\"title\":\"special\",\"moves\":[{\"name\":\"m1\",\"input\":\"236+A/B/C\",\"note\":\"air\"},{\"name\":\"\",\"input\":\"\"}]},"
                       "{\"title\":\"empty\",\"moves\":[]}]}";
    CHECK(ParseCommandSheet(text, &sheet, &err));
    CHECK(sheet.character == "nagamori" && sheet.name == "N");
    CHECK(sheet.sections.size() == 1 && sheet.sections[0].moves.size() == 1);   // 空の技・空の区分は、捨てる
    CHECK(sheet.sections[0].moves[0].input == "236+A/B/C" && sheet.sections[0].moves[0].note == "air");
    CHECK(!ParseCommandSheet("{\"sections\":[]}", &sheet, &err));
    CHECK(!ParseCommandSheet("[]", &sheet, &err));

    using K = InputToken::Kind;
    std::vector<InputToken> t = TokenizeInput("236+A/B/C");
    CHECK(t.size() == 9);
    CHECK(t[0].kind == K::Dir && t[0].dir == 2 && t[2].dir == 6);
    CHECK(t[3].kind == K::Text && t[3].text == "+");
    CHECK(t[4].kind == K::Button && t[4].button == 'A' && t[5].text == "/" && t[8].button == 'C');
    t = TokenizeInput("j.[4]6+S");
    CHECK(t.size() == 5 && t[0].kind == K::Air && t[1].kind == K::HoldDir && t[1].dir == 4 && t[2].kind == K::Dir && t[4].button == 'S');
    t = TokenizeInput("360+C");
    CHECK(t.size() == 3 && t[0].kind == K::Text && t[0].text != "360" && t[2].button == 'C');
    t = TokenizeInput("A\xE9\x80\xA3\xE6\x89\x93");   // 「A連打」
    CHECK(t.size() == 2 && t[0].kind == K::Button && t[1].kind == K::Text && t[1].text.size() == 6);
    t = TokenizeInput("CB");   // 英字が続くものは、ボタンにしない
    CHECK(t.size() == 1 && t[0].kind == K::Text);
    CHECK(TokenizeInput("").empty());
}

static void TestPack()
{
    TrialPack pack;
    CHECK(!ParseTrialPack("", &pack) && pack.revision == -1);
    CHECK(!ParseTrialPack("something else\n", &pack));
    const std::string text =
        "efz-trial-pack 1 2026122401\r\n"
        "@@ trials/Akane.json\r\n"
        "{ \"character\": \"akane\", \"trials\": [ { \"id\": \"akane-01\", \"title\": \"t\", \"steps\": [ { \"label\": \"5A\", \"move\": 200 } ] } ] }\r\n"
        "@@ demos/akane-01.demo\r\n"
        "efz-trial-demo 1\r\n"
        "00*10 10*5\r\n"
        "00/04*20\r\n";
    CHECK(ParseTrialPack(text, &pack));
    CHECK(pack.revision == 2026122401LL && pack.files.size() == 2);
    const std::string* list = pack.Find("trials/akane.json");
    CHECK(list != nullptr);
    std::vector<Trial> trials;
    std::string err;
    CHECK(list != nullptr && ParseTrials(*list, &trials, &err) && trials.size() == 1 && trials[0].id == "akane-01");
    const std::string* demo = pack.Find("DEMOS/akane-01.demo");
    CHECK(demo != nullptr && *demo == "efz-trial-demo 1\n00*10 10*5\n00/04*20\n");
    CHECK(pack.Find("demos/none.demo") == nullptr);
    // 改訂番号が無い = 0。名前の無い "@@ " は、壊れたパック
    CHECK(ParseTrialPack("efz-trial-pack 1\n@@ trials/a.json\n{}", &pack) && pack.revision == 0 && pack.files.size() == 1 && pack.files[0].second == "{}\n");
    CHECK(!ParseTrialPack("efz-trial-pack 1 7\n@@ \n", &pack));
}

static void TestPackListing()
{
    long long rev = 0;
    std::string id;
    CHECK(!FindNewestPackInListing("", &rev, &id));
    CHECK(!FindNewestPackInListing("<html><body>nothing here</body></html>", &rev, &id));
    const std::string html =
        "<div class=\"flip-entry\" id=\"entry-1AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\" tabindex=\"0\" role=\"link\"><div class=\"flip-entry-info\">"
        "<div class=\"flip-entry-title\">trials-2026122402.pack</div></div></div>"
        "<div class=\"flip-entry\" id=\"entry-1BBBBBBBBBBB_BBBBBBBBB-BBBBBBBBBBB\" tabindex=\"0\" role=\"link\">"
        "<div class=\"flip-entry-title\">trials-2026122501.pack</div></div>"
        "<div class=\"flip-entry\" id=\"entry-1CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC\" tabindex=\"0\" role=\"link\">"
        "<div class=\"flip-entry-title\">readme.txt</div></div>"
        "<div class=\"flip-entry\" id=\"entry-1DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD\" tabindex=\"0\" role=\"link\">"
        "<div class=\"flip-entry-title\">trials-9999999999x.pack</div></div>"
        "<div class=\"flip-entry\" id=\"entry-short\"><div class=\"flip-entry-title\">trials-2027010101.pack</div></div>";
    CHECK(FindNewestPackInListing(html, &rev, &id));
    CHECK(rev == 2026122501LL && id == "1BBBBBBBBBBB_BBBBBBBBB-BBBBBBBBBBB");
    // 題の無い1件のあとに、別の1件の題があっても、取り違えない
    const std::string odd =
        "<div id=\"entry-1EEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEE\"></div>"
        "<div id=\"entry-1FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\"><div class=\"flip-entry-title\">trials-5.pack</div></div>";
    CHECK(FindNewestPackInListing(odd, &rev, &id) && rev == 5 && id == "1FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF");
}

static void TestComboStats()
{
    ComboStats st;
    auto frame = [](int hp, int stunned, int sp0, double rf0, int sp1, double rf1)
    {
        StatsFrame f; f.defHp = hp; f.defStunned = stunned; f.sp[0] = sp0; f.rf[0] = rf0; f.sp[1] = sp1; f.rf[1] = rf1; return f;
    };
    st.Feed(frame(9999, 0, 3000, 1000.0, 0, 0.0));
    CHECK(!st.Info().live && st.Info().hpBefore == -1);
    st.Feed(frame(9800, 1, 3000, 1000.0, 10, 0.0));           // 1発目
    CHECK(st.Info().live && st.Info().hits == 1 && st.Info().lastDamage == 199 && st.Info().damage == 199);
    CHECK(st.Info().hpBefore == 9999 && st.Info().hpAfter == 9800 && st.Info().gauges && st.Info().sp[1] == 10);
    st.Feed(frame(9800, 1, 3000, 800.0, 10, 0.0));            // IC: RF が減る
    CHECK(st.Info().rf[0] == -200.0 && st.Info().sp[0] == 0);
    st.Feed(frame(9500, 1, 2000, 800.0, 25, 0.0));            // 2発目（SP を使った）
    CHECK(st.Info().hits == 2 && st.Info().lastDamage == 300 && st.Info().damage == 499 && st.Info().maxDamage == 499 && st.Info().sp[0] == -1000 && st.Info().sp[1] == 25);
    for (int i = 0; i < 3; ++i) { st.Feed(frame(9500, 0, 2000, 800.0, 25, 0.0)); }   // 相手が動けるようになった
    CHECK(!st.Info().live && st.Info().damage == 499 && st.Info().hpAfter == 9500);
    st.Feed(frame(9999, 0, 3000, 1000.0, 0, 0.0));            // 体力とゲージを、満たした: 数えない
    CHECK(!st.Info().live && st.Info().damage == 499 && st.Info().sp[0] == -1000);
    st.Feed(frame(9899, 1, 3000, 1000.0, 5, 0.0));            // 次のコンボ: 合計は、最初から。最大は、残る
    CHECK(st.Info().live && st.Info().hits == 1 && st.Info().damage == 100 && st.Info().maxDamage == 499 && st.Info().hpBefore == 9999 && st.Info().sp[0] == 0);
    st.Break();
    st.Feed(frame(9999, 0, 3000, 1000.0, 0, 0.0));
    st.Feed(frame(9999, 0, 3000, 1000.0, 0, 0.0));
    CHECK(!st.Info().live && st.Info().maxDamage == 499);
    // やられ中かどうかが分からないとき: 当たらない時間で、切る。ゲージが読めないとき: 増減は、出さない
    JudgeOptions o; o.dropFrames = 5;
    ComboStats st2;
    StatsFrame a; a.defHp = 9999; st2.Feed(a, o);
    CHECK(st2.Info().untech == -1);
    a.defHp = 9000; a.untech = 96; st2.Feed(a, o);
    CHECK(st2.Info().live && !st2.Info().gauges && st2.Info().damage == 999 && st2.Info().untech == 96);
    for (int i = 0; i < 5; ++i) { st2.Feed(a, o); }
    CHECK(!st2.Info().live);
    st2.Reset();
    CHECK(st2.Info().maxDamage == 0 && st2.Info().hpBefore == -1);
}

void TestPadKeys()
{
    CHECK(FindPadKey("LB") != nullptr && FindPadKey("LB")->xinput == 0x0100 && FindPadKey("LB")->code == 5);
    CHECK(FindPadKey("rb") != nullptr && FindPadKey("rb")->code == 6);
    CHECK(FindPadKey("R1") == FindPadKey("RB"));
    CHECK(FindPadKey("select") == FindPadKey("BACK") && FindPadKey("BACK")->code == 7);
    CHECK(FindPadKey("none") != nullptr && FindPadKey("none")->xinput == 0);
    CHECK(FindPadKey("A") == nullptr && FindPadKey("START") == nullptr && FindPadKey("") == nullptr);
}

void TestSelectCells()
{
    CHECK(FindSelectCellByName("nagamori") != nullptr && FindSelectCellByName("nagamori")->col == 0 && FindSelectCellByName("nagamori")->row == 0);
    CHECK(FindSelectCellByName("Nayuki") != nullptr && FindSelectCellByName("Nayuki")->number == 10 && FindSelectCellByName("nayuki")->col == 1 && FindSelectCellByName("nayuki")->row == 2);
    CHECK(FindSelectCellByNumber(7) == FindSelectCellByName("misaki") && FindSelectCellAt(0, 1) == FindSelectCellByName("misaki"));
    CHECK(FindSelectCellAt(1, 7) == nullptr && FindSelectCellAt(3, 0) == nullptr && FindSelectCellByNumber(255) == nullptr && FindSelectCellByName("") == nullptr);
    {
        // マスと番号は、どれも1回ずつ
        int cells = 0;
        for (int row = 0; row < 8; ++row) { for (int col = 0; col < 3; ++col) { const SelectCell* c = FindSelectCellAt(col, row); if (c != nullptr) { ++cells; CHECK(FindSelectCellByNumber(c->number) == c && FindSelectCellByName(c->name) == c); } } }
        CHECK(cells == 23);
    }
    {
        // 相手は、ファイル全体に書く。書いていなければ、空（既定の相手）
        std::vector<Trial> list;
        std::string err;
        CHECK(ParseTrials("{\"character\":\"misaki\",\"opponent\":\"nayuki\",\"trials\":[{\"id\":\"m1\",\"steps\":[{\"move\":1}]}]}", &list, &err));
        CHECK(list.size() == 1 && list[0].opponent == "nayuki");
        CHECK(ParseTrials("{\"character\":\"akane\",\"trials\":[{\"id\":\"a1\",\"steps\":[{\"move\":1}]}]}", &list, &err));
        CHECK(list.size() == 1 && list[0].opponent.empty());
    }
}

int main()
{
    TestPadKeys();
    TestSelectCells();
    TestComboStats();
    TestSuccess();
    TestFailures();
    TestNoStunInfo();
    TestHitCountAndDamage();
    TestRecorder();
    TestJson();
    TestCommands();
    TestInfoStep();
    TestPack();
    TestPackListing();
    if (g_fail == 0) { std::printf("trial_tests: all passed\n"); return 0; }
    std::printf("trial_tests: %d failed\n", g_fail);
    return 1;
}
