// The game in assets: its files, or a disc image (.iso) with this executable's xbe on it. The xbe must be the one
// this executable was recompiled from; another release's would run its own data under this code.
#include <algorithm>
#include <cwctype>
#include <fstream>

#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"

extern const char kImageSha1[];  // the xbe recompiled into this executable, written by CMake
extern const char* const kImageAlsoSha1[];  // releases with its code and a different header, null-ended

namespace app {

namespace {

namespace fs = std::filesystem;

// where the game may be, in the order they are looked in: assets beside the exe and, on Android, what adb and SideQuest
// can reach (the app's own folder is out of their way): files/assets of its external storage, and its obb folder
// (/sdcard/Android/obb/<package>), where a disc image named main.<version>.<package>.obb is expected on a headset
std::vector<fs::path> FindAssets() {
    std::vector<fs::path> dirs;
    std::error_code ec;
    auto add = [&](const fs::path& dir) {
        if (fs::is_directory(dir, ec)) dirs.push_back(dir);
    };
    add(ExeDir() / "assets");
#ifdef __ANDROID__
    const fs::path external = AndroidDir(2);  // /storage/emulated/0/Android/data/<package>/files
    add(external / "assets");
    std::string obb = external.parent_path().string();
    if (const size_t at = obb.rfind("/Android/data/"); at != std::string::npos) {
        obb.replace(at, 14, "/Android/obb/");
        add(obb);
    }
#endif
    return dirs;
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

bool ReadHostFile(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

fs::path g_game_dir;

}  // namespace

const fs::path& GameDir() { return g_game_dir; }

bool FindGame(GameFiles& game) {
    const std::vector<fs::path> dirs = FindAssets();
    std::vector<fs::path> isos;
    std::error_code ec;
    for (const fs::path& dir : dirs)
        for (auto& e : fs::directory_iterator(dir, ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
            // .obb: Android's name for a file of an app's expansion, here a disc image like any other
            if ((ext == L".iso" || ext == L".obb") && e.is_regular_file(ec)) isos.push_back(e.path());
        }
    std::sort(isos.begin(), isos.end());

    // the first copy with this xbe wins, the extracted files before any image; another release is kept to offer
    GameFiles other;
    std::unique_ptr<kernel::Disc> other_disc;
    fs::path other_name;
    auto consider = [&](const fs::path& dir, const fs::path& name, std::vector<uint8_t> xbe,
                        std::unique_ptr<kernel::Disc> disc) {
        std::string sha = Sha1(xbe);
        bool match = sha == kImageSha1;
        for (const char* const* also = kImageAlsoSha1; *also; also++) match |= sha == *also;
        LOGR("Game: %s in %s, sha1 %s%s", IMAGE_XBE, name.string().c_str(), sha.c_str(), match ? "" : ", another release");
        if (match) {
            game = {dir, std::move(xbe)};
            g_game_dir = dir;
            kernel::MountDisc(std::move(disc));
            return true;
        }
        if (other_name.empty()) {
            other = {dir, std::move(xbe)};
            other_disc = std::move(disc);
            other_name = name;
        }
        return false;
    };

    std::vector<uint8_t> xbe;
    for (const fs::path& dir : dirs)
        if (ReadHostFile(dir / IMAGE_XBE, xbe) && consider(dir, dir, std::move(xbe), nullptr)) return true;
    for (const fs::path& iso : isos) {
        auto disc = std::make_unique<kernel::Disc>();
        std::string error;
        if (!disc->Open(iso, error)) {
            LOGW("game: %s: %s", iso.string().c_str(), error.c_str());
            continue;
        }
        if (!disc->Load(IMAGE_XBE, xbe)) {
            LOGW("game: %s has no %s", iso.string().c_str(), IMAGE_XBE);
            continue;
        }
        if (consider(iso.parent_path(), iso, std::move(xbe), std::move(disc))) return true;
    }

    if (other_name.empty()) {
        Alert(kGame.missing);
        return false;
    }
    std::wstring text = other_name.filename().wstring() +
                        L" is a different release of the game than this build was made from, and will most likely "
                        L"crash.\n\nStart it anyway?";
    if (!Alert(text, true)) return false;
    game = std::move(other);
    g_game_dir = game.dir;
    kernel::MountDisc(std::move(other_disc));
    return true;
}

}  // namespace app
