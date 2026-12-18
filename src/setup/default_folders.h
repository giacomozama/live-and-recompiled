#pragma once
// Where Setup and the APK builder put their folders by default
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

// What the player keeps: on Linux and macOS ~/Games/LiveAndRecompiled, wherever the program was unpacked (a Mac's app
// has its executable inside it: hidden, gone with the app, read only when macOS runs a download from a copy of its
// own); beside the program on Windows, and without a HOME
inline std::filesystem::path DefaultsRoot(const std::filesystem::path& exe_dir) {
#ifndef _WIN32
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / "Games" / "LiveAndRecompiled";
#endif
    return exe_dir;
}

// The working folder of name ("setup", "apk-builder"), in the system's temporary folder; fallback when there is none.
// On Linux that is TMPDIR or /var/tmp, not /tmp: /tmp is often held in memory, which the compiler needs, and is emptied
// at every boot, with the compiler the APK builder downloaded. A temporary folder is every user's, and the compiler is
// run from here: the folder is one's own, and closed to the others
inline std::filesystem::path TempWork(const char* name, const std::filesystem::path& fallback) {
    std::error_code ec;
#if defined(_WIN32) || defined(__APPLE__)
    const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
    if (ec) return fallback;
#else
    const char* tmpdir = std::getenv("TMPDIR");
    const std::filesystem::path temp = tmpdir && *tmpdir ? tmpdir : "/var/tmp";
    if (!std::filesystem::is_directory(temp, ec)) return fallback;
#endif
#ifdef _WIN32
    return temp / "LiveAndRecompiled" / name;
#else
    const std::filesystem::path own = temp / ("LiveAndRecompiled-" + std::to_string(getuid()));
    mkdir(own.c_str(), 0700);
    struct stat s{};
    if (lstat(own.c_str(), &s) != 0 || !S_ISDIR(s.st_mode) || s.st_uid != getuid() || chmod(own.c_str(), 0700) != 0)
        return fallback;
    return own / name;
#endif
}
