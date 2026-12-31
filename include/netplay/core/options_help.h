#pragma once
// オプションの説明は EfzRevival.ini のコメントから作る。日本語の ini を英語の表示で使うときは、ここの英語にする（試験: ranked_tests）。
#include <string>

namespace netplay::options_help
{
inline std::string Pick(const std::string& parsed, const std::string& section, const std::string& key, bool japaneseUi)
{
    bool ascii = true;
    for (const char ch : parsed) { if (static_cast<unsigned char>(ch) >= 0x80) { ascii = false; break; } }
    if (japaneseUi || ascii) { return parsed; }
    static const struct { const char* section; const char* key; const char* help; } kEnglish[] = {
        {"Network", "Name", "Your handle name (up to 20 half-width characters)."},
        {"Network", "MaxRollback", "Maximum number of rollback frames (4 to 20)."},
        {"Network", "Port", "Port number used for matches."},
        {"Network", "Protocol", "Choose IPv4 or IPv6. The default is IPv4."},
        {"Network", "AllowPracticeKeys", "Enable F4 and F5 in online matches (both players have to agree)."},
        {"Network", "AllowSpectating", "Whether others may watch your matches."},
        {"Network", "DisplayScore", "Show the running win count. It can be hidden."},
        {"Network", "LogScore", "Record wins and losses in the battle log file."},
        {"Network", "SaveAllReplays", "Save every replay automatically."},
        {"Network", "SavePreviousReplay", "Lets you save the replay by hand after a match."},
        {"Practice", "ToggleRecord", "Let the 2P character repeat actions you record (VS Human only; does not work with the training mod)."},
        {"Practice", "SetBuffer1", "Attack record buffers 1 to 5. Random plays one of them at random."},
        {"Practice", "ToggleDisplay", "Switch the on-screen display."},
        {"Practice", "ToggleHitBoxes", "Show hit, hurt and collision boxes."},
        {"Practice", "SwitchPlayers", "Swap the player controls and the dummy controls (VS Human only)."},
        {"Practice", "MirrorPlayers", "Mirror both players around the centre of the stage. Projectiles are not moved."},
        {"Practice", "IncreaseFPS", "Change the game speed in steps of 16 FPS."},
        {"Tournament", "P1_Name", "Your handle name (up to 20 half-width characters)."},
        {"Tournament", "TournamentFolder", "Folder where tournament replays are saved."},
        {"Global", "WindowX", "Window size. The position at start-up can be set too."},
        {"Global", "BackBufferWidth", "Back buffer size. A larger value looks better in full screen but costs performance."},
        {"Global", "ToggleBGM", "Play random music files (wav or mp3) from the chosen folder."},
        {"Global", "SoftwareRendering", "Render with the CPU only, without the GPU."},
        {"Global", "Debug", "Debug mode: writes logDdraw.txt, logEfz.txt and logNet.txt."},
    };
    for (const auto& e : kEnglish)
    {
        if (section == e.section && key == e.key) { return e.help; }
    }
    return parsed;
}
}
