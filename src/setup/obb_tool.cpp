// xbe_obb <game folder> <image>: the game's files as the disc image the headset's app reads (setup/xiso.cpp), for
// tools/build.sh --android --quest; Setup's --obb does the same from any copy of the game.
#include <chrono>
#include <cstdio>
#include <filesystem>

#include "xiso.h"

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: xbe_obb <the game's folder> <disc image to write>\n");
        return 2;
    }
    int last = -1;
    std::string error;
    const bool ok = setup::WriteXiso(std::filesystem::path(argv[1]), std::filesystem::path(argv[2]),
                                     [&](uint64_t done, uint64_t total) {
                                         const int pct = total ? int(done * 100 / total) : 100;
                                         if (pct != last) std::fprintf(stderr, "\r      %d%%", last = pct);
                                     },
                                     error);
    std::fprintf(stderr, "\n");
    if (!ok) std::fprintf(stderr, "xbe_obb: %s\n", error.c_str());
    return ok ? 0 : 1;
}
