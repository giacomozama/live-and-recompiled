#pragma once

// The way to the game Setup offers to add (shortcut.cpp): a desktop icon on Windows, a launcher in the applications
// menu on Linux, or on a Steam Deck an entry in Steam's library.
#include <filesystem>
#include <string>

#ifndef _WIN32
#include <cstdlib>
#include <fstream>
#endif

namespace shortcut {

// whether this is a Steam Deck (SteamOS, or the Deck's own environment): the shortcut is then an entry in Steam's
// library, as the Deck has no applications menu worth the name in Game Mode
inline bool OnSteamDeck() {
#ifdef _WIN32
    return false;
#else
    const char* deck = std::getenv("SteamDeck");
    if (deck && deck[0] == '1') return true;
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line))
        if (line == "ID=steamos" || line == "VARIANT_ID=steamdeck") return true;
    return false;
#endif
}

// adds or replaces the shortcut to the game at `exe`. Windows: a .lnk on the user's desktop, with the exe's own icon.
// Linux: a .desktop file in the user's applications folder, its icon written beside the game. `made` is the file made;
// false with `error` set when it cannot be. On a Steam Deck: a non-Steam game in each Steam account's
// config/shortcuts.vdf (the old file kept as shortcuts.vdf.bak), seen when Steam starts again
bool Add(const std::filesystem::path& exe, std::filesystem::path& made, std::string& error);

}  // namespace shortcut
