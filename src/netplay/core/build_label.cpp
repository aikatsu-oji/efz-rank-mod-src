#include "mod_version.h"

#ifndef EFZ_BUILD_LABEL
#define EFZ_BUILD_LABEL ""
#endif

namespace netplay::build_info
{
const char* BuildLabel() { return EFZ_BUILD_LABEL; }
bool IsTestBuild() { return EFZ_BUILD_LABEL[0] != '\0'; }
}
