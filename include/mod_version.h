#pragma once

namespace netplay::build_info
{
inline constexpr const char* kVersion = "0.1.40";
inline constexpr const char* kBuildTimestamp = __DATE__ " " __TIME__;
inline constexpr const char* kDisplayName = "EFZ Rank Mod";
// Test builds only (CMake cache entry EFZ_BUILD_LABEL of the build folder; empty for a release build): shown next to the version and in
// the log, and the automatic update is off, so a test build is never replaced by a public release. The version itself is unchanged.
const char* BuildLabel();
bool IsTestBuild();
}
