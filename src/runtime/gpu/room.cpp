// VR theater mode's furnished room, described in room.h.
#include "gpu/room.h"

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_surface.h>

#include <algorithm>
#include <cstring>

#include "core/log.h"

namespace gpu::room {

namespace {

const uint8_t kPack[] = {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#embed "room.bin"
#pragma clang diagnostic pop
};

struct Reader {
    const uint8_t* at;
    const uint8_t* end;
    bool bad = false;
    const uint8_t* Take(size_t n) {
        if (size_t(end - at) < n) {
            bad = true;
            return nullptr;
        }
        const uint8_t* r = at;
        at += n;
        return r;
    }
    uint32_t U32() {
        const uint8_t* p = Take(4);
        uint32_t v = 0;
        if (p) std::memcpy(&v, p, 4);
        return v;
    }
};

// the texels of a PNG as RGBA, and their levels: each a 2 x 2 average of the one before, alpha weighing the colour
bool Decode(const uint8_t* png, size_t size, Texture& t) {
    SDL_Surface* loaded = SDL_LoadPNG_IO(SDL_IOFromConstMem(png, size), true);
    SDL_Surface* rgba = loaded ? SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32) : nullptr;
    if (loaded) SDL_DestroySurface(loaded);
    if (!rgba) return false;
    t.w = uint32_t(rgba->w), t.h = uint32_t(rgba->h);
    t.texels.assign(size_t(t.w) * t.h * 4, 0);
    for (uint32_t y = 0; y < t.h; y++)
        std::memcpy(&t.texels[size_t(y) * t.w * 4], static_cast<const uint8_t*>(rgba->pixels) + size_t(y) * size_t(rgba->pitch),
                    size_t(t.w) * 4);
    SDL_DestroySurface(rgba);
    t.levels = 1;
    size_t at = 0;
    for (uint32_t w = t.w, h = t.h; (w > 1 || h > 1) && t.levels < 12; t.levels++) {
        const uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        const size_t next = at + size_t(w) * h * 4;
        t.texels.resize(next + size_t(nw) * nh * 4);
        const uint8_t* a = &t.texels[at];
        uint8_t* b = &t.texels[next];
        for (uint32_t y = 0; y < nh; y++) {
            for (uint32_t x = 0; x < nw; x++) {
                float c[3] = {}, wsum = 0.0f, alpha = 0.0f;
                for (uint32_t k = 0; k < 4; k++) {
                    const uint32_t sx = std::min(x * 2 + (k & 1), w - 1), sy = std::min(y * 2 + (k >> 1), h - 1);
                    const uint8_t* s = a + (size_t(sy) * w + sx) * 4;
                    const float wt = float(s[3]) + 1.0f;
                    for (int j = 0; j < 3; j++) c[j] += float(s[j]) * wt;
                    wsum += wt;
                    alpha += float(s[3]);
                }
                uint8_t* d = b + (size_t(y) * nw + x) * 4;
                for (int j = 0; j < 3; j++) d[j] = uint8_t(c[j] / wsum + 0.5f);
                d[3] = uint8_t(alpha / 4.0f + 0.5f);
            }
        }
        at = next;
        w = nw, h = nh;
    }
    return true;
}

}  // namespace

bool Load(Scene& out) {
    Reader r{kPack, kPack + sizeof(kPack)};
    const uint8_t* magic = r.Take(4);
    if (!magic || std::memcmp(magic, "ROOM", 4) != 0) {
        LOGE("room: the pack has no header");
        return false;
    }
    const uint32_t textures = r.U32(), groups = r.U32(), vertices = r.U32(), indices = r.U32(), lights = r.U32();
    if (r.bad || textures > 64 || groups > 4096) return false;
    out.textures.resize(textures);
    for (Texture& t : out.textures) {
        r.U32(), r.U32();  // the size the packer saw; the PNG's own is what counts
        const uint32_t n = r.U32();
        const uint8_t* png = r.Take(n);
        if (!png || !Decode(png, n, t)) {
            LOGE("room: a texture does not decode: %s", SDL_GetError());
            return false;
        }
    }
    out.groups.resize(groups);
    for (Group& g : out.groups) g = {r.U32(), r.U32(), r.U32(), r.U32()};
    out.vertices.resize(vertices);
    const uint8_t* v = r.Take(size_t(vertices) * sizeof(Vertex));
    if (v) std::memcpy(out.vertices.data(), v, size_t(vertices) * sizeof(Vertex));
    out.indices.resize(indices);
    const uint8_t* ix = r.Take(size_t(indices) * 4);
    if (ix) std::memcpy(out.indices.data(), ix, size_t(indices) * 4);
    out.lights.resize(lights);
    const uint8_t* lt = r.Take(size_t(lights) * sizeof(Light));
    if (lt) std::memcpy(out.lights.data(), lt, size_t(lights) * sizeof(Light));
    if (r.bad) {
        LOGE("room: the pack is cut short");
        return false;
    }
    for (const Group& g : out.groups)
        if (g.texture >= textures || uint64_t(g.first) + g.count > indices) return false;
    for (uint32_t i : out.indices)
        if (i >= vertices) return false;
    return true;
}

}  // namespace gpu::room
