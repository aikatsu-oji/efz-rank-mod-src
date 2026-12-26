// コンボトライアル: PRACTICE のキャラクター選択まで、ゲームを進める（入力の差し替えだけ）。キャラは、利用者が、ゲームの画面で選ぶ。
#include "trial/trial_launch.h"

#include "trial/trial_runtime.h"
#include "trial/combo_trial.h"
#include "netplay/bridge/frontend_return.h"
#include "netplay/hooks/menu_query.h"
#include "netplay/core/ranked_menu.h"
#include "logger.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstring>
#include <string>

namespace trial::launch
{
namespace
{
// ランクの mod が、すでに使っている場所（include/netplay/core/constants.h と同じ値）
constexpr uintptr_t kAddrScreenIndex = 0x00790148u;   // 0 タイトル / 1 キャラクター選択 / 2 読み込み / 3 対戦 / 5 リザルト
constexpr uintptr_t kAddrScreenTable = 0x00790110u;   // 画面ごとのオブジェクトへのポインタ
constexpr int kOffTitleSelection = 0x43C;             // タイトルのメニューの、選んでいる行（3 = PRACTICE）
constexpr int kOffGameMode = 4964;                    // ゲームシステムの、モード（ログに残すだけ。PRACTICE かどうかは、自分でタイトルの PRACTICE を決定したか、で決める）
constexpr int kTitlePractice = 3;
// 入力の置き場所（ゲームシステムの中）: 横 = 12、縦 = 14、決定 = 16（1P）。2P は、それぞれ +1
constexpr int kInH = 12, kInV = 14, kInOk = 16;
// キャラクター選択の画面のオブジェクト（画面の表の 1 番目）の中の、2P 側のカーソル（include/netplay/core/constants.h と同じ値）
constexpr int kOffSelectP2Col = 1337, kOffSelectP2Row = 1339;
// 1P 側のカーソルと、そのキャラ番号（実機で確認: 2026-12-24）
constexpr int kOffSelectP1Col = 1336, kOffSelectP1Row = 1338, kOffSelectP1Char = 1340;
// 1P のカラー（0 から。カラーを選ぶ段階で、右で +1、左で -1。実機で確認: 2026-12-25）。この画面のオブジェクトは、対戦中も残っていて、
// 決めたキャラ番号（+1340）とカラーが、そのまま読める（runtime が、やり直しの前に読む）
constexpr int kOffSelectP1Color = 1342;
// 選ぶ段階（SteerOpponent の説明を参照）
constexpr int kOffSelectStage = 1182;
// コンボトライアルの相手: 既定は、長森（マス目の左上）。お手本は、決まった相手で作って確かめてある。
// 相手が変わると、入らないコンボがある（長森の上級1は、茜には着地後の近中が届かない。実機で確認: 2026-12-24）ので、相手は選ばせない（ユーザーの決定）。
// お題のファイルが相手を決めているキャラ（"opponent"。例: みさき = 寝ている名雪）は、その相手にする（runtime::OpponentCellForNumber）。
// お題ごとの相手（0.1.27）: いまの相手と違うお題を選ぶと、runtime が、キャラクター選択のやり直しを頼む（runtime::GetAutoPick）。
// その間は、自キャラとカラーも、こちらで、前と同じものを選ぶ（利用者の入力は、通さない）。
constexpr uint8_t kOpponentCol = 0, kOpponentRow = 0;

bool Read(uintptr_t addr, void* dst, size_t n)
{
    __try { std::memcpy(dst, reinterpret_cast<const void*>(addr), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void Put(void* gameSystem, int index, uint8_t value)
{
    __try { reinterpret_cast<volatile uint8_t*>(gameSystem)[index] = value; }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ClearInput(void* gameSystem)
{
    __try { volatile uint8_t* const b = reinterpret_cast<volatile uint8_t*>(gameSystem); for (int i = 12; i <= 23; ++i) { b[i] = 0; } }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// キャラクター選択で、相手（2P 側）のカーソルを、決まったマスへ動かし、自キャラが決まったら、相手も決定する。
// カーソルの位置を読みながら、入力だけを差し替える（人が押すのと同じ道すじ）。対戦が始まるまで、毎フレーム呼ぶ。
// 実機で確認（2026-12-24）: PRACTICE では、自キャラが決まる前は、2P 側の方向で、相手のカーソルが動く。
// 自キャラが決まったあとは、1P 側の入力が、相手のカーソルを動かし、1P 側の決定で、相手が決まる（2P 側の決定は、効かない）。
void SteerOpponent(void* gameSystem)
{
    static unsigned s_frames = 0;
    static int s_lastCol = -1, s_lastRow = -1, s_lastStage = -1;
    uint32_t obj = 0;
    uint8_t col = 255, row = 255, stage = 0;
    if (!Read(kAddrScreenTable + 4, &obj, 4) || obj < 0x10000u || !Read(obj + kOffSelectP2Col, &col, 1) || !Read(obj + kOffSelectP2Row, &row, 1)
        || !Read(obj + kOffSelectStage, &stage, 1)) { return; }
    if (col > 2 || row > 15) { return; }
    uint8_t wantCol = kOpponentCol, wantRow = kOpponentRow;
    // 自キャラ: 1P 側のカーソルのマス（選んでいる間も、決めたあとも、そこにある）。ランダムのマスなどで分からなければ、キャラ番号で見る
    uint8_t myCol = 255, myRow = 255, myNumber = 255;
    Read(obj + kOffSelectP1Col, &myCol, 1); Read(obj + kOffSelectP1Row, &myRow, 1); Read(obj + kOffSelectP1Char, &myNumber, 1);
    {
        const SelectCell* const mine = FindSelectCellAt(myCol, myRow);
        const int cell = runtime::OpponentCellForNumber(mine != nullptr ? mine->number : static_cast<int>(myNumber));
        if (cell >= 0) { wantCol = static_cast<uint8_t>(cell % 16); wantRow = static_cast<uint8_t>(cell / 16); }
    }
    const runtime::AutoPick pick = runtime::GetAutoPick();
    if (pick.active && pick.opponentCell >= 0) { wantCol = static_cast<uint8_t>(pick.opponentCell % 16); wantRow = static_cast<uint8_t>(pick.opponentCell / 16); }
    { const int cell = runtime::TestOpponentCell(); if (cell >= 0) { wantCol = static_cast<uint8_t>(cell % 16); wantRow = static_cast<uint8_t>(cell / 16); } }
    static int s_lastMine = -1, s_lastWant = -1;
    const int mineKey = myCol + myRow * 16 + myNumber * 256, wantKey = wantCol + wantRow * 16;
    if (col != s_lastCol || row != s_lastRow || stage != s_lastStage || mineKey != s_lastMine || wantKey != s_lastWant)
    {
        s_lastCol = col; s_lastRow = row; s_lastStage = stage; s_lastMine = mineKey; s_lastWant = wantKey;
        mod::Log("trial_launch: opponent cursor at col %d row %d (want %d, %d), select stage %d, own cursor col %d row %d number %d", static_cast<int>(col), static_cast<int>(row),
                 static_cast<int>(wantCol), static_cast<int>(wantRow), static_cast<int>(stage), static_cast<int>(myCol), static_cast<int>(myRow), static_cast<int>(myNumber));
    }
    // 段階（実機で確認: 2026-12-24）: 5 = 画面が出るところ、0 = 自キャラを選んでいる、1 → 3 = 自キャラのカラーを選んでいる（1P の左右で切り替え、決定で確定）、
    // 6 = 相手のキャラを選んでいる（1P 側の入力で動かす）、7 = 相手のカラー、4 = 両方決まって、開始の決定を待っている（ここでも、1P の決定が要る）。
    // 自キャラとそのカラーは、利用者が選ぶ（その間、1P 側の入力には、触らない）。相手のカーソルは、2P 側の方向で、先に寄せておく。
    const bool opponentTurn = stage == 6 || stage == 7 || stage == 4;
    Put(gameSystem, kInH + 1, 0); Put(gameSystem, kInV + 1, 0); Put(gameSystem, kInOk + 1, 0); Put(gameSystem, kInOk + 3, 0);   // 2P 側の入力は、通さない
    if (opponentTurn) { Put(gameSystem, kInH, 0); Put(gameSystem, kInV, 0); Put(gameSystem, kInOk, 0); }   // 相手を選ぶ段階: 利用者の方向・決定は、通さない
    uint8_t myColor = 255;
    Read(obj + kOffSelectP1Color, &myColor, 1);
    static int s_colorPresses = 0;
    if (pick.active) { ClearInput(gameSystem); }   // やり直しの間は、利用者のキーを通さない（別のキャラやカラーが選ばれないように）
    if (stage == 0 || !pick.active) { s_colorPresses = 0; }
    if (++s_frames % 9 >= 2) { return; }   // 2フレーム押して、7フレーム離す
    if (stage == 7 || stage == 4) { Put(gameSystem, kInOk, 1); return; }   // 相手のカラーは、そのまま決定。そのあとの、開始の決定も、こちらで押す
    if (pick.active && stage == 0)
    {
        // やり直し: 自キャラのカーソルを、前と同じマスへ動かして、決定
        if (myCol != pick.col) { Put(gameSystem, kInH, myCol > pick.col ? 0xFF : 1); }
        else if (myRow != pick.row) { Put(gameSystem, kInV, myRow > pick.row ? 0xFF : 1); }
        else { Put(gameSystem, kInOk, 1); }
    }
    else if (pick.active && (stage == 1 || stage == 3))
    {
        // やり直し: カラーを、前と同じものにしてから、決定（分からないとき・合わせられないときは、そのまま決定）
        if (pick.color >= 0 && myColor != pick.color && s_colorPresses < 40) { ++s_colorPresses; Put(gameSystem, kInH, myColor > pick.color ? 0xFF : 1); }
        else { Put(gameSystem, kInOk, 1); }
    }
    const int side = stage == 6 ? 0 : 1;
    if (col != wantCol) { Put(gameSystem, kInH + side, col > wantCol ? 0xFF : 1); }
    else if (row != wantRow) { Put(gameSystem, kInV + side, row > wantRow ? 0xFF : 1); }
    else if (stage == 6) { Put(gameSystem, kInOk, 1); }
}

struct State
{
    bool active = false;
    ULONGLONG startMs = 0;
    int screen = -1;
    unsigned screenFrames = 0;
    bool returnAsked = false;
    int returns = 0;
    bool confirmedPractice = false;   // タイトルで、PRACTICE の行に、こちらが決定を入れた
    bool inPractice = false;          // その決定で、キャラクター選択に入った
};
State g;

void AskReturnToTitle(const char* reason)
{
    if (g.returnAsked) { return; }
    g.returnAsked = true;
    ++g.returns;
    namespace fr = netplay::bridge::frontend_return;
    fr::ReturnRequest req;
    req.target = fr::ReturnTarget::Title;
    req.owner = fr::ReturnOwner::UserMenuExit;
    req.reason = reason;
    req.preserveHelper = true;
    req.allowNativeBattleExit = true;
    req.allowNativeResultExit = true;
    req.allowForcedFallback = true;
    const fr::ReturnResult r = fr::BeginReturnToFrontend(req);
    mod::Log("trial_launch: back to the title first (%s) accepted=%d pending=%d completed=%d", reason, r.accepted ? 1 : 0, r.pending ? 1 : 0, r.completed ? 1 : 0);
}
}

// 描画のたびに呼ばれる。対戦画面・リザルトにいるのに、キャラクター選択へ進める待ちがあるとき（「キャラクターを選び直す」）は、タイトルへ戻す。
// （対戦画面では、入力のフックが呼ばれないので、ここで頼む。実機で確認: 2026-12-24）
void RenderTick()
{
    static ULONGLONG s_askedAt = 0, s_since = 0;
    static int s_asked = 0;
    if (!runtime::SelectPending()) { s_asked = 0; s_since = 0; return; }
    uint8_t screen = 255;
    if (!Read(kAddrScreenIndex, &screen, 1) || screen == 0 || screen == 1 || screen == 2) { s_since = 0; return; }
    namespace fr = netplay::bridge::frontend_return;
    if (fr::IsReturningToFrontend() || fr::HasPendingReturn()) { return; }
    const ULONGLONG now = GetTickCount64();
    if (s_since == 0) { s_since = now; }
    if (now - s_since < 250 || (s_askedAt != 0 && now - s_askedAt < 4000)) { return; }
    if (s_asked >= 3) { s_asked = 0; runtime::SelectFailed("Could not reach the character select"); return; }
    ++s_asked;
    s_askedAt = now;
    g.returnAsked = false;
    AskReturnToTitle(screen == 3 ? "combo_trial_from_battle" : "combo_trial_from_other_screen");
}

void InputTick(void* gameSystem)
{
    if (gameSystem == nullptr) { return; }
    // 通信対戦（ランク・フリー・ロビー・NETPLAY の接続中）では、入力に一切触らない。コンボトライアルの待ち印などが残っていても、
    // 2P 側の入力を書き換えて、両側のキャラ選択がずれることのないように（0.1.17）
    if (!netplay::ranked_menu::TrialAllowed()) { return; }
    if (!runtime::SelectPending())
    {
        if (g.active) { g.active = false; mod::Log("trial_launch: finished"); }
        // 試験用の台本: キャラクター選択で、決定を、間をあけて押し続ける（1P・2P とも、カーソルのあるキャラ）
        {
            // 試験用の台本（sel:）: 1つずつ、間をあけて押す
            static unsigned s_selFrames = 0;
            static char s_selKey = 0;
            uint8_t at = 255;
            if (Read(kAddrScreenIndex, &at, 1) && at == 1)
            {
                const unsigned phase = ++s_selFrames % 18;
                if (phase == 0) { s_selKey = runtime::TestSelectNext(); if (s_selKey != 0) { mod::Log("trial_launch: TEST select key '%c'", s_selKey); } }
                if (s_selKey != 0 && phase < 2)
                {
                    if (s_selKey == 'o') { Put(gameSystem, kInOk, 1); }
                    else if (s_selKey == 'l') { Put(gameSystem, kInH, 0xFF); }
                    else if (s_selKey == 'r') { Put(gameSystem, kInH, 1); }
                    else if (s_selKey == 'u') { Put(gameSystem, kInV, 0xFF); }
                    else if (s_selKey == 'd') { Put(gameSystem, kInV, 1); }
                    // 大文字 = 2P 側（PRACTICE では、相手のキャラは、2P 側の入力で選ぶ。実機で確認: 2026-12-24）
                    else if (s_selKey == 'O') { Put(gameSystem, kInOk + 1, 1); }
                    else if (s_selKey == 'L') { Put(gameSystem, kInH + 1, 0xFF); }
                    else if (s_selKey == 'R') { Put(gameSystem, kInH + 1, 1); }
                    else if (s_selKey == 'U') { Put(gameSystem, kInV + 1, 0xFF); }
                    else if (s_selKey == 'D') { Put(gameSystem, kInV + 1, 1); }
                }
            }
        }
        {
            uint8_t at = 255;
            if (runtime::AwaitingBattle() && Read(kAddrScreenIndex, &at, 1) && at == 1) { SteerOpponent(gameSystem); }
        }
        if (runtime::TestPickPending())
        {
            static unsigned s_frames = 0;
            uint8_t at = 255;
            if (Read(kAddrScreenIndex, &at, 1) && at == 1 && ++s_frames % 14 < 2) { Put(gameSystem, kInOk, 1); Put(gameSystem, kInOk + 1, 1); }
        }
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (!g.active)
    {
        g = State();
        g.active = true;
        g.startMs = now;
        mod::Log("trial_launch: start");
    }
    auto fail = [&](const char* why) { g.active = false; runtime::SelectFailed(why); };
    if (now - g.startMs > 40000) { fail("Could not reach the character select"); return; }
    if (netplay::hooks::IsNetplayMenuActive()) { fail("Close the NETPLAY menu first"); return; }

    uint8_t screen = 255;
    if (!Read(kAddrScreenIndex, &screen, 1)) { return; }
    if (static_cast<int>(screen) != g.screen)
    {
        uint8_t mode = 0;
        Read(reinterpret_cast<uintptr_t>(gameSystem) + kOffGameMode, &mode, 1);
        if (screen == 1) { g.inPractice = g.screen == 0 && g.confirmedPractice; }
        if (screen == 0) { g.inPractice = false; g.confirmedPractice = false; }
        mod::Log("trial_launch: screen %d -> %d (mode %d, practice by us=%d)", g.screen, static_cast<int>(screen), static_cast<int>(mode), g.inPractice ? 1 : 0);
        g.screen = screen;
        g.screenFrames = 0;
        g.returnAsked = false;
    }
    ++g.screenFrames;
    ClearInput(gameSystem);   // 進めている間は、利用者のキーを通さない（途中で、別の行やキャラが選ばれないように）

    namespace fr = netplay::bridge::frontend_return;
    if (fr::IsReturningToFrontend() || fr::HasPendingReturn()) { return; }

    if (screen == 0)
    {
        // タイトル: 選んでいる行を PRACTICE まで動かして、決定
        if (g.screenFrames < 30) { return; }   // 画面が出きるまで待つ
        uint32_t obj = 0;
        int8_t sel = -1;
        if (!Read(kAddrScreenTable, &obj, 4) || obj < 0x10000u || !Read(obj + kOffTitleSelection, &sel, 1) || sel < 0 || sel > 7) { return; }
        if (g.screenFrames % 9 >= 3) { return; }   // 3フレーム押して、6フレーム離す
        if (sel < kTitlePractice) { Put(gameSystem, kInV, 1); }
        else if (sel > kTitlePractice) { Put(gameSystem, kInV, 0xFF); }
        else { Put(gameSystem, kInOk, 1); g.confirmedPractice = true; }
        return;
    }
    if (screen == 1)
    {
        if (!g.inPractice)
        {
            // タイトルの PRACTICE から入ったのではない（「キャラクターを選び直す」の途中など）: タイトルへ戻して、入り直す
            if (g.returns >= 3) { fail("Could not reach the character select"); return; }
            if (g.screenFrames > 20) { AskReturnToTitle("combo_trial_not_practice"); }
            return;
        }
        // 着いた。ここからは、利用者が、いつもどおりキャラを選ぶ
        g.active = false;
        runtime::SelectArrived();
        mod::Log("trial_launch: finished (on the character select)");
        return;
    }
    // 読み込み中・対戦・リザルト: ここでは何もしない（対戦画面では、この入力のフックは呼ばれない。タイトルへ戻すのは、RenderTick）
}
}
