// xbe_unpack: the game's files into a folder, for builds without Setup (tools/build-macos.sh). From a disc image
// (.iso: a whole disc dump, or its game partition alone) with the runtime's own reader (kernel/disc.cpp), or from the
// digital release's package with Setup's unpacker (setup/store.cpp).
//
//   xbe_unpack --iso FILE OUTDIR
//   xbe_unpack --store PACKAGE OUTDIR
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "kernel/disc.h"
#include "../setup/store.h"

namespace fs = std::filesystem;

namespace {

void Say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stdout, fmt, ap);
    va_end(ap);
    std::fflush(stdout);
}

bool Extract(const kernel::Disc& disc, const kernel::Disc::Entry& dir, const fs::path& out, uint64_t& files) {
    std::error_code ec;
    fs::create_directories(out, ec);
    if (ec) {
        std::fprintf(stderr, "xbe_unpack: cannot make %s: %s\n", out.string().c_str(), ec.message().c_str());
        return false;
    }
    std::vector<uint8_t> buf(1u << 20);
    for (const auto& e : dir.children) {
        const fs::path to = out / e.name;
        if (e.dir) {
            if (!Extract(disc, e, to, files)) return false;
            continue;
        }
        std::ofstream f(to, std::ios::binary | std::ios::trunc);
        if (!f) {
            std::fprintf(stderr, "xbe_unpack: cannot write %s\n", to.string().c_str());
            return false;
        }
        for (uint64_t at = 0; at < e.size;) {
            const uint32_t want = uint32_t(std::min<uint64_t>(buf.size(), e.size - at));
            const uint32_t got = disc.Read(e, at, buf.data(), want);
            if (got != want) {
                std::fprintf(stderr, "xbe_unpack: short read in %s\n", e.name.c_str());
                return false;
            }
            f.write(reinterpret_cast<const char*>(buf.data()), got);
            at += got;
        }
        if (++files % 100 == 0) Say("  %llu files\n", static_cast<unsigned long long>(files));
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4 || (std::strcmp(argv[1], "--iso") && std::strcmp(argv[1], "--store"))) {
        std::fprintf(stderr, "usage: xbe_unpack --iso FILE OUTDIR\n       xbe_unpack --store PACKAGE OUTDIR\n");
        return 2;
    }
    const fs::path from = fs::absolute(argv[2]), out = fs::absolute(argv[3]);
    std::string error;
    if (!std::strcmp(argv[1], "--store")) {
        if (!store::Unpack(from, out, Say, error)) {
            std::fprintf(stderr, "\nxbe_unpack: %s\n", error.c_str());
            return 1;
        }
        return 0;
    }
    kernel::Disc disc;
    if (!disc.Open(from, error)) {
        std::fprintf(stderr, "xbe_unpack: %s: %s\n", from.string().c_str(), error.c_str());
        return 1;
    }
    const kernel::Disc::Entry* root = disc.Find(std::vector<std::string>{});
    uint64_t files = 0;
    if (!root || !Extract(disc, *root, out, files)) return 1;
    Say("xbe_unpack: %llu files into %s\n", static_cast<unsigned long long>(files), out.string().c_str());
    return 0;
}
