// What the renderers share past their APIs, see draw.h
#include "gpu/draw.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "gpu/dxgi_formats.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/texture_pack.h"
#include "kernel/memory.h"

namespace gpu {

bool CaptureOn() { return !diag::CaptureDir().empty(); }

int DepthByteLayout(uint32_t format) {
    switch (format) {
        case 0x3A: case 0x3F: return 1;
        case 0x3B: case 0x40: return 2;
        case 0x3C: case 0x41: return 3;
        default: return 0;
    }
}

void DepthLayoutOrder(int layout, float order[4]) {
    static const float o[4][4] = {{2, 1, 0, 3}, {0, 1, 2, 3}, {1, 2, 3, 0}, {3, 2, 1, 0}};  // ARGB ABGR BGRA RGBA
    std::copy(o[layout & 3], o[layout & 3] + 4, order);
}

void DepthByteOrder(uint32_t format, float order[4]) { DepthLayoutOrder(DepthByteLayout(format), order); }

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    g_perf.sigs++;
    g_perf.sig_bytes += total <= kSigWholeMax ? total : kSigSamples * kSigSampleBytes;
    if (total <= kSigWholeMax) return BulkHash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

uint64_t SourceHash(const std::string& src, const char* entry, const char* profile) {
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    return Hash(src.data(), src.size(), entry_seed);
}

PsoKey PipelineKey(const PsoKey& k) {
    PsoKey p;
    std::memcpy(&p, &k, sizeof(p));  // padding included: the bytes are hashed
    p.cull = p.ccw = 0;
    p.zen = p.zwrite = p.zfunc = 0;
    p.sten = p.sfunc = p.smask = p.swmask = p.sfail = p.szfail = p.spass = 0;
    return p;
}

PipelineEntry MakePipelineEntry(const PsoKey& k, const ShaderChoice& sh) {
    PipelineEntry e;
    std::memset(&e, 0, sizeof(e));  // padding included: the bytes are hashed and stored
    e.vs_id = sh.vid;
    e.ps_id = sh.pid;
    const PsoKey p = PipelineKey(k);
    std::memcpy(&e.k, &p, sizeof(p));
    e.k.vs = e.k.ps = 0;
    return e;
}

void LowerThreadPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;          // D3DFMT_P8
    constexpr uint32_t kPaletteCommon = 0;     // D3DPalette: Common, its top two bits the size code
    constexpr uint32_t kPaletteData = 4;       // D3DPalette: Data, physical address of the colors
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    size_t bytes = (std::size(palette.colors) >> size_code) * sizeof(uint32_t);
    std::memcpy(palette.colors, kernel::HostPtr(palette.va), bytes);
    if (bytes < sizeof(palette.colors)) std::memset(reinterpret_cast<uint8_t*>(palette.colors) + bytes, 0, sizeof(palette.colors) - bytes);
    palette.hash = Hash(palette.colors, sizeof(palette.colors));
}

void ClassifyShaders(const State& s, const Assembled& a, uint32_t count, ShaderChoice& sh) {
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // up to a quad with no depth test: it may be a pass over the whole target, see QuadGlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    if (!sh.prog) sh.fk = MakeFixedKey(s);
}

// the title's thread hashes the shaders it makes (HashProgram); one made without, hashed here, may be hashed by frame
// generation's recorder at the same time, the same value
void EnsureProgramHash(const State& s) {
    std::atomic_ref<uint64_t> h(s.vs->hash);
    if (!h.load(std::memory_order_relaxed))
        h.store(Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1, std::memory_order_relaxed);
}

void HashProgram(VertexShader& vs) {
    if (!vs.program.empty()) vs.hash = Hash(vs.program.data(), vs.program.size() * 4) | 1;
}

uint64_t ChipProgramHash(const uint32_t* words, size_t count) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < count; i++) h = (h ^ words[i]) * 1099511628211ull;
    return h | 1;
}

namespace {

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadGlsl variant, apart from the plain shader
constexpr uint64_t kMotionSalt = 0x6D6F74566572ull;  // the motion variant (MotionVertexGlsl), apart from the plain one

}  // namespace

uint64_t VertexKey(const State& s, const Assembled& a, const ShaderChoice& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (sh.motion) vkey ^= kMotionSalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    if (sh.shading) vkey = Hash(&sh.shading, sizeof(sh.shading), vkey);
    return vkey;
}

shader_record::VertexEntry MakeVertexEntry(const State& s, const Assembled& a, const ShaderChoice& sh) {
    shader_record::VertexEntry v;
    v.program = sh.prog ? s.vs->hash : 0;
    v.decode = a.decode;
    if (!sh.prog) v.fixed = sh.fk;
    v.shading = uint8_t(sh.shading);
    v.regs = a.regs;
    v.pretransformed = !sh.prog && a.pretransformed;
    v.quad = sh.quad;
    v.motion = sh.motion;
    return v;
}

const std::vector<uint32_t>& DrawProgram(const State& s, const ShaderChoice& sh) {
    static const std::vector<uint32_t> none;
    return sh.prog ? s.vs->program : none;
}

namespace {

// the pack key of the draw's texture on a stage, 0 without one: worked out once per texture's bytes, kept by address
// and checked again by its dirty epoch and a sample of its bytes (the title loads another texture in a freed one's
// place)
thread_local uint64_t g_key_scope = 0;  // the draw whose keys are kept (DrawKeys), 0: none
struct KeptKey {
    uint64_t scope = 0, key = 0;
    uint32_t handle = 0;
};
thread_local KeptKey g_kept_keys[4];

uint64_t StageKeyWork(const State& s, uint32_t stage);

uint64_t StageKey(const State& s, uint32_t stage) {
    if (!g_key_scope || stage >= 4) return StageKeyWork(s, stage);
    KeptKey& m = g_kept_keys[stage];
    if (m.scope == g_key_scope && m.handle == uint32_t(s.textures[stage])) return m.key;
    const uint64_t key = StageKeyWork(s, stage);
    m = {g_key_scope, key, uint32_t(s.textures[stage])};
    return key;
}

uint64_t StageKeyWork(const State& s, uint32_t stage) {
    TextureDesc d;
    if (stage >= 4 || !s.textures[stage] || !Describe(s.textures[stage], d) || d.linear || d.cube || d.depth != 1)
        return 0;
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    if (!p) return 0;
    const uint32_t size = LevelSize(d, 0);
    if (size < 32) return 0;
    // its bytes in memory that is there: the shader records' walk (shader_gen.cpp) has only its block in memory, and
    // a texture of a block can lie past it
    if (!mem::IsCommitted(d.data) || !mem::IsCommitted(d.data + size - 1)) return 0;
    struct Kept {
        uint64_t epoch, sample, key;
        uint32_t format, w, h;
    };
    static std::unordered_map<uint32_t, Kept> kept;
    static std::mutex lock;
    const uint64_t epoch = DirtyEpoch(d.data);
    uint8_t probe[96];
    for (int i = 0; i < 3; i++) std::memcpy(probe + i * 32, p + (size_t(size - 32) * i) / 2, 32);
    const uint64_t sample = Hash(probe, sizeof(probe));
    std::lock_guard<std::mutex> g(lock);
    Kept& k = kept[d.data];
    if (k.key && k.epoch == epoch && k.sample == sample && k.format == d.format && k.w == d.width && k.h == d.height)
        return k.key;
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    k = {epoch, sample, pack::Key(d, p, palette.hash), d.format, d.width, d.height};
    // XBE_TEXKEY_TRACE=1: each texture's key as it is worked out, for a texture_key entry that catches nothing
    static const bool trace = [] {
        const char* e = std::getenv("XBE_TEXKEY_TRACE");
        return e && *e && *e != '0';
    }();
    if (trace)
        LOGR("texkey: stage %u texture at %08X, format %X, %ux%u: key %016llx", stage, d.data, d.format, d.width,
             d.height, (unsigned long long)k.key);
    return k.key;
}

}  // namespace

DrawKeys::DrawKeys() {
    static thread_local uint64_t n = 0;
    g_key_scope = ++n;
}
DrawKeys::~DrawKeys() { g_key_scope = 0; }

// the entries of g_program_shading the draw's vertex program matches (a bit each, on or not)
static uint64_t ProgramShadingMask(const State& s) {
    // translating a program to match it is slow: once per program
    static std::unordered_map<uint64_t, uint64_t> matched;
    thread_local uint64_t last_hash = 0, last_mask = 0;  // the draw before's program: most draws repeat it
    if (last_hash && last_hash == s.vs->hash) return last_mask;
    auto [it, fresh] = matched.try_emplace(s.vs->hash, 0);
    if (fresh) it->second = MatchProgramShading(s.vs->program);
    last_hash = s.vs->hash, last_mask = it->second;
    return it->second;
}

uint32_t DrawShading(const State& s, const ShaderChoice& sh) {
    if (g_program_shading.empty()) return 0;
    // entries by texture first, the more particular: a vertex program's draws or the fixed function's on untransformed
    // vertices, no screen quad
    // the entries by texture, found once (a draw went through every entry to see whether one was on)
    static const std::vector<uint32_t> keyed = [] {
        std::vector<uint32_t> v;
        for (size_t i = 0; i < g_program_shading.size(); i++)
            if (g_program_shading[i].texture_key) v.push_back(uint32_t(i));
        return v;
    }();
    const bool any = !keyed.empty();
    static const bool trace = [] {
        const char* e = std::getenv("XBE_TEXKEY_TRACE");
        return e && *e && *e != '0';
    }();
    static int told = 0;
    if (trace && told < 1 && ++told) LOGR("texkey: %s entries by texture", any ? "there are" : "no");
    if (any && (sh.prog || sh.fixed_transform) && !sh.quad) {
        bool on = false;
        for (uint32_t i : keyed) on |= g_program_shading[i].on && *g_program_shading[i].on;
        static bool was_on = false;
        if (trace && on != was_on) LOGR("texkey: entries by texture %s", on ? "on" : "off");
        was_on = on;
        uint64_t keys[4] = {};
        bool known[4] = {};
        if (on)
            for (uint32_t i : keyed) {
                const ProgramShading& e = g_program_shading[i];
                if (!e.on || !*e.on || e.texture_stage >= 4) continue;
                const uint32_t st = e.texture_stage;
                if (!known[st]) keys[st] = StageKey(s, st), known[st] = true;
                if (keys[st] == e.texture_key) return uint32_t(i) + 1;
            }
    }
    if (!sh.prog) return 0;
    const uint64_t mask = ProgramShadingMask(s);
    // the first entry the program matches that is on
    for (uint64_t m = mask; m; m &= m - 1) {
        const ProgramShading& e = g_program_shading[size_t(std::countr_zero(m))];
        if (!e.on || !*e.on) continue;
        if (e.water_only && !s.water) continue;
        return uint32_t(std::countr_zero(m)) + 1;
    }
    return 0;
}

namespace {

// g_texture_watch's: each watch whose key the draw's texture on its stage has
void WatchTextures(const State& s, uint32_t start, uint32_t count, const uint8_t* indices) {
    bool on = false;
    for (const TextureWatch& w : g_texture_watch) on |= !w.on || *w.on;
    if (!on) return;
    uint64_t keys[4] = {};
    bool known[4] = {};
    static std::vector<float> in[16];
    for (const TextureWatch& w : g_texture_watch) {
        if ((w.on && !*w.on) || w.stage >= 4) continue;
        if (!known[w.stage]) keys[w.stage] = StageKey(s, w.stage), known[w.stage] = true;
        if (!keys[w.stage] || w.key != keys[w.stage]) continue;
        WatchedDraw d;
        d.vertices = std::min(count, w.vertices);
        for (int r = 0; r < 16; r++) {
            if (!((w.regs >> r) & 1)) continue;
            in[r].resize(size_t(d.vertices) * 4);
            auto out = reinterpret_cast<float (*)[4]>(in[r].data());
            if (ReadInput(s, r, start, indices, d.vertices, out)) d.v[r] = out;
        }
        d.tex_modes = s.ps ? s.rs[kRsPsTextureModes] : 0;
        d.c = s.vsc.data();
        if ((s.vs_handle & 1) && s.vs && !s.vs->program.empty()) {
            EnsureProgramHash(s);
            d.program = s.vs->hash;
        }
        w.seen(d);
    }
}

}  // namespace

void WatchDraw(const State& s, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (!g_texture_watch.empty()) WatchTextures(s, start, count, indices);
    if (g_program_watch.empty() || !((s.vs_handle & 1) && s.vs && !s.vs->program.empty())) return;
    EnsureProgramHash(s);
    struct Match {
        uint64_t watch = 0;  // the entries it matches, bit i for entry i
        std::string glsl;
    };
    static std::unordered_map<uint64_t, Match> matched;  // as DrawShading's
    auto [it, fresh] = matched.try_emplace(s.vs->hash);
    if (fresh) {
        it->second.watch = MatchProgramWatch(s.vs->program);
        if (it->second.watch) it->second.glsl = VertexProgramGlsl(s.vs->program, 0xFFFF);
    }
    static std::vector<float> in[16];  // kept: a watched draw allocating its own was a heap call per draw
    for (uint64_t bits = it->second.watch; bits; bits &= bits - 1) {
        const ProgramWatch& w = g_program_watch[size_t(std::countr_zero(bits))];
        if (w.on && !*w.on) continue;
        if (w.water_only && !s.water) continue;
        WatchedDraw d;
        d.vertices = std::min(count, w.vertices);
        for (int r = 0; r < 16; r++) {
            if (!((w.regs >> r) & 1)) continue;
            in[r].resize(size_t(d.vertices) * 4);
            auto out = reinterpret_cast<float (*)[4]>(in[r].data());
            bool read = w.spread ? ReadInputSpread(s, r, start, indices, count, d.vertices, out)
                                 : ReadInput(s, r, start, indices, d.vertices, out);
            if (read) d.v[r] = out;
        }
        d.tex_modes = s.ps ? s.rs[kRsPsTextureModes] : 0;
        d.c = s.vsc.data();
        d.program = s.vs->hash;
        d.glsl = &it->second.glsl;
        w.seen(d);
    }
}

bool SurfaceDepth(const State& s, uint32_t start, uint32_t count, const uint8_t* indices) {
    const SurfaceDepthHook& h = g_surface_depth;
    if (!h.takes || !h.on || !*h.on || !count) return false;
    static std::vector<float> in;  // kept, as WatchDraw's
    WatchedDraw d;
    d.vertices = std::min(count, h.vertices);
    in.resize(size_t(d.vertices) * 4);
    auto out = reinterpret_cast<float (*)[4]>(in.data());
    if (!ReadInputSpread(s, 0, start, indices, count, d.vertices, out)) return false;
    d.v[0] = out;
    d.tex_modes = s.ps ? s.rs[kRsPsTextureModes] : 0;
    if ((s.vs_handle & 1) && s.vs && !s.vs->program.empty()) {
        EnsureProgramHash(s);
        d.program = s.vs->hash;
    }
    return h.takes(d);
}

bool TessellatedDraw(const State& s, uint32_t prim) {
    static const bool any = std::any_of(g_program_shading.begin(), g_program_shading.end(),
                                        [](const ProgramShading& p) { return *p.tess; });
    if (!any || prim < 5) return false;  // triangles, strips, fans, quads, polygons
    ShaderChoice sh;
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    if (!sh.prog) return false;
    EnsureProgramHash(s);
    // DrawShading's texture keys (a hash of each stage's texture, for every draw) only matter when an entry by texture
    // can be tessellated, or the program matches an entry that can: else the draw is not
    static const bool keyed_tess = std::any_of(g_program_shading.begin(), g_program_shading.end(),
                                               [](const ProgramShading& p) { return p.texture_key && *p.tess; });
    if (!keyed_tess) {
        bool maybe = false;
        for (uint64_t m = ProgramShadingMask(s); m && !maybe; m &= m - 1) {
            const ProgramShading& e = g_program_shading[size_t(std::countr_zero(m))];
            maybe = e.on && *e.on && *e.tess;
        }
        if (!maybe) return false;
    }
    uint32_t i = DrawShading(s, sh);
    return i && *g_program_shading[i - 1].tess;
}

namespace {

// per g_program_shading entry: the largest top of each run of its draws (a draw whose top is 0 starts the next) this
// frame and last frame, by the runs' order in the frame
struct ShadingTop {
    std::vector<float> frame, last;
    float x = 0;          // the latest draw's top
    float before = -1;    // the top of the draw before it in its run, -1 when it began one
    int layer = -1, layer_before = -1;  // ProgramShading::top_layers: the latest draw's shell and the shell before it
};
std::vector<ShadingTop> g_shading_tops;
float g_shading_clock = 0;  // xc.y: seconds from the first frame's end to this frame's start
float g_shading_clock_before = 0;  // the frame before's
std::vector<ShadingTop> g_replay_tops;
float g_replay_clock = 0;

}  // namespace

void FillShadingConstants(const State& s, uint32_t shading, DrawConstants& c) {
    const ProgramShading& ps = g_program_shading[shading - 1];
    c.xc[1] = g_shading_clock;
    c.xc[2] = s.ps && ((s.rs[kRsPsTextureModes] >> 15) & 0x1F) ? 1.0f : 0.0f;
    c.xc[3] = ps.level ? float(*ps.level) / 100.0f : 0.0f;
    if (ps.flag) c.xc[0] = *ps.flag ? 1.0f : 0.0f;
    if (ps.fill) {
        const bool reg = ps.fill_register >= 0 && ps.fill_register < int(s.vsc.size());
        ps.fill(c.xs, reg ? s.vsc[size_t(ps.fill_register)].data() : nullptr);
    }
    int top = ps.top;
    if (top < 0 || top >= int(s.vsc.size())) return;
    if (g_shading_tops.size() < g_program_shading.size()) g_shading_tops.resize(g_program_shading.size());
    ShadingTop& t = g_shading_tops[shading - 1];
    float x = s.vsc[size_t(top)][0];
    if (ps.top_layers) {
        const float w = s.vsc[size_t(top)][3];
        const int layer = x > 0 ? int(w) : -1;
        if (layer != t.layer) {
            t.layer_before = layer > t.layer ? t.layer : -1;
            t.layer = layer;
        }
        t.before = x > 0 ? x * float(t.layer_before + 1) / (w + 1) : -1;
        c.xc[0] = x > 0 ? (w + 1) / (float(ps.top_layers) * x) : 0;
        return;
    }
    bool begins = t.frame.empty() || x <= 0;
    t.before = begins ? -1 : t.x;
    t.x = x;
    if (begins) t.frame.push_back(0);
    size_t run = t.frame.size() - 1;
    t.frame[run] = std::max(t.frame[run], x);
    float most = std::max(t.frame[run], run < t.last.size() ? t.last[run] : 0.0f);
    c.xc[0] = most > 0 ? 1 / most : 0;
}

float ShadingBefore(uint32_t shading) {
    return shading - 1 < g_shading_tops.size() ? g_shading_tops[shading - 1].before : -1;
}

namespace {
// NoteDepthOfField's table, FocusField's
constexpr uint32_t kFocusBins = 256;
float g_focus[kFocusBins];
uint64_t g_focus_version = 1;
int g_focus_idle = 2;  // frames ended since a composite last filled g_focus
int g_dof_idle = 2;    // frames ended since a composite was drawn, table or none
// HazeField's: the table as super fur reads it, and what it was made from
int g_smooth_idle = 2;  // frames ended since the renderer drew a composite as a lens blur (NoteSmoothDepthOfField)
float g_haze[kFocusBins];
uint64_t g_haze_version = 1, g_haze_of = 0;
bool g_haze_smooth = false;
}  // namespace

float ShadingClock() { return g_shading_clock; }

void EndShadingFrame() {
    static const auto start = std::chrono::steady_clock::now();
    g_shading_clock_before = g_shading_clock;
    g_shading_clock = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
    for (const ProgramWatch& w : g_program_watch)
        if (w.frame && (!w.on || *w.on)) w.frame();
    for (const TextureWatch& w : g_texture_watch)
        if (w.frame && (!w.on || *w.on)) w.frame();
    if (g_dof_idle < 2) g_dof_idle++;
    if (g_smooth_idle < 2) g_smooth_idle++;
    if (g_focus_idle < 2 && ++g_focus_idle == 2) {  // no depth of field lately: nothing blurs
        std::fill(std::begin(g_focus), std::end(g_focus), 0.0f);
        g_focus_version++;
    }
    for (ShadingTop& t : g_shading_tops) {
        t.last.swap(t.frame);
        t.frame.clear();
    }
}

namespace {

// The register combiners on the CPU, as shaders.cpp's Ps writes them in GLSL, for the alpha a draw outputs: the
// inputs t (stages 0..3), v0, v1 and fog given
using C4 = std::array<float, 4>;
struct Combiners {
    const PixelKey& k;
    const float (*pc)[4];
    C4 t[4], v0, v1, fog, r0{}, r1{};

    C4 Var(uint32_t reg, int stage) const {
        const uint32_t flags = k.count >> 8;
        auto c = [&](int i) { return C4{pc[i][0], pc[i][1], pc[i][2], pc[i][3]}; };
        switch (reg) {
            case 1: return c(stage == 8 ? 16 : (flags & 0x10) ? stage * 2 : 0);
            case 2: return c(stage == 8 ? 17 : (flags & 0x100) ? stage * 2 + 1 : 1);
            case 3: return fog;
            case 4: return v0;
            case 5: return v1;
            case 8: case 9: case 10: case 11: return t[reg - 8];
            case 12: return r0;
            case 13: return r1;
            default: return {};  // zero; the final combiner's sum and product only its rgb reads
        }
    }
    C4* Dest(uint32_t reg) {
        switch (reg) {
            case 4: return &v0;
            case 5: return &v1;
            case 8: case 9: case 10: case 11: return &t[reg - 8];
            case 12: return &r0;
            case 13: return &r1;
            default: return nullptr;
        }
    }
    // an input's channels (rgb, or the alpha half's one in [0]), mapped
    C4 Input(uint32_t v, bool alpha, int stage) const {
        const C4 r = Var(v & 0xF, stage);
        const bool chan = v & 0x10;
        C4 o{};
        for (int i = 0; i < 3; i++) o[i] = alpha ? (chan ? r[3] : r[2]) : (chan ? r[3] : r[i]);
        for (float& x : o) {
            switch (v & 0xE0) {
                case 0x00: x = std::max(x, 0.0f); break;
                case 0x20: x = 1 - std::clamp(x, 0.0f, 1.0f); break;
                case 0x40: x = 2 * std::max(x, 0.0f) - 1; break;
                case 0x60: x = -2 * std::max(x, 0.0f) + 1; break;
                case 0x80: x = std::max(x, 0.0f) - 0.5f; break;
                case 0xA0: x = -std::max(x, 0.0f) + 0.5f; break;
                case 0xC0: break;
                default: x = -x; break;
            }
        }
        return o;
    }
    static float Map(float v, uint32_t m) {
        switch (m) {
            case 0x08: return v - 0.5f;
            case 0x10: return v * 2;
            case 0x18: return (v - 0.5f) * 2;
            case 0x20: return v * 4;
            case 0x30: return v / 2;
            default: return v;
        }
    }
    struct Out {
        C4 ab, cd, ms;
        uint32_t ab_dst, cd_dst, sum_dst, fl;
    };
    Out Half(uint32_t inputs, uint32_t output, bool alpha, int stage) const {
        const C4 A = Input(inputs >> 24, alpha, stage), B = Input((inputs >> 16) & 0xFF, alpha, stage),
                 C = Input((inputs >> 8) & 0xFF, alpha, stage), D = Input(inputs & 0xFF, alpha, stage);
        Out o{{}, {}, {}, (output >> 4) & 0xF, output & 0xF, (output >> 8) & 0xF, output >> 12};
        const int n = alpha ? 1 : 3;
        const uint32_t map = o.fl & 0x38;
        float abd = 0, cdd = 0;
        for (int i = 0; i < n; i++) abd += A[i] * B[i], cdd += C[i] * D[i];
        const bool mux_r0 = ((k.count >> 8) & 1) ? r0[3] >= 0.5f : (uint32_t(std::max(r0[3], 0.0f) * 255) & 1) == 1;
        for (int i = 0; i < n; i++) {
            const float ab = (o.fl & 2) ? abd : A[i] * B[i], cd = (o.fl & 1) ? cdd : C[i] * D[i];
            o.ab[i] = std::clamp(Map(ab, map), -1.0f, 1.0f);
            o.cd[i] = std::clamp(Map(cd, map), -1.0f, 1.0f);
            o.ms[i] = std::clamp(Map((o.fl & 4) ? (mux_r0 ? cd : ab) : ab + cd, map), -1.0f, 1.0f);
        }
        return o;
    }
    void Write(const Out& o, bool alpha) {
        auto put = [&](uint32_t dst, const C4& v) {
            if (C4* r = Dest(dst)) {
                if (alpha) (*r)[3] = v[0];
                else for (int i = 0; i < 3; i++) (*r)[i] = v[i];
            }
        };
        put(o.ab_dst, o.ab);
        if (!alpha && (o.fl & 0x80))
            if (C4* r = Dest(o.ab_dst)) (*r)[3] = o.ab[2];
        put(o.cd_dst, o.cd);
        if (!alpha && (o.fl & 0x40))
            if (C4* r = Dest(o.cd_dst)) (*r)[3] = o.cd[2];
        put(o.sum_dst, o.ms);
    }
    float Alpha() {
        r0 = {0, 0, 0, (k.tex_modes & 0x1F) ? t[0][3] : 1};
        r1 = {};
        const uint32_t n = std::min<uint32_t>(k.count & 0xFF, 8);
        for (uint32_t st = 0; st < n; st++) {
            const Out c = Half(k.rgb_in[st], k.rgb_out[st], false, int(st));
            const Out a = Half(k.a_in[st], k.a_out[st], true, int(st));
            Write(c, false);
            Write(a, true);
        }
        if (k.final_abcd || k.final_efg) return std::max(Input((k.final_efg >> 8) & 0xFF, true, 8)[0], 0.0f);
        return r0[3];
    }
};

}  // namespace

static bool DepthOfFieldComposite(const PixelKey& k, uint32_t dst_blend) {
    return k.programmable && dst_blend == 0x303 && (k.tex[0].flags & kTexDepthBytes) && (k.tex_modes & 0x1F) == 1;
}

bool SkipDepthOfField(const PixelKey& k, uint32_t dst_blend) {
    return !app::Get().depth_of_field && DepthOfFieldComposite(k, dst_blend);
}

bool NoteDepthOfField(const PixelKey& k, const float (*pc)[4], uint32_t dst_blend) {
    if (!DepthOfFieldComposite(k, dst_blend)) return false;
    g_dof_idle = 0;
    // the table worked out again only for a composite of other combiners or constants than the last: each is 4608
    // runs of the combiners on the CPU, 2.2 ms a frame in the bloodbath's intro, whose composite stays the same.
    // XBE_FOCUS_MEMO=0 works it out each time, to compare against
    static const bool memo = [] {
        const char* e = diag::Env("XBE_FOCUS_MEMO");
        return !(e && *e == '0');
    }();
    static PixelKey last_k;
    static float last_pc[18][4];
    static bool last_set = false, last_table = false;  // last_table: the last gave a table (its alpha the depth's alone)
    static uint64_t last_version = 0;  // the table's version it left (an idle spell's clear moves it on)
    if (memo && last_set && last_version == g_focus_version && k == last_k &&
        std::memcmp(last_pc, pc, sizeof(last_pc)) == 0) {
        if (last_table) g_focus_idle = 0;
        return last_table;
    }
    last_k = k;
    std::memcpy(last_pc, pc, sizeof(last_pc));
    last_set = true;
    last_table = false;
    float order[4];
    DepthLayoutOrder(k.tex[0].flags >> kTexDepthLayoutShift, order);
    // the alpha at a depth, with what the CPU doesn't know (the other stages, the vertex colors, fog) at 0 and then at
    // 1: unequal, the alpha isn't the depth's alone
    auto blur = [&](uint32_t z24, bool& depth_only) {
        const uint32_t d = z24 << 8;  // the stencil byte, unknown, 0
        float out[2];
        for (int pass = 0; pass < 2; pass++) {
            const float u = float(pass);
            Combiners cb{k, pc, {}, {u, u, u, u}, {u, u, u, u}, {u, u, u, u}};
            for (int c = 0; c < 4; c++) cb.t[0][c] = float((d >> (uint32_t(order[c]) * 8)) & 255) / 255;
            for (int i = 1; i < 4; i++) cb.t[i] = {u, u, u, u};
            out[pass] = std::min(cb.Alpha(), 1.0f);
        }
        depth_only &= std::fabs(out[0] - out[1]) < 1e-3f;
        return out[0];
    };
    float bins[kFocusBins];
    bool depth_only = true;
    for (uint32_t i = 0; i < kFocusBins && depth_only; i++) {
        float least = 1;
        for (uint32_t m = 0; m <= 256; m += 32)  // the middle byte across its range: the lower bytes count for little
            least = std::min(least, blur(i << 16 | std::min(m, 255u) << 8 | 0x80, depth_only));
        bins[i] = least;
    }
    // XBE_FOCUS_TRACE=1: each new table, as the host depths whose pixels blur over 90% (what super fur takes as
    // blurred away) and the least blur in the table, or why a composite gave none
    static const bool trace = [] {
        const char* e = diag::Env("XBE_FOCUS_TRACE");
        return e && *e && *e != '0';
    }();
    if (!depth_only) {
        static int told = 0;
        if (trace && told++ < 4) LOGR("focus: a depth of field composite whose alpha hangs on more than the depth, no table");
        last_version = g_focus_version;
        return false;
    }
    g_focus_idle = 0;
    last_table = true;
    bool same = true;
    for (uint32_t i = 0; i < kFocusBins; i++) {
        const float v = std::min({bins[i], bins[i ? i - 1 : 0], bins[std::min(i + 1, kFocusBins - 1)]});
        same &= g_focus[i] == v;
        g_focus[i] = v;
    }
    if (!same) g_focus_version++;
    last_version = g_focus_version;
    if (trace && !same) {
        std::string spans;
        float least = 1;
        for (uint32_t i = 0; i < kFocusBins; i++) {
            least = std::min(least, g_focus[i]);
            if (g_focus[i] > 0.9f && (i == 0 || g_focus[i - 1] <= 0.9f)) {
                uint32_t j = i;
                while (j + 1 < kFocusBins && g_focus[j + 1] > 0.9f) j++;
                char span[48];
                snprintf(span, sizeof(span), " %.3f..%.3f", i / 256.0f, (j + 1) / 256.0f);
                spans += span;
            }
        }
        LOGR("focus: table %llu, blurred away at depths%s, least blur %.2f", (unsigned long long)g_focus_version,
             spans.empty() ? " none" : spans.c_str(), least);
    }
    return true;
}

ShadingField FocusField() { return {g_focus, kFocusBins, 1, g_focus_version}; }

void NoteSmoothDepthOfField() { g_smooth_idle = 0; }

// XBE_DOF_RADIUS: the smooth depth of field's widest blur, the disc's radius in console pixels (6.5 unless set): as
// soft as the title's 128x128 copy of its 640x480 frame stretched back, side by side over capture 153413_0's depth
// (the passes rerun in numpy)
float DofRadius() {
    static const float r = [] {
        const char* e = diag::Env("XBE_DOF_RADIUS");
        const float v = e && *e ? float(std::atof(e)) : 0.0f;
        return v > 0 ? v : 6.5f;
    }();
    return r;
}

// the focus: the least blur's depth, the middle of its run of bins (nearer is the near side's)
float DofFocus(const ShadingField& table) {
    uint32_t lo = 0;
    for (uint32_t i = 1; i < table.w; i++)
        if (table.data[i] < table.data[lo]) lo = i;
    uint32_t hi = lo;
    while (hi + 1 < table.w && table.data[hi + 1] <= table.data[lo]) hi++;
    return (float(lo + hi) * 0.5f + 0.5f) / float(table.w);
}

// Super fur takes a pixel over 0.9 of its field as blurred away. The title's cross-fade keeps the sharp frame showing
// under all but its last tenth, strands and all; a lens blur's disc at a quarter of the table's blur is already some
// 1.6 console pixels round (SmoothDepthOfField, 6.5 at 1), wider than a strand, so while it is drawn the table is
// scaled for a quarter to read as 0.9. XBE_FUR_HAZE: that share (0.25 unless set; 0.9 as the title's)
ShadingField HazeField() {
    static const float share = [] {
        const char* e = diag::Env("XBE_FUR_HAZE");
        const float v = e && *e ? float(std::atof(e)) : 0.0f;
        return v > 0 && v <= 1 ? v : 0.25f;
    }();
    const bool smooth = g_smooth_idle < 2;
    if (g_haze_of != g_focus_version || g_haze_smooth != smooth) {
        const float k = smooth ? 0.9f / share : 1.0f;
        for (uint32_t i = 0; i < kFocusBins; i++) g_haze[i] = std::min(g_focus[i] * k, 1.0f);
        g_haze_of = g_focus_version;
        g_haze_smooth = smooth;
        g_haze_version++;
    }
    return {g_haze, kFocusBins, 1, g_haze_version};
}
bool DepthOfFieldLately() { return g_dof_idle < 2; }

void ShadingReplay(bool begin, float t) {
    if (!begin) {
        g_shading_tops.swap(g_replay_tops);
        g_shading_clock = g_replay_clock;
        return;
    }
    g_replay_tops = g_shading_tops;
    g_replay_clock = g_shading_clock;
    for (ShadingTop& top : g_shading_tops) {
        top.frame.clear();
        top.x = 0;
        top.before = -1;
        top.layer = top.layer_before = -1;
    }
    g_shading_clock = g_shading_clock_before + (g_shading_clock - g_shading_clock_before) * t;
}

uint64_t RecordLayout() {
    uint64_t h = 0xCBF29CE484222325ull;  // FNV-1a over each entry's GLSL and settings
    auto mix = [&h](const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ static_cast<const uint8_t*>(p)[i]) * 0x100000001B3ull;
    };
    auto text = [&mix](const char* s) { mix(s ? s : "", s ? std::strlen(s) + 1 : 1); };
    for (const ProgramShading& e : g_program_shading) {
        for (const char* s : {e.match, e.vs, e.ps, e.tess, e.functions, e.pre, e.also[0], e.also[1], e.also[2], e.without,
                              e.fixed_vs})
            text(s);
        mix(&e.texture_key, sizeof(e.texture_key));
        if (e.texture_stage) mix(&e.texture_stage, sizeof(e.texture_stage));
        mix(&e.premultiplied, sizeof(e.premultiplied));
        const int ints[] = {e.top, e.between, e.soft, e.fill != nullptr, e.field != nullptr, e.plain, e.variant != nullptr};
        mix(ints, sizeof(ints));
        mix(&e.depth_alpha, sizeof(e.depth_alpha));
        mix(&e.surface_alpha, sizeof(e.surface_alpha));
    }
    return h == 0xCBF29CE484222325ull ? kRecordLayout : kRecordLayout ^ h;
}

std::string VertexGlsl(const shader_record::VertexEntry& v, const std::vector<uint32_t>& program) {
    const bool motion = v.motion != 0;
    std::string src = v.program ? VertexProgramGlsl(program, v.regs, v.decode, v.shading, motion)
                                : FixedVertexGlsl(v.regs, v.pretransformed, v.decode, v.fixed, motion, v.shading);
    return v.quad ? QuadGlsl(std::move(src)) : src;
}

std::string MotionVertexGlsl(const shader_record::VertexEntry& v, const std::vector<uint32_t>& program) {
    return v.program ? VertexProgramGlsl(program, v.regs, v.decode, v.shading, true)
                     : FixedVertexGlsl(v.regs, v.pretransformed, v.decode, v.fixed, true, v.shading);
}

uint32_t SampledStages(const State& s) {
    uint32_t mask = 0;
    if (s.ps) {
        uint32_t modes = s.rs[kRsPsTextureModes];
        for (int i = 0; i < 4; i++) {
            uint32_t m = (modes >> (i * 5)) & 0x1F;
            if (m && m != 4 && m != 5 && m != 0xA && m != 0x11) mask |= 1u << i;  // none, pass through, clip plane, dots
        }
        return mask;
    }
    for (int i = 0; i < 4 && s.tss[size_t(i)][kTssColorOp] > 1; i++) mask |= 1u << i;  // D3DTOP_DISABLE
    return mask;
}

uint32_t ShadingStages(uint32_t shading) {
    if (!shading || shading > g_program_shading.size()) return 0;
    static std::vector<int> made;  // by entry, -1 not worked out yet; the list is filled before the title boots
    static std::mutex lock;
    std::lock_guard<std::mutex> g(lock);
    if (made.size() != g_program_shading.size()) made.assign(g_program_shading.size(), -1);
    int& m = made[shading - 1];
    if (m >= 0) return uint32_t(m);
    const ProgramShading& e = g_program_shading[shading - 1];
    uint32_t mask = 0;
    auto scan = [&mask](const char* text) {
        if (!text) return;
        const std::string t = text;
        for (int i = 0; i < 4; i++) {
            for (const std::string& name : {"tex" + std::to_string(i), "smp" + std::to_string(i)})
                for (size_t p = t.find(name); p != std::string::npos; p = t.find(name, p + 1)) {
                    const bool before = p > 0 && (std::isalnum(uint8_t(t[p - 1])) || t[p - 1] == '_');
                    const size_t q = p + name.size();
                    const bool after = q < t.size() && (std::isalnum(uint8_t(t[q])) || t[q] == '_');
                    if (!before && !after) mask |= 1u << i;
                }
            if (t.find("texsize[" + std::to_string(i) + "]") != std::string::npos) mask |= 1u << i;
        }
    };
    for (const char* text : {e.vs, e.ps, e.tess, e.functions, e.pre, e.coords, e.also[0], e.also[1], e.also[2]})
        scan(text);
    m = int(mask);
    return mask;
}

void KeyShadingBlend(uint32_t shading, PsoKey& k) {
    constexpr uint32_t kOne = 1, kInvSrcAlpha = 0x303, kAdd = 0x8006;  // D3DBLEND_ONE, INVSRCALPHA, D3DBLENDOP_ADD
    if (!shading || shading > g_program_shading.size() || !k.blend || !g_program_shading[shading - 1].premultiplied)
        return;
    k.src = kOne;
    k.dst = kInvSrcAlpha;
    k.op = kAdd;
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to RGBA bits, D3D12's and Vulkan's alike
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

void KeyDepthStencil(const State& s, const Assembled& a, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: bias in depth buffer units, the target is always 24 bit; the slope stays per host pixel, so an
    // upscaled target pulls a decal in by less, and the projected shadows climb less far up the feet standing in them
    if ((a.topology == Topology::Triangles || a.topology == Topology::Patches) && SimpleState(s, kMSolidOffsetEnable)) {
        k.zbias = int32_t(std::lround(Bits(SimpleState(s, kMDepthOffset)) * kDepth24Max / s.zscale));
        k.zslope = Bits(SimpleState(s, kMSlopeScale));
    }
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;  // not patches: their winding is the tessellator's
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

namespace {

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

}  // namespace

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (ChipFogConstants(s, c.fog)) return;
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    c.fog[0] = Bits(s.rs[kRsFogStart]);
    c.fog[1] = Bits(s.rs[kRsFogEnd]);
    c.fog[2] = Bits(s.rs[kRsFogDensity]);
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    Color(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(CmpIndex(SimpleState(s, kMAlphaFunc))) : kAlphaTestAlways;
    c.misc[2] = float(CmpIndex(s.rs[kRsShadowFunc]));
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
}

namespace {

constexpr float kMaxPointSize = 64;  // the console's largest point

}  // namespace

// a vertex program's oPts is the size; the fixed function takes D3DRS_POINTSIZE, scaled when D3DRS_POINTSCALEENABLE
// is
void FillPointConstants(const State& s, bool vertex_program, bool stage0, DrawConstants& c) {
    c.pts[3] = kMaxPointSize;
    c.ptsk[3] = !s.rs[kRsPointSpriteEnable] ? 0.0f : stage0 ? 2.0f : 1.0f;
    if (vertex_program) return;
    c.pts[0] = Bits(s.rs[kRsPointSize]);
    if (s.rs[kRsPointScaleEnable]) {
        c.pts[1] = float(s.viewport.h);
        c.ptsk[0] = Bits(s.rs[kRsPointScaleA]);
        c.ptsk[1] = Bits(s.rs[kRsPointScaleB]);
        c.ptsk[2] = Bits(s.rs[kRsPointScaleC]);
    }
    // the limits as set, when they make sense
    float lo = Bits(s.rs[kRsPointSizeMin]), hi = Bits(s.rs[kRsPointSizeMax]);
    if (hi > 0 && hi < kMaxPointSize) c.pts[3] = hi;
    if (lo > 0 && lo <= c.pts[3]) c.pts[2] = lo;
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(TextureFactor(s), c.tfactor);
}

namespace {

constexpr float kGlowBoxTexels = 3.0f;  // console texels across the box each wide tap averages

void FillTexelConstants(int i, const TextureDesc& d, bool rt, bool exact, float k, float wide, float box,
                        DrawConstants& c) {
    c.texsize[i][0] = float(d.width);
    c.texsize[i][1] = float(d.height);
    // the console samples pixels at integer positions, D3D12 and Vulkan half a pixel on: targets are read half a
    // texel back, but for those the draw reads exactly where they lie
    if (!rt) return;
    if (!exact) {
        c.texsize[i][2] = -0.5f / (float(d.width) * k);
        c.texsize[i][3] = -0.5f / (float(d.height) * k);
    }
    // a 3 console texel box per tap keeps the console chain's glow width and brightness; other reads name their own
    if (wide > 0) {
        if (box <= 0) box = kGlowBoxTexels;
        float n = std::max(1.0f, std::ceil(box * wide * 0.5f));
        c.spread[i][0] = box / (n * float(d.width) * k);
        c.spread[i][1] = box / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

}  // namespace

void FillTextureConstants(const State& s, const bool rt[4], const bool exact[4], const float k[4],
                          const float wide[4], const float box[4], DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d))
            FillTexelConstants(i, d, rt[i], exact[i], k[i], wide[i], box[i], c);
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

namespace {

void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

}  // namespace

void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c) {
    uint32_t gw = size.w;
    uint32_t gh = size.h;
    // world, view, projection, then the viewport inside the target
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    const auto& v = s.viewport;
    float sx = float(v.w) / gw;
    float sy = float(v.h) / gh;
    float ox = (2.0f * v.x + v.w) / gw - 1;
    float oy = 1 - (2.0f * v.y + v.h) / gh;
    float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
    float full[16];
    MatMul(wvp, vpm, full);
    Transpose(full, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

bool ScreenSpace(const State& s, const Assembled& a, int pos_w) {
    auto flat = [](float x, float y, float z) { return std::fabs(x) < 1e-6f && std::fabs(y) < 1e-6f && std::fabs(z) < 1e-6f; };
    if (a.pretransformed) return true;
    // the fixed function's w is the projection's last column, world and view being affine
    if (!((s.vs_handle & 1) && s.vs && !s.vs->program.empty())) {
        const float* m = s.transforms[kTsProjection].data();
        return flat(m[3], m[7], m[11]);
    }
    if (pos_w == kPosWInput) return true;
    if (pos_w < 0 || size_t(pos_w) >= s.vsc.size()) return false;
    const auto& c = s.vsc[size_t(pos_w)];
    return flat(c[0], c[1], c[2]);
}

namespace {

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

}  // namespace

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

namespace {

// s.vsc holds the 192 vertex shader constants in hardware order: D3D register + 96
constexpr int kVsConstants = 192;
constexpr int kVsConstantBias = 96;

}  // namespace

void CaptureInputs(FILE* f, const State& s, const Assembled& a, const DrawConstants& c) {
    fprintf(f, "\n     verts");
    uint32_t n = 0;
    for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
    for (size_t v = 0; v < std::min<size_t>(16, n ? a.vertices.size() / (n * 4) : 0); v++) {
        fprintf(f, " [");
        for (uint32_t k = 0; k < n * 4; k++) fprintf(f, " %g", a.vertices[v * n * 4 + k]);
        fprintf(f, " ]");
    }
    for (int r = 0; r < kVsConstants; r++) {
        const auto& v = s.vsc[r];
        if (v[0] || v[1] || v[2] || v[3]) {
            fprintf(f, "\n     c%d %g %g %g %g", r - kVsConstantBias, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(f, "\n     pc");
    for (size_t r = 0; r < std::size(c.pc); r++) {
        fprintf(f, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
    }
}

void CaptureConstantChanges(FILE* f, const State& s, std::array<std::array<float, 4>, 192>& prev) {
    fprintf(f, "\n     cset");
    for (int r = 0; r < kVsConstants;) {
        if (s.vsc[size_t(r)] == prev[size_t(r)]) {
            r++;
            continue;
        }
        int e = r;
        while (e + 1 < kVsConstants && s.vsc[size_t(e + 1)] != prev[size_t(e + 1)]) e++;
        if (e == r)
            fprintf(f, " c%d", r - kVsConstantBias);
        else
            fprintf(f, " c%d-c%d", r - kVsConstantBias, e - kVsConstantBias);
        r = e + 1;
    }
    // the values of short runs (4 registers or fewer: not the bone matrices), e.g. a fur shell's offset;
    // XBE_CAPTURE_BONES=1: every run's, the bone palettes too
    static const bool bones = [] {
        const char* v = diag::Env("XBE_CAPTURE_BONES");
        return v && *v && *v != '0';
    }();
    for (int r = 0; r < kVsConstants;) {
        if (s.vsc[size_t(r)] == prev[size_t(r)]) {
            r++;
            continue;
        }
        int e = r;
        while (e + 1 < kVsConstants && s.vsc[size_t(e + 1)] != prev[size_t(e + 1)]) e++;
        if (bones || e - r < 4) {
            for (int k = r; k <= e; k++) {
                const auto& v = s.vsc[size_t(k)];
                fprintf(f, "\n     = c%d %g %g %g %g", k - kVsConstantBias, v[0], v[1], v[2], v[3]);
            }
        }
        r = e + 1;
    }
    prev = s.vsc.v;
}

void CaptureDrawLine(FILE* f, uint32_t index, uint32_t ds_data, const State& s, uint32_t prim, uint32_t count,
                     const PsoKey& k, const DrawConstants& c) {
    fprintf(f,
            "%04u draw rt %08X ds %08X prim %u count %u vs %08X ps %08X blend %u %X %X zen %u %X zwrite %u "
            "zbias %d %.2f cull %u cw %X c0 %.3f %.3f %.3f %.3f",
            index, s.rt.data, ds_data, prim, count, s.vs_handle, s.ps ? s.ps->handle : 0, k.blend, k.src, k.dst,
            k.zen, k.zfunc, k.zwrite, k.zbias, k.zslope, k.cull, k.wmask, c.pc[0][0], c.pc[0][1], c.pc[0][2],
            c.pc[0][3]);
    // stencil as drawn, then the chip's own enable and fail op (the renderer takes those two from the render states)
    fprintf(f, " sten %u func %X ref %02X mask %02X wmask %02X ops %X %X %X chip %X %X", k.sten,
            SimpleState(s, kMStencilFunc), SimpleState(s, kMStencilRef) & 0xFF, SimpleState(s, kMStencilMask) & 0xFF,
            SimpleState(s, kMStencilWriteMask) & 0xFF, s.rs[kRsStencilFail], SimpleState(s, kMStencilZFail),
            SimpleState(s, kMStencilPass), SimpleState(s, kMStencilTestEnable), SimpleState(s, kMStencilFail));
}

FILE* OpenFile(const std::filesystem::path& p, const char* mode) {
#ifdef _WIN32
    std::wstring m(mode, mode + std::strlen(mode));
    return _wfopen(p.c_str(), m.c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}

namespace {

// BMP file and info header: byte offsets of the fields WriteBmp writes
constexpr int kBmpHeaderBytes = 54;
constexpr int kBmpFileSize = 2;
constexpr int kBmpPixelOffset = 10;
constexpr int kBmpInfoSize = 14;
constexpr int kBmpWidth = 18;
constexpr int kBmpHeight = 22;  // negative: rows top down
constexpr int kBmpPlanes = 26;
constexpr int kBmpBitCount = 28;
constexpr int kBmpImageSize = 34;
constexpr uint32_t kBmpInfoBytes = 40;

}  // namespace

void WriteBmp(const std::filesystem::path& p, const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    FILE* f = OpenFile(p, "wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};  // BITMAPFILEHEADER and BITMAPINFOHEADER, top down 32 bit
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, w);
    put(kBmpHeight, uint32_t(-int32_t(h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway. Border
// is read as clamp too: the dung boulders' floor splats drew their quads' outlines in the border color.
// A vertex program has to pass its coordinates through as they are: the throne room candles' flames read 0..1 as
// 2 - v, wrapped onto the flame; clamped, every pixel took the transparent edge row and the flames were gone.
bool UnitTexcoords(const State& s, const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    // the program first, its answer kept on it: one that changes its coordinates needs no look at the vertices
    if ((s.vs_handle & 1) && s.vs && !s.vs->program.empty()) {
        if (s.vs->copies_texcoords < 0) s.vs->copies_texcoords = ProgramCopiesTexcoords(s.vs->program) ? 1 : 0;
        if (!s.vs->copies_texcoords) return false;
    }
    bool any = false;
    for (int r = 0; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

void CountedSkip(const State& s, const char* why) {
    static const bool trace = diag::Env("XBE_TRACE_REPORTS") != nullptr;
    static std::atomic<int> n{0};
    if (trace && s.simple[kMCountEnable >> 2] && n++ < 64) LOGR("gpu: counted draw skipped (%s)", why);
}

// The console gives only stage 3 sprite coordinates. A fixed function point sprite whose stages reach stage 3 samples
// the sprite there; one whose stages end before it runs them on stage 3's texture in stage 0, sampled as stage 3 sets
// it. Conker draws one blood splash both ways, by the stage states earlier draws left: stages 0 to 3 with the sprite
// on stage 3, or stage 0 alone, empty, with the sprite on stage 3, which read as white squares.
bool FixedSprite(const State& s, uint32_t prim) {
    if (prim != kPrimPoints || s.ps || !s.rs[kRsPointSpriteEnable] || !s.textures[3]) return false;
    uint32_t stages = 0;
    while (stages < 4 && s.tss[stages][kTssColorOp] > 1) stages++;  // D3DTOP_DISABLE ends them
    return stages >= 1 && stages < 4;
}

// s as FixedSprite draws it: stage 3's texture and sampling on stage 0, which takes the sprite's coordinates
void SpriteStage(State& s) {
    s.textures[0] = std::exchange(s.textures[3], 0);
    s.palettes[0] = std::exchange(s.palettes[3], 0);
    for (uint32_t i : {kTssAddressU, kTssAddressV, kTssAddressW, kTssMagFilter, kTssMinFilter, kTssMipFilter,
                       kTssMipLodBias, kTssMaxMipLevel, kTssMaxAnisotropy, kTssColorKeyOp, kTssColorSign,
                       kTssAlphaKill, kTssBorderColor, kTssColorKeyColor})
        s.tss.set(0, i, s.tss[3][i]);
}

namespace {

constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;

}  // namespace

GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}

DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

void LogPerf() {
    static PerfClock::time_point perf_start = PerfClock::now();
    static uint64_t perf_frames = 0;
    perf_frames++;
    double el = PerfMs(perf_start);
    if (el >= 1000.0) {
        Perf& p = g_perf;
        double n = double(perf_frames);
        double host = p.draw + p.clear + p.copy + p.present + p.sync;
        LOGR("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f: assemble %.2f bind %.2f [check %.2f, upload %.2f] "
             "compile %.2f; clear %.2f copy %.2f sync %.2f present %.2f [swap %.2f wait %.2f]) other %.2f",
             n * 1000.0 / el, el / n, host / n, p.draw / n, p.assemble / n, p.bind / n, p.sig / n, p.texup / n,
             p.compile / n, p.clear / n, p.copy / n, p.sync / n, p.present / n, p.swap / n, p.wait / n,
             (el - host) / n);
        LOGR("perf: present split: held pictures queued %.2f, DLSS %.2f, submits %.2f, acquires %.2f, pictures drawn "
             "%.2f, overlay %.2f, frame end %.2f, swap %.2f, the rest %.2f",
             p.p_held / n, p.p_dlss / n, p.p_submit / n, p.p_acquire / n, p.p_frame / n, p.p_ui / n,
             (p.p_end - p.wait) / n, p.swap / n,
             (p.present - p.p_held - p.p_dlss - p.p_submit - p.p_acquire - p.p_frame - p.p_ui - p.p_end - p.swap) / n);
        LOGR("perf: draw steps per frame: setup %.2f vs %.2f ps %.2f pso %.2f consts %.2f record %.2f | %.0f of %.0f "
             "draws in the state before (%.0f with registers of their own, %.0f of them run with them), drawn as %.0f runs "
             "(%.0f reused)",
             p.d_setup / n, p.d_vs / n, p.d_ps / n, p.d_pso / n, p.d_consts / n, p.d_record / n, p.fast / n,
             p.draws / n, p.own_constants / n, p.run_constants / n, p.runs / n, p.reused / n);
        {
            uint64_t cyc[5], all = 0;
            for (int i = 0; i < 5; i++) all += cyc[i] = g_perf_rec_cycles[i].exchange(0);
            auto pct = [&](int i) { return all ? 100.0 * double(cyc[i]) / double(all) : 0.0; };
            LOGR("perf: title thread recording draws: state %.0f%% headers %.0f%% command %.0f%% uses %.0f%% "
                 "handover %.0f%%",
                 pct(0), pct(1), pct(2), pct(3), pct(4));
        }
        LOGR("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
             "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | read-backs waited for: %.1f lock, "
             "%.1f NOOVERWRITE",
             g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
             g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
             g_perf_sync_late.exchange(0) / n);
        LOGR("perf: per frame %.0f draws (%.0f raw) %.0fk verts %.1f MB upload %.1f overflow | %.0f checks %.2f MB "
             "hashed | %.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f shrinks, "
             "%.1f read-backs %.1f late | %.1f shell uploads shared | %llu shaders %llu psos this second",
             p.draws / n, p.raw / n, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n, p.sigs / n,
             p.sig_bytes / n / 1048576.0, p.texups / n, p.texup_bytes / n / 1048576.0, p.newtex / n,
             p.targets / n, p.rtups / n, p.shrinks / n, p.syncs / n, p.lates / n, p.shell_shared / n,
             (unsigned long long)p.shaders, (unsigned long long)p.psos);
        if (p.eye_shared) LOGR("perf: stereoscopic 3D: %.0f draws a frame left out of the right eye's passes", p.eye_shared / n);
        if (p.wide_copies) LOGR("perf: %.1f smaller copies of targets a frame for passes averaging them", p.wide_copies / n);
        LOGR("perf: frame's draws again (ReuseDraw) per frame: %.0f drawn, %.2f ms (%.2f us each): find and targets "
             "%.2f, textures %.2f, constants %.2f, recording %.2f, keeping %.2f",
             p.reuse_n / n, (p.reuse_ms[0] + p.reuse_ms[1] + p.reuse_ms[2] + p.reuse_ms[3] + p.reuse_ms[4]) / n,
             p.reuse_n ? (p.reuse_ms[0] + p.reuse_ms[1] + p.reuse_ms[2] + p.reuse_ms[3] + p.reuse_ms[4]) * 1000.0 /
                             double(p.reuse_n)
                       : 0.0,
             p.reuse_ms[0] / n, p.reuse_ms[1] / n, p.reuse_ms[2] / n, p.reuse_ms[3] / n, p.reuse_ms[4] / n);
        LOGR("perf: frame copies per frame: %.1f for draws reading their target (%.1f first, %.1f draws between, "
             "%.1f writes between, %.1f other shader; %.1f shared), %.1f screen, %.1f in the HUD redraw, %.1f 3D copies, "
             "%.1f FSR 3 opaque copies",
             (p.fb_first + p.fb_gap + p.fb_writes + p.fb_ps) / n, p.fb_first / n, p.fb_gap / n, p.fb_writes / n,
             p.fb_ps / n, p.fb_shared / n, p.fb_screen / n, p.fb_hud / n, p.hdr_copies / n, p.fsr_copies / n);
        {
            // the programs that took the most time, with why their draws missed the fast path: changed (state set
            // between), unkept (the draw before not kept), gated (capture, post effects, a surface's depth), inputs
            // (vertex layout or buffers), ring (constants no longer at the ring's end), reads (a register it reads
            // changed), targets; consts: fast, with its registers uploaded (KeptConstants)
            std::vector<std::pair<uint64_t, ProgramPerf>> list(g_perf_programs.begin(), g_perf_programs.end());
            std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
            static const char* const kWhyName[] = {"fast", "changed", "unkept", "gated", "inputs", "ring", "reads",
                                                   "targets", "consts"};
            for (size_t i = 0; i < list.size() && i < 12; i++) {
                const auto& [prog, pp] = list[i];
                std::string why;
                for (int w = 0; w < ProgramPerf::kWhyCount; w++) {
                    if (!pp.why[w]) continue;
                    char part[48];
                    std::snprintf(part, sizeof(part), " %s %.0f", kWhyName[w], pp.why[w] / n);
                    why += part;
                }
                LOGR("perf: programs %2zu: %llX %.2f ms %.0f draws %.1fk verts |%s", i + 1, (unsigned long long)prog,
                     pp.ms / n, pp.draws / n, pp.verts / n / 1000.0, why.c_str());
            }
            g_perf_programs.clear();
        }
        if (g_slow_draw.ms > 0) {
            const SlowDraw& d = g_slow_draw;
            static const char* const kStep[kSlowSteps] = {"assemble", "bind", "checks", "tex uploads", "compile",
                                                          "copy",     "sync", "clear",  "setup",       "vs",
                                                          "ps",       "pso",  "consts", "record"};
            std::string steps;
            for (size_t i = 0; i < kSlowSteps; i++) {
                if (d.steps[i] < 0.01) continue;
                char part[48];
                std::snprintf(part, sizeof(part), " %s %.2f", kStep[i], d.steps[i]);
                steps += part;
            }
            LOGR("perf: slowest draw: %llX %.2f ms, %u vertices, %s%s%s, shading %u |%s | record: pass %.2f binds %.2f "
                 "query %.2f geometry %.2f query end %.2f rest %.2f",
                 (unsigned long long)d.prog, d.ms, d.count, d.way, d.flat ? ", screen space" : "",
                 d.counted ? ", counted" : "", d.shading, steps.c_str(), d.rec[0], d.rec[1], d.rec[2], d.rec[3], d.rec[4],
                 d.rec[5]);
            g_slow_draw = SlowDraw{};
        }
        g_perf = Perf{};
        perf_start = PerfClock::now();
        perf_frames = 0;
    }
}

}  // namespace gpu
