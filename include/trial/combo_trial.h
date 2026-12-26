#pragma once
// コンボトライアル（お題どおりのコンボを、決められるかを判定する）。
// このファイルは、ゲームに依存しない部分（お題の形、判定、記録、JSON の読み書き）。ゲームの状態を読む側は trial_runtime。
//
// 判定の考え方:
//  - 攻める側（1P）の「いまの技の番号」と、受ける側（2P）の体力（またはコンボ数）を、毎フレーム受け取る。
//  - 「当たった」= 受ける側の体力が減った（コンボ数が分かるときは、コンボ数が増えた）。
//  - 当たった瞬間の、攻める側の技の番号が、お題の、いまの段と合っていれば、その段は成功。全部の段を、1つのコンボの中で決めれば、成功。
//  - コンボが切れた（受ける側が動けるようになった・一定時間当たらない）ら、最初からやり直し。
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace trial
{
struct Step
{
    std::vector<int> moves;   // 当たったときの、攻める側の技の番号。どれか1つと合えばよい。空 = どの技でもよい
    int hits = 1;             // この技で、最低何回当てるか（多段技）。余分に当たるのは、構わない
    std::string label;        // 画面に出す名前（例: "5A"、"236B"）
    bool info = false;        // 表示だけの段（例: "IC（22+C）"）。当たりでは判定しない: 前の段が決まったら、決めたものとして、次の段へ進む
};

struct Trial
{
    std::string id;           // ファイルの中での名前
    std::string title;        // 画面に出す題
    std::string character;    // 攻める側のキャラ（空 = どのキャラでも）
    std::vector<Step> steps;
    int minDamage = 0;        // 0 より大きければ、合計のダメージが、これ以上で成功
    int level = 1;            // 難易度: 1 = 初級、2 = 中級、3 = 上級（一覧のタブと、札の色に使う）
    std::string note;         // 一覧の右側に出す説明（1〜3行）。空でもよい
    std::string start;        // 始める位置: ""（= "center"。画面の中央で、近い距離）/ "corner"（相手が画面端）/ "far"（離れた位置）
    std::string opponent;     // 相手のキャラの内部名（例: "nayuki"）。空 = 既定の相手（長森）。お題ごとに変えられる（0.1.27 から。いまの相手と違うお題を選ぶと、キャラクター選択を、こちらでやり直す）
};

// 1フレーム分の、ゲームの状態
struct Frame
{
    int atkMove = -1;         // 攻める側の技の番号
    int defHp = -1;           // 受ける側の体力
    int hitCount = -1;        // コンボ数（分からなければ -1。分かるときは、体力より、こちらを優先して「当たった」を決める）
    int defStunned = -1;      // 受ける側が、やられ中か（1 = やられ中、0 = 動ける、-1 = 分からない）
};

enum class Event { None, Hit, StepDone, Success, Failed };

struct JudgeOptions
{
    int dropFrames = 90;      // これだけのフレーム、当たらなければ、コンボが切れたとみなす（やられ中かどうかが、分からないとき用）
    int freeFrames = 3;       // 受ける側が、これだけのフレーム続けて動ければ、コンボが切れたとみなす（やられ中かどうかが、分かるとき）
};

class Judge
{
public:
    void Reset(const Trial* trial, const JudgeOptions& options = JudgeOptions());
    Event Feed(const Frame& frame);

    int StepIndex() const { return m_index; }         // 次に決める段（0 始まり）。全部決めたら、段の数
    int StepHits() const { return m_stepHits; }       // いまの段で、当てた回数
    int ComboHits() const { return m_comboHits; }
    int ComboDamage() const { return m_comboDamage; }
    bool Succeeded() const { return m_success; }
    bool InCombo() const { return m_inCombo; }
    int SuccessCount() const { return m_successCount; }
    const char* FailReason() const { return m_failReason; }   // 直前の失敗の理由（"wrong_move" / "dropped" / "damage"）。無ければ ""

private:
    bool StepMatches(size_t index, int move) const;
    void SkipInfo();
    Event Fail(const char* reason);
    void ClearCombo();

    const Trial* m_trial = nullptr;
    JudgeOptions m_options;
    int m_index = 0, m_stepHits = 0, m_comboHits = 0, m_comboDamage = 0;
    int m_prevHp = -1, m_prevHitCount = -1;
    int m_sinceHit = 0, m_freeRun = 0;
    bool m_inCombo = false, m_success = false;
    int m_successCount = 0;
    const char* m_failReason = "";
};

// コンボの情報（対戦中の表示用）。お題の判定（Judge）とは別に、当たった攻撃を、ただ数える:
// 直前の1発のダメージ・コンボの合計・これまでの最大・体力の前後・両者のゲージの増減（コンボの始まりから）。
struct StatsFrame
{
    int defHp = -1;                 // 受ける側の体力
    int defStunned = -1;            // 受ける側が、やられ中か（1 / 0 / -1 = 分からない）
    int sp[2] = {-1, -1};           // SP ゲージ（0 = 攻める側、1 = 受ける側）。分からなければ -1
    double rf[2] = {-1.0, -1.0};    // RF ゲージ。分からなければ、負の値
    int untech = -1;                // 受ける側の、受け身が取れない残り時間（ゲームの中の数え方のまま）。分からなければ -1
    double correction = -1.0;       // 攻める側の、いまの補正（%。次の1発にかかる値）。コンボの外・分からないときは、負の値
};
struct ComboInfo
{
    bool live = false;              // いま、コンボの最中
    int hits = 0, lastDamage = 0, damage = 0, maxDamage = 0;
    int hpBefore = -1, hpAfter = -1;   // コンボの前と、いまの体力。まだ当たっていなければ -1
    bool gauges = false;            // ゲージの増減が、分かる
    int sp[2] = {0, 0};
    double rf[2] = {0.0, 0.0};
    int untech = -1;                // いまの値（コンボの外でも、そのまま）。分からなければ -1
    double correction = -1.0;       // 補正（%）。コンボの間は、いまの値（次の1発にかかる）。終わったら、最後の値のまま。分からなければ、負の値
};
class ComboStats
{
public:
    void Reset();                   // 全部消す（最大も。お題を替えたとき）
    void Break();                   // いまのコンボを、ここで打ち切る（位置とゲージを戻すとき。戻した分を、増減に数えない）
    void Feed(const StatsFrame& frame, const JudgeOptions& options = JudgeOptions());
    const ComboInfo& Info() const { return m_info; }

private:
    ComboInfo m_info;
    StatsFrame m_prev, m_base;
    bool m_havePrev = false;
    int m_sinceHit = 0, m_freeRun = 0;
};

// お題を、実際に決めたコンボから作る（技の番号を、手で調べなくてよいように）。
// 当たった瞬間の、攻める側の技の番号を、順に記録する。同じ技が続けて当たったら、1つの段の hits にまとめる。
class Recorder
{
public:
    void Start(const JudgeOptions& options = JudgeOptions());
    // true = コンボが1つ終わった（Result() に、そのコンボが入っている）
    bool Feed(const Frame& frame);
    bool Recording() const { return m_active; }
    int HitsSoFar() const { return m_hits; }
    const Trial& Result() const { return m_result; }   // 最後に終わったコンボ
    void Stop() { m_active = false; }

private:
    void Finish();

    JudgeOptions m_options;
    bool m_active = false, m_inCombo = false;
    int m_prevHp = -1, m_prevHitCount = -1, m_sinceHit = 0, m_freeRun = 0, m_hits = 0, m_damage = 0;
    Trial m_current, m_result;
};

// お題のファイル（JSON）。形:
// { "character": "Akane", "trials": [ { "id": "akane-01", "title": "...", "level": "beginner", "note": "...", "minDamage": 0,
//     "steps": [ { "label": "5A", "move": 200 }, { "label": "236B", "moves": [260, 261], "hits": 2 } ] } ] }
// "character" は、ファイル全体にも、お題ごとにも書ける（お題ごとのほうが優先）。
// "level" は、"beginner" / "intermediate" / "advanced"、または 1〜3。無ければ 1（初級）。
// "opponent" は、相手のキャラの内部名（例: "nayuki"）。ファイル全体にも、お題ごとにも書ける（お題のほうが優先）。無ければ、既定の相手（長森）。
// そのキャラのお手本を、どの相手で作って確かめたか、に合わせる（相手が変わると、入らないコンボがある）。
bool ParseTrials(const std::string& jsonText, std::vector<Trial>* out, std::string* error);
// 1つのお題を、上の形のファイルとして書き出す（記録したコンボの保存用）
std::string SerializeTrialFile(const Trial& trial);

// お題のパック: お題のファイル（trials/<名前>.json）と、お手本（demos/<id>.demo）を、1つのテキストにまとめたもの。
// mod は、これを DLL の中に持つ。あとから、新しいパックを mod のフォルダーに trials\trials.pack として置けば、
// 改訂番号の大きいほうが使われる（コンボの一覧だけを、あとから更新できる）。作るのは tools/make_trial_pack.cmake。
// 形: 1行目 "efz-trial-pack 1 <改訂番号>"。あとは、"@@ <名前>" の行に続けて、そのファイルの中身。
struct TrialPack
{
    long long revision = -1;                                       // -1 = 読めていない
    std::vector<std::pair<std::string, std::string>> files;       // 名前（小文字。"trials/x.json" / "demos/x.demo"）と、中身
    const std::string* Find(const std::string& name) const;       // 無ければ nullptr（名前は、大文字小文字を区別しない）
};
bool ParseTrialPack(const std::string& text, TrialPack* out);

// パックの配布先は、Google ドライブの公開フォルダー。新しい版は、"trials-<改訂番号>.pack" という名前で、フォルダーに足す。
// フォルダーの一覧（https://drive.google.com/embeddedfolderview?id=<フォルダー>#list の HTML）から、改訂番号の一番大きい
// パックの、番号とファイルの ID を取り出す。見つからなければ false。
bool FindNewestPackInListing(const std::string& html, long long* revision, std::string* fileId);

// ---------------- コマンドリスト（キャラごとの、技とコマンドの表）----------------
// ファイル: DLL と同じフォルダの commands\<キャラ>.json
//   { "character": "nagamori", "name_ja": "長森 瑞佳",
//     "sections": [ { "title": "必殺技", "moves": [ { "name": "…", "input": "236+A/B/C", "note": "空中可" } ] } ] }
// input の書き方: 方向はテンキー表記（236 など）、ボタンは A / B / C / S、溜めは [4]6、空中は先頭に j.、そのほかの文字は、そのまま出す。
struct CommandMove { std::string name, input, note; };
struct CommandSection { std::string title; std::vector<CommandMove> moves; };
struct CommandSheet { std::string character, name; bool draft = false; std::vector<CommandSection> sections; };   // draft: 実機で確かめていない表（画面に「未確認」と出す）
bool ParseCommandSheet(const std::string& jsonText, CommandSheet* out, std::string* error);

// input を、描く単位に分ける
struct InputToken
{
    enum class Kind { Dir, HoldDir, Button, Text, Air };
    Kind kind = Kind::Text;
    int dir = 0;          // Dir / HoldDir: テンキーの数字（1〜9）
    char button = 0;      // Button: 'A' 'B' 'C' 'S'
    std::string text;     // Text: そのまま出す文字（"+"、"/"、"連打" など）
};
std::vector<InputToken> TokenizeInput(const std::string& input);

// 対戦中の操作（前へ・次へ・リセット）に使える、パッドのボタン。ini の [ComboTrial] PadPrev / PadNext / PadReset に、名前で書く。
// xinput = XInput のボタンのビット、code = ゲームのキー設定でのボタン番号（1〜16。winmm と同じ並び）、label = 画面に出す名前。
// "None" は、使わない（xinput = 0）。決定・キャンセル（A / B）と、一覧を開く START は、選べない。
// LT / RT（トリガー）は、XInput の wButtons に無いので、0x10000 / 0x20000 を当てる（番号は、パッドの層と同じ 11 / 12）。
struct PadKey { const char* name; unsigned xinput; int code; const char* label; };
const PadKey* FindPadKey(const std::string& name);   // 大文字・小文字は区別しない。知らない名前は nullptr

// 操作に使うキー・ボタンを、その PC のコントローラー設定（ゲームの方向・攻撃）と重ならないように、自動で選ぶ。
// wish = 使いたいキー（ini の値。無ければ既定）。重なっていなければ、そのまま。重なっていれば、空いている候補へ移す（候補が尽きたら "None"）。
//  - キーボード: 前へ / 次へは、対で移す（7・8 → , . → N・M）。リセット・お手本は、1つずつ（9 → 6 → U → V → C → - のうち、空いているもの）。
//  - パッド: 前へ / 次へは、対で移す（LB・RB → LT・RT → L3・R3）。リセットは、BACK → L3 → R3 → LT → RT。
// "None"（使わない）と書いてある操作は、移さない。
// dikOf = キーの名前（DIK_xxx）から、走査コードへ（分からなければ 0）。boundDik = ゲームに割り当ててあるキーの走査コード（0 は無視）。
// boundPadMask = ゲームに割り当ててあるパッドのボタン: bit (番号 - 1)。
struct TrialKeyWish { std::string keyPrev = "DIK_7", keyNext = "DIK_8", keyReset = "DIK_9", keyDemo = "DIK_6"; std::string padPrev = "LB", padNext = "RB", padReset = "BACK"; };
struct TrialKeyPlan
{
    std::string keyPrev, keyNext, keyReset, keyDemo;
    PadKey padPrev{}, padNext{}, padReset{};
    unsigned moved = 0;   // 移した操作: bit0 = キーの前へ、1 = 次へ、2 = リセット、3 = お手本、4 = パッドの前へ、5 = 次へ、6 = リセット
};
TrialKeyPlan PlanTrialKeys(const TrialKeyWish& wish, const std::function<int(const std::string&)>& dikOf, const uint8_t* boundDik, int boundCount, uint32_t boundPadMask);

// キャラクター選択のマス目（3列 × 8行。実機で確認: 2026-12-24）。name は、お題のファイルで使う内部名、number は、ゲームの中のキャラ番号
struct SelectCell { const char* name; int number; int col; int row; };
const SelectCell* FindSelectCellByName(const std::string& name);   // 大文字・小文字は区別しない。知らない名前は nullptr
const SelectCell* FindSelectCellByNumber(int number);
const SelectCell* FindSelectCellAt(int col, int row);               // ランダムのマス（1, 7）と、範囲の外は nullptr
const SelectCell* OpponentOf(const Trial& trial);                   // そのお題の相手。書いていない・知らない名前は、既定の相手（長森）
}
