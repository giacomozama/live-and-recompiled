#pragma once

// The way to the game Setup offers to add (shortcut.cpp): a desktop icon on Windows, a launcher in the applications
// menu on Linux.
#include <filesystem>
#include <string>

namespace shortcut {

// adds or replaces the shortcut to the game at `exe`. Windows: a .lnk on the user's desktop, with the exe's own icon.
// Linux: a .desktop file in the user's applications folder, its icon written beside the game. `made` is the file made;
// false with `error` set when it cannot be
bool Add(const std::filesystem::path& exe, std::filesystem::path& made, std::string& error);

}  // namespace shortcut
