#include "shortcut.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <objbase.h>
#include <shlobj.h>
#else
#include <miniz.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "app/icon.h"
#endif

namespace fs = std::filesystem;

namespace shortcut {

#ifdef _WIN32

bool Add(const fs::path& exe, fs::path& made, std::string& error) {
    // the shell knows where the desktop is: OneDrive and policies move it
    PWSTR desktop = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop))) {
        CoTaskMemFree(desktop);
        error = "there is no desktop folder";
        return false;
    }
    made = fs::path(desktop) / L"Live & Recompiled.lnk";
    CoTaskMemFree(desktop);

    // called on the build's own thread, which has no COM yet
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&link));
    if (SUCCEEDED(hr)) {
        link->SetPath(exe.c_str());
        link->SetWorkingDirectory(exe.parent_path().c_str());
        IPersistFile* file = nullptr;
        hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file));
        if (SUCCEEDED(hr)) {
            hr = file->Save(made.c_str(), TRUE);
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    if (FAILED(hr)) error = "Windows could not write " + made.string();
    return SUCCEEDED(hr);
}

#elif defined(__APPLE__)

namespace {

// a string as one word of a shell script: in single quotes, with each quote closed around an escaped one
std::string ShellWord(const std::string& s) {
    std::string out = "'";
    for (char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

// the game's icon as an .icns: one 256 x 256 picture (type ic08, a PNG), which is all a bundle's icon needs
bool WriteIcns(const fs::path& path) {
    size_t size = 0;
    void* png = tdefl_write_image_to_png_file_in_memory_ex(app::kIcon, app::kIconSize, app::kIconSize, 4, &size,
                                                           MZ_DEFAULT_LEVEL, MZ_FALSE);
    if (!png) return false;
    auto be32 = [](std::string& o, uint32_t v) {
        for (int i = 3; i >= 0; i--) o += char((v >> (8 * i)) & 0xFF);
    };
    std::string icns = "icns";
    be32(icns, uint32_t(16 + size));
    icns += "ic08";
    be32(icns, uint32_t(8 + size));
    icns.append(static_cast<const char*>(png), size);
    mz_free(png);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    return f.write(icns.data(), std::streamsize(icns.size())) && f.flush();
}

}  // namespace

// a small app in ~/Applications whose one job is to start the game from its folder, so Launchpad and Spotlight find it
bool Add(const fs::path& exe, fs::path& made, std::string& error) {
    const char* home = std::getenv("HOME");
    if (!home || home[0] != '/') {
        error = "HOME is not set";
        return false;
    }
    made = fs::path(home) / "Applications" / "Live & Recompiled.app";
    std::error_code ec;
    fs::remove_all(made, ec);
    fs::create_directories(made / "Contents/MacOS", ec);
    fs::create_directories(made / "Contents/Resources", ec);
    if (ec) {
        error = "cannot create " + made.string() + ": " + ec.message();
        return false;
    }
    bool has_icon = WriteIcns(made / "Contents/Resources/Game.icns");
    {
        std::ofstream f(made / "Contents/MacOS/launch", std::ios::binary | std::ios::trunc);
        f << "#!/bin/sh\ncd " << ShellWord(exe.parent_path().string()) << " && exec " << ShellWord(exe.string()) << "\n";
        if (!f.flush()) {
            error = "cannot write " + (made / "Contents/MacOS/launch").string();
            return false;
        }
    }
    fs::permissions(made / "Contents/MacOS/launch", fs::perms(0755), ec);
    std::ofstream f(made / "Contents/Info.plist", std::ios::binary | std::ios::trunc);
    f << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
         "<plist version=\"1.0\">\n<dict>\n"
         "    <key>CFBundleName</key><string>Live &amp; Recompiled</string>\n"
         "    <key>CFBundleIdentifier</key><string>io.github.giacomozama.liveandrecompiled.launcher</string>\n"
         "    <key>CFBundleExecutable</key><string>launch</string>\n"
         "    <key>CFBundlePackageType</key><string>APPL</string>\n";
    if (has_icon) f << "    <key>CFBundleIconFile</key><string>Game</string>\n";
    f << "    <key>LSApplicationCategoryType</key><string>public.app-category.games</string>\n"
         "</dict>\n</plist>\n";
    if (!f.flush()) {
        error = "cannot write " + made.string();
        return false;
    }
    return true;
}

#else

namespace {

// a value of type string, as the Desktop Entry Specification escapes it
std::string Value(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

// one argument of Exec: quoted, with the characters a quoted argument reserves escaped, % doubled so it is no field
// code, and then the whole escaped as any string value
std::string Argument(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') out += '\\';
        if (c == '%') out += '%';
        out += c;
    }
    return Value(out + "\"");
}

bool WritePng(const fs::path& path) {
    size_t size = 0;
    void* png = tdefl_write_image_to_png_file_in_memory_ex(app::kIcon, app::kIconSize, app::kIconSize, 4, &size,
                                                           MZ_DEFAULT_LEVEL, MZ_FALSE);
    if (!png) return false;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    bool ok = f.write(static_cast<const char*>(png), std::streamsize(size)) && f.flush();
    mz_free(png);
    return ok;
}

// Steam's binary VDF: a type byte, a NUL-ended name, then the value
void Str(std::string& o, const char* key, const std::string& v) {
    o += '\x01';
    o += key;
    o += '\0';
    o += v;
    o += '\0';
}

void Int(std::string& o, const char* key, uint32_t v) {
    o += '\x02';
    o += key;
    o += '\0';
    for (int i = 0; i < 4; i++) o += char((v >> (8 * i)) & 0xFF);
}

// the game as an entry of shortcuts.vdf, number `index`
std::string Entry(unsigned index, const fs::path& exe, const std::string& icon) {
    std::string quoted = "\"" + exe.string() + "\"";
    std::string name = "Live & Recompiled";
    // the id Steam gives a non-Steam game: the CRC of the quoted exe and the name, top bit set
    std::string key = quoted + name;
    uint32_t appid = uint32_t(mz_crc32(0, reinterpret_cast<const unsigned char*>(key.data()), key.size())) | 0x80000000u;

    std::string o;
    o += '\0';
    o += std::to_string(index);
    o += '\0';
    Int(o, "appid", appid);
    Str(o, "AppName", name);
    Str(o, "Exe", quoted);
    Str(o, "StartDir", "\"" + exe.parent_path().string() + "\"");
    Str(o, "icon", icon);
    Str(o, "ShortcutPath", "");
    Str(o, "LaunchOptions", "");
    Int(o, "IsHidden", 0);
    Int(o, "AllowDesktopConfig", 1);
    Int(o, "AllowOverlay", 1);
    Int(o, "OpenVR", 0);
    Int(o, "Devkit", 0);
    Str(o, "DevkitGameID", "");
    Int(o, "LastPlayTime", 0);
    o += '\0';
    o += "tags";
    o += '\0';
    o += '\x08';
    o += '\x08';
    return o;
}

// adds the game to one shortcuts.vdf; true when it is there afterwards
bool AddToVdf(const fs::path& vdf, const fs::path& exe, const std::string& icon, std::string& error) {
    std::string data;
    std::error_code ec;
    if (fs::exists(vdf, ec)) {
        std::ifstream in(vdf, std::ios::binary);
        data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (data.size() < 2 || data.compare(data.size() - 2, 2, "\x08\x08") != 0 ||
            data.compare(0, 11, std::string("\0shortcuts\0", 11)) != 0) {
            error = vdf.string() + " is not in the form expected";
            return false;
        }
        std::string quoted = "\"" + exe.string() + "\"";
        if (data.find(std::string("\x01" "Exe\0", 5) + quoted + std::string("\0", 1)) != std::string::npos) return true;
        fs::copy_file(vdf, vdf.string() + ".bak", fs::copy_options::overwrite_existing, ec);
        data.resize(data.size() - 2);  // the ends of the list and of the file
    } else {
        data = std::string("\0shortcuts\0", 11);
    }
    // the next entry number: one past the largest "\0N\0\x02appid" met
    unsigned next = 0;
    const std::string tail = std::string("\0", 1) + "\x02" + "appid";
    for (size_t at = data.find(tail); at != std::string::npos; at = data.find(tail, at + 1)) {
        size_t start = at;
        while (start > 0 && data[start - 1] >= '0' && data[start - 1] <= '9') start--;
        if (start == at || start == 0 || data[start - 1] != '\0') continue;
        next = std::max(next, unsigned(std::strtoul(data.substr(start, at - start).c_str(), nullptr, 10)) + 1);
    }
    data += Entry(next, exe, icon);
    data += "\x08\x08";

    fs::create_directories(vdf.parent_path(), ec);
    std::ofstream f(vdf, std::ios::binary | std::ios::trunc);
    if (!f.write(data.data(), std::streamsize(data.size())) || !f.flush()) {
        error = "cannot write " + vdf.string();
        return false;
    }
    return true;
}

// the Steam Deck's way: an entry in each Steam account's library. The file is read when Steam starts, so a Steam
// that is running shows it after its next start (switching to Game Mode starts it)
bool AddToSteam(const fs::path& exe, fs::path& made, std::string& error) {
    const char* home = std::getenv("HOME");
    if (!home || home[0] != '/') {
        error = "HOME is not set";
        return false;
    }
    std::error_code ec;
    fs::path steam;
    for (const char* rel : {".local/share/Steam", ".steam/steam", ".steam/root"}) {
        if (fs::is_directory(fs::path(home) / rel / "userdata", ec)) {
            steam = fs::path(home) / rel;
            break;
        }
    }
    if (steam.empty()) {
        error = "Steam has no accounts here yet; sign in to Steam once and run Setup again";
        return false;
    }
    fs::path icon = exe.parent_path() / "icon.png";
    std::string icon_path = WritePng(icon) ? icon.string() : "";
    bool any = false;
    for (const auto& d : fs::directory_iterator(steam / "userdata", ec)) {
        std::string id = d.path().filename().string();
        // accounts are numbers; 0 and anonymous are Steam's own
        if (!d.is_directory() || id.empty() || id == "0" || id.find_first_not_of("0123456789") != std::string::npos) continue;
        fs::path vdf = d.path() / "config" / "shortcuts.vdf";
        if (!AddToVdf(vdf, exe, icon_path, error)) return false;
        made = vdf;
        any = true;
    }
    if (!any) error = "Steam has no accounts here yet; sign in to Steam once and run Setup again";
    return any;
}

}  // namespace

bool Add(const fs::path& exe, fs::path& made, std::string& error) {
    if (OnSteamDeck()) return AddToSteam(exe, made, error);
    // $XDG_DATA_HOME when it is an absolute path, else ~/.local/share, as the base directory spec has it
    const char* data = std::getenv("XDG_DATA_HOME");
    const char* home = std::getenv("HOME");
    fs::path base;
    if (data && data[0] == '/') base = data;
    else if (home && home[0] == '/') base = fs::path(home) / ".local/share";
    else {
        error = "HOME is not set";
        return false;
    }
    fs::path dir = base / "applications";
    made = dir / "live-and-recompiled.desktop";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        error = "cannot create " + dir.string() + ": " + ec.message();
        return false;
    }
    fs::path icon = exe.parent_path() / "icon.png";
    bool has_icon = WritePng(icon);

    std::ofstream f(made, std::ios::binary | std::ios::trunc);
    f << "[Desktop Entry]\n"
         "Type=Application\n"
         "Name=Live & Recompiled\n"
         "Exec=" << Argument(exe.string()) << "\n"
         "Path=" << Value(exe.parent_path().string()) << "\n";
    if (has_icon) f << "Icon=" << Value(icon.string()) << "\n";
    // the game's window is named after its executable, so a dock shows it under this entry
    f << "Terminal=false\n"
         "Categories=Game;\n"
         "StartupWMClass=" << Value(exe.filename().string()) << "\n";
    if (!f.flush()) {
        error = "cannot write " + made.string();
        return false;
    }
    return true;
}

#endif

}  // namespace shortcut
