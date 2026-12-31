#include "netplay/core/ranked_menu.h"
#include "netplay/core/player_rooms_menu.h"

#include "efz_netplay_state.h"
#include "logger.h"
#include "netplay/core/i18n.h"
#include "netplay/core/text_utils.h"
#include "netplay/core/validation.h"
#include "netplay/hooks/internal/shared.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

namespace netplay::player_rooms
{
namespace
{
using NetplayMenuAction = netplay::menu::NetplayMenuAction;
using NetplayMenuEntry = netplay::menu::NetplayMenuEntry;
using NetplayMenuId = netplay::menu::NetplayMenuId;
using NetplayMenuSpec = netplay::menu::NetplayMenuSpec;
namespace hooks = netplay::hooks::internal;

constexpr int kMaxBrowserEntries = 5;   // rooms_list::Item と同じ並び
constexpr int kBackRow = netplay::menu::RowToIndex(netplay::menu::NetplayObRow::Blank);
constexpr DWORD kStatusDisplayMs = 2000;

enum class AsyncRoomActionKind : uint8_t
{
    None = 0,
    Join = 1,
    Create = 2,
};

struct State
{
    netplay::rooms_list::Selection cursor = {};
    std::string roomCode;
    bool createPublic = false;
    std::vector<netplay::lobby::PublicRoomSummary> publicRooms;
    std::string statusMessage;
    DWORD statusExpireTick = 0;
    netplay::lobby::LobbyJoinedRoom pendingJoinedRoom = {};
    bool hasPendingJoinedRoom = false;
    std::array<NetplayMenuEntry, kMaxBrowserEntries> entries = {};
    NetplayMenuSpec spec = {};
};

State g_state = {};
std::mutex g_refreshMutex;
hooks::RoomRequestState g_refreshRequest;
std::atomic<uint32_t> g_refreshGeneration{1};
bool g_refreshResultShowStatus = false;
uint32_t g_refreshResultGeneration = 0;
std::vector<netplay::lobby::PublicRoomSummary> g_refreshResultRooms;
std::string g_refreshResultError;
std::mutex g_roomActionMutex;
hooks::RoomRequestState g_roomActionRequest;
std::atomic<uint32_t> g_roomActionGeneration{1};
uint32_t g_roomActionResultGeneration = 0;
AsyncRoomActionKind g_roomActionResultKind = AsyncRoomActionKind::None;
netplay::lobby::LobbyJoinedRoom g_roomActionResultJoinedRoom = {};
std::string g_roomActionResultError;
hooks::RoomReturnRefreshState g_roomReturnRefresh;
std::array<int8_t, 2> g_lastHorizontalInput = {};

enum class RoomWorkerKind : uint8_t
{
    Refresh = 0,
    Join,
    Create,
};

struct RoomWorkerContext
{
    RoomWorkerKind kind = RoomWorkerKind::Refresh;
    uint32_t generation = 0;
    bool showStatusMessage = false;
    std::string nickname;
    std::string roomArgument;
    uint16_t hostPort = 0;
    HMODULE moduleReference = nullptr;
};

void PublishRefreshWorkerResult(
    bool showStatusMessage,
    uint32_t generation,
    bool ok,
    std::vector<netplay::lobby::PublicRoomSummary> rooms,
    std::string error)
{
    std::lock_guard<std::mutex> lock(g_refreshMutex);
    g_refreshResultShowStatus = showStatusMessage;
    g_refreshRequest.Complete(ok);
    g_refreshResultGeneration = generation;
    g_refreshResultRooms = std::move(rooms);
    g_refreshResultError = std::move(error);
}

void PublishRoomActionWorkerResult(
    AsyncRoomActionKind kind,
    uint32_t generation,
    bool ok,
    netplay::lobby::LobbyJoinedRoom joinedRoom,
    std::string error)
{
    std::lock_guard<std::mutex> lock(g_roomActionMutex);
    g_roomActionRequest.Complete(ok);
    g_roomActionResultGeneration = generation;
    g_roomActionResultKind = kind;
    g_roomActionResultJoinedRoom = std::move(joinedRoom);
    g_roomActionResultError = std::move(error);
}

DWORD WINAPI RoomWorkerThreadMain(void* rawContext)
{
    auto* raw = static_cast<RoomWorkerContext*>(rawContext);
    const HMODULE moduleReference =
        raw != nullptr ? raw->moduleReference : nullptr;
    const bool isBackgroundRefresh =
        raw != nullptr && raw->kind == RoomWorkerKind::Refresh;

    if (isBackgroundRefresh)
    {
        (void)SetThreadPriority(
            GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }

    {
        // Destroy everything before releasing the module that owns their code.
        std::unique_ptr<RoomWorkerContext> context(raw);
        if (context != nullptr)
        {
            switch (context->kind)
            {
            case RoomWorkerKind::Refresh:
            {
                std::vector<netplay::lobby::PublicRoomSummary> rooms;
                std::string error;
                bool ok = false;
                try
                {
                    ok = netplay::lobby::ListPublicRooms(&rooms, &error);
                }
                catch (...)
                {
                    error = I18N_KEY("Public room list request failed.");
                    mod::Log("PlayerRooms::RefreshWorker: unhandled exception");
                }
                PublishRefreshWorkerResult(
                    context->showStatusMessage,
                    context->generation,
                    ok,
                    std::move(rooms),
                    std::move(error));
                break;
            }
            case RoomWorkerKind::Join:
            {
                netplay::lobby::LobbyJoinedRoom joinedRoom = {};
                std::string error;
                bool ok = false;
                try
                {
                    ok = netplay::lobby::JoinRoom(
                        context->nickname,
                        context->roomArgument,
                        context->hostPort,
                        netplay::lobby::RoomOrigin::PlayerRooms,
                        &joinedRoom,
                        &error);
                }
                catch (...)
                {
                    error = I18N_KEY("Join request failed.");
                    mod::Log("PlayerRooms::JoinWorker: unhandled exception");
                }
                PublishRoomActionWorkerResult(
                    AsyncRoomActionKind::Join,
                    context->generation,
                    ok,
                    std::move(joinedRoom),
                    std::move(error));
                break;
            }
            case RoomWorkerKind::Create:
            {
                netplay::lobby::LobbyJoinedRoom joinedRoom = {};
                std::string error;
                bool ok = false;
                try
                {
                    ok = netplay::lobby::CreateRoom(
                        context->nickname,
                        context->roomArgument,
                        context->hostPort,
                        netplay::lobby::RoomOrigin::PlayerRooms,
                        &joinedRoom,
                        &error);
                }
                catch (...)
                {
                    error = I18N_KEY("Create room request failed.");
                    mod::Log("PlayerRooms::CreateWorker: unhandled exception");
                }
                PublishRoomActionWorkerResult(
                    AsyncRoomActionKind::Create,
                    context->generation,
                    ok,
                    std::move(joinedRoom),
                    std::move(error));
                break;
            }
            }
        }
    }

    // Release atomically with thread exit: FreeLibrary then return would run unmapped code.
    if (moduleReference != nullptr)
    {
        FreeLibraryAndExitThread(moduleReference, 0);
    }
    return 0;
}

bool LaunchRoomWorker(
    std::unique_ptr<RoomWorkerContext> context,
    const char* operation)
{
    if (context == nullptr)
    {
        mod::Log(
            "PlayerRooms::%sWorker: launch failed reason=allocation",
            operation != nullptr ? operation : "Unknown");
        return false;
    }

    HMODULE moduleReference = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCSTR>(&RoomWorkerThreadMain),
            &moduleReference)
        || moduleReference == nullptr)
    {
        mod::Log(
            "PlayerRooms::%sWorker: launch failed reason=module_reference error=%lu",
            operation != nullptr ? operation : "Unknown",
            static_cast<unsigned long>(GetLastError()));
        return false;
    }

    context->moduleReference = moduleReference;
    RoomWorkerContext* const rawContext = context.release();
    HANDLE worker = CreateThread(
        nullptr,
        0,
        &RoomWorkerThreadMain,
        rawContext,
        0,
        nullptr);
    if (worker == nullptr)
    {
        const DWORD error = GetLastError();
        std::unique_ptr<RoomWorkerContext> restoreOwnership(rawContext);
        restoreOwnership->moduleReference = nullptr;
        FreeLibrary(moduleReference);
        mod::Log(
            "PlayerRooms::%sWorker: launch failed reason=CreateThread error=%lu",
            operation != nullptr ? operation : "Unknown",
            static_cast<unsigned long>(error));
        return false;
    }

    CloseHandle(worker);
    return true;
}

bool StartAsyncRefresh(bool showStatusMessage);
bool StartAsyncJoinRoom(const std::string& roomCode);
bool StartAsyncCreateRoom();

void EnsureSpecInitialized()
{
    if (g_state.spec.entries != nullptr)
    {
        return;
    }

    g_state.spec.menuId = NetplayMenuId::PlayerRooms;
    g_state.spec.headerLabel = I18N_KEY("PLAYER ROOMS");
    g_state.spec.entries = g_state.entries.data();
    g_state.spec.entryCount = 1;
    g_state.spec.defaultSelection = 0;
    g_state.entries[0] = {NetplayMenuAction::BackToMain, kBackRow, "BACK"};
}

bool HasStatusMessage()
{
    return !g_state.statusMessage.empty() && GetTickCount() < g_state.statusExpireTick;
}

void SetStatusMessage(const char* text)
{
    g_state.statusMessage = text != nullptr ? text : "";
    g_state.statusExpireTick = g_state.statusMessage.empty() ? 0 : (GetTickCount() + kStatusDisplayMs);
}

void ClearStatusMessage()
{
    g_state.statusMessage.clear();
    g_state.statusExpireTick = 0;
}

void InvalidateRefreshResults()
{
    g_refreshGeneration.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(g_refreshMutex);
    g_refreshRequest.DiscardResult();
    g_refreshResultShowStatus = false;
    g_refreshResultGeneration = 0;
    g_refreshResultRooms.clear();
    g_refreshResultError.clear();
}

void InvalidateRoomActionResults()
{
    g_roomActionGeneration.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(g_roomActionMutex);
    g_roomActionRequest.DiscardResult();
    g_roomActionResultGeneration = 0;
    g_roomActionResultKind = AsyncRoomActionKind::None;
    g_roomActionResultJoinedRoom = {};
    g_roomActionResultError.clear();
}

void ResetHorizontalInputState()
{
    g_lastHorizontalInput.fill(0);
}

const char* GetRoomTypeLabel()
{
    return g_state.createPublic ? I18N_KEY("Public") : I18N_KEY("Private");
}

std::string BuildPlayerCountText(int playerCount)
{
    char buffer[64] = {};
    std::snprintf(
        buffer,
        sizeof(buffer),
        playerCount == 1 ? i18n::Tr("%d player") : i18n::Tr("%d players"),
        playerCount);
    return buffer;
}

std::vector<std::string> RoomCodes()
{
    std::vector<std::string> codes;
    for (const auto& room : g_state.publicRooms)
    {
        codes.push_back(room.roomCode);
    }
    return codes;
}

int CursorSlot()
{
    return static_cast<int>(g_state.cursor.item);
}

void RebuildMenuEntries()
{
    EnsureSpecInitialized();

    // 画面は重ね描きで出す。ゲームのメニューは、選んでいる種類だけを持つ（番号は rooms_list::Item）
    g_state.entries[0] = {NetplayMenuAction::PlayerRoomsSlot0, kBackRow, "ROOMS_SLOT"};
    g_state.entries[1] = {NetplayMenuAction::PlayerRoomsCreate, kBackRow, "ROOMS_CREATE"};
    g_state.entries[2] = {NetplayMenuAction::PlayerRoomsEditCode, kBackRow, "ROOMS_EDIT_CODE"};
    g_state.entries[3] = {NetplayMenuAction::PlayerRoomsRefresh, kBackRow, "ROOMS_REFRESH"};
    g_state.entries[4] = {NetplayMenuAction::BackToMain, kBackRow, "BACK"};

    g_state.spec.menuId = NetplayMenuId::PlayerRooms;
    g_state.spec.headerLabel = I18N_KEY("PLAYER ROOMS");
    g_state.spec.entries = g_state.entries.data();
    g_state.spec.entryCount = kMaxBrowserEntries;
    g_state.spec.defaultSelection = CursorSlot();

    hooks::g_netplayMenuState.optionCount = g_state.spec.entryCount;
    hooks::g_netplayMenuState.backIndex = g_state.spec.entryCount - 1;
}

std::string BuildRoomCodeDisplay(bool includePlaceholder)
{
    if (!g_state.roomCode.empty())
    {
        return g_state.roomCode;
    }
    return includePlaceholder ? std::string(i18n::Tr("<enter code>")) : std::string();
}

bool IsRefreshInFlight()
{
    return g_refreshRequest.IsInFlight();
}

bool IsRoomActionInFlight()
{
    return g_roomActionRequest.IsInFlight();
}

void PumpRefreshResult()
{
    bool ready = false;
    bool showStatusMessage = false;
    bool ok = false;
    uint32_t resultGeneration = 0;
    std::vector<netplay::lobby::PublicRoomSummary> rooms;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(g_refreshMutex);
        ready = g_refreshRequest.HasResult();
        if (!ready)
        {
            return;
        }

        showStatusMessage = g_refreshResultShowStatus;
        ok = g_refreshRequest.Succeeded();
        resultGeneration = g_refreshResultGeneration;
        rooms = std::move(g_refreshResultRooms);
        error = std::move(g_refreshResultError);
        g_refreshResultRooms.clear();
        g_refreshResultError.clear();
        g_refreshRequest.DiscardResult();
        g_refreshResultShowStatus = false;
        g_refreshResultGeneration = 0;
    }

    g_refreshRequest.Reset();

    if (resultGeneration != g_refreshGeneration.load(std::memory_order_acquire))
    {
        mod::Log(
            "PlayerRooms::PumpRefreshResult: discarded stale refresh result generation=%u current=%u",
            static_cast<unsigned>(resultGeneration),
            static_cast<unsigned>(g_refreshGeneration.load(std::memory_order_relaxed)));
        if (g_roomReturnRefresh.IsRefreshPending() && !IsRefreshInFlight())
        {
            g_roomReturnRefresh.Reset();
            (void)StartAsyncRefresh(false);
        }
        return;
    }

    if (ok)
    {
        g_state.publicRooms = std::move(rooms);
        if (showStatusMessage)
        {
            if (g_state.publicRooms.empty())
            {
                SetStatusMessage(I18N_KEY("No public rooms found."));
            }
            else
            {
                SetStatusMessage(I18N_KEY("Public room list refreshed."));
            }
        }
    }
    else
    {
        if (showStatusMessage)
        {
            SetStatusMessage(error.empty() ? I18N_KEY("Public room list request failed.") : error.c_str());
        }
    }

    netplay::rooms_list::Sync(g_state.cursor, RoomCodes());
    RebuildMenuEntries();

    if (g_roomReturnRefresh.IsRefreshPending() && !IsRefreshInFlight())
    {
        g_roomReturnRefresh.Reset();
        (void)StartAsyncRefresh(false);
    }
}

bool StartAsyncRefresh(bool showStatusMessage)
{
    PumpRefreshResult();
    if (IsRefreshInFlight())
    {
        if (showStatusMessage)
        {
            SetStatusMessage(I18N_KEY("Public room list is already refreshing."));
        }
        return false;
    }

    const uint32_t generation = g_refreshGeneration.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_refreshMutex);
        g_refreshRequest.DiscardResult();
        g_refreshResultShowStatus = false;
        g_refreshResultGeneration = 0;
        g_refreshResultRooms.clear();
        g_refreshResultError.clear();
    }
    g_refreshRequest.Begin();

    if (showStatusMessage)
    {
        SetStatusMessage(I18N_KEY("Refreshing public room list..."));
    }

    auto context = std::unique_ptr<RoomWorkerContext>(
        new (std::nothrow) RoomWorkerContext());
    if (context != nullptr)
    {
        context->kind = RoomWorkerKind::Refresh;
        context->generation = generation;
        context->showStatusMessage = showStatusMessage;
    }
    if (!LaunchRoomWorker(std::move(context), "Refresh"))
    {
        g_refreshRequest.Reset();
        if (showStatusMessage)
        {
            SetStatusMessage(I18N_KEY("Public room list request failed."));
        }
        return false;
    }

    return true;
}

bool PumpRoomActionResult(uint32_t screenContext)
{
    bool ready = false;
    bool ok = false;
    uint32_t resultGeneration = 0;
    AsyncRoomActionKind kind = AsyncRoomActionKind::None;
    netplay::lobby::LobbyJoinedRoom joinedRoom = {};
    std::string error;
    {
        std::lock_guard<std::mutex> lock(g_roomActionMutex);
        ready = g_roomActionRequest.HasResult();
        if (!ready)
        {
            return false;
        }

        ok = g_roomActionRequest.Succeeded();
        resultGeneration = g_roomActionResultGeneration;
        kind = g_roomActionResultKind;
        joinedRoom = std::move(g_roomActionResultJoinedRoom);
        error = std::move(g_roomActionResultError);
        g_roomActionRequest.DiscardResult();
        g_roomActionResultGeneration = 0;
        g_roomActionResultKind = AsyncRoomActionKind::None;
        g_roomActionResultJoinedRoom = {};
        g_roomActionResultError.clear();
    }

    g_roomActionRequest.Reset();

    if (resultGeneration != g_roomActionGeneration.load(std::memory_order_acquire))
    {
        mod::Log(
            "PlayerRooms::PumpRoomActionResult: discarded stale result generation=%u current=%u kind=%d",
            static_cast<unsigned>(resultGeneration),
            static_cast<unsigned>(g_roomActionGeneration.load(std::memory_order_relaxed)),
            static_cast<int>(kind));
        return false;
    }

    if (!ok)
    {
        SetStatusMessage(error.empty()
            ? (kind == AsyncRoomActionKind::Create ? I18N_KEY("Create room failed.") : I18N_KEY("Join room failed."))
            : error.c_str());
        return true;
    }

    g_state.pendingJoinedRoom = std::move(joinedRoom);
    g_state.hasPendingJoinedRoom = true;
    ClearStatusMessage();
    if (screenContext != 0)
    {
        hooks::StartMenuSlideTransition(screenContext, NetplayMenuId::Lobby, -1, +1);
    }
    return true;
}

bool StartAsyncJoinRoom(const std::string& roomCode)
{
    PumpRefreshResult();
    if (IsRoomActionInFlight())
    {
        SetStatusMessage(I18N_KEY("Room request is already in progress."));
        return false;
    }

    const uint32_t generation = g_roomActionGeneration.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_roomActionMutex);
        g_roomActionRequest.DiscardResult();
        g_roomActionResultGeneration = 0;
        g_roomActionResultKind = AsyncRoomActionKind::None;
        g_roomActionResultJoinedRoom = {};
        g_roomActionResultError.clear();
    }
    g_roomActionRequest.Begin();
    SetStatusMessage(I18N_KEY("Joining room..."));

    const std::string nickname = netplay::ranked_menu::LobbyName(hooks::g_netplayMenuState.nickname);
    const uint16_t hostPort = hooks::g_netplayMenuState.hostPort;
    auto context = std::unique_ptr<RoomWorkerContext>(
        new (std::nothrow) RoomWorkerContext());
    if (context != nullptr)
    {
        context->kind = RoomWorkerKind::Join;
        context->generation = generation;
        context->nickname = nickname;
        context->roomArgument = roomCode;
        context->hostPort = hostPort;
    }
    if (!LaunchRoomWorker(std::move(context), "Join"))
    {
        g_roomActionRequest.Reset();
        SetStatusMessage(I18N_KEY("Join request failed."));
        return false;
    }

    return true;
}

bool StartAsyncCreateRoom()
{
    PumpRefreshResult();
    if (IsRoomActionInFlight())
    {
        SetStatusMessage(I18N_KEY("Room request is already in progress."));
        return false;
    }

    const uint32_t generation = g_roomActionGeneration.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_roomActionMutex);
        g_roomActionRequest.DiscardResult();
        g_roomActionResultGeneration = 0;
        g_roomActionResultKind = AsyncRoomActionKind::None;
        g_roomActionResultJoinedRoom = {};
        g_roomActionResultError.clear();
    }
    g_roomActionRequest.Begin();
    SetStatusMessage(I18N_KEY("Creating room..."));

    const std::string nickname = netplay::ranked_menu::LobbyName(hooks::g_netplayMenuState.nickname);
    const std::string roomType = GetRoomTypeLabel();
    const uint16_t hostPort = hooks::g_netplayMenuState.hostPort;
    auto context = std::unique_ptr<RoomWorkerContext>(
        new (std::nothrow) RoomWorkerContext());
    if (context != nullptr)
    {
        context->kind = RoomWorkerKind::Create;
        context->generation = generation;
        context->nickname = nickname;
        context->roomArgument = roomType;
        context->hostPort = hostPort;
    }
    if (!LaunchRoomWorker(std::move(context), "Create"))
    {
        g_roomActionRequest.Reset();
        SetStatusMessage(I18N_KEY("Create room request failed."));
        return false;
    }

    return true;
}

void ToggleRoomType()
{
    g_state.createPublic = !g_state.createPublic;
    ClearStatusMessage();
}
}

const NetplayMenuSpec* GetMenuSpec()
{
    EnsureSpecInitialized();
    return &g_state.spec;
}

void ResetState()
{
    g_state = {};
    g_roomReturnRefresh.Reset();
    g_refreshRequest.Reset();
    g_refreshGeneration.store(1, std::memory_order_release);
    g_refreshRequest.DiscardResult();
    g_refreshResultShowStatus = false;
    g_refreshResultGeneration = 0;
    g_roomActionRequest.Reset();
    g_roomActionGeneration.store(1, std::memory_order_release);
    g_roomActionRequest.DiscardResult();
    g_roomActionResultGeneration = 0;
    g_roomActionResultKind = AsyncRoomActionKind::None;
    g_roomActionResultJoinedRoom = {};
    g_roomActionResultError.clear();
    ResetHorizontalInputState();
    EnsureSpecInitialized();
}

bool EnterMenu()
{
    EnsureSpecInitialized();
    PumpRefreshResult();
    ResetHorizontalInputState();
    if (g_state.roomCode.empty())
    {
        g_state.roomCode.clear();
    }
    if (g_roomReturnRefresh.IsWaitingForShutdown())
    {
        SetStatusMessage(I18N_KEY("Leaving room..."));
    }
    else
    {
        (void)StartAsyncRefresh(false);
    }
    RebuildMenuEntries();
    return true;
}

void LeaveMenu()
{
    PumpRefreshResult();
    InvalidateRefreshResults();
    InvalidateRoomActionResults();
    ResetHorizontalInputState();
    g_state.cursor = {};
    RebuildMenuEntries();
    ClearStatusMessage();
}

void NotifyLobbySessionShutdownStarted()
{
    g_roomReturnRefresh.BeginShutdown();
    InvalidateRefreshResults();
    if (!HasStatusMessage())
    {
        SetStatusMessage(I18N_KEY("Leaving room..."));
    }
}

void NotifyLobbySessionShutdownCompleted()
{
    g_roomReturnRefresh.CompleteShutdown();
    if (!g_roomReturnRefresh.IsRefreshPending())
    {
        return;
    }

    ClearStatusMessage();
    if (IsRefreshInFlight())
    {
        return;
    }

    g_roomReturnRefresh.Reset();
    (void)StartAsyncRefresh(false);
}

std::string BuildRowPrimaryText(NetplayMenuAction action)
{
    switch (action)
    {
    case NetplayMenuAction::PlayerRoomsSlot0:
        return i18n::Tr("Join Room");
    case NetplayMenuAction::PlayerRoomsCreate:
        return i18n::Tr("Create Room");
    case NetplayMenuAction::PlayerRoomsEditCode:
        return i18n::Tr("Room Code");
    case NetplayMenuAction::PlayerRoomsRefresh:
        return i18n::Tr("Refresh Rooms");
    case NetplayMenuAction::BackToMain:
        return i18n::Tr("Back");
    default:
        return {};
    }
}

std::string BuildRowSecondaryText(NetplayMenuAction action)
{
    return action == NetplayMenuAction::PlayerRoomsCreate ? std::string(i18n::Tr(GetRoomTypeLabel())) : std::string();
}

std::string BuildRowLabel(NetplayMenuAction action)
{
    const std::string primary = BuildRowPrimaryText(action);
    const std::string secondary = BuildRowSecondaryText(action);
    if (secondary.empty())
    {
        return primary;
    }
    return primary + ": " + secondary;
}

std::string BuildFooterText(NetplayMenuAction selectedAction)
{
    PumpRefreshResult();
    if (IsRoomActionInFlight())
    {
        if (g_state.statusMessage.empty())
        {
            return i18n::Tr("Processing room request...");
        }
        return i18n::Tr(g_state.statusMessage);
    }
    if (HasStatusMessage())
    {
        return i18n::Tr(g_state.statusMessage);
    }

    if (IsRefreshInFlight())
    {
        if (g_state.publicRooms.empty())
        {
            return i18n::Tr("Loading public room list...");
        }
        return i18n::Tr("Refreshing public room list...");
    }

    switch (selectedAction)
    {
    case NetplayMenuAction::PlayerRoomsSlot0:
        if (netplay::rooms_list::Target(g_state.cursor, RoomCodes()) < 0)
        {
            return i18n::Tr("That room is gone.\nUse Up/Down to choose again.");
        }
        return i18n::Tr("Join the highlighted public room.");
    case NetplayMenuAction::PlayerRoomsCreate:
        return i18n::Tr("Create a new room with the selected visibility.");
    case NetplayMenuAction::PlayerRoomsEditCode:
        return i18n::Tr("Join a room by its code or alias.");
    case NetplayMenuAction::PlayerRoomsRefresh:
        return i18n::Tr("Refresh the public room list.");
    case NetplayMenuAction::BackToMain:
        return i18n::Tr("Return to the netplay main menu.");
    default:
        return {};
    }
}

bool HandleVerticalNavigation(int currentSelection, int delta, int* outNextSelection)
{
    (void)currentSelection;
    if (outNextSelection == nullptr)
    {
        return false;
    }
    netplay::rooms_list::Move(g_state.cursor, RoomCodes(), delta);
    *outNextSelection = CursorSlot();
    return true;
}

bool HandleInput(uint32_t screenContext, const uint8_t* inputBytes, uint32_t* inactivityCounter)
{
    PumpRefreshResult();
    if (PumpRoomActionResult(screenContext))
    {
        return true;
    }
    if (inputBytes == nullptr)
    {
        return false;
    }

    // 一覧が届いて選択が変わったら、ゲームの選択番号も合わせる
    auto* const selectionPtr = reinterpret_cast<int8_t*>(screenContext + netplay::constants::kOffsetMenuSelection);
    *selectionPtr = static_cast<int8_t>(CursorSlot());

    for (int playerIndex = 0; playerIndex < 2; ++playerIndex)
    {
        auto* const inputLatch =
            reinterpret_cast<uint8_t*>(screenContext + netplay::constants::kOffsetInputLatchP1 + playerIndex);
        const int8_t horizontal = static_cast<int8_t>(inputBytes[playerIndex + 12]);
        if (horizontal == 0)
        {
            g_lastHorizontalInput[static_cast<size_t>(playerIndex)] = 0;
            continue;
        }

        if (horizontal == g_lastHorizontalInput[static_cast<size_t>(playerIndex)])
        {
            continue;
        }
        g_lastHorizontalInput[static_cast<size_t>(playerIndex)] = horizontal;

        *inactivityCounter = 0;
        if (*inputLatch != 0)
        {
            return false;
        }
        if (g_state.cursor.item != netplay::rooms_list::Item::Create || IsRoomActionInFlight())
        {
            return false;
        }

        ToggleRoomType();
        hooks::PlayUiSound(screenContext, netplay::constants::kSfxMove);
        *reinterpret_cast<uint16_t*>(screenContext + netplay::constants::kOffsetMenuAnimCounter) = 0;
        *inputLatch = 1;
        return true;
    }

    return false;
}

bool HandleCancel(uint32_t screenContext)
{
    PumpRefreshResult();
    if (PumpRoomActionResult(screenContext))
    {
        return true;
    }
    if (IsRoomActionInFlight())
    {
        SetStatusMessage(I18N_KEY("Wait for the room request to finish."));
        return true;
    }
    return false;
}

bool ExecuteAction(uint32_t screenContext, NetplayMenuAction action)
{
    PumpRefreshResult();
    if (PumpRoomActionResult(screenContext))
    {
        return true;
    }

    if (IsRoomActionInFlight())
    {
        SetStatusMessage(I18N_KEY("Room request is already in progress."));
        return true;
    }

    const bool requiresStableRoomState =
        action == NetplayMenuAction::PlayerRoomsSlot0
        || action == NetplayMenuAction::PlayerRoomsCreate
        || action == NetplayMenuAction::PlayerRoomsEditCode
        || action == NetplayMenuAction::PlayerRoomsRefresh;
    if (g_roomReturnRefresh.IsWaitingForShutdown() && requiresStableRoomState)
    {
        SetStatusMessage(I18N_KEY("Leaving room..."));
        return true;
    }

    switch (action)
    {
    case NetplayMenuAction::PlayerRoomsSlot0:
    {
        const int roomIndex = netplay::rooms_list::Target(g_state.cursor, RoomCodes());
        if (roomIndex < 0)
        {
            return true;
        }
        return StartAsyncJoinRoom(g_state.publicRooms[static_cast<size_t>(roomIndex)].roomCode);
    }
    case NetplayMenuAction::PlayerRoomsCreate:
        return StartAsyncCreateRoom();
    case NetplayMenuAction::PlayerRoomsEditCode:
        hooks::BeginInlineEdit(NetplayMenuAction::PlayerRoomsEditCode);
        return true;
    case NetplayMenuAction::PlayerRoomsRefresh:
        StartAsyncRefresh(true);
        return true;
    default:
        return false;
    }
}

Snapshot GetSnapshot()
{
    Snapshot snapshot;
    snapshot.rooms = g_state.publicRooms;
    snapshot.selection = g_state.cursor;
    snapshot.createPublic = g_state.createPublic;
    snapshot.refreshing = IsRefreshInFlight();
    if (hooks::g_inlineEditState.active
        && hooks::g_inlineEditState.action == NetplayMenuAction::PlayerRoomsEditCode)
    {
        snapshot.editingCode = true;
        snapshot.codeText = hooks::g_inlineEditState.buffer;
        if (hooks::g_inlineEditState.caretVisible)
        {
            snapshot.codeText.push_back('_');
        }
        snapshot.codeError = hooks::g_inlineEditState.errorMessage;
    }
    return snapshot;
}

void OnRoomCodeCommitted(uint32_t screenContext)
{
    (void)screenContext;
    if (hooks::g_netplayMenuState.menuId != NetplayMenuId::PlayerRooms
        || !netplay::validation::IsValidLobbyRoomCode(g_state.roomCode))
    {
        return;
    }
    if (!IsRoomActionInFlight() && !g_roomReturnRefresh.IsWaitingForShutdown())
    {
        (void)StartAsyncJoinRoom(g_state.roomCode);
    }
}

bool GetInlineEditDisplayValue(NetplayMenuAction action, std::string* outValue, bool includeCaret)
{
    if (action != NetplayMenuAction::PlayerRoomsEditCode || outValue == nullptr)
    {
        return false;
    }

    if (hooks::g_inlineEditState.active && hooks::g_inlineEditState.action == action)
    {
        *outValue = hooks::g_inlineEditState.buffer;
        if (includeCaret && hooks::g_inlineEditState.caretVisible)
        {
            outValue->push_back('_');
        }
    }
    else
    {
        *outValue = BuildRoomCodeDisplay(false);
    }
    return true;
}

std::string GetRoomCode()
{
    return g_state.roomCode;
}

void SetRoomCode(std::string value)
{
    g_state.roomCode = netplay::text::TrimAscii(std::move(value));
}

bool ConsumePendingJoinedRoom(netplay::lobby::LobbyJoinedRoom* outJoinedRoom)
{
    if (!g_state.hasPendingJoinedRoom || outJoinedRoom == nullptr)
    {
        return false;
    }

    *outJoinedRoom = g_state.pendingJoinedRoom;
    g_state.pendingJoinedRoom = {};
    g_state.hasPendingJoinedRoom = false;
    return true;
}

uint8_t GetMenuDetailForStateExport()
{
    if (hooks::g_inlineEditState.active
        && hooks::g_inlineEditState.action == NetplayMenuAction::PlayerRoomsEditCode)
    {
        return static_cast<uint8_t>(EFZ_MENU_DETAIL_PLAYER_ROOMS_JOIN);
    }
    return static_cast<uint8_t>(EFZ_MENU_DETAIL_PLAYER_ROOMS_ROOT);
}
}
