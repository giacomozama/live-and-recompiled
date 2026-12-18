#include "kit_archive.h"

#include <cstddef>
#include <cstdint>
#define XZ_USE_CRC64
extern "C" {
#include <xz.h>
}

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

// the tar's bytes, decompressed as they are asked for
struct Stream {
    xz_dec* dec;
    xz_buf in;

    // exactly n bytes into out; false when the stream ends or is damaged first
    bool Read(uint8_t* out, size_t n) {
        in.out = out;
        in.out_pos = 0;
        in.out_size = n;
        while (in.out_pos < n)
            if (xz_dec_run(dec, &in) != XZ_OK) return in.out_pos == n;
        return true;
    }
};

// a header's numbers are octal text
uint64_t Octal(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && p[i]; i++)
        if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (p[i] - '0');
    return v;
}

}  // namespace

// A reader of the tars package.cmake makes (CMake's gnutar): regular files and folders, names past 100 bytes in a
// record of their own ('L') before the file's
bool UnpackTarXz(const uint8_t* data, size_t size, const std::function<fs::path(const std::string&)>& dest,
                 const std::function<bool(double)>& step, std::string& error) {
    xz_crc32_init();
    xz_crc64_init();
    // the dictionary's limit is that of xz's largest preset
    std::unique_ptr<xz_dec, void (*)(xz_dec*)> dec(xz_dec_init(XZ_DYNALLOC, 1u << 26), xz_dec_end);
    if (!dec) {
        error = "not enough memory to unpack";
        return false;
    }
    Stream s{dec.get(), {data, 0, size, nullptr, 0, 0}};
    std::vector<uint8_t> buf(1 << 20);
    std::string long_name;
    const char* damaged = "the kit inside Setup is damaged";
    for (;;) {
        uint8_t h[512];
        if (!s.Read(h, sizeof(h))) {
            error = damaged;
            return false;
        }
        if (!h[0]) return true;  // the zeros at the end
        uint64_t left = Octal(h + 124, 12);
        uint64_t mode = Octal(h + 100, 8);
        char type = char(h[156]);
        std::string name = long_name;
        long_name.clear();
        if (name.empty()) name.assign(reinterpret_cast<char*>(h), strnlen(reinterpret_cast<char*>(h), 100));

        fs::path out;
        std::ofstream f;
        const bool file = type == '0' || type == 0;
        if (file || type == '5') {
            fs::path rel = fs::path(name).lexically_normal();
            if (!rel.is_absolute() && std::find(rel.begin(), rel.end(), "..") == rel.end()) out = dest(name);
            std::error_code ec;
            if (!file) {
                if (!out.empty()) fs::create_directories(out, ec);
                out.clear();
            } else if (!out.empty()) {
                fs::create_directories(out.parent_path(), ec);
                f.open(out, std::ios::binary | std::ios::trunc);
            }
        }
        // the contents, in whole blocks of 512
        while (left) {
            size_t n = size_t(std::min<uint64_t>(left, buf.size())), padded = (n + 511) & ~size_t(511);
            if (!s.Read(buf.data(), padded)) {
                error = damaged;
                return false;
            }
            if (type == 'L') long_name.append(reinterpret_cast<char*>(buf.data()), n);
            if (!out.empty()) f.write(reinterpret_cast<char*>(buf.data()), std::streamsize(n));
            left -= n;
            if (!step(double(s.in.in_pos) / double(size))) return false;
        }
        if (type == 'L') long_name.resize(std::strlen(long_name.c_str()));
        if (!out.empty()) {
            f.close();
            if (!f) {
                error = "cannot unpack " + out.string();
                return false;
            }
#ifndef _WIN32
            std::error_code ec;
            fs::permissions(out, mode & 0111 ? fs::perms(0755) : fs::perms(0644), ec);
#else
            (void)mode;
#endif
        }
    }
}
