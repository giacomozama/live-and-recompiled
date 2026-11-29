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

#include <cstdlib>
#include <fstream>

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

}  // namespace

bool Add(const fs::path& exe, fs::path& made, std::string& error) {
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
