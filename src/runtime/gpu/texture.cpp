#include "gpu/texture.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "core/log.h"
#include "kernel/kernel.h"

namespace gpu {

namespace {

const FormatInfo kUnknown{"unknown", 32, false, false, false, Host::None};

struct Entry {
    uint32_t id;
    FormatInfo info;
};

// console texture formats (XDK D3DFORMAT values) and how they reach the host
const Entry kFormats[] = {
    {0x00, {"L8", 8, true, false, false, Host::BGRA8}},
    {0x01, {"AL8", 8, true, false, false, Host::BGRA8}},
    {0x02, {"A1R5G5B5", 16, true, false, false, Host::BGRA8}},
    {0x03, {"X1R5G5B5", 16, true, false, false, Host::BGRA8}},
    {0x04, {"A4R4G4B4", 16, true, false, false, Host::BGRA8}},
    {0x05, {"R5G6B5", 16, true, false, false, Host::BGRA8}},
    {0x06, {"A8R8G8B8", 32, true, false, false, Host::BGRA8}},
    {0x07, {"X8R8G8B8", 32, true, false, false, Host::BGRA8}},
    {0x0B, {"P8", 8, true, false, false, Host::BGRA8}},
    {0x0C, {"DXT1", 8, false, true, false, Host::BC1}},
    {0x0E, {"DXT3", 16, false, true, false, Host::BC2}},
    {0x0F, {"DXT5", 16, false, true, false, Host::BC3}},
    {0x10, {"LIN_A1R5G5B5", 16, false, false, false, Host::BGRA8}},
    {0x11, {"LIN_R5G6B5", 16, false, false, false, Host::BGRA8}},
    {0x12, {"LIN_A8R8G8B8", 32, false, false, false, Host::BGRA8}},
    {0x13, {"LIN_L8", 8, false, false, false, Host::BGRA8}},
    {0x16, {"LIN_R8B8", 16, false, false, false, Host::BGRA8}},
    {0x17, {"LIN_G8B8", 16, false, false, false, Host::BGRA8}},
    {0x19, {"A8", 8, true, false, false, Host::BGRA8}},
    {0x1A, {"A8L8", 16, true, false, false, Host::BGRA8}},
    {0x1B, {"LIN_AL8", 8, false, false, false, Host::BGRA8}},
    {0x1C, {"LIN_X1R5G5B5", 16, false, false, false, Host::BGRA8}},
    {0x1D, {"LIN_A4R4G4B4", 16, false, false, false, Host::BGRA8}},
    {0x1E, {"LIN_X8R8G8B8", 32, false, false, false, Host::BGRA8}},
    {0x1F, {"LIN_A8", 8, false, false, false, Host::BGRA8}},
    {0x20, {"LIN_A8L8", 16, false, false, false, Host::BGRA8}},
    {0x24, {"YUY2", 16, false, false, false, Host::BGRA8}},
    {0x25, {"UYVY", 16, false, false, false, Host::BGRA8}},
    {0x27, {"L6V5U5", 16, true, false, false, Host::BGRA8}},
    {0x28, {"V8U8", 16, true, false, false, Host::BGRA8}},
    {0x29, {"R8B8", 16, true, false, false, Host::BGRA8}},
    {0x2A, {"D24S8", 32, true, false, true, Host::R32F}},
    {0x2B, {"F24S8", 32, true, false, true, Host::R32F}},
    {0x2C, {"D16", 16, true, false, true, Host::R32F}},
    {0x2D, {"F16", 16, true, false, true, Host::R32F}},
    {0x2E, {"LIN_D24S8", 32, false, false, true, Host::R32F}},
    {0x2F, {"LIN_F24S8", 32, false, false, true, Host::R32F}},
    {0x30, {"LIN_D16", 16, false, false, true, Host::R32F}},
    {0x31, {"LIN_F16", 16, false, false, true, Host::R32F}},
    {0x32, {"L16", 16, true, false, false, Host::BGRA8}},
    {0x33, {"V16U16", 32, true, false, false, Host::BGRA8}},
    {0x35, {"LIN_L16", 16, false, false, false, Host::BGRA8}},
    {0x36, {"LIN_V16U16", 32, false, false, false, Host::BGRA8}},
    {0x37, {"LIN_L6V5U5", 16, false, false, false, Host::BGRA8}},
    {0x38, {"R5G5B5A1", 16, true, false, false, Host::BGRA8}},
    {0x39, {"R4G4B4A4", 16, true, false, false, Host::BGRA8}},
    {0x3A, {"A8B8G8R8", 32, true, false, false, Host::BGRA8}},
    {0x3B, {"B8G8R8A8", 32, true, false, false, Host::BGRA8}},
    {0x3C, {"R8G8B8A8", 32, true, false, false, Host::BGRA8}},
    {0x3D, {"LIN_R5G5B5A1", 16, false, false, false, Host::BGRA8}},
    {0x3E, {"LIN_R4G4B4A4", 16, false, false, false, Host::BGRA8}},
    {0x3F, {"LIN_A8B8G8R8", 32, false, false, false, Host::BGRA8}},
    {0x40, {"LIN_B8G8R8A8", 32, false, false, false, Host::BGRA8}},
    {0x41, {"LIN_R8G8B8A8", 32, false, false, false, Host::BGRA8}},
};

uint32_t Log2(uint32_t v) {
    uint32_t n = 0;
    while ((1u << n) < v) n++;
    return n;
}

// Morton order: bits of x, y and z interleave from the lowest, an axis drops out once its size is used up
void SwizzleMasks(uint32_t w, uint32_t h, uint32_t d, uint32_t& mx, uint32_t& my, uint32_t& mz) {
    mx = my = mz = 0;
    uint32_t bit = 1, lx = Log2(w), ly = Log2(h), lz = Log2(d);
    for (uint32_t i = 0; bit && (i < lx || i < ly || i < lz); i++) {
        if (i < lx) {
            mx |= bit;
            bit <<= 1;
        }
        if (i < ly) {
            my |= bit;
            bit <<= 1;
        }
        if (i < lz) {
            mz |= bit;
            bit <<= 1;
        }
    }
}

uint32_t Deposit(uint32_t v, uint32_t mask) {
    uint32_t r = 0;
    for (uint32_t bit = 1; mask; bit <<= 1) {
        uint32_t low = mask & (~mask + 1);
        if (v & bit) r |= low;
        mask &= mask - 1;
    }
    return r;
}

uint8_t Expand5(uint32_t v) { return uint8_t((v << 3) | (v >> 2)); }
uint8_t Expand6(uint32_t v) { return uint8_t((v << 2) | (v >> 4)); }
uint8_t Expand4(uint32_t v) { return uint8_t(v * 17); }
uint8_t Clamp255(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

// one texel to B, G, R, A
void Texel(uint32_t fmt, const uint8_t* p, uint8_t* o) {
    uint16_t s16;
    std::memcpy(&s16, p, 2);
    switch (fmt) {
        case 0x00: case 0x13:
            o[0] = o[1] = o[2] = p[0];
            o[3] = 255;
            break;
        case 0x01: case 0x1B:
            o[0] = o[1] = o[2] = o[3] = p[0];
            break;
        case 0x19: case 0x1F:
            o[0] = o[1] = o[2] = 255;
            o[3] = p[0];
            break;
        case 0x1A: case 0x20:
            o[0] = o[1] = o[2] = p[0];
            o[3] = p[1];
            break;
        case 0x02: case 0x10:
            o[0] = Expand5(s16 & 31);
            o[1] = Expand5((s16 >> 5) & 31);
            o[2] = Expand5((s16 >> 10) & 31);
            o[3] = (s16 & 0x8000) ? 255 : 0;
            break;
        case 0x03: case 0x1C:
            o[0] = Expand5(s16 & 31);
            o[1] = Expand5((s16 >> 5) & 31);
            o[2] = Expand5((s16 >> 10) & 31);
            o[3] = 255;
            break;
        case 0x04: case 0x1D:
            o[0] = Expand4(s16 & 15);
            o[1] = Expand4((s16 >> 4) & 15);
            o[2] = Expand4((s16 >> 8) & 15);
            o[3] = Expand4(s16 >> 12);
            break;
        case 0x05: case 0x11:
            o[0] = Expand5(s16 & 31);
            o[1] = Expand6((s16 >> 5) & 63);
            o[2] = Expand5(s16 >> 11);
            o[3] = 255;
            break;
        case 0x06: case 0x12:
            std::memcpy(o, p, 4);
            break;
        case 0x07: case 0x1E:
            std::memcpy(o, p, 3);
            o[3] = 255;
            break;
        case 0x3A: case 0x3F:  // memory R G B A
            o[0] = p[2];
            o[1] = p[1];
            o[2] = p[0];
            o[3] = p[3];
            break;
        case 0x3B: case 0x40:  // memory A R G B
            o[0] = p[3];
            o[1] = p[2];
            o[2] = p[1];
            o[3] = p[0];
            break;
        case 0x3C: case 0x41:  // memory A B G R
            o[0] = p[1];
            o[1] = p[2];
            o[2] = p[3];
            o[3] = p[0];
            break;
        case 0x38: case 0x3D:
            o[3] = (s16 & 1) ? 255 : 0;
            o[0] = Expand5((s16 >> 1) & 31);
            o[1] = Expand5((s16 >> 6) & 31);
            o[2] = Expand5(s16 >> 11);
            break;
        case 0x39: case 0x3E:
            o[3] = Expand4(s16 & 15);
            o[0] = Expand4((s16 >> 4) & 15);
            o[1] = Expand4((s16 >> 8) & 15);
            o[2] = Expand4(s16 >> 12);
            break;
        case 0x28: case 0x17:  // two channels, low byte then high byte
            o[2] = p[0];
            o[1] = p[1];
            o[0] = p[0];
            o[3] = p[1];
            break;
        case 0x29: case 0x16:
            o[2] = p[1];
            o[1] = p[0];
            o[0] = p[0];
            o[3] = p[1];
            break;
        case 0x27: case 0x37:
            o[2] = Expand5(s16 & 31);
            o[1] = Expand5((s16 >> 5) & 31);
            o[0] = Expand6(s16 >> 10);
            o[3] = 255;
            break;
        case 0x32: case 0x35:
            o[0] = o[1] = o[2] = p[1];
            o[3] = 255;
            break;
        case 0x33: case 0x36:
            o[2] = p[1];
            o[1] = p[3];
            o[0] = 0;
            o[3] = 255;
            break;
        default:
            o[0] = o[1] = o[2] = p[0];
            o[3] = 255;
            break;
    }
}

float DepthTexel(uint32_t fmt, const uint8_t* p) {
    uint32_t v;
    uint16_t s;
    std::memcpy(&v, p, 4);
    std::memcpy(&s, p, 2);
    switch (fmt) {
        case 0x2A: case 0x2E: return float(v >> 8) / 16777215.0f;
        case 0x2C: case 0x30: return float(s) / 65535.0f;
        case 0x2B: case 0x2F: {  // unsigned, 8 bit exponent, 16 bit mantissa: a float32 missing its low bits
            uint32_t exponent = v >> 24, mantissa = (v >> 8) & 0xFFFF;
            return std::bit_cast<float>(exponent << 23 | mantissa << 7);
        }
        default: {  // unsigned, 4 bit exponent biased 7, 12 bit mantissa, over its max 511.9375
            uint32_t exponent = (s >> 12) + 120u, mantissa = s & 0xFFFu;
            return std::bit_cast<float>(exponent << 23 | mantissa << 11) / 511.9375f;
        }
    }
}

std::mutex g_dirty_lock;
std::unordered_map<uint32_t, uint64_t> g_dirty;
uint64_t g_epoch = 1;

}  // namespace

const FormatInfo& Format(uint32_t f) {
    for (auto& e : kFormats)
        if (e.id == f) return e.info;
    return kUnknown;
}

uint8_t OffsetSigned(uint32_t f, uint32_t sign) {
    if (f == 0x28 || f == 0x17) return 0xF;
    const FormatInfo& i = Format(f);
    if (i.compressed || i.depth || i.host == Host::R32F) return 0;
    return uint8_t((sign >> 29 & 1) | (sign >> 29 & 2) | (sign >> 29 & 4) | (sign >> 25 & 8));
}

namespace {
// The boot logo is a 640x480 picture in the corner of a 1024x512 DXT1 texture whose other texels are solid magenta
// (0xF81F). The console samples the quad's far edge half a texel short, but upscaled, the last half texel blends with
// the padding: a magenta line on the picture's right and bottom. The padding is made the picture's edge texels, in
// guest memory, once: the corner block of the texture is the test, a block compare per Describe of one size.
void ExtendMagentaPadding(const TextureDesc& d) {
    if (d.format != 0x0C || d.width != 1024 || d.height != 512 || d.cube || d.depth != 1) return;
    // a stale header names no texture: its data has to lie in the contiguous memory, whole
    constexpr uint32_t kBytes = 1024 / 4 * 512 / 4 * 8;
    if (d.data < mem::kContiguousBase || d.data - mem::kContiguousBase > mem::kPhysicalSize - kBytes) return;
    uint8_t* p = static_cast<uint8_t*>(kernel::HostPtr(d.data));
    constexpr uint32_t kCols = 256, kRows = 128, kBlock = 8;
    auto block = [&](uint32_t cx, uint32_t cy) { return p + (size_t(cy) * kCols + cx) * kBlock; };
    // a block that decodes to magenta alone: colour 0 is F81F and the second colour or the indices keep it
    auto magenta = [&](uint32_t cx, uint32_t cy) {
        const uint8_t* b = block(cx, cy);
        const uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | uint32_t(b[7]) << 24;
        const bool c0 = b[0] == 0x1F && b[1] == 0xF8, c1 = b[2] == 0x1F && b[3] == 0xF8;
        return c0 && (c1 || idx == 0);
    };
    static bool logged = false;
    if (!magenta(kCols - 1, kRows - 1) || !magenta(kCols - 1, 0)) {
        if (!logged) {
            logged = true;
            const uint8_t* b = block(kCols - 1, 0);
            LOGR("texture: 1024x512 DXT1 corner block %02X%02X%02X%02X %02X%02X%02X%02X, not the logo's padding", b[0], b[1],
                 b[2], b[3], b[4], b[5], b[6], b[7]);
        }
        return;
    }
    uint32_t w = kCols, h = kRows;
    while (w > 1 && magenta(w - 1, 0)) w--;
    while (h > 1 && magenta(0, h - 1)) h--;
    if (w == kCols && h == kRows) return;
    for (uint32_t y = 0; y < kRows; y++)
        for (uint32_t x = 0; x < kCols; x++)
            if (x >= w || y >= h) std::memcpy(block(x, y), block(std::min(x, w - 1), std::min(y, h - 1)), kBlock);
    LOGR("texture: the logo's magenta padding past %ux%u blocks made its edge", w, h);
    std::lock_guard<std::mutex> lock(g_dirty_lock);
    g_dirty[d.data] = ++g_epoch;
}
}  // namespace

bool Describe(uint32_t header, TextureDesc& d) {
    using namespace kernel;
    if (!header) return false;
    uint32_t common = R32(header);
    uint32_t type = common & 0x70000;  // 0x40000 texture, 0x50000 surface
    if (type != 0x40000 && type != 0x50000) return false;
    // D3DPixelContainer: Common, Data, Lock, Format, Size
    uint32_t fmt = R32(header + 12), size = R32(header + 16);
    d.data = mem::VirtualFromPhysical(R32(header + 4));
    // Format: cube bit 2, dimensions bits 4 to 7, format 8 to 15, levels 16 to 19, log2 sizes from bit 20
    d.format = (fmt >> 8) & 0xFF;
    d.cube = fmt & 4;
    uint32_t dims = (fmt >> 4) & 0xF;
    d.levels = std::max<uint32_t>((fmt >> 16) & 0xF, 1);
    if (size) {
        d.width = (size & 0xFFF) + 1;
        d.height = ((size >> 12) & 0xFFF) + 1;
        d.pitch = ((size >> 24) + 1) * 64;
        d.depth = 1;
        d.levels = 1;
        d.linear = true;
    } else {
        d.width = 1u << ((fmt >> 20) & 0xF);
        d.height = 1u << ((fmt >> 24) & 0xF);
        d.depth = dims == 3 ? 1u << ((fmt >> 28) & 0xF) : 1;
        d.linear = !Format(d.format).swizzled && !Format(d.format).compressed;
        d.pitch = d.width * Format(d.format).bits / 8;
    }
    ExtendMagentaPadding(d);
    return true;
}

void StoreBgra(const TextureDesc& d, const uint8_t* px, uint8_t* guest) {
    if (d.linear) {
        for (uint32_t y = 0; y < d.height; y++)
            std::memcpy(guest + size_t(y) * d.pitch, px + size_t(y) * d.width * 4, size_t(d.width) * 4);
        return;
    }
    uint32_t mx, my, mz;
    SwizzleMasks(d.width, d.height, 1, mx, my, mz);
    for (uint32_t y = 0; y < d.height; y++) {
        const uint32_t row = Deposit(y, my);
        for (uint32_t x = 0; x < d.width; x++)
            std::memcpy(guest + size_t(Deposit(x, mx) | row) * 4, px + (size_t(y) * d.width + x) * 4, 4);
    }
}

bool DescribeSurface(const Surface& s, TextureDesc& d) {
    if (!s.header) return false;
    return Describe(s.header, d);
}

uint32_t LevelSize(const TextureDesc& d, uint32_t level) {
    const FormatInfo& f = Format(d.format);
    if (d.linear) return d.pitch * d.height;
    uint32_t w = std::max(d.width >> level, 1u), h = std::max(d.height >> level, 1u), z = std::max(d.depth >> level, 1u);
    if (f.compressed) return std::max(1u, (w + 3) / 4) * std::max(1u, (h + 3) / 4) * f.bits * z;
    return w * h * z * f.bits / 8;
}

uint32_t LevelOffset(const TextureDesc& d, uint32_t level) {
    uint32_t off = 0;
    for (uint32_t l = 0; l < level; l++) off += LevelSize(d, l);
    return off;
}

uint32_t FaceSize(const TextureDesc& d) { return (LevelOffset(d, d.levels) + 127) & ~127u; }

uint32_t TotalSize(const TextureDesc& d) { return d.cube ? FaceSize(d) * 6 : LevelOffset(d, d.levels); }

void DecodeDxt(Host kind, uint32_t w, uint32_t h, const std::vector<uint8_t>& blocks, uint32_t pitch,
               std::vector<uint8_t>& out, uint32_t& row_pitch) {
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, size = kind == Host::BC1 ? 8 : 16;
    const uint32_t slices = pitch && bh ? std::max<uint32_t>(uint32_t(blocks.size() / pitch / bh), 1) : 1;
    row_pitch = w * 4;
    out.assign(size_t(row_pitch) * h * slices, 0);
    auto rgb = [](uint16_t c, uint8_t* p) {  // 565 into B G R
        uint32_t r = c >> 11, g = (c >> 5) & 63, b = c & 31;
        p[0] = uint8_t(b << 3 | b >> 2);
        p[1] = uint8_t(g << 2 | g >> 4);
        p[2] = uint8_t(r << 3 | r >> 2);
    };
    for (uint32_t z = 0; z < slices; z++)
        for (uint32_t by = 0; by < bh; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                size_t at = (size_t(z) * bh + by) * pitch + size_t(bx) * size;
                if (at + size > blocks.size()) continue;
                const uint8_t* b = &blocks[at];
                const uint8_t* c = kind == Host::BC1 ? b : b + 8;  // the colours, after the alpha in BC2 and BC3
                uint16_t c0 = uint16_t(c[0] | c[1] << 8), c1 = uint16_t(c[2] | c[3] << 8);
                uint8_t pal[4][4];
                rgb(c0, pal[0]);
                rgb(c1, pal[1]);
                pal[0][3] = pal[1][3] = pal[2][3] = pal[3][3] = 255;
                // BC1 with c0 <= c1 has three colours and transparent black; BC2 and BC3 always have four
                bool four = kind != Host::BC1 || c0 > c1;
                for (int i = 0; i < 3; i++) {
                    pal[2][i] = uint8_t(four ? (2 * pal[0][i] + pal[1][i] + 1) / 3 : (pal[0][i] + pal[1][i]) / 2);
                    pal[3][i] = uint8_t(four ? (pal[0][i] + 2 * pal[1][i] + 1) / 3 : 0);
                }
                if (!four) pal[3][3] = 0;
                uint32_t idx = uint32_t(c[4]) | uint32_t(c[5]) << 8 | uint32_t(c[6]) << 16 | uint32_t(c[7]) << 24;
                uint8_t alpha[16];
                if (kind == Host::BC2) {
                    for (int i = 0; i < 16; i++) {
                        uint8_t a = uint8_t(b[i / 2] >> (i & 1) * 4 & 15);
                        alpha[i] = uint8_t(a << 4 | a);
                    }
                } else if (kind == Host::BC3) {
                    uint8_t a[8] = {b[0], b[1]};
                    if (a[0] > a[1]) {
                        for (int i = 1; i < 7; i++) a[i + 1] = uint8_t(((7 - i) * a[0] + i * a[1] + 3) / 7);
                    } else {
                        for (int i = 1; i < 5; i++) a[i + 1] = uint8_t(((5 - i) * a[0] + i * a[1] + 2) / 5);
                        a[6] = 0;
                        a[7] = 255;
                    }
                    uint64_t bits = 0;
                    for (int i = 0; i < 6; i++) bits |= uint64_t(b[2 + i]) << (8 * i);
                    for (int i = 0; i < 16; i++) alpha[i] = a[bits >> (3 * i) & 7];
                }
                for (uint32_t y = 0; y < 4; y++) {
                    uint32_t ty = by * 4 + y;
                    if (ty >= h) break;
                    for (uint32_t x = 0; x < 4; x++) {
                        uint32_t tx = bx * 4 + x;
                        if (tx >= w) break;
                        uint32_t i = y * 4 + x;
                        uint8_t* o = &out[(size_t(z) * h + ty) * row_pitch + size_t(tx) * 4];
                        std::memcpy(o, pal[idx >> (2 * i) & 3], 4);
                        if (kind != Host::BC1) o[3] = alpha[i];
                    }
                }
            }
}

void DecodeLevel(const TextureDesc& d, uint32_t level, uint32_t face, const uint8_t* guest, const uint32_t* palette,
                 std::vector<uint8_t>& out, uint32_t& row_pitch) {
    const FormatInfo& f = Format(d.format);
    uint32_t w = d.linear ? d.width : std::max(d.width >> level, 1u);
    uint32_t h = d.linear ? d.height : std::max(d.height >> level, 1u);
    uint32_t z = d.linear ? 1 : std::max(d.depth >> level, 1u);
    const uint8_t* src = guest + (d.cube ? face * FaceSize(d) : 0) + LevelOffset(d, level);
    if (f.compressed) {
        uint32_t bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4);
        row_pitch = bw * f.bits;
        if (z == 1) {
            out.assign(src, src + size_t(row_pitch) * bh);
            return;
        }
        // a volume's blocks go by groups of four slices, each 4x4 tile's blocks for the group's slices together
        // (xemu s3tc_decompress_3d); the host wants them slice by slice
        out.resize(size_t(row_pitch) * bh * z);
        for (uint32_t k0 = 0; k0 < z; k0 += 4) {
            uint32_t n = std::min(4u, z - k0);
            for (uint32_t j = 0; j < bh; j++)
                for (uint32_t i = 0; i < bw; i++)
                    for (uint32_t s = 0; s < n; s++, src += f.bits)
                        std::memcpy(&out[((size_t(k0 + s) * bh + j) * bw + i) * f.bits], src, f.bits);
        }
        return;
    }
    if (f.host == Host::R32F) {
        row_pitch = w * 4;
        out.resize(size_t(row_pitch) * h * z);
        float* o = reinterpret_cast<float*>(out.data());
        uint32_t bpp = f.bits / 8;
        uint32_t mx, my, mz;
        SwizzleMasks(w, h, z, mx, my, mz);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t off = d.linear ? y * d.pitch + x * bpp : (Deposit(x, mx) | Deposit(y, my)) * bpp;
                o[y * w + x] = DepthTexel(d.format, src + off);
            }
        return;
    }
    row_pitch = w * 4;
    out.resize(size_t(row_pitch) * h * z);
    uint32_t bpp = f.bits / 8;
    if (d.format == 0x24 || d.format == 0x25) {
        // packed 4:2:2, two pixels share chroma
        bool yuy2 = d.format == 0x24;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x + 1 < w + 1; x += 2) {
                const uint8_t* p = src + y * d.pitch + x * 2;
                int y0 = yuy2 ? p[0] : p[1], u = yuy2 ? p[1] : p[0], y1 = yuy2 ? p[2] : p[3], v = yuy2 ? p[3] : p[2];
                for (int k = 0; k < 2 && x + uint32_t(k) < w; k++) {
                    int c = (k ? y1 : y0) - 16, dd = u - 128, e = v - 128;  // BT.601 studio range
                    uint8_t* o = &out[(y * w + x + uint32_t(k)) * 4];
                    o[2] = Clamp255((298 * c + 409 * e + 128) >> 8);
                    o[1] = Clamp255((298 * c - 100 * dd - 208 * e + 128) >> 8);
                    o[0] = Clamp255((298 * c + 516 * dd + 128) >> 8);
                    o[3] = 255;
                }
            }
        return;
    }
    if (d.linear) {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) Texel(d.format, src + y * d.pitch + x * bpp, &out[(y * w + x) * 4]);
        return;
    }
    uint32_t mx, my, mz;
    SwizzleMasks(w, h, z, mx, my, mz);
    std::vector<uint32_t> xo(w), yo(h), zo(z);
    for (uint32_t x = 0; x < w; x++) xo[x] = Deposit(x, mx);
    for (uint32_t y = 0; y < h; y++) yo[y] = Deposit(y, my);
    for (uint32_t k = 0; k < z; k++) zo[k] = Deposit(k, mz);
    for (uint32_t k = 0; k < z; k++)
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t* p = src + size_t(xo[x] | yo[y] | zo[k]) * bpp;
                uint8_t* o = &out[((size_t(k) * h + y) * w + x) * 4];
                if (d.format == 0x0B && palette) {
                    uint32_t c = palette[p[0]];
                    std::memcpy(o, &c, 4);
                } else {
                    Texel(d.format, p, o);
                }
            }
}

uint32_t LinearColorFormat(uint32_t f) {
    switch (f) {
        case 0x06: return 0x12;
        case 0x07: return 0x1E;
        case 0x05: return 0x11;
        case 0x02: return 0x10;
        case 0x03: return 0x1C;
        default: return Format(f).swizzled ? 0x1E : (f ? f : 0x1E);
    }
}

uint32_t LinearDepthFormat(uint32_t f) {
    switch (f) {
        case 0x2A: return 0x2E;
        case 0x2B: return 0x2F;
        case 0x2C: return 0x30;
        case 0x2D: return 0x31;
        default: return Format(f).depth ? f : 0x2E;
    }
}

void SurfaceSize(const Surface& s, uint32_t& w, uint32_t& h) {
    TextureDesc d;
    if (Describe(s.header, d)) {
        w = d.width;
        h = d.height;
    } else {
        w = 640;
        h = 480;
    }
}

void MarkDirty(uint32_t res) {
    if (!res) return;
    uint32_t data = mem::VirtualFromPhysical(kernel::R32(res + 4));
    std::lock_guard<std::mutex> lock(g_dirty_lock);
    g_dirty[data] = ++g_epoch;
}

// the epoch every address had at the last MarkAllDirty, below any it was given after
static uint64_t g_all_epoch = 0;

uint64_t DirtyEpoch(uint32_t data) {
    std::lock_guard<std::mutex> lock(g_dirty_lock);
    auto it = g_dirty.find(data);
    return it == g_dirty.end() ? g_all_epoch : std::max(it->second, g_all_epoch);
}

void MarkAllDirty() {
    std::lock_guard<std::mutex> lock(g_dirty_lock);
    g_all_epoch = ++g_epoch;
}

std::atomic<bool> g_font_atlases{false};

namespace {
std::mutex g_font_lock;
std::unordered_map<uint32_t, std::shared_ptr<const FontAtlas>> g_fonts;
std::atomic<bool> g_any_font{false};
}  // namespace

void SetFontAtlas(uint32_t data_va, std::shared_ptr<const FontAtlas> atlas) {
    std::lock_guard<std::mutex> lock(g_font_lock);
    if (atlas) g_fonts[data_va] = std::move(atlas);
    else g_fonts.erase(data_va);
    g_any_font.store(!g_fonts.empty(), std::memory_order_release);
}

std::shared_ptr<const FontAtlas> FontAtlasFor(uint32_t data_va) {
    if (!AnyFontAtlas()) return nullptr;
    std::lock_guard<std::mutex> lock(g_font_lock);
    auto it = g_fonts.find(data_va);
    return it == g_fonts.end() ? nullptr : it->second;
}

bool AnyFontAtlas() { return g_any_font.load(std::memory_order_acquire); }

namespace {
std::vector<uint32_t> g_glyph_textures;  // under g_font_lock
std::atomic<bool> g_any_glyphs{false};
}  // namespace

void SetGlyphTexture(uint32_t data_va, bool on) {
    std::lock_guard<std::mutex> lock(g_font_lock);
    auto it = std::find(g_glyph_textures.begin(), g_glyph_textures.end(), data_va);
    if (on && it == g_glyph_textures.end()) g_glyph_textures.push_back(data_va);
    if (!on && it != g_glyph_textures.end()) g_glyph_textures.erase(it);
    g_any_glyphs.store(!g_glyph_textures.empty(), std::memory_order_release);
}

namespace {
std::atomic<uint64_t> g_glyph_sizes[4];  // w << 32 | h, 0 free
}  // namespace

void SetGlyphSize(uint32_t w, uint32_t h) {
    const uint64_t v = uint64_t(w) << 32 | h;
    if (!v) return;
    for (auto& slot : g_glyph_sizes) {
        uint64_t cur = slot.load(std::memory_order_acquire);
        if (cur == v) return;
        if (!cur && slot.compare_exchange_strong(cur, v, std::memory_order_acq_rel)) return;
        if (cur == v) return;
    }
}

bool IsGlyphSize(uint32_t w, uint32_t h) {
    const uint64_t v = uint64_t(w) << 32 | h;
    for (const auto& slot : g_glyph_sizes)
        if (slot.load(std::memory_order_acquire) == v) return true;
    return false;
}

bool IsGlyphTexture(uint32_t data_va) {
    if (!g_any_glyphs.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g_font_lock);
    return std::find(g_glyph_textures.begin(), g_glyph_textures.end(), data_va) != g_glyph_textures.end();
}

void ComposeFontAtlas(const FontAtlas& a, const std::vector<uint8_t>& px, std::vector<uint8_t>& out) {
    const uint32_t ow = a.w * a.scale, oh = a.h * a.scale;
    // each channel without ink and with full ink: its least and most over the title's atlas, or its one value
    uint8_t lo[4] = {255, 255, 255, 255}, hi[4] = {0, 0, 0, 0};
    const size_t n = std::min(px.size() / 4, size_t(a.w) * a.h);
    for (size_t i = 0; i < n; i++)
        for (int c = 0; c < 4; c++) lo[c] = std::min(lo[c], px[i * 4 + c]), hi[c] = std::max(hi[c], px[i * 4 + c]);
    if (!n) lo[0] = lo[1] = lo[2] = lo[3] = 0, hi[0] = hi[1] = hi[2] = hi[3] = 255;
    for (int c = 0; c < 4; c++)
        if (hi[c] - lo[c] < 32) lo[c] = hi[c] = uint8_t((lo[c] + hi[c] + 1) / 2);
    out.resize(size_t(ow) * oh * 4);
    const size_t cov = std::min(a.coverage.size(), size_t(ow) * oh);
    for (size_t i = 0; i < size_t(ow) * oh; i++) {
        const uint32_t k = i < cov ? a.coverage[i] : 0;
        for (int c = 0; c < 4; c++) out[i * 4 + c] = uint8_t(lo[c] + ((hi[c] - lo[c]) * k + 127) / 255);
    }
    // the glyphs the font lacks, the title's own texels filtered into their boxes
    auto texel = [&](int x, int y, int c) -> float {
        x = std::clamp(x, 0, int(a.w) - 1), y = std::clamp(y, 0, int(a.h) - 1);
        const size_t i = (size_t(y) * a.w + size_t(x)) * 4 + size_t(c);
        return i < px.size() ? float(px[i]) : 0.0f;
    };
    for (const FontAtlas::Copy& cp : a.copies) {
        const uint32_t x1 = std::min(cp.dx1, ow), y1 = std::min(cp.dy1, oh);
        if (cp.dx0 >= x1 || cp.dy0 >= y1) continue;
        const float kx = (cp.sx1 - cp.sx0) / float(cp.dx1 - cp.dx0), ky = (cp.sy1 - cp.sy0) / float(cp.dy1 - cp.dy0);
        for (uint32_t y = cp.dy0; y < y1; y++)
            for (uint32_t x = cp.dx0; x < x1; x++) {
                const float sx = cp.sx0 + (float(x - cp.dx0) + 0.5f) * kx - 0.5f;
                const float sy = cp.sy0 + (float(y - cp.dy0) + 0.5f) * ky - 0.5f;
                const int ix = int(std::floor(sx)), iy = int(std::floor(sy));
                const float fx = sx - float(ix), fy = sy - float(iy);
                for (int c = 0; c < 4; c++) {
                    const float top = texel(ix, iy, c) * (1 - fx) + texel(ix + 1, iy, c) * fx;
                    const float bottom = texel(ix, iy + 1, c) * (1 - fx) + texel(ix + 1, iy + 1, c) * fx;
                    out[(size_t(y) * ow + x) * 4 + size_t(c)] = uint8_t(std::lround(top * (1 - fy) + bottom * fy));
                }
            }
    }
}

uint32_t FontAtlasLevels(const FontAtlas& a) {
    const uint32_t m = std::min(a.w, a.h) * a.scale;
    return uint32_t(std::min(int(std::bit_width(m)), int(std::bit_width(a.scale)) + 2));
}

namespace {
struct ReplacementEntry {
    ReplacementSource make;
    int id;
    std::shared_future<std::shared_ptr<const Replacement>> picture;  // valid once asked for
};
struct ReplacementTag {
    int index;
    uint32_t format, w, h;
    uint64_t hash;
};
struct Replacements {
    std::mutex lock;
    std::vector<ReplacementEntry> entries;
    std::unordered_map<uint32_t, ReplacementTag> tags;  // by the texture's data
    std::atomic<bool> any{false};
    std::atomic<uint64_t> generation{0};
};
Replacements& Reps() {
    static Replacements r;
    return r;
}

// level 0 as given (w by h BGRA texels), and each level after a box over the one before in premultiplied colour
std::shared_ptr<const Replacement> BuildLevels(std::vector<uint8_t> px, uint32_t w0, uint32_t h0) {
    auto r = std::make_shared<Replacement>();
    r->w = w0;
    r->h = h0;
    px.resize(size_t(r->w) * r->h * 4);
    r->levels.push_back(std::move(px));
    uint32_t w = r->w, h = r->h;
    while (w > 1 || h > 1) {
        const std::vector<uint8_t>& up = r->levels.back();
        const uint32_t nw = std::max(w >> 1, 1u), nh = std::max(h >> 1, 1u);
        std::vector<uint8_t> out(size_t(nw) * nh * 4);
        for (uint32_t y = 0; y < nh; y++)
            for (uint32_t x = 0; x < nw; x++) {
                const uint32_t xs[2] = {std::min(x * 2, w - 1), std::min(x * 2 + 1, w - 1)};
                const uint32_t ys[2] = {std::min(y * 2, h - 1), std::min(y * 2 + 1, h - 1)};
                uint32_t c[3] = {}, a = 0;
                for (uint32_t sy : ys)
                    for (uint32_t sx : xs) {
                        const uint8_t* t = &up[(size_t(sy) * w + sx) * 4];
                        for (int i = 0; i < 3; i++) c[i] += uint32_t(t[i]) * t[3];
                        a += t[3];
                    }
                uint8_t* o = &out[(size_t(y) * nw + x) * 4];
                for (int i = 0; i < 3; i++) o[i] = uint8_t(a ? (c[i] + a / 2) / a : 0);
                o[3] = uint8_t((a + 2) / 4);
            }
        r->levels.push_back(std::move(out));
        w = nw;
        h = nh;
    }
    return r;
}

// level 0 from the game
std::shared_ptr<const Replacement> MakeReplacement(ReplacementSource make, int id) {
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0;
    if (!make(id, px, w, h) || !w || !h || px.size() < size_t(w) * h * 4) return nullptr;
    return BuildLevels(std::move(px), w, h);
}
}  // namespace

int AddReplacement(ReplacementSource make, int id) {
    Replacements& r = Reps();
    std::lock_guard<std::mutex> lock(r.lock);
    r.entries.push_back({make, id, {}});
    return int(r.entries.size() - 1);
}

void TagReplacement(uint32_t data_va, int index, uint32_t xbox_format, uint32_t w, uint32_t h, uint64_t hash) {
    Replacements& r = Reps();
    std::lock_guard<std::mutex> lock(r.lock);
    if (index < 0) r.tags.erase(data_va);
    else r.tags[data_va] = {index, xbox_format, w, h, hash};
    r.any.store(!r.tags.empty(), std::memory_order_release);
    r.generation.fetch_add(1, std::memory_order_acq_rel);
}

uint64_t TextureHash(const uint8_t* p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

bool AnyReplacement() { return Reps().any.load(std::memory_order_acquire); }

uint64_t ReplacementTags() { return Reps().generation.load(std::memory_order_acquire); }

int FindReplacement(const TextureDesc& d, const uint8_t* p) {
    if (!AnyReplacement() || !p || d.cube || d.depth != 1) return -1;
    Replacements& r = Reps();
    ReplacementTag t;
    {
        std::lock_guard<std::mutex> lock(r.lock);
        const auto it = r.tags.find(d.data);
        if (it == r.tags.end()) return -1;
        t = it->second;
    }
    if (t.format != d.format || t.w != d.width || t.h != d.height) return -1;
    return TextureHash(p, LevelSize(d, 0)) == t.hash ? t.index : -1;
}

std::shared_ptr<const Replacement> ReplacementPicture(int index) {
    Replacements& r = Reps();
    std::shared_future<std::shared_ptr<const Replacement>> f;
    {
        std::lock_guard<std::mutex> lock(r.lock);
        if (index < 0 || size_t(index) >= r.entries.size()) return nullptr;
        ReplacementEntry& e = r.entries[size_t(index)];
        if (!e.picture.valid()) e.picture = std::async(std::launch::async, MakeReplacement, e.make, e.id).share();
        f = e.picture;
    }
    if (f.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
    return f.get();
}

namespace {
struct RedrawEntry {
    RedrawFn fn = nullptr;
    int id = 0;
    // the texture's level 0 as BGRA texels, decoded at the first ask (bad: a format it can't be)
    std::vector<uint8_t> src;
    uint32_t w = 0, h = 0;
    bool decoded = false, bad = false;
    std::shared_ptr<const Replacement> picture;  // the last one made
    uint64_t made = 0;                           // the generation it was made for
    bool running = false;                        // a worker is making one
};
struct Redraws {
    std::mutex lock;
    std::unordered_map<uint64_t, std::shared_ptr<RedrawEntry>> entries;  // by the texture's key
    std::atomic<bool> any{false};
    std::atomic<uint64_t> generation{1};
};
Redraws& Rds() {
    static Redraws r;
    return r;
}

// on a worker: the picture of the entry's texels as its function draws them now, for generation gen
void RunRedraw(std::shared_ptr<RedrawEntry> e, uint64_t gen) {
    std::vector<uint8_t> px;
    RedrawFn fn;
    int id;
    {
        std::lock_guard<std::mutex> lock(Rds().lock);
        px = e->src;
        fn = e->fn;
        id = e->id;
    }
    std::shared_ptr<const Replacement> r;
    if (fn) {
        fn(id, px, e->w, e->h);
        r = BuildLevels(std::move(px), e->w, e->h);
    }
    std::lock_guard<std::mutex> lock(Rds().lock);
    e->running = false;
    if (r) {
        e->picture = std::move(r);
        e->made = gen;
    }
}
}  // namespace

void SetRedraw(uint64_t key, RedrawFn fn, int id) {
    Redraws& r = Rds();
    std::lock_guard<std::mutex> lock(r.lock);
    if (!fn) {
        r.entries.erase(key);
    } else {
        std::shared_ptr<RedrawEntry>& e = r.entries[key];
        if (!e) e = std::make_shared<RedrawEntry>();
        e->fn = fn;
        e->id = id;
    }
    r.any.store(!r.entries.empty(), std::memory_order_release);
    r.generation.fetch_add(1, std::memory_order_acq_rel);
}

void RedrawAgain() { Rds().generation.fetch_add(1, std::memory_order_acq_rel); }

bool AnyRedraw() { return Rds().any.load(std::memory_order_acquire); }

uint64_t RedrawGeneration() { return Rds().generation.load(std::memory_order_acquire); }

RedrawState FindRedraw(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette,
                       std::shared_ptr<const Replacement>& out, uint64_t& made) {
    Redraws& r = Rds();
    if (!AnyRedraw() || !guest || d.cube || d.depth != 1) return RedrawState::None;
    const uint64_t gen = RedrawGeneration();
    std::shared_ptr<RedrawEntry> e;
    {
        std::lock_guard<std::mutex> lock(r.lock);
        const auto it = r.entries.find(key);
        if (it == r.entries.end()) return RedrawState::None;
        e = it->second;
        if (e->bad) return RedrawState::None;
        if (e->decoded && (e->w != d.width || e->h != d.height)) return RedrawState::None;
    }
    if (!e->decoded) {
        // level 0 decoded here, once: the texels are the guest's now, the worker may run after they change
        const FormatInfo& fi = Format(d.format);
        std::vector<uint8_t> raw, px;
        uint32_t pitch = 0;
        bool ok = !fi.depth;
        if (ok) DecodeLevel(d, 0, 0, guest, palette, raw, pitch);
        if (ok && (fi.host == Host::BC1 || fi.host == Host::BC2 || fi.host == Host::BC3)) {
            DecodeBlocks(fi.host, raw.data(), d.width, d.height, px);
        } else if (ok && fi.host == Host::BGRA8 && pitch >= d.width * 4 && raw.size() >= size_t(pitch) * d.height) {
            px.resize(size_t(d.width) * d.height * 4);
            for (uint32_t y = 0; y < d.height; y++)
                std::memcpy(&px[size_t(y) * d.width * 4], &raw[size_t(y) * pitch], size_t(d.width) * 4);
        } else {
            ok = false;
        }
        std::lock_guard<std::mutex> lock(r.lock);
        e->decoded = true;
        e->bad = !ok;
        e->src = std::move(px);
        e->w = d.width;
        e->h = d.height;
        if (!ok) {
            LOGI("textures: %016llX can't be redrawn (format %02X)", (unsigned long long)key, d.format);
            return RedrawState::None;
        }
    }
    std::lock_guard<std::mutex> lock(r.lock);
    if (e->made != gen && !e->running) {
        e->running = true;
        std::thread(RunRedraw, e, gen).detach();
    }
    if (!e->picture) return RedrawState::Pending;
    out = e->picture;
    made = e->made;
    return RedrawState::Ready;
}

bool CopySurfaceMemory(const Surface& src, const Surface& dst, uint32_t count, uint32_t rects, uint32_t points) {
    TextureDesc a, b;
    if (!DescribeSurface(src, a) || !DescribeSurface(dst, b)) return false;
    const FormatInfo &fa = Format(a.format), &fb = Format(b.format);
    // DXT copies whole 4x4 blocks, rows of blocks in memory
    bool block = fa.compressed;
    if (block != fb.compressed || (block && a.format != b.format) || fa.bits != fb.bits || fa.bits < 8) return false;
    uint32_t bpp = block ? fa.bits : fa.bits / 8, u = block ? 4 : 1;
    uint32_t ax, ay, az, bx, by, bz;
    SwizzleMasks(a.width, a.height, 1, ax, ay, az);
    SwizzleMasks(b.width, b.height, 1, bx, by, bz);
    auto addr = [&](const TextureDesc& d, uint32_t mx, uint32_t my, uint32_t x, uint32_t y) {
        if (block) return d.data + (y * ((d.width + 3) / 4) + x) * bpp;
        return d.data + (d.linear ? y * d.pitch + x * bpp : (Deposit(x, mx) | Deposit(y, my)) * bpp);
    };
    int32_t aw = int32_t((a.width + u - 1) / u), ah = int32_t((a.height + u - 1) / u);
    int32_t bw = int32_t((b.width + u - 1) / u), bh = int32_t((b.height + u - 1) / u);
    uint32_t n = count && rects ? count : 1;
    for (uint32_t i = 0; i < n; i++) {
        int32_t x0 = 0, y0 = 0, x1 = int32_t(a.width), y1 = int32_t(a.height), dx = 0, dy = 0;
        if (count && rects) {
            uint32_t r = rects + i * 16;
            x0 = int32_t(kernel::R32(r));
            y0 = int32_t(kernel::R32(r + 4));
            x1 = int32_t(kernel::R32(r + 8));
            y1 = int32_t(kernel::R32(r + 12));
            dx = x0;
            dy = y0;
        }
        if (points) {
            dx = int32_t(kernel::R32(points + i * 8));
            dy = int32_t(kernel::R32(points + i * 8 + 4));
        }
        int32_t U = int32_t(u);
        x0 /= U, y0 /= U, dx /= U, dy /= U, x1 = (x1 + U - 1) / U, y1 = (y1 + U - 1) / U;
        for (int32_t y = std::max(y0, 0); y < std::min(y1, ah); y++)
            for (int32_t x = std::max(x0, 0); x < std::min(x1, aw); x++) {
                int32_t tx = dx + x - x0, ty = dy + y - y0;
                if (tx < 0 || ty < 0 || tx >= bw || ty >= bh) continue;
                std::memcpy(kernel::HostPtr(addr(b, bx, by, uint32_t(tx), uint32_t(ty))),
                            kernel::HostPtr(addr(a, ax, ay, uint32_t(x), uint32_t(y))), bpp);
            }
    }
    MarkDirty(dst.header);
    return true;
}

// declarations

static uint32_t TypeSize(uint32_t t) {
    uint32_t kind = t & 15, count = (t >> 4) & 15;
    switch (kind) {
        case 0: return 4;                // D3DCOLOR
        case 1: case 5: return 2 * count;  // shorts
        case 2: return 4 * count;        // floats
        case 4: return count;            // bytes
        case 6: return 4;                // packed 11:11:10
        default: return 4 * count;
    }
}

void ParseDeclaration(VertexShader& vs) {
    int stream = 0;
    uint32_t offset = 0;
    vs.stream_stride.fill(0);
    for (size_t i = 0; i < vs.decl.size(); i++) {
        uint32_t t = vs.decl[i];
        if (t == 0xFFFFFFFF) break;  // D3DVSD_END
        uint32_t kind = t >> 29;
        if (kind == 1) {  // STREAM
            if (t & (1u << 28)) continue;  // tessellator stream
            vs.stream_stride[size_t(stream)] = std::max(vs.stream_stride[size_t(stream)], offset);
            stream = int(t & 15);
            offset = vs.stream_stride[size_t(stream)];
        } else if (kind == 2) {  // STREAMDATA
            if (t & (1u << 28)) {
                // SKIP counts dwords, SKIPBYTES bytes
                uint32_t n = (t >> 16) & 0xFF;
                offset += (t & (1u << 27)) ? n : n * 4;
            } else {
                uint32_t reg = t & 15, type = (t >> 16) & 0xFF;
                if (type != 0x02) vs.inputs[reg] = {stream, offset, type};  // 0x02 D3DVSDT_NONE
                offset += type == 0x02 ? 0 : TypeSize(type);
            }
        } else if (kind == 4) {  // CONSTMEM
            uint32_t count = (t >> 25) & 15, reg = t & 0xFF;
            for (uint32_t c = 0; c < count && i + 4 < vs.decl.size(); c++) {
                std::array<float, 4> v;
                std::memcpy(v.data(), &vs.decl[i + 1], 16);
                vs.constants.push_back({reg + c, v});
                i += 4;
            }
        }
    }
    vs.stream_stride[size_t(stream)] = std::max(vs.stream_stride[size_t(stream)], offset);
}

// pixel shader constants

uint32_t PackColor(const std::array<float, 4>& c) {
    auto q = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return q(c[3]) << 24 | q(c[0]) << 16 | q(c[1]) << 8 | q(c[2]);
}

// PSC0Mapping and PSC1Mapping give each combiner stage the D3D constant its C0 and C1 read,
// PSFinalCombinerConstants does the same for the final combiner. 0xF leaves the literal in place.
void ApplyPixelConstants(State& s, uint32_t first, uint32_t count) {
    if (!s.ps) return;
    const uint32_t* d = s.ps->def;
    uint32_t c0map = d[57], c1map = d[58], fmap = d[59];
    auto mine = [&](uint32_t m) { return m >= first && m < first + count && m < 8; };
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t m0 = (c0map >> (i * 4)) & 0xF, m1 = (c1map >> (i * 4)) & 0xF;
        if (mine(m0)) s.simple.set((kMPsConstant0 >> 2) + i, PackColor(s.psc[m0]));
        if (mine(m1)) s.simple.set((kMPsConstant1 >> 2) + i, PackColor(s.psc[m1]));
    }
    uint32_t f0 = fmap & 0xF, f1 = (fmap >> 4) & 0xF;
    if (mine(f0)) s.simple.set(kMPsFinalConstant0 >> 2, PackColor(s.psc[f0]));
    if (mine(f1)) s.simple.set(kMPsFinalConstant1 >> 2, PackColor(s.psc[f1]));
}

}  // namespace gpu
