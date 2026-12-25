#pragma once

#include <string>

namespace netplay::update_check
{
void Start();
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
