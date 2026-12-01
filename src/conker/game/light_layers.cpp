// Which textures are a level's baked lightmaps, read from the title's own materials as it loads them.
//
// The title's code has no notion of a lightmap: a material (the node 0x3F0650 draws) binds a texture per stage and
// its combiners mix them. What a stage is for is in the scenegraph's data, written by the export from the artists'
// Maya scenes: each material's parameter table names, per stage, the Maya attribute it came from and the source
// file ("colour0" + "colourpolySurfaceShape221_lambert46SG_lightmapxx11_tga", "colour1" + "colourhayStencilLil_tga").
// A lightmapped surface is a layered texture whose top layer, colour0, is the bake, multiplied over the layers under
// it. So a stage that is colour0 of a material with two colour layers or more is the material's light layer, and the
// renderer takes it for a lightmap where a draw multiplies it in (gpu::MultipliesStage), which leaves out a top layer
// laid over or added (a glow, a banner, fire). Measured over every scenegraph on the disc (2276): colour0 of such a
// material is a texture named as a bake ("_lightmap", "_light", "_normal_rgb", ...) 6865 times out of 7099; most of
// the rest are bakes by other names ("file523"). Characters' and props' materials have no layered colour.
//
// Layout (the asset as 0x3EDC10 gets it, h = its data + 0x20): [h - 0x10] its version, [h + 0x38] the texture table,
// one pointer per texture (texture asset + 0x20, its D3D texture 4 bytes further on) or 0. Before the table: each
// material's stages, {render states, constant blocks, stage records, stage count, block count, state count}, the
// stage records 0x2C bytes each (+0 the texture's index in the table or a runtime texture 0xFFFFFFxx, +4..6 the
// address modes), then the parameters, 16 bytes each {name, 0, stage, type}, type 3 a texture.

#include <cstdint>
#include <cstring>
#include <unordered_set>
#include <vector>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "gpu/lightmap_stage.h"
#include "gpu/texture.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

using kernel::R32;

constexpr uint32_t kMaxScene = 32u << 20;  // a scenegraph's data before its texture table, at most
constexpr uint32_t kMaxTextures = 4096;
constexpr uint32_t kStageRecord = 0x2C;
constexpr uint32_t kParam = 16;
constexpr uint32_t kTypeTexture = 3;

std::unordered_set<uint32_t> g_scanned;

// [va, va + n) is guest memory the title has (the guest space is reserved without access elsewhere: a stray pointer
// read there faults)
bool Readable(uint32_t va, uint32_t n) {
    if (!n || uint64_t(va) + n > 0x100000000ull) return false;
    for (uint64_t p = va & ~uint64_t(mem::kPage - 1); p < uint64_t(va) + n; p += mem::kPage)
        if (!mem::IsCommitted(uint32_t(p))) return false;
    return true;
}  // headers seen, until the title releases them (game thread)

// the parameter's name when it is one: a pointer into [lo, hi) to printable text
bool ParamName(uint32_t at, uint32_t lo, uint32_t hi, char* out, size_t cap) {
    const uint32_t name = R32(at), stage = R32(at + 8), type = R32(at + 12);
    if (name < lo || name >= hi || stage > 8 || type > 8) return false;
    size_t n = 0;
    for (; n + 1 < cap && name + n < hi; n++) {
        const char c = static_cast<char>(kernel::G<uint8_t>(name + uint32_t(n)));
        if (!c) break;
        if (c < 32 || c > 126) return false;
        out[n] = c;
    }
    out[n] = 0;
    return n > 0;
}

bool ColourLayer(const char* s) { return !std::strncmp(s, "colour", 6) && s[6] >= '0' && s[6] <= '9' && !s[7]; }

std::vector<uint32_t> Scan(uint32_t h) {
    std::vector<uint32_t> out;
    const uint32_t start = h - 0x20;
    if (h < 0x20 || !Readable(start, 0x60)) return out;
    const uint32_t table = R32(h + 0x38);
    // everything read below lies in [start, table + the table), checked once
    if (table <= h + 0x40 || table - start > kMaxScene || !Readable(start, table - start + 4)) return out;
    // the table: textures and empty slots, up to the first word that is neither
    std::vector<uint32_t> textures;
    for (uint32_t i = 0; i < kMaxTextures && Readable(table + i * 4, 4); i++) {
        const uint32_t p = R32(table + i * 4);
        gpu::TextureDesc d;
        if (!p) {
            textures.push_back(0);
            continue;
        }
        if (p > 0xFFFFFFFFu - 0x40 || !Readable(p + 0x24, 20) || !gpu::Describe(p + 0x24, d)) break;
        textures.push_back(d.data);
    }
    while (!textures.empty() && !textures.back()) textures.pop_back();
    if (textures.empty()) return out;
    const uint32_t n = uint32_t(textures.size());

    for (uint32_t o = h + 0x40; o + 0x18 <= table; o += 4) {
        const uint32_t stages = R32(o + 8), count = R32(o + 12), blocks = R32(o + 16), states = R32(o + 20);
        if (count < 1 || count > 4 || blocks >= 64 || states >= 64) continue;
        if (stages < start || stages >= table || table - stages < kStageRecord * count) continue;
        uint32_t refs[4];
        bool ok = true;
        for (uint32_t i = 0; i < count && ok; i++) {
            const uint32_t r = stages + i * kStageRecord;
            refs[i] = R32(r);
            const uint8_t u = kernel::G<uint8_t>(r + 4), v = kernel::G<uint8_t>(r + 5);
            ok = (refs[i] < n || refs[i] >= 0xFFFFFF00) && u >= 1 && u <= 5 && v >= 1 && v <= 5;
        }
        if (!ok) continue;
        // the parameters after the records: each stage's first texture parameter is its Maya attribute
        uint32_t at = stages + kStageRecord * count;
        char name[96];
        uint32_t k = 0;
        while (k < 0x400 && at + k + kParam <= table && !ParamName(at + k, start, table, name, sizeof(name))) k += 4;
        if (k >= 0x400 || at + k + kParam > table) continue;
        at += k;
        bool named[4] = {}, colour0[4] = {};
        uint32_t layers = 0;
        for (; at + kParam <= table && ParamName(at, start, table, name, sizeof(name)); at += kParam) {
            const uint32_t stage = R32(at + 8);
            if (R32(at + 12) != kTypeTexture || stage >= count || named[stage]) continue;
            named[stage] = true;
            if (ColourLayer(name)) {
                layers++;
                colour0[stage] = name[6] == '0';
            }
        }
        if (layers < 2) continue;
        for (uint32_t i = 0; i < count; i++)
            if (colour0[i] && refs[i] < n && textures[refs[i]]) out.push_back(textures[refs[i]]);
        o = at - 4;  // past this material's parameters
    }
    return out;
}

}  // namespace

// [[hook]] at 0x3EDC15 (in 0x3EDC10, the scenegraph asset's set-up as the title loads one), esi its data + 0x20
void ConkerSceneLightLayers(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t h = ctx.esi;
    if (!h || !g_scanned.insert(h).second) return;
    std::vector<uint32_t> layers = Scan(h);
    LOGI("light layers: scenegraph %08X, %zu textures", h, layers.size());
    gpu::NoteLightLayers(h, layers);
}

// [[hook]] at 0x3EDCB6 (in 0x3EDCB0, its release), edi its data + 0x20
void ConkerSceneLightLayersGone(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t h = ctx.edi;
    if (!h) return;
    g_scanned.erase(h);
    gpu::ForgetLightLayers(h);
}
