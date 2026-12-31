#pragma once
#include <string>

#include <cstdint>
#include <windows.h>
#include "compat/overlay_reset_gate.h"

struct IDirect3DDevice9;
struct ImGuiContext;

namespace netplay::debug_overlay
{
class DeviceRenderScope {
public:
    explicit DeviceRenderScope(IDirect3DDevice9* device = nullptr);
    ~DeviceRenderScope();
    DeviceRenderScope(const DeviceRenderScope&) = delete;
    DeviceRenderScope& operator=(const DeviceRenderScope&) = delete;
    bool Admitted() const { return admitted_; }
    void Release();
private:
    EfzOverlayResetGate::Access access_;
    ImGuiContext* previousContext_ = nullptr;
    ImGuiContext* ownedContextAtEntry_ = nullptr;
    bool admitted_ = false;
};

void Render(IDirect3DDevice9* device);

// デバイスの Reset の直前に呼ぶ。重ねの描画が持つバッファと文字のテクスチャ（Reset をまたいで持てない種類）を放す。
// 放さないと Reset が失敗し、窓と全画面の切り替えで画面が白いままになる。次に描くときに、作り直される。放したら true。
bool ReleaseDeviceObjectsBeforeReset(IDirect3DDevice9* device);

bool SuspendForOnlineSimulation();

bool ReplaceChainedWindowProc(
    HWND hwnd,
    WNDPROC expectedPrevious,
    WNDPROC replacement);

bool HasChainedWindowProc(HWND hwnd, WNDPROC expectedPrevious);

void ToggleDebugPanel();

bool IsDebugPanelActive();

enum class RtTextAlign : uint8_t
{
    Left = 0,
    Center,
    Right,
};

enum class RtTextProfile : uint8_t
{
    MenuHeader = 0,
    MenuRow,
    Footer,
    BattleLogHeader,
    BattleLogRow,
    MenuSection,
    OverlayTitle,
    OverlayBody,
    OverlayHint,
    Count,
};

struct RtTextItem
{
    int16_t x0 = 0;                    // 320-space
    int16_t x1 = 0;
    int16_t y = 0;
    RtTextAlign align = RtTextAlign::Left;
    RtTextProfile profile = RtTextProfile::MenuRow;
    uint32_t rgba = 0xFFFFFFFFu;       // ABGR-packed
    int16_t clipX0 = 0;
    int16_t clipX1 = 0;
    int16_t y1 = 0;
    bool occluder = false;             // hides items submitted before it inside [x0,x1)x[y,y1)
    char text[192] = {};
};

void SetRtText(RtTextItem& item, const char* text, size_t length);

bool IsRtTextAvailable();

bool RtTextHasExtendedGlyphs();

void NotifyFontSettingsChanged();

// Can the font that draws the settings screen draw every character of this UTF-8 text? (false before the fonts exist)
bool SettingsFontHasText(const std::string& utf8);

int MeasureRtTextWidth(RtTextProfile profile, const char* text);

// NETPLAY の最初の画面（札）。中身は title_draw_layers が作り、描くだけ
struct MainCardsView
{
    int selection = 0;
    bool japanese = false;
    float brightness = 1.0f;
    std::string name, rank;
    std::string rankedState, freeState;           // 「探索 OFF」「0:24」など
    bool rankedSearching = false, freeSearching = false;
    std::string searchNote;                       // 探している間の一言（空 = 出さない）
    std::string optionsBadge;                     // 更新の印
    std::string description;                      // 下の説明・状態の知らせ
};

float RtTextBrightness();   // 画面の暗転に合わせる明るさ（0〜1）
void BeginRtTextFrame();
void SubmitRtText(const RtTextItem& item);
void SubmitRtOccluder(int x, int y, int w, int h);
void CommitRtTextFrame();
void ClearRtText();

// Brackets the game's 21-step palette fade so RT frames dim with it.
void BeginRtTextFade(bool fadeIn);
void EndRtTextFade();
}
