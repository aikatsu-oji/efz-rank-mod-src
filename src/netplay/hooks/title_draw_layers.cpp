#include "netplay/hooks/internal/shared.h"
#include "netplay/bridge/async_hosting.h"
#include "netplay/bridge/session_bridge.h"
#include "netplay/core/connection_check.h"
#include "netplay/core/battle_log_menu.h"
#include "netplay/core/i18n.h"
#include "netplay/core/mod_settings.h"
#include "netplay/core/options_menu.h"
#include "netplay/hooks/debug_overlay.h"
#include "netplay/hooks/menu_query.h"
#include "netplay/hooks/netplay_views.h"
#include "netplay/core/main_menu_cards.h"
#include "netplay/core/ranked_menu.h"
#include "netplay/core/update_check.h"

#include "logger.h"
#if EFZ_LOBBY_DEMO
#include "netplay/core/lobby_demo.h"
#endif

#include <cctype>
#include <string>

namespace netplay::hooks::internal
{
using namespace netplay::constants;
using SpriteGlyph = netplay::fontmap::SpriteGlyph;
using NetplayObRow = netplay::menu::NetplayObRow;
using NetplayMenuAction = netplay::menu::NetplayMenuAction;
using NetplayMenuEntry = netplay::menu::NetplayMenuEntry;
using NetplayMenuId = netplay::menu::NetplayMenuId;
using netplay::menu::GetMenuEntries;
using netplay::menu::RowToIndex;

namespace
{
constexpr int kNetplayBackgroundWidth = 320;
constexpr int kNetplayBackgroundHeight = 240;
constexpr double kNetplayBackgroundScrollPixelsPerSecond = 12.5;

uint32_t s_cardsScreenContext = 0;   // 札の選択を読む画面
uint64_t s_cardsRenderedMs = 0;      // 最後に NETPLAY の画面を描いた時刻

void NoteCardsFrame(uint32_t screenContext)
{
    s_cardsScreenContext = screenContext;
    s_cardsRenderedMs = GetTickCount64();
}

bool BeginMenuRtTextFrame()
{
    if (!netplay::mod_settings::IsMenuTtfTextEnabled())
    {
        return false;
    }
    netplay::debug_overlay::BeginRtTextFrame();
    return true;
}

void CommitMenuRtTextFrame(bool began)
{
    if (began)
    {
        netplay::debug_overlay::CommitRtTextFrame();
    }
}

bool UseScrollingNetplayBackground()
{
    return g_netplayMenuState.theme == NetplayMenuTheme::Scroll
        && g_netplayMenuState.backgroundSupportsScroll;
}

void ResetNetplayBackgroundAnimation()
{
    g_netplayMenuState.backgroundScrollOffset = 0.0;
    g_netplayMenuState.backgroundScrollTick = 0;
}

void AdvanceNetplayBackgroundAnimation()
{
    if (!UseScrollingNetplayBackground())
    {
        ResetNetplayBackgroundAnimation();
        return;
    }

    const DWORD now = GetTickCount();
    if (g_netplayMenuState.backgroundScrollTick == 0)
    {
        g_netplayMenuState.backgroundScrollTick = now;
        return;
    }

    DWORD elapsedMs = now - g_netplayMenuState.backgroundScrollTick;
    if (elapsedMs > 250)
    {
        elapsedMs = 250;
    }
    g_netplayMenuState.backgroundScrollTick = now;

    g_netplayMenuState.backgroundScrollOffset +=
        (static_cast<double>(elapsedMs) * kNetplayBackgroundScrollPixelsPerSecond) / 1000.0;
    while (g_netplayMenuState.backgroundScrollOffset >= kNetplayBackgroundWidth)
    {
        g_netplayMenuState.backgroundScrollOffset -= kNetplayBackgroundWidth;
    }
}

void LogRecoveryConfigFullFrameIfNeeded(BOOL presentResult, const char* path)
{
    (void)presentResult;
    (void)path;
    if (!kEnableGameplayExitRecoveryRenderDiagnostics
        || g_recoveryRenderTraceFramesRemaining <= 0)
    {
        return;
    }

    mod::Log(
        "NETPLAY_RENDER_CONFIG_FULL_FRAME bgDraw=1 bgDest=0,0,320,240 present=%d path=%s",
        presentResult ? 1 : 0,
        path != nullptr ? path : "unknown");
}

void DrawNetplayBackgroundSurface(uint32_t screenContext)
{
    auto const blit = reinterpret_cast<BlitSurfaceWithTransparencyFn>(RuntimeAddress(kVaBlitSurfaceWithTransparency));
    auto* const graphicsContext = GetGraphicsContext(screenContext);
    const int backgroundSurface = *reinterpret_cast<int*>(screenContext + kOffsetBackgroundSurface);

    if (!UseScrollingNetplayBackground())
    {
        (void)blit(
            graphicsContext,
            0,
            0,
            kNetplayBackgroundWidth,
            kNetplayBackgroundHeight,
            backgroundSurface,
            0,
            0,
            kNetplayBackgroundWidth,
            kNetplayBackgroundHeight,
            0,
            0);
        return;
    }

    AdvanceNetplayBackgroundAnimation();
    const int scrollX = static_cast<int>(g_netplayMenuState.backgroundScrollOffset);
    const int firstSliceWidth = kNetplayBackgroundWidth - scrollX;
    if (firstSliceWidth > 0)
    {
        (void)blit(
            graphicsContext,
            0,
            0,
            firstSliceWidth,
            kNetplayBackgroundHeight,
            backgroundSurface,
            scrollX,
            0,
            kNetplayBackgroundWidth,
            kNetplayBackgroundHeight,
            0,
            0);
    }

    if (scrollX > 0)
    {
        (void)blit(
            graphicsContext,
            firstSliceWidth,
            0,
            kNetplayBackgroundWidth,
            kNetplayBackgroundHeight,
            backgroundSurface,
            0,
            0,
            scrollX,
            kNetplayBackgroundHeight,
            0,
            0);
    }
}
}

int MeasureSpriteTextWidth(const std::string& text, bool upperCaseText)
{
    // DrawSpriteText と同じ進み方で、1行目の幅を数える（中央寄せ用）。
    int width = 0;
    for (char raw : text)
    {
        char c = raw;
        if (g_spriteFont.uppercaseInput || upperCaseText)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        if (c == '\n')
        {
            break;
        }
        if (c == ' ')
        {
            width += g_spriteFont.lineHeight / 2;
            continue;
        }
        auto it = g_spriteFont.glyphs.find(c);
        if (it == g_spriteFont.glyphs.end())
        {
            width += g_spriteFont.lineHeight / 2;
            continue;
        }
        width += it->second.advance + g_spriteFont.letterSpacing;
    }
    return width;
}

void DrawSpriteText(
    uint32_t screenContext,
    int startX,
    int startY,
    const std::string& text,
    int maxWidth,
    bool upperCaseText)
{
    if (!g_spriteFont.loaded)
    {
        return;
    }

    auto const blit = reinterpret_cast<BlitSurfaceWithTransparencyFn>(RuntimeAddress(kVaBlitSurfaceWithTransparency));
    auto* const graphicsContext = GetGraphicsContext(screenContext);
    const int objectsSurface = *reinterpret_cast<int*>(screenContext + kOffsetObjectsSurface);
    const char transparentColor = static_cast<char>(*reinterpret_cast<uint8_t*>(screenContext + kOffsetTransparentColor));

    int x = startX;
    int y = startY;
    for (char raw : text)
    {
        char c = raw;
        if (g_spriteFont.uppercaseInput || upperCaseText)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }

        if (c == '\n')
        {
            x = startX;
            y += g_spriteFont.lineHeight;
            continue;
        }

        if (c == ' ')
        {
            x += g_spriteFont.lineHeight / 2;
            continue;
        }

        auto it = g_spriteFont.glyphs.find(c);
        if (it == g_spriteFont.glyphs.end())
        {
            x += g_spriteFont.lineHeight / 2;
            continue;
        }

        const SpriteGlyph& glyph = it->second;
        if (maxWidth > 0 && x + glyph.width > startX + maxWidth)
        {
            break;
        }

        (void)blit(
            graphicsContext,
            x,
            y,
            x + glyph.width,
            y + glyph.height,
            objectsSurface,
            glyph.srcX,
            glyph.srcY,
            glyph.srcX + glyph.width,
            glyph.srcY + glyph.height,
            transparentColor,
            0);
        x += glyph.advance + g_spriteFont.letterSpacing;
    }
}

void DrawRuntimeSpriteOverlay(uint32_t screenContext)
{
    // The game's sprite font is ASCII-only; translated text takes the GDI path.
    if (!g_useRuntimeTextOverlay || !g_netplayMenuState.active || !g_spriteFont.loaded
        || netplay::i18n::IsTranslationActive())
    {
        return;
    }

    // RANKED ページは、文字で全面を描く（GDI 側）。ここでは、何も描かない。
    if (g_netplayMenuState.menuId == NetplayMenuId::Ranked)
    {
        return;
    }

    const int panelLeft = 152;
    const int panelRight = 316;
    const int titleY = 18;
    const int rowTextOffsetY = 1;

    DrawSpriteText(screenContext, panelLeft, titleY, BuildMenuHeaderText(), panelRight - panelLeft, true);

    int count = 0;
    const NetplayMenuEntry* entries = GetMenuEntries(g_netplayMenuState.menuId, &count);
    if (entries != nullptr && count > 0)
    {
        for (int i = 0; i < count; ++i)
        {
            const int rowIndex = entries[i].renderRow;
            if (rowIndex < 0 || rowIndex >= kNetplayConfigOptionCount)
            {
                continue;
            }

            if (g_netplayMenuState.menuId == NetplayMenuId::Main)
            {
                if (netplay::menu::IsRankedOverlayRow(entries[i].action))
                {
                    // 主メニューの行名は、絵（ob.dat）に焼き込まれている。RANKED の絵は無いので、
                    // 空の帯（Blank 行）の上に、文字を重ねる。
                    const int labelY =
                        kNetplayCompactMenuTopY + i * kNetplayCompactMenuRowStep + rowTextOffsetY;
                    const std::string label = BuildRowLabel(entries[i]);
                    const int labelX = 160 - MeasureSpriteTextWidth(label, true) / 2;
                    DrawSpriteText(screenContext, labelX, labelY, label, 320 - labelX, true);
                    continue;
                }
                const std::string badge = BuildRowBadgeText(entries[i]);
                if (!badge.empty())
                {
                    const int badgeY =
                        kNetplayCompactMenuTopY + i * kNetplayCompactMenuRowStep + rowTextOffsetY;
                    DrawSpriteText(screenContext, panelRight - 30, badgeY, badge, 30, false);
                }
                continue;
            }

            const bool isLobbyNicknameRow =
                g_netplayMenuState.menuId == NetplayMenuId::Lobby
                && entries[i].action >= NetplayMenuAction::LobbySlot0
                && entries[i].action <= NetplayMenuAction::LobbyPlaying0;
            if (isLobbyNicknameRow)
            {
                continue;
            }

            const int y = g_netplayMenuState.renderLayout.highlightDestY[static_cast<size_t>(rowIndex)] + rowTextOffsetY;
            DrawSpriteText(screenContext, panelLeft, y, BuildRowLabel(entries[i]), panelRight - panelLeft, false);
        }
    }

}

void BlitMenuRowClipped(
    BlitSurfaceWithTransparencyFn blit,
    void** graphicsContext,
    int objectsSurface,
    char transparentColor,
    int srcX,
    int srcY,
    int width,
    int height,
    int destX,
    int destY)
{
    int clippedLeft = destX;
    int clippedRight = destX + width;
    if (clippedLeft < 0)
    {
        clippedLeft = 0;
    }
    if (clippedRight > 320)
    {
        clippedRight = 320;
    }
    if (clippedRight <= clippedLeft || height <= 0)
    {
        return;
    }

    const int clippedWidth = clippedRight - clippedLeft;
    const int srcLeft = srcX + (clippedLeft - destX);
    const int srcRight = srcLeft + clippedWidth;
    (void)blit(
        graphicsContext,
        clippedLeft,
        destY,
        clippedRight,
        destY + height,
        objectsSurface,
        srcLeft,
        srcY,
        srcRight,
        srcY + height,
        transparentColor,
        0);
}

void DrawCompactMenuRows(
    uint32_t screenContext,
    NetplayMenuId menuId,
    int logicalSelection,
    int offsetX)
{
    auto const blit = reinterpret_cast<BlitSurfaceWithTransparencyFn>(RuntimeAddress(kVaBlitSurfaceWithTransparency));
    auto* const graphicsContext = GetGraphicsContext(screenContext);
    const int objectsSurface = *reinterpret_cast<int*>(screenContext + kOffsetObjectsSurface);
    const char transparentColor = static_cast<char>(*reinterpret_cast<uint8_t*>(screenContext + kOffsetTransparentColor));

    int count = 0;
    const NetplayMenuEntry* entries = GetMenuEntries(menuId, &count);
    if (entries == nullptr || count <= 0)
    {
        return;
    }

    const int clampedSelection = (logicalSelection < 0) ? 0 : ((logicalSelection >= count) ? (count - 1) : logicalSelection);
    const int height = g_netplayMenuState.renderLayout.highlightHeight;
    const int srcX = g_netplayMenuState.renderLayout.highlightSourceX;
    const int widthDefault = 320;
    const int slideY = GetScaledNativeSlideY(screenContext);

    for (int i = 0; i < count; ++i)
    {
        const int rowIndex = entries[i].renderRow;
        if (rowIndex < 0 || rowIndex >= kNetplayConfigOptionCount)
        {
            continue;
        }

        const bool isSelected = (i == clampedSelection);
        const int srcY = isSelected
            ? g_netplayMenuState.renderLayout.highlightSourceY[static_cast<size_t>(rowIndex)]
            : g_netplayMenuState.renderLayout.highlightDestY[static_cast<size_t>(rowIndex)];
        const int width = g_netplayMenuState.renderLayout.highlightWidth[static_cast<size_t>(rowIndex)] > 0
            ? g_netplayMenuState.renderLayout.highlightWidth[static_cast<size_t>(rowIndex)]
            : widthDefault;
        const int destY = kNetplayCompactMenuTopY + i * kNetplayCompactMenuRowStep + slideY;

        BlitMenuRowClipped(
            blit,
            graphicsContext,
            objectsSurface,
            transparentColor,
            srcX,
            srcY,
            width,
            height,
            offsetX,
            destY);
    }
}

void DrawCompactMenuTitle(uint32_t screenContext)
{
    auto const blit = reinterpret_cast<BlitSurfaceWithTransparencyFn>(RuntimeAddress(kVaBlitSurfaceWithTransparency));
    auto* const graphicsContext = GetGraphicsContext(screenContext);
    const int objectsSurface = *reinterpret_cast<int*>(screenContext + kOffsetObjectsSurface);
    const char transparentColor = static_cast<char>(*reinterpret_cast<uint8_t*>(screenContext + kOffsetTransparentColor));
    constexpr int titleY = 0;
    BlitMenuRowClipped(
        blit,
        graphicsContext,
        objectsSurface,
        transparentColor,
        0,
        0,
        320,
        14,
        0,
        titleY);
}

bool DrawDynamicFieldValuesGdi(uint32_t screenContext, bool allowWindowDc)
{
    const int optionsSlideOffsetX =
        (g_netplayMenuState.menuId == NetplayMenuId::Options)
            ? netplay::options::GetOptionsSlideOffsetX()
            : 0;
    const netplay::render::DynamicFieldOverlayState state = {
        g_netplayMenuState.active,
        g_useRuntimeTextOverlay,
        IsMenuSlideTransitionActive(),
        g_netplayMenuState.menuId,
        g_netplayMenuState.renderLayout.highlightHeight,
        g_netplayMenuState.paletteStart,
        g_netplayMenuState.paletteCount,
        optionsSlideOffsetX,
    };
    return netplay::render::DrawDynamicFieldValuesGdi(GetOverlayCallbacks(), state, screenContext, allowWindowDc);
}

void DrawAnimatedCompactMenuLayer(uint32_t screenContext)
{
    DrawNetplayBackgroundSurface(screenContext);
    DrawCompactMenuTitle(screenContext);
    const int logicalSelection = ClampSelectionToCurrentMenu(static_cast<int>(*reinterpret_cast<int8_t*>(screenContext + kOffsetMenuSelection)));
    DrawCompactMenuRows(screenContext, g_netplayMenuState.menuId, logicalSelection, 0);
}

void DrawNetplayBackgroundOnly(uint32_t screenContext)
{
    DrawNetplayBackgroundSurface(screenContext);
}

void DrawNetplayBaseLayer(uint32_t screenContext)
{
    auto const blit = reinterpret_cast<BlitSurfaceWithTransparencyFn>(RuntimeAddress(kVaBlitSurfaceWithTransparency));

    auto* const graphicsContext = GetGraphicsContext(screenContext);
    const int objectsSurface = *reinterpret_cast<int*>(screenContext + kOffsetObjectsSurface);
    const char transparentColor = static_cast<char>(*reinterpret_cast<uint8_t*>(screenContext + kOffsetTransparentColor));

    DrawNetplayBackgroundSurface(screenContext);
    (void)blit(graphicsContext, 0, 0, 320, 240, objectsSurface, 0, 0, 320, 240, transparentColor, 0);

    {
        constexpr int kBlankRowIndex = RowToIndex(NetplayObRow::Blank);
        if (kBlankRowIndex >= 0 && kBlankRowIndex < kNetplayConfigOptionCount)
        {
            const int blankSrcY = g_netplayMenuState.renderLayout.highlightDestY[static_cast<size_t>(kBlankRowIndex)];
            const int blankSrcX = g_netplayMenuState.renderLayout.highlightDestX;
            const int blankHeight = g_netplayMenuState.renderLayout.highlightHeight;
            const int blankWidth = g_netplayMenuState.renderLayout.highlightWidth[static_cast<size_t>(kBlankRowIndex)];

            for (int row = 0; row < kNetplayConfigOptionCount; ++row)
            {
                if (IsRenderRowUsedByMenu(g_netplayMenuState.menuId, row))
                {
                    continue;
                }

                const int dstY = g_netplayMenuState.renderLayout.highlightDestY[static_cast<size_t>(row)];
                const int dstX = g_netplayMenuState.renderLayout.highlightDestX;
                const int rowWidth = g_netplayMenuState.renderLayout.highlightWidth[static_cast<size_t>(row)];
                const int drawWidth = (rowWidth < blankWidth) ? rowWidth : blankWidth;

                (void)blit(
                    graphicsContext,
                    dstX,
                    dstY,
                    dstX + drawWidth,
                    dstY + blankHeight,
                    objectsSurface,
                    blankSrcX,
                    blankSrcY,
                    blankSrcX + drawWidth,
                    blankSrcY + blankHeight,
                    transparentColor,
                    0);
            }
        }
    }

    const int logicalSelection = ClampSelectionToCurrentMenu(static_cast<int>(*reinterpret_cast<int8_t*>(screenContext + kOffsetMenuSelection)));
    const int rowIndex = GetRenderRowForSelection(logicalSelection);
    if (rowIndex >= 0 && rowIndex < static_cast<int>(g_netplayMenuState.renderLayout.highlightSourceY.size()))
    {
        const int srcY = g_netplayMenuState.renderLayout.highlightSourceY[rowIndex];
        const int dstY = g_netplayMenuState.renderLayout.highlightDestY[rowIndex];
        const int width = g_netplayMenuState.renderLayout.highlightWidth[rowIndex];
        const int srcX = g_netplayMenuState.renderLayout.highlightSourceX;
        const int dstX = g_netplayMenuState.renderLayout.highlightDestX;
        const int height = g_netplayMenuState.renderLayout.highlightHeight;
        (void)blit(
            graphicsContext,
            dstX,
            dstY,
            dstX + width,
            dstY + height,
            objectsSurface,
            srcX,
            srcY,
            srcX + width,
            srcY + height,
            transparentColor,
            0);
    }
}

BOOL RenderNetplayMenuRuntimeText(uint32_t screenContext)
{
    NoteCardsFrame(screenContext);
    auto const present = reinterpret_cast<PresentFrameToScreenFn>(RuntimeAddress(kVaPresentFrameToScreen));
    const bool rtTextFrame = BeginMenuRtTextFrame();
    if (g_netplayMenuState.menuId == NetplayMenuId::BattleLog)
    {
        DrawNetplayBackgroundOnly(screenContext);
        (void)netplay::battle_log::DrawOverlayGdi(screenContext, false);
        const bool drewBattleLogImages = netplay::battle_log::DrawImageOverlayGdi(screenContext, false);
        (void)DrawFooterTooltipOverlayGdi(screenContext, false);
        (void)netplay::options::DrawSaveOverlayGdi(screenContext, false);
        (void)DrawDelaySetupOverlayGdi(screenContext, false);
        (void)DrawHostingOverlayGdi(screenContext, false);
        (void)DrawJoiningOverlayGdi(screenContext, false);
        (void)DrawSpectateConfirmOverlayGdi(screenContext, false);
        (void)DrawStopHostingConfirmGdi(screenContext);
        (void)DrawDebugOverlay(screenContext);
        CommitMenuRtTextFrame(rtTextFrame);
        const BOOL presentResult = present(*reinterpret_cast<int*>(screenContext + kOffsetGraphicsContext));
        LogRecoveryConfigFullFrameIfNeeded(presentResult, "runtime_battlelog");
        if (!drewBattleLogImages)
        {
            (void)netplay::battle_log::DrawImageOverlayGdi(screenContext, true);
        }
        return presentResult;
    }
    DrawNetplayBaseLayer(screenContext);
    DrawRuntimeSpriteOverlay(screenContext);
    const bool forceGdi = (g_netplayMenuState.menuId == NetplayMenuId::Lobby
        || g_netplayMenuState.menuId == NetplayMenuId::Ranked);
    if (!g_spriteFont.loaded || forceGdi || netplay::i18n::IsTranslationActive())
    {
        (void)DrawRuntimeTextOverlayGdi(screenContext, false);
    }
    (void)DrawFooterTooltipOverlayGdi(screenContext, false);
    (void)netplay::options::DrawSaveOverlayGdi(screenContext, false);
    (void)DrawDelaySetupOverlayGdi(screenContext, false);
    (void)DrawHostingOverlayGdi(screenContext, false);
    (void)DrawJoiningOverlayGdi(screenContext, false);
    (void)DrawSpectateConfirmOverlayGdi(screenContext, false);
    (void)DrawStopHostingConfirmGdi(screenContext);
    (void)DrawDebugOverlay(screenContext);
    CommitMenuRtTextFrame(rtTextFrame);
    const BOOL presentResult = present(*reinterpret_cast<int*>(screenContext + kOffsetGraphicsContext));
    LogRecoveryConfigFullFrameIfNeeded(presentResult, "runtime");
    return presentResult;
}

BOOL RenderNetplayMenuConfigStyle(uint32_t screenContext)
{
    NoteCardsFrame(screenContext);
    auto const present = reinterpret_cast<PresentFrameToScreenFn>(RuntimeAddress(kVaPresentFrameToScreen));
    const bool rtTextFrame = BeginMenuRtTextFrame();
    if (g_netplayMenuState.menuId == NetplayMenuId::BattleLog)
    {
        DrawNetplayBackgroundOnly(screenContext);
        (void)netplay::battle_log::DrawOverlayGdi(screenContext, false);
        const bool drewBattleLogImages = netplay::battle_log::DrawImageOverlayGdi(screenContext, false);
        (void)DrawFooterTooltipOverlayGdi(screenContext, false);
        (void)netplay::options::DrawSaveOverlayGdi(screenContext, false);
        (void)DrawDelaySetupOverlayGdi(screenContext, false);
        (void)DrawHostingOverlayGdi(screenContext, false);
        (void)DrawJoiningOverlayGdi(screenContext, false);
        (void)DrawSpectateConfirmOverlayGdi(screenContext, false);
        (void)DrawStopHostingConfirmGdi(screenContext);
        (void)DrawDebugOverlay(screenContext);
        CommitMenuRtTextFrame(rtTextFrame);
        const BOOL presentResult = present(*reinterpret_cast<int*>(screenContext + kOffsetGraphicsContext));
        LogRecoveryConfigFullFrameIfNeeded(presentResult, "config_battlelog");
        if (!drewBattleLogImages)
        {
            (void)netplay::battle_log::DrawImageOverlayGdi(screenContext, true);
        }
        return presentResult;
    }
    DrawAnimatedCompactMenuLayer(screenContext);
    (void)DrawDynamicFieldValuesGdi(screenContext, false);
    (void)DrawFooterTooltipOverlayGdi(screenContext, false);
    (void)netplay::options::DrawSaveOverlayGdi(screenContext, false);
    (void)DrawDelaySetupOverlayGdi(screenContext, false);
    (void)DrawHostingOverlayGdi(screenContext, false);
    (void)DrawJoiningOverlayGdi(screenContext, false);
    (void)DrawSpectateConfirmOverlayGdi(screenContext, false);
    (void)DrawStopHostingConfirmGdi(screenContext);
    (void)DrawDebugOverlay(screenContext);
    CommitMenuRtTextFrame(rtTextFrame);
    const BOOL presentResult = present(*reinterpret_cast<int*>(screenContext + kOffsetGraphicsContext));
    LogRecoveryConfigFullFrameIfNeeded(presentResult, "config");
    return presentResult;
}
}

namespace netplay::hooks
{
bool GetMainCards(netplay::debug_overlay::MainCardsView* out)
{
    using namespace netplay::hooks::internal;
    // 画面の切り替えの間（横すべり）は、描画が止まるので、少し長めに見る
    if (!g_netplayMenuState.active || g_netplayMenuState.menuId != netplay::menu::NetplayMenuId::Main
        || s_cardsScreenContext == 0 || GetTickCount64() - s_cardsRenderedMs > 1500
        || IsOnlineSimulationUiSuspended())
    {
        return false;
    }
    if (!netplay::main_cards::ShowCards({g_stopHostingConfirm.active, g_delaySetupOverlay.IsActive(), g_hostingOverlay.IsActive(),
            g_joiningOverlay.IsActive(), g_spectateConfirmOverlay.active}))
    {
        return false;
    }
    if (out == nullptr) { return true; }

    netplay::debug_overlay::MainCardsView view;
    view.selection = ClampSelectionToCurrentMenu(
        static_cast<int>(*reinterpret_cast<int8_t*>(s_cardsScreenContext + kOffsetMenuSelection)));
    view.japanese = netplay::i18n::IsTranslationActive();
    view.optionsBadge = netplay::update_check::BadgeText();

    static netplay::ranked_menu::MainCardsInfo s_info;   // ロックが取れないフレームは、前の値
    netplay::ranked_menu::RefreshForMainCards();
    (void)netplay::ranked_menu::GetMainCardsInfo(&s_info);
    view.name = s_info.name;
    view.rank = s_info.rank;
    const auto stateText = [&](bool searching, bool wanted) {
        if (searching)
        {
            char buf[16] = {};
            std::snprintf(buf, sizeof(buf), "%d:%02d", s_info.queuedSeconds / 60, s_info.queuedSeconds % 60);
            return std::string(buf);
        }
        return std::string(netplay::i18n::Tr(wanted ? "Search ON" : "Search OFF"));
    };
    view.rankedSearching = s_info.searchingRanked;
    view.freeSearching = s_info.searchingFree;
    view.rankedState = stateText(s_info.searchingRanked, s_info.wantRanked);
    view.freeState = stateText(s_info.searchingFree, s_info.wantFree);
    if (s_info.noticeShown) {}   // 知らせの帯と重なるので、出さない
    else if (s_info.searchingRanked && s_info.searchingFree) { view.searchNote = netplay::i18n::Tr("Searching for ranked and free opponents..."); }
    else if (s_info.searchingRanked) { view.searchNote = netplay::i18n::Tr("Searching for a ranked opponent..."); }
    else if (s_info.searchingFree) { view.searchNote = netplay::i18n::Tr("Searching for a free opponent..."); }

    {
        namespace ah = netplay::bridge::async_host;
        const bool minimized = g_hostingOverlay.IsActive() && ah::IsActive() && ah::IsMinimized();
        const char* waiting = netplay::main_cards::WaitingText(
            {minimized, minimized && ah::IsTimedOut(), minimized && ah::IsPeerFoundHeld(), g_lobbySession != nullptr});
        if (waiting[0] != '\0') { view.searchNote = netplay::i18n::Tr(waiting); }
    }

    int count = 0;
    const NetplayMenuEntry* entries = netplay::menu::GetMenuEntries(netplay::menu::NetplayMenuId::Main, &count);
    const NetplayMenuAction action = (entries != nullptr && view.selection >= 0 && view.selection < count)
        ? entries[view.selection].action : NetplayMenuAction::LeaveNetplay;
    if (HasNetplayStatusMessage() || (s_info.offerPending
        && (action == NetplayMenuAction::RankedSearchRanked || action == NetplayMenuAction::RankedSearchFree)))
    {
        view.description = BuildFooterText();   // 状態の知らせ（対戦の申し込みなど）を優先する
    }
    else
    {
        switch (action)
        {
        case NetplayMenuAction::RankedSearchRanked:
            view.description = netplay::i18n::Tr("Ranked match. Confirm opens the battle settings to turn searching ON.\nYour rank and points change."); break;
        case NetplayMenuAction::RankedSearchFree:
            view.description = netplay::i18n::Tr("Free match. Confirm opens the battle settings to turn searching ON.\nYour rank does not change."); break;
        case NetplayMenuAction::OpenPlayerRooms: view.description = netplay::i18n::Tr("Browse public and private player rooms."); break;
        case NetplayMenuAction::OpenLobby: view.description = netplay::i18n::Tr("Enter the global lobby player list."); break;
        case NetplayMenuAction::OpenBattleLog: view.description = netplay::i18n::Tr("Browse and search BattleLog.txt."); break;
        default: view.description = BuildFooterText(); break;
        }
    }
    view.brightness = netplay::debug_overlay::RtTextBrightness();
#if EFZ_LOBBY_DEMO
    // 試験用: 手元で作れない状態を、値だけ差し替えて確かめる
    {
        const std::string scene = netplay::lobby::demo::Scenario();
        if (scene == "cards_placement")
        {
            char buf[96] = {};
            std::snprintf(buf, sizeof(buf), netplay::i18n::Tr("Placement: %d left"), 3);
            view.rank = buf;
        }
        if (scene == "cards_norank") { view.rank = netplay::i18n::Tr("No rank yet"); }
        if (scene == "cards_badge") { view.optionsBadge = "[!]"; }
    }
#endif
    *out = std::move(view);
    return true;
}
}

namespace netplay::hooks
{
namespace
{
bool NetplayViewsAlive()
{
    using namespace netplay::hooks::internal;
    return g_netplayMenuState.active && s_cardsScreenContext != 0 && GetTickCount64() - s_cardsRenderedMs <= 1500
        && !IsOnlineSimulationUiSuspended();
}

std::string Format(const char* format, const char* a, const char* b = "")
{
    char buf[256] = {};
    std::snprintf(buf, sizeof(buf), format, a, b);
    return buf;
}
}

bool GetLobbyView(LobbyView* out)
{
    using namespace netplay::hooks::internal;
    using netplay::i18n::Tr;
    if (!NetplayViewsAlive() || g_netplayMenuState.menuId != netplay::menu::NetplayMenuId::Lobby) { return false; }
    if (out == nullptr) { return true; }

    LobbyView v;
    v.japanese = netplay::i18n::IsTranslationActive();
    v.brightness = netplay::debug_overlay::RtTextBrightness();
    v.chatKey = netplay::ranked_menu::ChatKeyLabel();
    v.title = Tr("LOBBY");
    v.selection = g_lobbySelection;
    netplay::lobby::LobbyStatus st = {};
    const bool have = g_lobbySession != nullptr;
    if (have) { st = g_lobbySession->GetStatus(); }
    if (have && st.roomOrigin == netplay::lobby::RoomOrigin::PlayerRooms)
    {
        v.playerRoom = true;
        v.title = st.roomAlias.empty() ? std::string(Tr("PLAYER ROOM")) : st.roomAlias;
        v.roomCode = st.roomCode;
    }
    const bool ready = have && st.pollState == netplay::lobby::PollState::Polling;
    if (ready)
    {
        v.entries = st.displayEntries;
        for (const auto& e : v.entries)
        {
            std::pair<std::string, std::string> names;
            if (e.isPlaying && !e.isChallenge)
            {
                ++v.people;
                names = {e.name, ""};
                for (const auto& pair : st.playing)   // 一覧の名前は "A vs B"。2 人に分けて出す
                {
                    if (e.name == pair.p1Name + " vs " + pair.p2Name) { names = {pair.p1Name, pair.p2Name}; break; }
                }
            }
            ++v.people;
            v.pairs.push_back(std::move(names));
        }
    }
    else
    {
        v.status = st.statusMessage.empty() ? std::string(Tr("Refreshing lobby status.")) : std::string(Tr(st.statusMessage.c_str()));
    }

    if (HasNetplayStatusMessage()) { v.description = GetNetplayStatusMessage(); }
    else if (!ready) { v.description = Tr("Refreshing lobby status."); }
    else if (const char* lost = netplay::lobby_list::LostText(v.selection, v.entries, g_delaySetupOverlay.IsActive()); *lost != '\0') { v.description = Tr(lost); }
    else if (v.selection.back) { v.description = Tr(v.playerRoom ? "Leave this room." : "Leave the lobby."); }
    else
    {
        const int i = netplay::lobby_list::Target(v.selection, v.entries);
        if (i >= 0)
        {
            switch (netplay::lobby_list::ActionFor(v.entries[i]))
            {
            case netplay::lobby_list::Action::Self: v.description = Tr("This is your current lobby entry."); break;
            case netplay::lobby_list::Action::Accept: v.description = Tr("Accept this player's challenge."); break;
            case netplay::lobby_list::Action::Spectate: v.description = Tr("Spectate this player's live match."); break;
            case netplay::lobby_list::Action::Challenge: v.description = Tr("Challenge this idle player to a match."); break;
            }
        }
    }
    *out = std::move(v);
    return true;
}

bool GetRoomsView(RoomsView* out)
{
    using namespace netplay::hooks::internal;
    if (!NetplayViewsAlive() || g_netplayMenuState.menuId != netplay::menu::NetplayMenuId::PlayerRooms) { return false; }
    if (out == nullptr) { return true; }

    RoomsView v;
    v.japanese = netplay::i18n::IsTranslationActive();
    v.brightness = netplay::debug_overlay::RtTextBrightness();
    v.rooms = netplay::player_rooms::GetSnapshot();
    static constexpr NetplayMenuAction kActions[] = {NetplayMenuAction::PlayerRoomsSlot0, NetplayMenuAction::PlayerRoomsCreate,
        NetplayMenuAction::PlayerRoomsEditCode, NetplayMenuAction::PlayerRoomsRefresh, NetplayMenuAction::BackToMain};
    v.description = HasNetplayStatusMessage() ? std::string(GetNetplayStatusMessage())
        : netplay::player_rooms::BuildFooterText(kActions[static_cast<int>(v.rooms.selection.item)]);
    *out = std::move(v);
    return true;
}

bool GetLogView(LogView* out)
{
    using namespace netplay::hooks::internal;
    if (!NetplayViewsAlive() || g_netplayMenuState.menuId != netplay::menu::NetplayMenuId::BattleLog) { return false; }
    if (out == nullptr) { return true; }
    LogView v;
    v.japanese = netplay::i18n::IsTranslationActive();
    v.brightness = netplay::debug_overlay::RtTextBrightness();
    v.log = netplay::battle_log::GetSnapshot(
        static_cast<int>(*reinterpret_cast<int8_t*>(s_cardsScreenContext + netplay::constants::kOffsetMenuSelection)));
    *out = std::move(v);
    return true;
}

bool GetOptionsView(OptionsView* out)
{
    using namespace netplay::hooks::internal;
    if (!NetplayViewsAlive() || g_netplayMenuState.menuId != netplay::menu::NetplayMenuId::Options) { return false; }
    if (out == nullptr) { return true; }

    OptionsView v;
    v.japanese = netplay::i18n::IsTranslationActive();
    v.brightness = netplay::debug_overlay::RtTextBrightness();
    v.options = netplay::options::GetSnapshot();
    v.description = HasNetplayStatusMessage() ? std::string(GetNetplayStatusMessage()) : v.options.footer;
    *out = std::move(v);
    return true;
}

// 中身は、title_overlay_text.cpp の Draw…Gdi と同じ。重ねて出る順（後に描くものが上）の、いちばん上を出す
bool GetNetplayWindow(WindowView* out)
{
    using namespace netplay::hooks::internal;
    using netplay::i18n::Tr;
    namespace ah = netplay::bridge::async_host;
    if (!NetplayViewsAlive()) { return false; }
#if EFZ_LOBBY_DEMO
    // 試験用: 2 台がないと出せない窓を、状態だけ差し替えて、本物の組み立てで描く（抜けるときに元へ戻す）
    struct DemoState
    {
        DelaySetupOverlayState delay = g_delaySetupOverlay;
        SpectateConfirmOverlayState spectate = g_spectateConfirmOverlay;
        ~DemoState() { g_delaySetupOverlay = delay; g_spectateConfirmOverlay = spectate; }
    } demoState;
    {
        const std::string scene = netplay::lobby::demo::Scenario();
        if (scene == "win_spectate") { g_spectateConfirmOverlay.active = true; }
        if (scene == "win_delay")
        {
            auto& d = g_delaySetupOverlay;
            d.BeginSelection();
            d.limitsReady = true; d.pingMs = 34; d.selectedDelay = 3; d.recommendedDelay = 3; d.minDelay = 2; d.maxDelay = 12;
            std::snprintf(d.p1Name, sizeof(d.p1Name), "Hanako_sample");
            std::snprintf(d.p2Name, sizeof(d.p2Name), "Player-C");
        }
    }
#endif
    const bool hosting = g_hostingOverlay.IsActive();
    const bool minimized = hosting && !g_hostingOverlay.HasFailed() && ah::IsMinimized();
    if (!g_stopHostingConfirm.active && !g_delaySetupOverlay.IsActive() && !hosting
        && !g_joiningOverlay.IsActive() && !g_spectateConfirmOverlay.active)
    {
        return false;
    }
    if (out == nullptr) { return true; }

    WindowView w;
    w.brightness = netplay::debug_overlay::RtTextBrightness();
    const auto line = [&](const std::string& t, Tone tone = Tone::Body, bool minor = false) {
        if (!t.empty()) { w.lines.push_back({t, tone, minor}); }
    };
    if (minimized)
    {
        w.badge = g_hostingOverlay.challengeMode ? Tr("CHALLENGING") : Tr("HOSTING");
        if (ah::HasHostListenerStartupFailed()) { w.badge = Tr("HOST FAILED"); w.badgeTone = Tone::Error; }
        else if (ah::IsTimedOut()) { w.badge = Tr("TIMED OUT"); w.badgeTone = Tone::Warn; }
        else if (ah::IsPeerFoundHeld()) { w.badge = Tr("OPPONENT FOUND!"); w.badgeTone = Tone::Ok; }
    }

    w.open = true;
    if (g_stopHostingConfirm.active)
    {
        const bool leave = g_stopHostingConfirm.leaveRoom;
        w.title = leave ? Tr("LEAVE ROOM?") : Tr("STOP HOSTING?");
        w.titleTone = Tone::Warn;
        line(leave ? Tr("Leave the room to continue?") : Tr("End the host session to continue?"));
        w.options = {leave ? Tr("Leave room") : Tr("Stop hosting"), leave ? Tr("Stay in room") : Tr("Keep hosting")};
        w.selected = g_stopHostingConfirm.selection;
    }
    else if (g_spectateConfirmOverlay.active)
    {
        const bool notYet = g_spectateConfirmOverlay.promptKind
            == static_cast<int>(netplay::bridge::NetbridgeSpectatePromptKind::HostNotYetPlaying);
        w.title = notYet ? Tr("HOST NOT PLAYING") : Tr("SPECTATE?");
        line(notYet ? Tr("Host is not in a match yet.") : Tr("Host is already in a match."));
        line(notYet ? Tr("Choose what to do:") : Tr("Join as a spectator?"));
        if (notYet) { w.options = {Tr("Join"), Tr("Wait"), Tr("Cancel")}; }
        else { w.options = {Tr("Yes"), Tr("No")}; }
        w.selected = g_spectateConfirmOverlay.selectedOption;
        if (g_spectateConfirmOverlay.errorMessage[0] != '\0') { line(Tr(g_spectateConfirmOverlay.errorMessage), Tone::Error); }
        w.hint = Tr("Up/Down: Select    A: Confirm    B: Cancel");
    }
    else if (g_joiningOverlay.IsActive())
    {
        w.title = Tr("JOINING");
        if (g_joiningOverlay.spectateMode) { w.title = g_joiningOverlay.IsWaitingForGame() ? Tr("WAIT TO SPECTATE") : Tr("SPECTATING"); }
        const bool named = g_joiningOverlay.displayTargetName && g_joiningOverlay.targetName[0] != '\0';
        if (g_joiningOverlay.HasFailed())
        {
            line(Tr("Connection failed"), Tone::Error);
            if (g_joiningOverlay.errorText[0] != '\0') { line(Tr(g_joiningOverlay.errorText)); }
            w.hint = Tr("Press any button to dismiss");
        }
        else if (g_joiningOverlay.IsWaitingForGame())
        {
            line(named ? Format(Tr("%s is not in a match yet"), g_joiningOverlay.targetName) : std::string(Tr("Host is not in a match yet.")));
            line(Tr("Waiting for game to begin..."), Tone::Dim);
            w.hint = Tr("B/ESC: Cancel");
        }
        else
        {
            std::string to = g_joiningOverlay.targetName;
            if (!named)
            {
                netplay::network::NetworkEndpoint endpoint;
                endpoint.family = g_joiningOverlay.family;
                endpoint.host = g_joiningOverlay.address;
                endpoint.port = g_joiningOverlay.port;
                if (!netplay::network::FormatEndpoint(endpoint, &to)) { to = Tr("invalid endpoint"); }
            }
            line(Format(Tr("Connecting to %s ..."), to.c_str()));
            w.hint = Tr("B/ESC: Cancel");
        }
    }
    else if (hosting)
    {
        if (minimized) { w.open = false; *out = std::move(w); return true; }
        const bool challenge = g_hostingOverlay.challengeMode;
        w.title = challenge ? Tr("CHALLENGING") : Tr("HOSTING");
        if (g_hostingOverlay.HasFailed())
        {
            line(Tr("Hosting failed"), Tone::Error);
            if (g_hostingOverlay.errorText[0] != '\0') { line(Tr(g_hostingOverlay.errorText)); }
            w.hint = Tr("Press any button to dismiss");
        }
        else if (g_hostingOverlay.IsDiscovering())
        {
            line(Tr("Connecting..."), Tone::Dim);
            if (challenge) { w.hint = Tr("B/ESC: Cancel challenge"); }
        }
        else if (challenge)
        {
            line(g_hostingOverlay.IsListening() ? Format(Tr("vs %s"), g_hostingOverlay.targetName) : std::string(Tr("Connecting...")), Tone::Bright);
            if (g_hostingOverlay.IsListening() && g_lobbySession)
            {
                const auto send = g_lobbySession->GetChallengeSendState();
                if (send == netplay::lobby::ChallengeSendState::Sending) { line(Tr("Sending challenge..."), Tone::Dim, true); }
                else if (send == netplay::lobby::ChallengeSendState::Sent)
                {
                    line(GetTickCount() - g_lobbySession->GetChallengeSentTick() >= 30000u
                        ? Tr("No reply yet. They may be away.") : Tr("Challenge sent. Waiting for a reply..."), Tone::Dim, true);
                }
            }
            w.hint = g_hostingOverlay.IsListening() ? Tr("D: Minimize    B/ESC: Cancel") : Tr("B/ESC: Cancel challenge");
        }
        else
        {
            if (g_hostingOverlay.listenerMismatch || !g_hostingOverlay.IsListening()) { line(Tr("Connecting..."), Tone::Dim); }
            else if (g_hostingOverlay.AddressFetchFailed())
            {
                char buf[128] = {};
                std::snprintf(buf, sizeof(buf), Tr("Ready on port %u. Public IP unavailable."), static_cast<unsigned>(g_hostingOverlay.port));
                line(buf);
            }
            else
            {
                netplay::network::NetworkEndpoint endpoint;
                endpoint.family = g_hostingOverlay.effectiveFamily;
                endpoint.host = g_hostingOverlay.publicIp;
                endpoint.port = g_hostingOverlay.port;
                std::string text;
                if (!netplay::network::FormatEndpoint(endpoint, &text)) { text = Tr("Invalid detected endpoint"); }
                Tone tone = Tone::Bright;
                switch (netplay::connection_check::GetResult(g_hostingOverlay.port))
                {
                case netplay::connection_check::Result::Direct: text = Format(Tr("%s (direct)"), text.c_str()); tone = Tone::Ok; break;
                case netplay::connection_check::Result::Relay: text = Format(Tr("%s (relay)"), text.c_str()); tone = Tone::Ok; break;
                case netplay::connection_check::Result::Failed: text = Format(Tr("%s (connection test failed)"), text.c_str()); tone = Tone::Error; break;
                default: break;
                }
                line(text, tone);
            }

            if (g_hostingOverlay.copiedToClipboard && GetTickCount() - g_hostingOverlay.copiedFlashTick < 2000)
            {
                line(Tr("Copied to clipboard!"), Tone::Ok);
            }
            else if (g_hostingOverlay.IsListening() && g_hostingOverlay.usedFamilyFallback
                && g_hostingOverlay.familyFallbackNoticeStarted
                && GetTickCount() - g_hostingOverlay.familyFallbackNoticeStartTick < 3000u)
            {
                line(g_hostingOverlay.automaticFamilyRetryAttempted
                    ? Format(Tr("Automatic retry succeeded with %s"), netplay::network::FamilyName(g_hostingOverlay.effectiveFamily))
                    : Format(Tr("%s address not detected, using %s"), netplay::network::FamilyName(g_hostingOverlay.preferredFamily),
                             netplay::network::FamilyName(g_hostingOverlay.effectiveFamily)), Tone::Warn, true);
            }
            else if (g_hostingOverlay.IsListening() && g_hostingOverlay.HasAddressResult() && !g_hostingOverlay.AddressFetchFailed())
            {
                line(Tr("Press C to copy IP address"), Tone::Dim, true);
            }

            if (!g_hostingOverlay.IsListening()) { w.hint = Tr("B/ESC: Cancel"); }
            else if (ah::HasHostListenerStartupFailed()) { w.hint = Tr("HOSTING FAILED   B/ESC: Cancel"); }
            else if (ah::IsTimedOut()) { w.hint = Tr("OPPONENT TIMED OUT   B/ESC: Cancel"); }
            else if (ah::IsPeerFoundHeld()) { w.hint = Tr("OPPONENT FOUND!"); w.hintTone = Tone::Ok; }
            else { w.hint = Tr("D: Minimize    B/ESC: Cancel"); }
        }
    }
    else
    {
        const auto& d = g_delaySetupOverlay;
        char buf[192] = {};
        w.title = Tr("MATCH DELAY");
        if (d.pingMs >= 0) { std::snprintf(buf, sizeof(buf), Tr("Ping: %d ms"), d.pingMs); line(buf); }
        else { line(Tr("Ping: measuring...")); }
        if (!d.limitsReady) { line(Tr("Delay: measuring..."), Tone::Bright); line(Tr("Range: measuring..."), Tone::Dim, true); }
        else
        {
            if (d.recommendedDelay >= 0) { std::snprintf(buf, sizeof(buf), Tr("Delay: %d   (recommended %d)"), d.selectedDelay, d.recommendedDelay); }
            else { std::snprintf(buf, sizeof(buf), Tr("Delay: %d"), d.selectedDelay); }
            line(buf, Tone::Bright);
            std::snprintf(buf, sizeof(buf), Tr("Range: %d to %d"), d.minDelay, d.maxDelay);
            line(buf, Tone::Dim, true);
        }
        if (d.IsWaitingForRuntime()) { line(Tr("Delay submitted. Waiting for sync...")); }
        else
        {
            if (d.errorMessage[0] != '\0')
            {
                line(std::strcmp(d.errorMessage, "Delay apply failed") == 0
                    ? std::string(Tr(d.errorMessage)) : Format(Tr("Delay apply failed: %s"), Tr(d.errorMessage)), Tone::Error);
            }
            else if (d.p1Name[0] != '\0' && d.p2Name[0] != '\0') { line(Format(Tr("%s vs %s"), d.p1Name, d.p2Name)); }
            w.hint = d.limitsReady ? Tr("Left/Right: Adjust    A: Confirm    B: Cancel") : Tr("B/ESC: Cancel");
        }
    }
    *out = std::move(w);
    return true;
}
}
