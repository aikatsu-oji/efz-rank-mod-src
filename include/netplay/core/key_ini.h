#pragma once
// The game's own controller settings (KEY.ini in the game folder), edited from the in-game Controller tab.
// Format (same as EfzConfig+ / the original config.exe): 157 bytes = 4 presets x 39 bytes + 1 byte (selected preset).
// A preset = 16 bindings (2 bytes each: device, code; player 1 first, then player 2; Up Down Left Right A B C D)
// followed by 7 option bytes. Device 0 = keyboard (code = DirectInput scan code, 0 = nothing), 1 / 2 = first / second
// controller (codes 1-16 buttons, 17-20 stick up / down / left / right).
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace netplay::key_ini
{
struct Binding { uint8_t device = 0; uint8_t code = 0; };

struct KeyConfig
{
    std::array<uint8_t, 157> raw{};
    int Selected() const { return raw[156] < 4 ? raw[156] : 0; }
    Binding Get(int player, int slot) const;
    void Set(int player, int slot, Binding b);
    void Clear(int player, int slot) { Set(player, slot, Binding{}); }
};

constexpr int kSlots = 8;   // Up, Down, Left, Right, A, B, C, D

// パッドの割り当て（キーボード＝KEY.ini と、同時に使えるようにする、2つ目の層）。
// ゲームの KEY.ini は、1つの項目に、1つしか割り当てられない。キーボードは KEY.ini に、パッドは、mod 自身の ini（[PadBindings]）に置き、
// mod が、毎フレーム、パッドの入力を、ゲームの入力（1P・2P の方向とボタン）に、足し合わせる。
struct PadMap { Binding b[2][8]; };
bool LoadPadMap(PadMap* out);               // efz_rank_mod.ini の [PadBindings]
bool SavePadMap(const PadMap& map);
// ゲームの入力（1P・2P の方向とボタン）に割り当ててある、パッドのボタン: bit (番号 - 1)。KEY.ini（選んでいる設定）と、[PadBindings] の両方。
// 1 秒おきに読み直す（コンボトライアルが、対戦で使うボタンを、切り替えやリセットに使わないため）
uint32_t BoundPadButtons();
// ゲームの入力に割り当ててある、キーボードのキー（KEY.ini の、選んでいる設定）: player * 8 + slot。割り当てていなければ -1。1 秒おきに読み直す
int BoundKeyboardSlot(int dik);
void BoundKeyboardKeys(uint8_t* out16);     // 同じもの: 16 項目（player * 8 + slot）の走査コード。キーボードでない項目・空の項目は 0
// パッドのボタン（番号 1〜16）が割り当ててある、ゲームの項目: player * 8 + slot。無ければ -1（KEY.ini と [PadBindings] の両方。1 秒おきに読み直す）
int BoundPadSlot(int code);
void SetActivePadMap(const PadMap& map);    // 入力のフックが使う割り当て（毎フレーム足し合わせる）
void ApplyPadLayer(void* gameSystem);       // （使わない。以前の方式: ゲームの入力欄へ直接足す。対戦画面では届かなかった）

// 今の方式: ゲームが DirectInput でキーボードを読むとき、パッドの押下を、「その項目のキーボードのキー」の押下として、合成して見せる。
// 対戦画面でも、メニューでも、ゲームは、同じ入力機器から読むので、どちらでも効く。
// キーボードの割り当てが無い項目のために、使われないキー（F13 など）を、予約して割り当てる。
uint8_t ReservedDik(int player, int slot);  // 0x64 + player*8 + slot（F13〜）
bool IsReservedDik(uint8_t code);
void SetSynthLogger(void (*fn)(int player, int slot, int dik, bool down));   // 診断: 合成したキーの押下・解放を知らせる
// ゲームがキーボードを読むたびに、本物の Esc の扱いを決める（keys は 256 バイト。渡さないときは、keys[1] を消す）。
// blocked は、mod の画面が上にあって、ゲームに入力が届かない間 true。InstallKeyboardSynth の前に呼ぶ
bool TestEscDown();   // 試験用の Esc（EFZ_TEST_ESC_FILE）が押されているか。ふだんは false
bool TestEscOff();    // 試験用: Esc を止める処理を切っているか。ふだんは false
void SetEscHandler(void (*filter)(uint8_t* keys), bool (*blocked)());
bool InstallKeyboardSynth(uintptr_t inputManager);   // 入力マネージャー（gameSystem+4 の先）の、キーボード機器の GetDeviceState に、合成を足す
// 対戦の確認画面: この PC の入力（キーボード・パッドのボタン）を、ゲームが読む前に消す。通信に乗る前に消すので、2台の進み方は、ずれない
void MaskLocalInput(bool on);
void MaskTrialInput(bool on);               // コンボトライアルの一覧が開いている間の分（MaskLocalInput とは別に持つ。どちらかが入なら、止める）
// コンボトライアルのお手本: 1P の入力（8 項目のビット。bit0〜3 = 上下左右、bit4〜7 = A B C D）を、ゲームがキーボードを読むたびに、1コマずつ、記録・再生する。
// 再生の間は、この PC の入力は、ゲームに届かない（TapeRealBits で、押しているかどうかだけ、分かる）。
void TapeRecordStart();                     // 記録を始める（前の記録は、捨てる）
void TapeRecordStop();
std::vector<uint8_t> TapeRecorded();        // これまでの記録の写し
bool TapeRecordOverflowed();                // 長すぎて、記録を打ち切った
// 再生は、キーボードのキーを押した形で行う。パッドに置いた項目・空の項目は、再生の間だけ、ゲームの中の割り当ての表を、予約のキーに書き替えて押し、
// 終わったら元に戻す（KEY.ini には触らない。表が KEY.ini と食い違うときは、書き替えず、その項目は押せない）。
bool TapeCanPlay();                         // 1P の方向と A B C を、押せる（キーボードのキーがある。または、表を書き替えられる）
bool TapeCanPlayP2();                       // 2P も、押せる（相手の入力があるお手本に要る）
uint32_t TapePatchedSlots();                // いま書き替えている項目: bit (player * 8 + slot)。0 = 書き替えていない
bool TapePlay(const std::vector<uint8_t>& frames, const std::vector<uint8_t>& framesP2 = std::vector<uint8_t>());
void TapeStop();
bool TapePlaying();
uint8_t TapeRealBits();                     // ゲームが最後にキーボードを読んだときの、この PC の 1P の入力
uint32_t KeyboardReads();                   // ゲームがキーボードを読んだ回数（1フレームに1回かを、確かめる用）
void PressLocalConfirm(uint32_t ms);        // 1P の攻撃ボタン（A）を、ms の間、押したことにする（MaskLocalInput より優先）
uint32_t LocalMenuKeysAgeMs();   // 控えの古さ（ゲームが最後にキーボードを読んでからの時間）
void LocalMenuKeys(bool* prev, bool* next, bool* ok); // 消す前の、この PC の 1P の 上または左・下または右・A（KEY.ini の割り当てとパッド）
void RefreshSynthKeys();                    // KEY.ini と、パッドの割り当てから、合成するキーの表を作り直す
bool AnyInputActive();                   // いま、キーボードのキー・パッドのボタンが、どれか押されているか（自動再起動の前に、操作中でないかを見る用）
int AnyInputSource();                    // 0 = なし。下位8ビット: 1 キー（上位 = VK）/ 2 パッド（winmm）/ 3 パッド（XInput）。診断用

bool Load(KeyConfig* out);                 // false when KEY.ini is missing or too short
bool Save(const KeyConfig& cfg);           // writes KEY.ini (a .bak_mod copy of the original is made once)
std::string Describe(Binding b);           // "Z", "PAD1 Button 3", "PAD2 Stick Up", "-" (nothing)

// Capture (call every frame while waiting for a press). Returns true when a new binding was pressed.
struct CaptureState
{
    std::array<uint8_t, 256> keys{};
    uint32_t padDown[2] = {0, 0};          // buttons (bits 0-15) and stick directions (bits 16-19) held last frame
    bool blockedKey = false;               // the last press was a key that cannot be bound
    uint32_t xDown[2] = {0, 0};            // XInput extras held last frame: bit0 LT, bit1 RT, bit2-5 right stick up/down/left/right
    bool needsControllsFix = false;        // a trigger / right stick was pressed but the ControllsFix mod is not installed
};
void PrimeCapture(CaptureState* st);       // ignore everything that is held right now
bool Capture(CaptureState* st, Binding* out);
}
