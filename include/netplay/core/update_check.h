#pragma once

#include <string>

namespace netplay::update_check
{
// Call it all the time (cheap): looks for a newer mod at launch and then about once an hour (ranked/update_schedule.h), on a thread of its own.
// busy: a match is being connected or played. Nothing is checked or downloaded meanwhile, and a download under way is given up until later.
void Tick(bool busy);
std::string LatestVersion();
bool HasNewerRelease();
bool IsUpdateAvailable();
const char* BadgeText();
void AcknowledgeLatest();
const char* ReleasesPageUrl();
bool OpenReleasesPage();
bool IsUpdateInstalled();      // a newer DLL was downloaded and placed; it is used from the next game start
std::string InstalledVersion();     // the version installed in this run ("" if none)
const char* StatusFormat();    // printf format with one %s (the version): installed / available. Pass it through Tr().
std::string StatusVersion();
}
