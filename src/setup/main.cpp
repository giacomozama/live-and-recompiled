// Setup: builds the game on the player's machine from the player's own copy, so no release ever carries the
// title's code. A release is this program, with a kit inside it (the recompiler, the prebuilt host library with
// everything but the title's code, the headers the generated code includes, the config; unpacked into the working
// folder on the first run) and an empty assets folder.
// Setup takes the game from where the player points it (its files, a disc image or the digital release's package, which
// it unpacks), checks it is the release the kit was made for,
// unpacks the kit with the compiler for this host (into work/toolchain/<os>-<host>), recompiles the game,
// compiles the result with that compiler and links the game beside itself. It runs on Windows, on Linux and on macOS
// (Apple Silicon), and builds for the system it runs on: <exe>.exe on Windows (Zig's mingw-w64), the native <exe> on
// Linux (Zig, against glibc) and on macOS (Zig, linked against the kit's stubs of the system libraries), all with the Zig the kit pins. On macOS the kit is the kit.payload file beside the executable (in the app's
// Resources), not appended to it.
//
// It builds the Android app too, on any of the three: only default.xbe is read from the player's copy, the code is
// compiled with the same Zig for 64-bit ARM against the kit's copy of the NDK's sysroot into libmain.so, and that goes
// into the release's base APK, signed (apk.cpp). The game's files go onto the device separately: the app asks for them
// the first time it runs.
//
//   setup-windows.exe, setup-linux, setup-macos         a window: pick the game, the working folder and the folder
//                                                       the game is made in (the last two start as the defaults)
//   setup-windows.exe, setup-linux, setup-macos --cli --source PATH [--work DIR] [--game-dir DIR]
//                                  [--jobs N] [--keep] [--portable] [--debug-features] [--shortcut]
//                                  [--launcher] [--root DIR]
//   setup-windows.exe, setup-linux, setup-macos --cli --android|--quest --source PATH [--out DIR] [--key FILE] [--unsigned] [--no-obb]
//
// Run with no arguments, Setup opens the window (when there is a display), with any it runs on the console. --source
// is the game: its DefaultPackage (the digital release's package, unpacked for you), a disc image (.iso), a folder
// with the extracted default.xbe, or a folder holding one of these. The game's files are put in
// assets/ below the game folder, where the game looks for them, unless they are already there. --work is where the
// kit, the compiler and, while building, the generated code and objects go (a folder in the system's temporary one);
// --game-dir is where the game is linked (game, beside Setup, on Windows; ~/Games/LiveAndRecompiled/game elsewhere).
// Both are made when missing.
// --portable puts portable.txt in the game folder, so the game keeps its settings and saves there. --shortcut adds a
// desktop icon (Windows) or a launcher in the applications menu (Linux) for the game. --debug-features
// links the kit's host with the debug features (the XBE_* variables, the F3 to F8 keys, the settings menu's Debug tab)
// in place of the one without. --keep leaves the generated code and the unpacked kit in the work folder (the unpacked compiler is always removed
// when done); --launcher starts the game, building it first when it is missing or was made by another kit (on the
// console); --root is the folder Setup would be in. --help lists them all with their defaults.
// With --android, --out is where the APK is written; --key is another signing key (a .toml like the settings folder's).
// Without it, android-signing.toml there (%APPDATA%\LiveAndRecompiled or ~/.config/LiveAndRecompiled) is used, written
// with the default key (apk.cpp) when there is none. --unsigned leaves the APK unsigned, to be signed with apksigner.
#include <miniz.h>
#if !defined(_WIN32) && !defined(__APPLE__)
#include "mspack/mspack.h"
#include <strings.h>
#endif
#include <toml++/toml.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "apk.h"
#include "gpu/disc_programs.h"
#include "default_folders.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"
#include "kit_archive.h"
#include "setup.h"
#include "shortcut.h"
#include "store.h"
#include "version.h"
#include "xiso.h"

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
constexpr const char* kHost = "windows";
#elif defined(__APPLE__)
constexpr const char* kHost = "macos";
#else
constexpr const char* kHost = "linux";
#endif

// the kit's per-OS tomls, which an unpacked kit is cleared of
constexpr const char* kKitTomls[] = {"kit.toml", "windows.toml", "linux.toml", "macos.toml", "android.toml", ".payload"};
// and its folders
constexpr const char* kKitDirs[] = {"bin", "config", "xdk", "include", "lib", "files", "trebuc", "sysroot", "apk"};

void (*g_sink)(const char*) = nullptr;  // the window's, when there is one
std::atomic<bool> g_cancel{false};
void (*g_progress)(double) = nullptr;  // the window's bar: how much of the install is done, 0 to 1
double g_done = 0;

// the bar only moves forward
void Progress(double fraction) {
    g_done = std::max(g_done, std::min(fraction, 1.0));
    if (g_progress) g_progress(g_done);
}

void Say(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    if (g_sink) {
        char text[2048];
        va_list c;
        va_copy(c, a);
        std::vsnprintf(text, sizeof(text), fmt, c);
        va_end(c);
        g_sink(text);
    } else {
        std::vfprintf(stdout, fmt, a);
        std::fflush(stdout);
    }
    va_end(a);
}

// what the kit says, kit.toml and, for the target, <os>.toml or android.toml
struct Kit {
    std::string title, exe, xbe, sha1;
    std::vector<std::string> also_sha1;  // releases with the same code and another header
    std::string target;  // windows, linux or macos, what the game is built for
    fs::path config, xdk, recomp, cxx;
    std::vector<fs::path> include;
    std::vector<std::string> driver;  // the compiler's own first arguments (zig's "c++"), before every command
    std::vector<std::string> cxxflags, ldflags, libs;
    std::string host, host_debug;                 // the host in libs, and the one with the debug features
    std::vector<fs::path> files;                  // put beside the game as it is (the DLSS module and NVIDIA's library)
    fs::path toolchain;                           // work/toolchain/<os>-<host>, cxx is in it
    fs::path sysroot, base_apk, quest_apk;        // Android: the phone's app and the headset's, without libmain.so
    int api = 0;                                  // Android's API level
    std::string Game() const { return target == "windows" ? exe + ".exe" : exe; }
};

// a list of strings, {kit} in each the folder the kit is unpacked in
std::vector<std::string> Strings(const toml::node_view<toml::node>& n, const fs::path& kit_dir) {
    std::vector<std::string> out;
    std::string kit = kit_dir.generic_string();
    if (auto* a = n.as_array())
        for (auto& e : *a)
            if (auto s = e.value<std::string>()) {
                std::string v = *s;
                for (size_t at; (at = v.find("{kit}")) != std::string::npos;) v.replace(at, 5, kit);
                out.push_back(v);
            }
    return out;
}

fs::path ExePath() {
#ifdef _WIN32
    std::wstring p(32768, L'\0');
    p.resize(GetModuleFileNameW(nullptr, p.data(), DWORD(p.size())));
    return fs::path(p);
#else
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) return {};
    path.resize(std::strlen(path.c_str()));
    std::error_code ec;
    fs::path real = fs::canonical(path, ec);
    return ec ? fs::path(path) : real;
#else
    return fs::read_symlink("/proc/self/exe");
#endif
#endif
}

fs::path ExeDir() { return ExePath().parent_path(); }

void SetEnv(const char* name, const fs::path& value) {
#ifdef _WIN32
    SetEnvironmentVariableW(fs::path(name).c_str(), value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// A release carries its kit inside Setup: a zip appended to the executable, then a footer of kMagic and the zip's size
// as 16 decimal digits (tools/package.cmake). The zip holds the tomls (kit.toml, <os>.toml, android.toml) and the licences
// (licenses.txt), which Setup reads as they are, and two archives, unpacked into the working folder when Setup builds: kKitArchive, the kit's files
// for this host (config, xdk, include, lib, bin, ...), and kToolchainArchive, the compiler (all below one folder).
constexpr char kMagic[] = "XBEKIT01";
constexpr const char* kKitArchive = "kit.tar.xz";
constexpr const char* kToolchainArchive = "toolchain.tar.xz";
constexpr size_t kMagicSize = 8, kFooterSize = kMagicSize + 16;

std::vector<uint8_t> g_kit_zip;
std::string g_kit_stamp;  // the zip's checksum and size: what .payload holds in a folder it is unpacked in

// reads the kit out of the file at `path` (Setup's executable, or on macOS the kit.payload beside it); false only when
// there is one and it is damaged
bool LoadPayloadFrom(const fs::path& path, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    in.seekg(0, std::ios::end);
    uint64_t end = uint64_t(std::max<std::streamoff>(in.tellg(), 0));
    char footer[kFooterSize];
    if (!in || end < kFooterSize) return true;
    in.seekg(std::streamoff(end - kFooterSize));
    in.read(footer, kFooterSize);
    if (!in || std::memcmp(footer, kMagic, kMagicSize) != 0) return true;
    uint64_t size = std::strtoull(std::string(footer + kMagicSize, 16).c_str(), nullptr, 10);
    if (size == 0 || size > end - kFooterSize) {
        error = "the kit inside Setup is damaged";
        return false;
    }
    g_kit_zip.resize(size);
    in.seekg(std::streamoff(end - kFooterSize - size));
    in.read(reinterpret_cast<char*>(g_kit_zip.data()), std::streamsize(size));
    if (!in) {
        g_kit_zip.clear();
        error = "cannot read the kit inside Setup";
        return false;
    }
    char stamp[64];
    unsigned long crc = static_cast<unsigned long>(mz_crc32(MZ_CRC32_INIT, g_kit_zip.data(), g_kit_zip.size()));
    std::snprintf(stamp, sizeof(stamp), "%08lx %llu", crc, static_cast<unsigned long long>(size));
    g_kit_stamp = stamp;
    return true;
}

bool LoadPayload(std::string& error) {
    if (!LoadPayloadFrom(ExePath(), error) || !g_kit_zip.empty()) return error.empty();
#ifdef __APPLE__
    // macOS: a signed executable is left as it was linked, so the kit is its own file beside it: kit.payload (the
    // zip and its footer, as the other systems append), in the same folder or in the bundle's Resources
    for (const fs::path& dir : {ExeDir(), ExeDir() / ".." / "Resources"}) {
        std::error_code ec;
        if (fs::is_regular_file(dir / "kit.payload", ec)) return LoadPayloadFrom(dir / "kit.payload", error);
    }
#endif
    return true;
}

const char* const kNoKit = "this Setup has no kit inside (tools/package.cmake makes one that does)";

// a file of the kit, read from the zip in Setup
bool KitFile(const std::string& name, std::string& out, std::string& error) {
    mz_zip_archive z{};
    if (g_kit_zip.empty() || !mz_zip_reader_init_mem(&z, g_kit_zip.data(), g_kit_zip.size(), 0)) {
        error = kNoKit;
        return false;
    }
    size_t n = 0;
    void* data = mz_zip_reader_extract_file_to_heap(&z, name.c_str(), &n, 0);
    mz_zip_reader_end(&z);
    if (!data) {
        error = "the kit inside Setup has no " + name;
        return false;
    }
    out.assign(static_cast<const char*>(data), n);
    mz_free(data);
    return true;
}

// a toml of the kit
bool ParseToml(const std::string& name, toml::table& t, std::string& error) {
    std::string text;
    if (!KitFile(name, text, error)) return false;
    try {
        t = toml::parse(text, name);
    } catch (const toml::parse_error& e) {
        error = name + ": " + std::string(e.description());
        return false;
    }
    return true;
}

// the kit for a target: the system Setup runs on, or Android. The compiler is this host's either way. kit_dir is where
// its files are unpacked
bool LoadKit(const fs::path& kit_dir, bool android, Kit& k, std::string& error) {
    std::string target = android ? "android" : kHost;
    toml::table t, o, host;
    if (!ParseToml("kit.toml", t, error) || !ParseToml(std::string(kHost) + ".toml", host, error) ||
        !ParseToml(target + ".toml", o, error))
        return false;
    k.target = target;
    k.title = t["title"].value_or(std::string("the game"));
    k.exe = t["exe"].value_or(std::string());
    k.xbe = t["xbe"].value_or(std::string());
    k.sha1 = t["sha1"].value_or(std::string());
    k.also_sha1 = Strings(t["also_sha1"], kit_dir);
    k.config = kit_dir / t["config"].value_or(std::string());
    k.xdk = kit_dir / t["xdk"].value_or(std::string());
    k.recomp = kit_dir / t["recomp"].value_or(std::string());
    k.toolchain = kit_dir / "toolchain" / (std::string(kHost) + "-" + kHost);
    k.cxx = k.toolchain / host["cxx"].value_or(std::string());
    for (auto& s : Strings(t["include"], kit_dir)) k.include.push_back(kit_dir / s);
    k.driver = Strings(o["driver"], kit_dir);
    k.cxxflags = Strings(o["cxxflags"], kit_dir);
    k.ldflags = Strings(o["ldflags"], kit_dir);
    for (auto& s : Strings(o["libs"], kit_dir))
        k.libs.push_back(s.rfind("-", 0) == 0 || s.find('/') == std::string::npos ? s : (kit_dir / s).generic_string());
    for (auto& s : Strings(o["files"], kit_dir)) k.files.push_back(kit_dir / s);
    if (auto s = o["host"].value<std::string>()) k.host = (kit_dir / *s).generic_string();
    if (auto s = o["host_debug"].value<std::string>()) k.host_debug = (kit_dir / *s).generic_string();
    if (android) {
        k.sysroot = kit_dir / o["sysroot"].value_or(std::string("sysroot"));
        k.api = o["api"].value_or(0);
        k.base_apk = kit_dir / "apk" / "base.apk";
        k.quest_apk = kit_dir / "apk" / "quest.apk";
        if (!k.api) {
            error = "android.toml: api must be set";
            return false;
        }
    }
    if (k.exe.empty() || k.xbe.empty() || k.sha1.size() != 40) {
        error = "exe, xbe and sha1 must be set";
        return false;
    }
#ifdef _WIN32
    k.recomp += ".exe";
    k.cxx += ".exe";
#endif
    return true;
}

std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}

bool ReadFile(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

bool WriteFile(const fs::path& p, const void* data, size_t n) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    return f.write(static_cast<const char*>(data), std::streamsize(n)) && f.flush();
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return char(std::tolower(uint8_t(c))); });
    return s;
}

// where a player's copy is: what it is made of decides how Setup gets the game's files into assets
enum class Kind { Missing, Files, Iso, Package };
struct Source {
    Kind kind = Kind::Missing;
    fs::path path;                  // Files: the folder with the xbe; Iso: the image; Package: what Unpack is given
    std::vector<uint8_t> xbe;       // Files and Iso: the xbe, checked
    std::vector<std::string> other;  // releases found that the kit was not made for
};

bool MatchXbe(std::vector<uint8_t>& data, const Kit& k, const fs::path& where, Source& s) {
    std::string sha = Sha1(data);
    if (sha != k.sha1 && std::find(k.also_sha1.begin(), k.also_sha1.end(), sha) == k.also_sha1.end()) {
        s.other.push_back(where.string() + " (sha1 " + sha + ")");
        return false;
    }
    s.xbe = std::move(data);
    return true;
}

bool TryFiles(const fs::path& dir, const Kit& k, Source& s) {
    std::vector<uint8_t> data;
    if (!ReadFile(dir / k.xbe, data) || !MatchXbe(data, k, dir / k.xbe, s)) return false;
    s.kind = Kind::Files;
    s.path = dir;
    return true;
}

bool TryIso(const fs::path& iso, const Kit& k, Source& s) {
    kernel::Disc disc;
    std::vector<uint8_t> data;
    std::string error;
    if (!disc.Open(iso, error)) {
        s.other.push_back(iso.string() + ": " + error);
        return false;
    }
    if (!disc.Load(k.xbe, data)) {
        s.other.push_back(iso.string() + " has no " + k.xbe);
        return false;
    }
    if (!MatchXbe(data, k, iso, s)) return false;
    s.kind = Kind::Iso;
    s.path = iso;
    return true;
}

// what `given` is: a disc image, the xbe or a folder with it, a package (DefaultPackage, its .data folder, or the folder
// holding both), or a folder holding one of these (the files before images before a package, as the game looks)
Source Resolve(const fs::path& given, const Kit& k) {
    Source s;
    std::error_code ec;
    auto is_package = [&](const fs::path& dir) { return store::HasPackage(dir); };
    if (fs::is_regular_file(given, ec)) {
        std::string name = Lower(given.filename().string()), ext = Lower(given.extension().string());
        if (ext == ".iso") TryIso(given, k, s);
        else if (name == Lower(k.xbe)) TryFiles(given.parent_path(), k, s);
        else if (name == "defaultpackage" && is_package(given.parent_path())) s.kind = Kind::Package, s.path = given;
        return s;
    }
    if (!fs::is_directory(given, ec)) return s;
    if (TryFiles(given, k, s)) return s;
    std::vector<fs::path> isos;
    for (auto& e : fs::directory_iterator(given, ec))
        if (Lower(e.path().extension().string()) == ".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
    std::sort(isos.begin(), isos.end());
    for (auto& iso : isos)
        if (TryIso(iso, k, s)) return s;
    if (is_package(given)) s.kind = Kind::Package, s.path = given;
    else if (Lower(given.extension().string()) == ".data" && is_package(given.parent_path()))
        s.kind = Kind::Package, s.path = given.parent_path();
    return s;
}

// the same file or folder, by what is on disk
bool Same(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec);
}

// one file into place: a hard link when the disks are the same (no second 5 GB), else a copy
bool Place(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (Same(from, to)) return true;
    fs::create_directories(to.parent_path(), ec);
    fs::remove(to, ec);
    fs::create_hard_link(from, to, ec);
    if (!ec) return true;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (ec) Say("Cannot copy %s to %s: %s\n", from.string().c_str(), to.string().c_str(), ec.message().c_str());
    return !ec;
}

// child processes: one command each, output into a log file

#ifdef _WIN32
std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
// one argument as CommandLineToArgvW reads it back
std::wstring Quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        q.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}
using Handle = HANDLE;
#else
using Handle = pid_t;
#endif

struct Child {
    Handle h{};
    size_t job = 0;
};

bool Spawn(const fs::path& exe, const std::vector<std::string>& args, const fs::path& log, Child& c) {
#ifdef _WIN32
    std::wstring cmd = Quote(exe.wstring());
    for (auto& a : args) cmd += L" " + Quote(Wide(a));
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = si.hStdError = out;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.wstring().c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
    CloseHandle(out);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    c.h = pi.hProcess;
    return true;
#else
    std::vector<std::string> all{exe.string()};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& a : all) argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (!log.empty()) {  // without one, the child writes to the terminal
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
    }
    int r = posix_spawn(&c.h, exe.c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    return r == 0;
#endif
}

// waits for one of the children; its index and exit code
size_t WaitAny(const std::vector<Child>& kids, int& code) {
#ifdef _WIN32
    std::vector<HANDLE> hs;
    for (auto& k : kids) hs.push_back(k.h);
    DWORD r = WaitForMultipleObjects(DWORD(hs.size()), hs.data(), FALSE, INFINITE);
    size_t i = r - WAIT_OBJECT_0;
    DWORD ec = 1;
    GetExitCodeProcess(hs[i], &ec);
    CloseHandle(hs[i]);
    code = int(ec);
    return i;
#else
    for (;;) {
        for (size_t i = 0; i < kids.size(); i++) {
            int status = 0;
            if (waitpid(kids[i].h, &status, WNOHANG) == kids[i].h) {
                code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
                return i;
            }
        }
        usleep(5000);
    }
#endif
}

void ShowLog(const fs::path& log, size_t max_lines = 30) {
    std::ifstream f(log);
    std::vector<std::string> lines;
    for (std::string s; std::getline(f, s);) lines.push_back(s);
    size_t from = lines.size() > max_lines ? lines.size() - max_lines : 0;
    for (size_t i = from; i < lines.size(); i++) Say("    %s\n", lines[i].c_str());
}

// runs one command to the end
bool Run(const char* what, const fs::path& exe, const std::vector<std::string>& args, const fs::path& log) {
    Child c;
    if (!Spawn(exe, args, log, c)) {
        Say("%s: cannot start %s\n", what, exe.string().c_str());
        return false;
    }
    int code = 0;
    WaitAny({c}, code);
    if (code && log.empty()) {
        Say("%s failed (exit code %d).\n", what, code);
        return false;
    }
    if (code) {
        Say("%s failed (exit code %d). The end of %s:\n", what, code, log.string().c_str());
        ShowLog(log);
        return false;
    }
    return true;
}

// The kit's files into dir, the working folder, and the compiler into its place there. A folder that holds them already
// is left as it is, one that holds another version of the kit is cleared of the kit's own parts first (never of
// anything else, it may be a folder the player chose). from and to are the progress bar's span for it
bool UnpackKit(const fs::path& dir, const Kit& k, double from, double to) {
    if (g_kit_zip.empty()) {
        Say("%s\n", kNoKit);
        return false;
    }
    std::error_code ec;
    auto stamped = [&](const fs::path& file) {
        std::ifstream have(file);
        std::string line;
        return have && std::getline(have, line) && line == g_kit_stamp;
    };
    const fs::path tc_stamp = k.toolchain / "kit.txt";
    const bool need_kit = !stamped(dir / ".payload") || !fs::is_directory(dir / "config", ec);
    const bool need_tc = !stamped(tc_stamp) || !fs::exists(k.cxx, ec);
    if (!need_kit && !need_tc) return true;

    if (need_kit && fs::exists(dir / ".payload", ec)) {
        for (const char* d : kKitDirs) fs::remove_all(dir / d, ec);
        for (const char* f : kKitTomls) fs::remove(dir / f, ec);
    }
    const fs::path fresh = k.toolchain.string() + ".new";
    fs::remove_all(fresh, ec);
    fs::create_directories(dir, ec);
    Say("Unpacking the tools needed to build the game...\n");

    mz_zip_archive z{};
    if (!mz_zip_reader_init_mem(&z, g_kit_zip.data(), g_kit_zip.size(), 0)) {
        Say("Cannot read the kit inside Setup.\n");
        return false;
    }
    // the archives this folder lacks, the bar shared between them by their size
    std::vector<const char*> wanted;
    if (need_kit) wanted.push_back(kKitArchive);
    if (need_tc) wanted.push_back(kToolchainArchive);
    uint64_t total = 0, read = 0;
    for (const char* name : wanted) {
        int i = mz_zip_reader_locate_file(&z, name, nullptr, 0);
        mz_zip_archive_file_stat st;
        if (i >= 0 && mz_zip_reader_file_stat(&z, mz_uint(i), &st)) total += st.m_uncomp_size;
    }
    bool ok = true;
    std::string error;
    for (const char* name : wanted) {
        size_t size = 0;
        void* archive = mz_zip_reader_extract_file_to_heap(&z, name, &size, 0);
        if (!archive) {
            error = "the kit inside Setup has no " + std::string(name);
            ok = false;
        } else {
            // the compiler's files are below one folder, named as its release was: its place here is fresh
            const bool tc = name == kToolchainArchive;
            auto dest = [&](const std::string& file) -> fs::path {
                return tc ? fresh / file.substr(file.find('/') + 1) : dir / file;
            };
            ok = UnpackTarXz(static_cast<const uint8_t*>(archive), size, dest, [&](double fraction) {
                Progress(from + (to - from) * (double(read) + fraction * double(size)) / double(total));
                return !g_cancel;
            }, error);
            read += size;
            mz_free(archive);
        }
        if (!ok) break;
    }
    mz_zip_reader_end(&z);
    if (!ok) {
        if (!error.empty()) Say("Could not unpack the tools into %s: %s\n", dir.string().c_str(), error.c_str());
        fs::remove_all(fresh, ec);
        return false;
    }
    if (need_kit) std::ofstream(dir / ".payload") << g_kit_stamp << "\n";
    if (need_tc) {
        std::ofstream(fresh / "kit.txt") << g_kit_stamp << "\n";
        fs::remove_all(k.toolchain, ec);
        fs::rename(fresh, k.toolchain, ec);
        if (ec || !fs::exists(k.cxx, ec)) {
            Say("Could not unpack the tools into %s\n", k.toolchain.string().c_str());
            fs::remove_all(fresh, ec);
            return false;
        }
    }
    return true;
}

// the game's files in `assets` below the game folder, from wherever the source has them
bool Stage(const setup::Options& opt, const Kit& k, Source& src, fs::path& assets_out) {
    fs::path assets = opt.game_dir / "assets";
    assets_out = assets;
    std::error_code ec;
    fs::create_directories(assets, ec);
    switch (src.kind) {
        case Kind::Package: {
            Say("Unpacking the game's package into %s ...\n", assets.string().c_str());
            std::string error;
            if (!store::Unpack(src.path, assets, Say, error)) {
                Say("\nCould not unpack %s: %s\n", src.path.string().c_str(), error.c_str());
                return false;
            }
            Say("\n");
            std::vector<uint8_t> data;
            Source after;
            if (!ReadFile(assets / k.xbe, data) || !MatchXbe(data, k, assets / k.xbe, after)) {
                Say("This package is a different version of the game than this Setup supports.\n");
                if (after.other.empty()) Say("  There is no %s in it.\n", k.xbe.c_str());
                for (auto& o : after.other) Say("  %s, and this Setup is for sha1 %s\n", o.c_str(), k.sha1.c_str());
                return false;
            }
            src.xbe = std::move(after.xbe);
            return true;
        }
        case Kind::Iso: {
            fs::path to = assets / src.path.filename();
            if (!Same(src.path, to)) Say("Copying the disc image into %s ...\n", assets.string().c_str());
            return Place(src.path, to);
        }
        case Kind::Files: {
            if (Same(src.path, assets)) return true;
            Say("Copying the game's files into %s ...\n", assets.string().c_str());
            size_t n = 0;
            for (auto it = fs::recursive_directory_iterator(src.path, ec); !ec && it != fs::recursive_directory_iterator();
                 it.increment(ec)) {
                if (!it->is_regular_file(ec)) continue;
                if (!Place(it->path(), assets / it->path().lexically_relative(src.path))) return false;
                if (++n % 50 == 0) Say("\r  %zu files", n);
            }
            Say("\r  %zu files\n", n);
            return !ec;
        }
        default:
            return false;
    }
}

// the headset's game file out of the player's copy: a disc image is the file itself (linked, or copied); the extracted
// files, or the package unpacked beside, are made into a disc image
bool MakeObb(const Source& src, const fs::path& work, const fs::path& obb, std::string& error) {
    std::error_code ec;
    fs::create_directories(obb.parent_path(), ec);
    auto progress = [last = -1](uint64_t done, uint64_t total) mutable {
        const int pct = total ? int(done * 100 / total) : 100;
        if (pct != last) Say("\r  %d%%", last = pct);
    };
    if (src.kind == Kind::Iso) {
        Say("Making the headset's game file from the disc image ...\n");
        if (!Place(src.path, obb)) {
            error = "Could not make " + obb.string();
            return false;
        }
        return true;
    }
    fs::path files = src.path;
    fs::path staging;
    if (src.kind == Kind::Package) {
        staging = work / "obb-files";
        fs::remove_all(staging, ec);
        Say("Unpacking the game's package for the headset's game file ...\n");
        if (!store::Unpack(src.path, staging, Say, error)) return false;
        Say("\n");
        files = staging;
    }
    Say("Making the headset's game file from the game's files (about 5 GB) ...\n");
    bool ok = setup::WriteXiso(files, obb, progress, error);
    Say("\n");
    if (!staging.empty()) fs::remove_all(staging, ec);
    return ok;
}

// the vertex programs on the player's copy, beside the game (gpu/disc_programs.h): the game makes the shaders its
// records name before it needs them. Without the file the game finds them itself, once
void FindDiscPrograms(const Source& src, const fs::path& assets, const fs::path& game_dir) {
    namespace dp = gpu::disc_programs;
    Say("Finding the game's vertex programs ...\n");
    kernel::Disc disc;
    std::vector<dp::File> files;
    std::string error;
    if (src.kind != Kind::Iso) files = dp::FolderFiles(assets);
    else if (disc.Open(assets / src.path.filename(), error)) files = dp::DiscFiles(disc);
    std::vector<dp::Program> programs = dp::Scan(files);
    if (!programs.empty() && dp::Write(game_dir / dp::kFileName, programs)) Say("  %zu found\n", programs.size());
    else Say("  none found; the game looks for them itself on its first run\n");
}

#if !defined(_WIN32) && !defined(__APPLE__)
// Trebuchet MS Bold out of the kit's trebuc32.exe (Microsoft's installer of it, a CAB inside, which Setup carries
// whole) into the file font
bool ExtractFont(const fs::path& trebuc, const fs::path& font) {
    // libmspack keeps the names' pointers while the cabinet is open
    const std::string exe = (trebuc / "trebuc32.exe").string(), to = font.string();
    bool ok = false;
    if (mscab_decompressor* cab = mspack_create_cab_decompressor(nullptr)) {
        if (mscabd_cabinet* found = cab->search(cab, exe.c_str())) {
            for (mscabd_file* f = found->files; f && !ok; f = f->next)
                if (strcasecmp(f->filename, "Trebucbd.ttf") == 0) ok = cab->extract(cab, f, to.c_str()) == MSPACK_ERR_OK;
            cab->close(cab, found);
        }
        mspack_destroy_cab_decompressor(cab);
    }
    return ok;
}

// the game's text font on Linux, into fonts/ beside the game. Without it the game draws its own font
void InstallFont(const fs::path& kit_dir, const fs::path& game_dir) {
    std::error_code ec;
    const fs::path from = kit_dir / "trebuc", to = game_dir / "fonts";
    if (!fs::exists(from / "trebuc32.exe", ec)) return;
    fs::create_directories(to, ec);
    const fs::path font = to / "Trebucbd.ttf";
    if (!ExtractFont(from, font)) {
        fs::remove(font, ec);  // not half written
        Say("  (could not install the Trebuchet MS font; the game uses its own)\n");
    }
}
#endif

// the same font for the APK's assets. Windows and macOS have it: the system's copy. Linux takes it out of the kit's
// installer.
// Without it the app draws its own font
std::vector<apk::Extra> ApkFont([[maybe_unused]] const fs::path& kit_dir, [[maybe_unused]] const fs::path& work) {
    auto read = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), {});
    };
#if defined(_WIN32) || defined(__APPLE__)
#ifdef _WIN32
    const char* windir = std::getenv("WINDIR");
    const fs::path system = fs::path(windir && *windir ? windir : "C:\\Windows") / "Fonts" / "trebucbd.ttf";
#else
    const fs::path system = "/System/Library/Fonts/Supplemental/Trebuchet MS Bold.ttf";
#endif
    std::vector<uint8_t> ttf = read(system);
    if (ttf.empty()) {
        Say("  (this computer has no Trebuchet MS font; the game uses its own)\n");
        return {};
    }
    return {{"assets/fonts/Trebucbd.ttf", std::move(ttf)}};
#else
    std::error_code ec;
    const fs::path from = kit_dir / "trebuc", font = work / "Trebucbd.ttf";
    if (!fs::exists(from / "trebuc32.exe", ec)) return {};
    bool ok = ExtractFont(from, font);
    std::vector<uint8_t> ttf = ok ? read(font) : std::vector<uint8_t>();
    fs::remove(font, ec);
    if (ttf.empty()) {
        Say("  (could not take the Trebuchet MS font out of its installer; the game uses its own)\n");
        return {};
    }
    return {{"assets/fonts/Trebucbd.ttf", std::move(ttf)}};
#endif
}

// Zig takes where Android's C library is from a file: the kit's sysroot, the API level's link stubs
bool WriteLibc(const fs::path& file, const Kit& k) {
    std::string inc = (k.sysroot / "usr" / "include").generic_string();
    std::string crt = (k.sysroot / "usr" / "lib" / "aarch64-linux-android" / std::to_string(k.api)).generic_string();
    std::string text = "include_dir=" + inc + "\nsys_include_dir=" + inc + "/aarch64-linux-android\ncrt_dir=" + crt +
                       "\nmsvc_lib_dir=\nkernel32_lib_dir=\ncc_dir=" + crt + "\ndarwin_sdk_dir=\n";
    return WriteFile(file, text.data(), text.size());
}

// the user's settings folder: %APPDATA% or $XDG_CONFIG_HOME (~/.config), each with LiveAndRecompiled, as the game has it
fs::path SettingsDir(const fs::path& fallback) {
#ifdef _WIN32
    if (const wchar_t* a = _wgetenv(L"APPDATA"); a && *a) return fs::path(a) / "LiveAndRecompiled";
#elif defined(__APPLE__)
    if (const char* h = std::getenv("HOME"); h && *h)
        return fs::path(h) / "Library" / "Application Support" / "LiveAndRecompiled";
#else
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x == '/') return fs::path(x) / "LiveAndRecompiled";
    if (const char* h = std::getenv("HOME"); h && *h) return fs::path(h) / ".config" / "LiveAndRecompiled";
#endif
    return fallback;
}

// the player's way to the game (shortcut.h); the game is made all the same without it
void AddShortcut(const fs::path& game) {
    std::error_code ec;
    fs::path made;
    std::string error;
    if (shortcut::Add(fs::absolute(game, ec), made, error)) Say("Added a shortcut to the game: %s\n", made.string().c_str());
    else Say("  (could not add a shortcut: %s)\n", error.c_str());
}

// double-clicked: the console would close before the player reads it
void Pause() {
#ifdef _WIN32
    DWORD ids[2];
    if (GetConsoleProcessList(ids, 2) > 1) return;
    std::printf("\nPress Enter to close.");
    std::fflush(stdout);
    std::getchar();
#endif
}

bool SayCancelled() {
    if (!g_cancel) return false;
    Say("\nCancelled.\n");
    return true;
}

}  // namespace

namespace setup {

void SetSink(void (*sink)(const char*)) { g_sink = sink; }
void SetProgress(void (*progress)(double)) { g_progress = progress; }
void Cancel() { g_cancel = true; }
bool Cancelled() { return g_cancel; }

KitInfo ReadKit() {
    KitInfo info;
    toml::table t, o;
    if (!ParseToml("kit.toml", t, info.error)) return info;
    info.title = t["title"].value_or(std::string("the game"));
    std::string ignored;
    toml::table android;
    info.android = ParseToml("android.toml", android, ignored);
    KitFile("licenses.txt", info.licenses, ignored);
    std::erase(info.licenses, '\r');  // a release packaged on Windows
    info.game = t["exe"].value_or(std::string());
    if (std::string(kHost) == "windows" && !info.game.empty()) info.game += ".exe";
    ParseToml(std::string(kHost) + ".toml", o, info.error);
    return info;
}

// beside the game Setup made: the kit it came from (the checksum of the kit inside Setup) and which host it linked
const char kStampName[] = ".setup";
std::string BuildStamp(bool debug_features) {
    return g_kit_stamp + "\n" + (debug_features ? "debug features" : "no debug features") + "\n";
}

fs::path BuiltGame(const Options& opt) {
    Kit k;
    std::string error;
    fs::path work = opt.work.empty() ? TempWork("setup", opt.root / "work") : opt.work;
    if (!LoadKit(work, false, k, error)) return {};
    fs::path game_dir = opt.game_dir.empty() ? opt.root / "game" : opt.game_dir, game = game_dir / k.Game();
    std::error_code ec;
    std::ifstream f(game_dir / kStampName, std::ios::binary);
    std::string have((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (!f || !fs::is_regular_file(game, ec) || have != BuildStamp(opt.debug_features)) return {};
    return game;
}

// stereo: one of kStereo's keys, or empty
int Launch(const fs::path& game, const std::string& stereo) {
    std::fflush(stdout);
#ifdef _WIN32
    std::wstring cmd = L"\"" + game.wstring() + L"\"";
    if (!stereo.empty()) cmd += L" --stereo " + std::wstring(stereo.begin(), stereo.end());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(game.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, game.parent_path().c_str(), &si,
                        &pi)) {
        Say("Could not start %s (error %lu).\n", game.string().c_str(), GetLastError());
        return 1;
    }
    CloseHandle(pi.hThread);
    // a console only Setup has (started by a launcher, not from a terminal) goes, so only the game shows
    DWORD ids[2];
    if (GetConsoleProcessList(ids, 2) <= 1) FreeConsole();
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return int(code);
#else
    std::string path = game.string();
    if (chdir(game.parent_path().c_str()) == 0) {
        std::string flag = "--stereo", key = stereo;
        char* args[] = {path.data(), key.empty() ? nullptr : flag.data(), key.data(), nullptr};
        execv(path.c_str(), args);
    }
    Say("Could not start %s: %s\n", path.c_str(), std::strerror(errno));
    return 1;
#endif
}

Options Defaults(const fs::path& root) {
    Options o;
    o.root = root;
    o.jobs = std::max(1u, std::thread::hardware_concurrency());
    o.game_dir = root / "game";
    o.out_dir = root / "android";
    o.work = TempWork("setup", root / "work");
    return o;
}

// where the Microsoft Store puts the game, on whichever drive it was installed to; empty when it isn't there
fs::path FindStoreInstall() {
#ifdef _WIN32
    std::error_code ec;
    for (char drive = 'C'; drive <= 'Z'; drive++) {
        fs::path dir = fs::path(std::string(1, drive) + ":\\") / "XboxGames" / "Conker- Live and Reloaded" / "Content" / "Game";
        if (store::HasPackage(dir) || fs::is_regular_file(dir / "default.xbe", ec)) return dir;
    }
#endif
    return {};
}

Existing FindExisting(const Options& opt) {
    Existing e;
    Kit k;
    std::string error;
    if (opt.game_dir.empty() || !LoadKit(opt.work, false, k, error)) return e;
    std::error_code ec;
    e.game = fs::is_regular_file(opt.game_dir / k.Game(), ec);
    std::ifstream f(opt.game_dir / kStampName, std::ios::binary);
    std::string stamp;
    e.current = e.game && std::getline(f, stamp) && stamp == g_kit_stamp;
    fs::path assets = opt.game_dir / "assets";
    if (fs::is_directory(assets, ec) && Resolve(assets, k).kind != Kind::Missing) e.source = assets;
    return e;
}

Probe CheckSource(const Options& opt) {
    Probe p;
    Kit k;
    std::string error;
    if (!LoadKit(opt.work, opt.android, k, error)) {
        p.text = error;
        return p;
    }
    std::error_code ec;
    if (opt.source.empty()) {
        p.text = "Pick your copy of the game.";
        return p;
    }
    if (!fs::exists(opt.source, ec)) {
        p.text = "Nothing found there.";
        return p;
    }
    Source s = Resolve(opt.source, k);
    switch (s.kind) {
        case Kind::Files: p.text = "Found the game's files. This is the right version."; break;
        case Kind::Iso: p.text = "Found a disc image. This is the right version."; break;
        case Kind::Package: {
            if (!opt.android) {
                p.text = "Found the digital release. Setup will unpack it, which needs about 5 GB of free space.";
                break;
            }
            // only default.xbe is read for Android, so its version can be told now
            std::vector<uint8_t> data;
            if (!store::LoadFile(s.path, k.xbe, data, error) || !MatchXbe(data, k, s.path, s)) {
                p.text = "This package is not a version of the game this Setup supports.";
                return p;
            }
            p.text = "Found the digital release. This is the right version.";
            break;
        }
        default:
            if (s.other.empty()) p.text = "This isn't the game. Choose the DefaultPackage file, a disc image (.iso) or the folder with " + k.xbe + " in it.";
            else p.text = "This is a different version of the game than this Setup supports (" + s.other[0] + ").";
            return p;
    }
    p.ok = true;
    return p;
}

bool Build(const Options& opt) {
    g_cancel = false;
    g_done = 0;
    Progress(0);
    auto start = std::chrono::steady_clock::now();
    const fs::path& root = opt.root;
    const bool android = opt.android;
    const int steps = android ? 4 : 3;
    unsigned jobs = opt.jobs;
#ifdef _WIN32
    jobs = std::min(jobs, unsigned(MAXIMUM_WAIT_OBJECTS));
#endif
    std::error_code ec;
    auto fail = [&]() {
        Say(android ? "\nThe APK could not be built.\n" : "\nSetup could not finish.\n");
        return false;
    };

    // the working folder holds the kit, the compiler and, while building, the generated code and objects
    fs::path work = opt.work.empty() ? TempWork("setup", root / "work") : opt.work;
    Kit k;
    std::string error;
    if (!LoadKit(work, android, k, error)) {
        Say("%s\n", error.c_str());
        return fail();
    }
    if (opt.quest && !fs::exists(k.quest_apk, ec)) {
        Say("This Setup has no app for a Meta Quest headset.\n");
        return fail();
    }
    fs::path game_dir = opt.game_dir.empty() ? root / "game" : opt.game_dir;
    fs::path out_dir = opt.out_dir.empty() ? root / "android" : opt.out_dir;
    fs::create_directories(android ? out_dir : game_dir, ec);
    // Zig's caches: the C++ library it builds for the target once beside the unpacked compiler
    SetEnv("ZIG_GLOBAL_CACHE_DIR", k.toolchain / "cache");
    SetEnv("ZIG_LOCAL_CACHE_DIR", work / "zig-cache");
    // the window builds one target after another in one process
#ifdef _WIN32
    SetEnvironmentVariableW(L"ZIG_LIBC", nullptr);
#else
    unsetenv("ZIG_LIBC");
#endif
    if (android) Say("Building %s for %s. This takes a few minutes.\n\n", k.title.c_str(), opt.quest ? "Meta Quest" : "Android");
    else
        Say("Recompiling %s for %s. This takes a few minutes and only needs doing once.\n\n", k.title.c_str(),
            k.target == "windows" ? "Windows" : k.target == "macos" ? "macOS" : "Linux");

    // 1. the game
    Source src = Resolve(opt.source, k);
    if (src.kind == Kind::Missing) {
        if (opt.source.empty()) {
            Say("Say where your copy of the game is with --source: the DefaultPackage file, a disc image (.iso) or the "
                "folder with %s in it.\n", k.xbe.c_str());
        } else if (src.other.empty()) {
            Say("There is no game at %s. Choose the DefaultPackage file, a disc image (.iso) or the folder with %s in "
                "it.\n", opt.source.string().c_str(), k.xbe.c_str());
        } else {
            Say("This Setup works with one version of %s, and your copy is a different one. What it found:\n",
                k.title.c_str());
            for (auto& o : src.other) Say("  %s\n", o.c_str());
        }
        return fail();
    }
    Say("Using your game at: %s\n", src.path.string().c_str());
    Progress(0.02);
    if (!android) {
        Options staged = opt;
        staged.game_dir = game_dir;
        fs::path assets;
        if (!Stage(staged, k, src, assets)) return fail();
        Progress(0.10);
        if (SayCancelled()) return false;
        FindDiscPrograms(src, assets, game_dir);
    } else if (src.kind == Kind::Package) {
        std::vector<uint8_t> data;
        Source found;
        if (!store::LoadFile(src.path, k.xbe, data, error) || !MatchXbe(data, k, src.path, found)) {
            Say("Could not read a supported %s from the package %s\n", k.xbe.c_str(), src.path.string().c_str());
            for (auto& o : found.other) Say("  %s\n", o.c_str());
            return fail();
        }
        src.xbe = std::move(found.xbe);
    }
    Progress(0.12);
    if (SayCancelled()) return false;
    if (!UnpackKit(work, k, 0.12, 0.25)) {
        if (SayCancelled()) return false;
        return fail();
    }
    Progress(0.25);
    if (SayCancelled()) return false;

    // the work folder's own parts only: it may be a folder the player chose
    fs::path gen = work / "generated", obj = work / "obj", logs = work / "logs", so = work / "libmain.so";
    auto clear = [&]() {
        for (const char* d : {"generated", "obj", "logs", "zig-cache"}) fs::remove_all(work / d, ec);
        for (const fs::path& f : {work / "link.rsp", work / "libc.txt", so, work / k.xbe}) fs::remove(f, ec);
        fs::remove(work, ec);  // only when it is empty now
    };
    clear();
    // what a finished (or cancelled) install leaves in the work folder, as the player chose: the unpacked kit and the
    // generated code with it; the compiler always goes
    auto finish = [&]() {
        if (!opt.keep) {
            clear();
            for (const char* d : kKitDirs) fs::remove_all(work / d, ec);
            for (const char* f : kKitTomls) fs::remove(work / f, ec);
        }
        fs::remove_all(work / "toolchain", ec);
        fs::remove(work, ec);  // only when it is empty now
    };
    fs::create_directories(gen, ec);
    fs::create_directories(obj, ec);
    fs::create_directories(logs, ec);
    if (ec) {
        Say("Could not create the folder %s: %s\n", work.string().c_str(), ec.message().c_str());
        return fail();
    }
    fs::path xbe_path = work / k.xbe;
    if (!WriteFile(xbe_path, src.xbe.data(), src.xbe.size())) {
        Say("Could not write %s\n", xbe_path.string().c_str());
        return fail();
    }

    if (android) {
        if (!WriteLibc(work / "libc.txt", k)) {
            Say("Could not write into %s\n", work.string().c_str());
            return fail();
        }
        SetEnv("ZIG_LIBC", work / "libc.txt");
    }

    // 2. recompile
    Say("Step 1 of %d: converting the game's code ...\n", steps);
    if (!Run("Recompiling", k.recomp,
             {k.config.string(), xbe_path.string(), gen.string(), "--xdk", k.xdk.string()}, logs / "recompile.log"))
        return fail();
    // the host library was built against these addresses; another set would call the wrong functions
    std::vector<uint8_t> made, expected;
    for (auto& inc : k.include)
        if (ReadFile(inc / "image_symbols.h", expected)) break;
    if (!ReadFile(gen / "image_symbols.h", made) || made != expected) {
        Say("The converted code does not match what this Setup expects. Delete the working folder and run Setup again.\n");
        return fail();
    }

    // 3. compile, every file on its own
    std::vector<fs::path> sources;
    for (auto& e : fs::directory_iterator(gen, ec))
        if (e.path().extension() == ".cpp") sources.push_back(e.path());
    std::sort(sources.begin(), sources.end(), [](const fs::path& a, const fs::path& b) {
        return fs::file_size(a) > fs::file_size(b);  // the big ones first, so the last to finish is short
    });
    Progress(0.30);
    Say("Step 2 of %d: building the game%s (%zu parts) ...\n", steps, android ? (opt.quest ? " for Meta Quest" : " for Android") : "", sources.size());
    std::vector<std::string> base = k.cxxflags;
    for (auto& inc : k.include) base.push_back("-I" + inc.generic_string());
    base.push_back("-I" + gen.generic_string());
    std::vector<Child> running;
    std::vector<fs::path> objects(sources.size());
    size_t next = 0, done = 0;
    bool failed = false;
    while (done < sources.size() && !(failed && running.empty())) {
        if (g_cancel) failed = true;
        while (!failed && next < sources.size() && running.size() < jobs) {
            size_t i = next++;
            objects[i] = obj / (sources[i].stem().string() + ".o");
            std::vector<std::string> args = k.driver;
            args.insert(args.end(), base.begin(), base.end());
            args.insert(args.end(), {"-c", sources[i].generic_string(), "-o", objects[i].generic_string()});
            Child c;
            c.job = i;
            if (!Spawn(k.cxx, args, logs / (sources[i].stem().string() + ".log"), c)) {
                Say("Could not start the build tools at %s\n", k.cxx.string().c_str());
                failed = true;
                break;
            }
            running.push_back(c);
        }
        if (running.empty()) break;
        int code = 0;
        size_t r = WaitAny(running, code);
        size_t job = running[r].job;
        running.erase(running.begin() + std::ptrdiff_t(r));
        done++;
        if (code) {
            if (!failed) {
                Say("Building %s failed:\n", sources[job].filename().string().c_str());
                ShowLog(logs / (sources[job].stem().string() + ".log"));
            }
            failed = true;
            continue;
        }
        Say("\r  %zu / %zu", done, sources.size());
        Progress(0.30 + 0.65 * double(done) / double(sources.size()));
    }
    Say("\n");
    if (g_cancel) {
        SayCancelled();
        finish();
        return false;
    }
    if (failed) return fail();

    // 4. link, in the game folder (Android: libmain.so, in the work folder); a response file keeps the command line short
    if (opt.debug_features && (k.host_debug.empty() || !fs::exists(k.host_debug, ec))) {
        Say("This Setup's kit has no host with the debug features. Build without them, or use a newer release.\n");
        return fail();
    }
    Say("Step 3 of %d: putting %s together%s ...\n", steps, android ? "libmain.so" : k.Game().c_str(),
        opt.debug_features ? " with the debug features" : "");
    if (!android) fs::create_directories(game_dir, ec);
    fs::path rsp = work / "link.rsp", out = game_dir / k.Game(), tmp = android ? so : game_dir / (k.exe + ".new");
    {
        std::ofstream f(rsp);
        auto put = [&](const std::string& s) { f << '"' << s << "\"\n"; };
        // in the order the project's own build links them (the mapping, then the partitions by number), so every player's
        // exe has the layout of the developers' and a crash address means the same in both
        auto rank = [](const fs::path& o) {
            std::string s = o.stem().string();
            size_t dot = s.rfind('.');
            return dot == std::string::npos ? -1 : std::atoi(s.c_str() + dot + 1);
        };
        std::vector<fs::path> order = objects;
        std::sort(order.begin(), order.end(), [&](const fs::path& a, const fs::path& b) { return rank(a) < rank(b); });
        for (auto& o : order) put(o.generic_string());
#ifdef __APPLE__
        // the system libraries' stubs, the kit's own (tools/macos_stubs.py): the Mac needs none of Apple's tools
        if (!android) {
            const std::string stubs = (work / "lib/macos/sdk").generic_string();
            put("-F" + stubs + "/System/Library/Frameworks");
            put("-L" + stubs + "/usr/lib");
        }
#endif
        for (auto& s : k.ldflags) put(s);
        // with the debug features, their host in place of the other
        for (auto& s : k.libs) put(opt.debug_features && s == k.host ? k.host_debug : s);
        put("-o");
        put(tmp.generic_string());
    }
    std::vector<std::string> link = k.driver;
    link.push_back("@" + rsp.generic_string());
    Progress(0.95);
    if (!Run("Linking", k.cxx, link, logs / "link.log")) return fail();

    if (android) {
        // the APK, signed unless the player does that
        Say("Step 4 of 4: making the APK%s ...\n", opt.sign ? " and signing it" : "");
        std::vector<apk::Extra> extras = ApkFont(work, work);
        apk::Key key;
        fs::path apk_path = out_dir / (opt.quest ? (opt.sign ? kQuestApkName : kUnsignedQuestApkName)
                                                 : (opt.sign ? kApkName : kUnsignedApkName));
        const fs::path& base = opt.quest ? k.quest_apk : k.base_apk;
        if (opt.sign) {
            fs::path key_path = opt.key.empty() ? SettingsDir(root) / "android-signing.toml" : opt.key;
            if (!apk::LoadKey(key_path, opt.key.empty(), key, error)) {
                Say("%s\n", error.c_str());
                return fail();
            }
        }
        if (!apk::Build(base, so, apk_path, opt.sign ? &key : nullptr, extras, error)) {
            Say("%s\n", error.c_str());
            return fail();
        }
        // the game for the headset: a disc image of it, whatever the player gave (a disc image goes as it is)
        fs::path obb_path;
        if (opt.quest && !opt.no_obb) {
            obb_path = out_dir / kObbName;
            if (!MakeObb(src, work, obb_path, error)) {
                Say("%s\n", error.c_str());
                return fail();
            }
        }
        finish();
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        Progress(1);
        if (!opt.sign)
            Say("\nThe APK is not signed: sign it with your key before installing it (the Android SDK's `apksigner sign`).\n");
        if (opt.quest) {
            Say("\nDone in %.0f seconds. The app for your Meta Quest headset is ready:\n  %s\n", secs,
                apk_path.string().c_str());
            if (!obb_path.empty())
                Say("and its game file:\n  %s\n", obb_path.string().c_str());
            Say("\nSideload it with SideQuest (developer mode on)%s\n",
                obb_path.empty() ? "."
                                 : ": install the APK, and send the game file to\n"
                                   "/sdcard/Android/obb/io.github.giacomozama.liveandrecompiled/");
            return true;
        }
        Say("\nDone in %.0f seconds. The app is ready:\n  %s\n", secs, apk_path.string().c_str());
        Say("\nInstall it on your device (copy it there and open it, or `adb install`), then copy your game (the disc image, "
            "or the folder with the extracted files or the Xbox Store package) to the device. The app asks for it the "
            "first time it starts.\n");
        return true;
    }
    // Zig puts .exe after the name it is given for a Windows program
    if (!fs::exists(tmp, ec)) {
        fs::path with_ext = tmp;
        with_ext += ".exe";
        if (fs::exists(with_ext, ec)) tmp = with_ext;
    }
    fs::rename(tmp, out, ec);
    if (ec) {
        Say("Could not replace %s (%s). Is the game still running? Close it and try again.\n", out.string().c_str(),
            ec.message().c_str());
        return fail();
    }

    if (opt.portable) {
        std::ofstream(game_dir / "portable.txt").put('\n');
    }
    // what goes beside the game; without it the game runs all the same, without what it brings (DLSS)
    for (auto& f : k.files)
        if (!Place(f, game_dir / f.filename())) Say("  (the game runs without %s)\n", f.filename().string().c_str());

#if !defined(_WIN32) && !defined(__APPLE__)
    InstallFont(work, game_dir);
#endif

    if (opt.shortcut) AddShortcut(out);

    // what the game was made from, for --launcher to tell it is current
    std::ofstream(game_dir / kStampName, std::ios::binary) << BuildStamp(opt.debug_features);

    // the generated code and objects are the title's code: only kept when asked for
    finish();
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    Progress(1);
    Say("\nDone in %.0f seconds. The game is ready:\n  %s\n", secs, out.string().c_str());
    return true;
}

}  // namespace setup

namespace {

const char kUsage[] =
    "usage: setup [--cli] [--gui] [--source GAME] [--work DIR] [--game-dir DIR] [--jobs N] [--keep] [--portable]\n"
    "             [--debug-features] [--shortcut] [--launcher] [--root DIR]\n"
    "       setup --android|--quest [--cli] [--gui] [--source GAME] [--work DIR] [--out DIR] [--key FILE] [--unsigned] [--no-obb]\n"
    "             [--jobs N] [--keep] [--debug-features] [--root DIR]\n"
    "       setup --unpack PACKAGE OUTDIR\n";

const char kOptions[] =
    "With no options Setup opens a window with the same choices (on the console when there is no display).\n"
    "\n"
    "  --cli              build on the console, without the window (the default when any option is given)\n"
    "  --gui              open the window even with other options; they fill in its choices\n"
    "  --source GAME      your copy of the game: the DefaultPackage file of the digital release, a disc image\n"
    "                     (.iso), the folder with default.xbe in it, or a folder holding one of these.\n"
    "                     Needed on the console; the window looks for the Microsoft Store install on Windows\n"
    "  --work DIR         where the kit, the compiler and, while building, the generated code go\n"
    "                     (default: a folder in the system's temporary one)\n"
    "  --game-dir DIR     where the game is made, with its files in assets/ below it (default: game, in the --root folder)\n"
    "  --jobs N           how many files to compile at once (default: the number of CPU threads)\n"
    "  --keep             leave the generated code and the unpacked kit in the work folder, for troubleshooting\n"
    "                     (default: removed when done; the compiler is always removed)\n"
    "  --portable         keep the game's settings and saves in the game folder (default: the user's folders)\n"
    "  --shortcut         add a desktop icon (Windows) or a launcher in ~/.local/share/applications (Linux,\n"
    "                     or under $XDG_DATA_HOME) for the game; on a Steam Deck, add it to Steam's library\n"
    "  --debug-features   link the game with the debug features: the XBE_* variables, the F3 to F8 keys and the\n"
    "                     settings menu's Debug tab (default: without them)\n"
    "  --launcher         start the game; when it is not built yet, or was built by another version of Setup or\n"
    "                     with other --debug-features, build it first (on the console, as --cli) and then start\n"
    "                     it. For game launchers: point one at Setup with this flag\n"
    "  --android          build the Android app (an APK) instead of the game for this computer\n"
    "  --out DIR          with --android: where the APK is written (default: android, in the --root folder)\n"
    "  --key FILE         with --android: another signing key (default: android-signing.toml in the settings folder,\n"
    "                     made with the default key when there is none)\n"
    "  --unsigned         with --android: leave the APK unsigned, to sign with apksigner\n"
    "  --quest            build the app for a Meta Quest headset (an APK, and the game as a disc image, .obb, in the\n"
    "                     output folder), to sideload with SideQuest; takes the other --android options\n"
    "  --no-obb           with --quest: make the APK only\n"
    "  --stereo OUTPUT    with --launcher, start the game in stereoscopic 3D, which it then keeps as its setting: off,\n"
    "                     sbs, sbs_full (side by side, half or full width), over_under, over_under_full, leiasr\n"
    "                     (Acer SpatialLabs, Samsung Odyssey 3D), anaglyph (red-cyan glasses). In the window, the choice it starts with\n"
    "  --root DIR         the folder the game folder is in by default\n"
#ifdef _WIN32
    "                     (default: Setup's own folder)\n"
#else
    "                     (default: ~/Games/LiveAndRecompiled)\n"
#endif
    "  --unpack PACKAGE OUTDIR\n"
    "                     only unpack the digital release's package into OUTDIR, nothing else\n"
    "  --help, -h         this text\n";

}  // namespace

int main(int argc, char** argv) {
    fs::path root = DefaultsRoot(ExeDir());
    for (int i = 1; i + 1 < argc; i++)
        if (std::strcmp(argv[i], "--root") == 0) root = fs::absolute(argv[i + 1]);
    {
        std::string error;
        if (!LoadPayload(error)) {
            std::fprintf(stderr, "setup: %s\n", error.c_str());
            return 1;
        }
    }
    setup::Options opt = setup::Defaults(root);
    bool cli = argc > 1, gui = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        bool more = i + 1 < argc;
        if (a == "--jobs" && more) opt.jobs = unsigned(std::max(1, std::atoi(argv[++i])));
        else if (a == "--keep") opt.keep = true;
        else if (a == "--portable") opt.portable = true;
        else if (a == "--debug-features") opt.debug_features = true;
        else if (a == "--shortcut") opt.shortcut = true;
        else if (a == "--launcher") opt.launcher = true;
        else if (a == "--android") opt.android = true;
        else if (a == "--unsigned") opt.sign = false;
        else if (a == "--quest") opt.android = opt.quest = true;
        else if (a == "--no-obb") opt.no_obb = true;
        else if (a == "--out" && more) opt.out_dir = fs::absolute(argv[++i]);
        else if (a == "--key" && more) opt.key = fs::absolute(argv[++i]);
        else if (a == "--stereo" && more) {
            opt.stereo = argv[++i];
            if (std::none_of(std::begin(setup::kStereo), std::end(setup::kStereo),
                             [&](const setup::Stereo& o) { return opt.stereo == o.key; })) {
                std::fprintf(stderr, "setup: --stereo takes off, sbs, sbs_full, over_under, over_under_full, leiasr or anaglyph\n");
                return 2;
            }
        }
        else if (a == "--cli") cli = true;
        else if (a == "--gui") gui = true;
        else if (a == "--unpack" && i + 2 < argc) {
            // the digital release's package into a folder, nothing else (tools/build.sh --store)
            std::string error;
            bool ok = store::Unpack(fs::absolute(argv[i + 1]), fs::absolute(argv[i + 2]), Say, error);
            if (!ok) std::fprintf(stderr, "\nsetup: %s\n", error.c_str());
            return ok ? 0 : 1;
        }
        else if (a == "--source" && more) opt.source = fs::absolute(argv[++i]);
        else if (a == "--work" && more) opt.work = fs::absolute(argv[++i]);
        else if (a == "--game-dir" && more) opt.game_dir = fs::absolute(argv[++i]);
        else if (a == "--root" && more) i++;
        else if (a == "--help" || a == "-h") {
            std::printf("Live & Recompiled Setup " XBE_VERSION "\n%s\n%s", kUsage, kOptions);
            return 0;
        } else {
            std::fprintf(stderr, "setup: unknown option, or one missing its value: %s\n%s(setup --help explains them)\n", a.c_str(), kUsage);
            return 2;
        }
    }
    if (opt.android && opt.launcher) {
        std::fprintf(stderr, "setup: --launcher starts the game on this computer, so it does not go with --android\n");
        return 2;
    }
    if (opt.launcher) {
        // on the console, whatever else was asked: the game when it is current, else built first
        fs::path game = setup::BuiltGame(opt);
        if (game.empty()) {
            if (opt.source.empty()) opt.source = setup::FindStoreInstall();
            if (!setup::Build(opt)) {
                Pause();
                return 1;
            }
            game = setup::BuiltGame(opt);
            if (game.empty()) {
                Say("The game was made, but Setup cannot find it to start it.\n");
                Pause();
                return 1;
            }
            Say("\n");
        } else {
            std::error_code ec;
            if (opt.portable && !fs::exists(game.parent_path() / "portable.txt", ec))
                std::ofstream(game.parent_path() / "portable.txt").put('\n');
            if (opt.shortcut) AddShortcut(game);
        }
        Say("Starting %s\n", game.string().c_str());
        return setup::Launch(game, opt.stereo);
    }
    if (gui || (!cli && setup::WindowAvailable())) {
#ifdef _WIN32
        DWORD ids[2];
        if (GetConsoleProcessList(ids, 2) <= 1) FreeConsole();  // double-clicked: no console behind the window
#endif
        if (opt.source.empty()) {
            opt.source = setup::FindStoreInstall();
            opt.source_found = true;
        }
        int code = setup::RunWindow(opt);
        if (code != setup::kNoWindow) return code;
    }

    bool ok = setup::Build(opt);
    Pause();
    return ok ? 0 : 1;
}
