// Test executables do not link the mod's logger; give them a silent mod::Log.
#include "logger.h"
namespace mod { void Log(const char*, ...) {} }
