#pragma once

#include "efz_netplay_state.h"
#include "netplay/bridge/session_bridge.h"

namespace netplay::bridge::state_export
{
void Initialize();

void Shutdown();
/// Process-termination detach only: no waiting under the loader lock.
void EmergencyShutdown();

/// Control-plane only; never called from the active rollback-frame hook.
void Update(const NetbridgeStatus& status);

bool SuspendForOnlineSimulation();

void ResumeControlPlaneUpdates();

bool IsSuspendedForOnlineSimulation();

// Game thread only, outside battle.
bool OnlineCharSelectChanged();

// Game thread only, on a non-battle screen edge.
void PublishOnlineBoundary(const NetbridgeStatus& status);

// Requires a drained export worker; reads only the supplied status.
void PublishTrainingHandoffBoundary(const NetbridgeStatus& status);

// The engine ids of the characters locked in on the last character select (0xFF = none yet). Kept after the select ends.
void GetLastLockedCharIds(uint8_t* p1, uint8_t* p2);
// Forget the locked characters of an earlier match (call when a ranked match begins), so a stale value is never reported.
void ClearLastLockedCharIds(const char* why);
// One log line with the character-select object as it is right now (diagnosis: is a previous match's select screen left over?).
void LogCharSelectLeftover(const char* when);

const EFZNetplayState* GetExportedState();
bool CopyExportedState(EFZNetplayState* output, uint32_t outputSize, uint32_t minimumVersion);
}
