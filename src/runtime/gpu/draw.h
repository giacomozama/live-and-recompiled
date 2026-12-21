#pragma once
// What the renderers share past their APIs: the keys a draw's shaders and pipeline are made from, its constants, the
// title's surfaces as guest memory holds them, the frame captures' text, and the perf diagnostic
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/diag.h"
#include "gpu/shader_record.h"
#include "gpu/shaders.h"
#include "gpu/state.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"

namespace gpu {

// perf diagnostic: where a frame's time goes, logged once a second with diag::Perf. The clock is read only then: tens
// of reads a draw, and a Windows that times with the ACPI timer instead of the TSC makes each a kernel call of ~6 µs,
// which alone held a 900-draw frame to 10 FPS
struct PerfClock {
    using time_point = std::chrono::steady_clock::time_point;
    static time_point now() { return diag::Perf() ? std::chrono::steady_clock::now() : time_point{}; }
};
inline double PerfMs(PerfClock::time_point t) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - t).count();
}
// the timings logged without XBE_PERF (a slow shader or pipeline, the warm-up), rare enough for the real clock
inline double SinceMs(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
struct Perf {
    // milliseconds
    double draw = 0;
    double assemble = 0;
    double bind = 0;
    double sig = 0;
    double texup = 0;
    double compile = 0;
    double clear = 0;
    double copy = 0;
    double present = 0;
    double wait = 0;
    double swap = 0;
    double sync = 0;
    // inside present: held pictures queued (ShowHeld), DLSS (Upscale), submits, swap chain acquires, the pictures'
    // DrawFrame, the overlay (BuildUi), the frame's end (old textures, ResetFrame but its wait)
    double p_held = 0, p_dlss = 0, p_submit = 0, p_acquire = 0, p_frame = 0, p_ui = 0, p_end = 0;
    // inside draw: the steps Draw takes past assembling and binding textures
    double d_setup = 0;   // depth copy check, post effects, ring check, targets
    double d_vs = 0;      // classify, vertex key and shader
    double d_ps = 0;      // pixel key and shader
    double d_pso = 0;     // pipeline key and pipeline
    double d_consts = 0;  // constants filled and uploaded
    double d_record = 0;  // render pass, pipeline, descriptors, viewport, geometry
    // counts and bytes
    uint64_t draws = 0;
    uint64_t verts = 0;
    uint64_t upload = 0;
    uint64_t overflow = 0;
    uint64_t sigs = 0;
    uint64_t shell_shared = 0;  // vertex and index uploads a shell took from the shell before it
    uint64_t sig_bytes = 0;
    uint64_t texups = 0;
    uint64_t texup_bytes = 0;
    uint64_t newtex = 0;
    uint64_t targets = 0;
    uint64_t rtups = 0;
    uint64_t shrinks = 0;
    uint64_t syncs = 0;
    uint64_t psos = 0;
    uint64_t shaders = 0;
    uint64_t raw = 0;
    uint64_t lates = 0;
    uint64_t fast = 0;  // draws that took the kept draw's state up again (FastDraw)
    uint64_t runs = 0;  // runs of fast draws drawn as one
    uint64_t reused = 0;  // runs a frame drawn again took from the frame's own
    uint64_t own_constants = 0;
    uint64_t run_constants = 0;  // of those, joined to a run with their registers (the renderer's constants runs)  // fast draws (or reused runs) with registers of their own uploaded (KeptConstants)
    // copies of a target for draws reading it as they draw to it (Feedback): why each didn't share the copy before
    // (none yet, draws between, a write between, another pixel shader), ProgramShading::screen's, in the HUD drawn
    // again at the output's size, and the 3D picture's copies (KeepHdr3d)
    uint64_t fb_first = 0, fb_gap = 0, fb_writes = 0, fb_ps = 0, fb_shared = 0, fb_screen = 0, fb_hud = 0, hdr_copies = 0, fsr_copies = 0;
    uint64_t redrawn = 0;  // draws a frame drawn again took from the frame's own whole-way draws (ReuseDraw)
    // drawn again the whole way instead: changed for the picture (moved vertices, a decal), the frame's draw not kept
    // (a FastDraw one, fur, a depth pass), or refused (ring, targets, textures)
    uint64_t redraw_changed = 0, redraw_unkept = 0, redraw_refused = 0;
    uint64_t redraw_textures = 0;  // refused: its stages of other kinds than the frame's draw had
    // motion passes' draws: worked out the whole way, taken whole from the frame's first pass, left out
    uint64_t motion_slow = 0, motion_reused = 0, motion_skipped = 0;
    uint64_t motion_same = 0;  // motion draws worked out with the setup of the draw before (MotionSame)
    double motion_slow_ms = 0, motion_reused_ms = 0;  // the backend's time for each kind
    // inside them, logged as 'perf: motion draw steps': worked out (assemble and classify, vertex shader, textures,
    // pixel shader, pipeline, constants, the picture before's constants, recording), then taken from the first pass
    // (constants, the picture before's, recording)
    double ms_steps[11] = {};
    // the frame's whole-way draws drawn again (ReuseDraw), logged as 'perf: frame's draws again': how many drew, and
    // the time of its steps: finding the draw and binding its targets, its stage textures, its constants, recording,
    // keeping its state for the fast draws after it
    uint64_t reuse_n = 0;
    double reuse_ms[5] = {};
};
inline Perf g_perf;
// XBE_PERF: the frame's own draws (not frame generation's) per vertex program (its hash, or the fixed function's
// handle), on the render thread: the time Draw took, how many took the kept draw's state (FastDraw), and why the rest
// did not (ProgramPerf::kWhy), logged as 'perf: programs' with the most time first
struct ProgramPerf {
    enum Why { kFast, kChanged, kUnkept, kGated, kInputs, kRing, kReads, kTargets, kConsts, kWhyCount };
    double ms = 0;
    uint64_t draws = 0, verts = 0;
    uint64_t why[kWhyCount] = {};
};
inline std::unordered_map<uint64_t, ProgramPerf> g_perf_programs;
// XBE_PERF: the frame's own draw (not frame generation's) that took the render thread longest this second, with the
// counters it added to, logged as 'perf: slowest draw'. kSlowSteps: assemble, bind, hash checks, texture uploads,
// compiles, copies, syncs, clears, then Draw's steps setup, vs, ps, pso, consts, record
constexpr size_t kSlowSteps = 14;
struct SlowDraw {
    double ms = 0;
    double steps[kSlowSteps] = {};
    uint64_t prog = 0;
    uint32_t count = 0, shading = 0;
    bool flat = false;
    const char* way = "";  // fast, whole, skipped
    // inside its record step: render pass, binds, query begun, geometry, query ended, the rest
    double rec[6] = {};
    bool counted = false;  // drawn while the title counts visible pixels (an occlusion query)
};
inline SlowDraw g_slow_draw;
inline void SlowSteps(const Perf& p, double* out) {
    const double v[kSlowSteps] = {p.assemble, p.bind,  p.sig,  p.texup, p.compile, p.copy,     p.sync,
                                  p.clear,    p.d_setup, p.d_vs, p.d_ps, p.d_pso,   p.d_consts, p.d_record};
    for (size_t i = 0; i < kSlowSteps; i++) out[i] = v[i];
}
// the milliseconds since t, then t is now
inline double PerfLap(PerfClock::time_point& t) {
    auto now = PerfClock::now();
    double ms = std::chrono::duration<double, std::milli>(now - t).count();
    t = now;
    return ms;
}
struct PerfScope {
    double& acc;
    PerfClock::time_point t = PerfClock::now();
    ~PerfScope() { acc += PerfMs(t); }
};
// each present: the second's lines once one has passed
void LogPerf();

// n bytes onto the end of v in one copy: vector::insert from pointers went a byte at a time, per draw
inline void AppendBytes(std::vector<uint8_t>& v, const void* p, size_t n) {
    // inserted, not resized then copied over: the resize zeroed every byte first (a run's vertices, megabytes a frame)
    if (n) v.insert(v.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
}

// F3 captures only with diag::CaptureDir set
bool CaptureOn();

// the memory byte R G B A take in a 32 bit color format, as texture.cpp decodes it
void DepthByteOrder(uint32_t format, float order[4]);
// which of those orders: 0 ARGB, 1 ABGR, 2 BGRA, 3 RGBA; and the order of each
int DepthByteLayout(uint32_t format);
void DepthLayoutOrder(int layout, float order[4]);
float Bits(uint32_t v);
void Color(uint32_t argb, float* o);
// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207 as 0 to 7, the order D3D12's and Vulkan's comparisons both take
inline uint32_t CmpIndex(uint32_t v) { return v >= 0x200 && v <= 0x207 ? v - 0x200 : 7; }

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// TexInfo::shadow of a depth texture
inline uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
inline uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

// MemSig hashes a surface up to kSigWholeMax bytes whole, a bigger one as evenly spaced samples
constexpr uint32_t kSigWholeMax = 65536;
constexpr uint32_t kSigSamples = 64;
constexpr uint32_t kSigSampleBytes = 64;
uint64_t MemSig(uint32_t data, uint32_t total);

// A renderer's target as guest memory sees it: data, bytes, gw, gh, epoch, sig, drawn and read

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
template <typename T>
bool Changed(const T& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
template <typename T>
bool LatchCpuWrite(T& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
template <typename T>
std::vector<uint8_t> LatchCpuChanges(T& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// PsoKey::wmask: alpha written as the larger of the draw's and the target's, the color blended as the draw sets
// (ProgramShading::unsharpened)
constexpr uint32_t kWmaskAlphaMax = 0x10;
// PsoKey::wmask: the pipeline's fragment shading rate, two pixels wide and/or tall where the GPU has one
// (ProgramShading::coarse)
constexpr uint32_t kWmaskCoarseWide = 0x20;
constexpr uint32_t kWmaskCoarseTall = 0x40;
// PsoKey::wmask: the pipeline draws into the frame's velocity image beside its colour (a second attachment, R16G16
// float), and with kWmaskVelWrite writes it (the pixel shader's second output); without, the attachment is masked off
constexpr uint32_t kWmaskVel = 0x80;
constexpr uint32_t kWmaskVelWrite = 0x100;
struct PsoKey {
    uint64_t vs;
    uint64_t ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t has_rt;
    uint32_t has_ds;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend;
    uint32_t src;
    uint32_t dst;
    uint32_t op;
    uint32_t wmask;  // RGBA bits, and kWmaskAlphaMax
    uint32_t zen;
    uint32_t zwrite;
    uint32_t zfunc;
    uint32_t sten;
    uint32_t sfunc;
    uint32_t smask;
    uint32_t swmask;
    uint32_t sfail;
    uint32_t szfail;
    uint32_t spass;
    uint32_t cull;
    uint32_t ccw;
    uint32_t fill;
    int32_t zbias;
    float zslope;
    uint32_t rtfmt;    // DXGI format of the color target, whichever API draws it
    uint32_t samples;  // of the bound targets
};

// a pipeline in shaders.rec: its shaders by record id, the key with vs and ps zero
struct PipelineEntry {
    uint64_t vs_id;
    uint64_t ps_id;
    PsoKey k;
};
// the motion pass's in shaders.rec, zeroed before they are filled (their padding is hashed): its vertex shader
// (MotionVertexGlsl, instanced: MotionInstancedGlsl over it), its pixel shader (PixelGlsl's motion, plain: without the
// draw's discards) and its pipeline, the key as the motion pass made it and the viewports it takes
struct MotionVertexEntry {
    shader_record::VertexEntry v;
    uint32_t instanced;
    uint32_t pad;
};
struct MotionPixelEntry {
    PixelKey pk;
    uint32_t plain;
};
struct MotionPipelineEntry {
    uint64_t vs_id;
    uint64_t ps_id;
    PsoKey k;
    uint32_t viewports;
};
// the record layouts shaders.rec was written with; bump kRecordRevision when what a record makes changes meaning
// 2: a draw keys no stage its pixel shader doesn't read (DrawTextures::kept, MakePixelKey); pipelines are kept by
// PipelineKey
constexpr uint64_t kRecordRevision = 2;
constexpr uint64_t kRecordLayout = kRecordRevision << 48 | uint64_t(sizeof(PixelKey)) << 32 |
                                   uint64_t(sizeof(PipelineEntry)) << 16 | sizeof(shader_record::VertexEntry);
// kRecordLayout mixed with the game's g_program_shading entries: records name an entry by its place in the list, so
// a list that changed starts shaders.rec over. After the game's init has filled the list
uint64_t RecordLayout();
// program: the words v.program names, unused without one
std::string VertexGlsl(const shader_record::VertexEntry& v, const std::vector<uint32_t>& program);
// the motion pass's vertex shader for the draw (VertexProgramGlsl's motion), never a screen quad's
std::string MotionVertexGlsl(const shader_record::VertexEntry& v, const std::vector<uint32_t>& program);

// a draw's shaders: what they are made from, their cache keys and the hashes the compiles returned
struct ShaderChoice {
    bool prog = false;  // a vertex program, else the fixed function pipeline
    bool quad = false;
    bool fixed_transform = false;  // fixed function on untransformed vertices: the shader reads matrices and lights
    FixedKey fk;
    uint64_t vkey = 0;
    uint64_t vh = 0;
    uint64_t pkey = 0;
    uint64_t ph = 0;
    uint64_t vid = 0;  // shader_record ids
    uint64_t pid = 0;
    uint32_t shading = 0;  // g_program_shading's entry, 1 based: DrawShading
    bool motion = false;   // the vertex shader hands on the position as the picture before had it too (MotionVertexGlsl)
};

// the render target's console size in pixels, or the depth buffer's without one
struct GuestExtent {
    uint32_t w;
    uint32_t h;
};

// a renderer's targets by key: a surface's color or depth target
inline uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }

// a smaller depth surface's console size, above the address bits
constexpr int kKeyWidthShift = 34;
constexpr int kKeyHeightShift = 48;

// a compile's key for the source, entry point and profile: one source can hold several entry points
uint64_t SourceHash(const std::string& src, const char* entry, const char* profile);

constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME
constexpr uint32_t kCullCw = 0x900;          // D3DCULL_CW

// the key a pipeline is made and kept by: k without what each draw sets on the Vulkan renderer's pipelines as
// dynamic state (culling and winding, the depth test, write and compare, the stencil test, ops and masks), which the
// title's code and its patches to the static push buffers change from one object to the next
PsoKey PipelineKey(const PsoKey& k);
// the pipeline as shaders.rec keeps it, its key PipelineKey's
PipelineEntry MakePipelineEntry(const PsoKey& k, const ShaderChoice& sh);

// a pool thread making shaders ahead, below the title's threads
void LowerThreadPriority();

// fn(i) for each i below n on a few threads under the title's, until stop
template <typename Fn>
void ParallelFor(size_t n, const std::atomic<bool>& stop, Fn fn) {
    unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u);
    std::atomic<size_t> next{0};
    auto run = [&] {
        LowerThreadPriority();
        for (size_t i; !stop && (i = next++) < n;) fn(i);
    };
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < threads; t++) pool.emplace_back(run);
    run();
    for (auto& t : pool) t.join();
}

TexKind TextureKind(const TextureDesc& d);

constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled

// a P8 texture's palette: its colors, their address (part of the texture's key) and their hash, all 0 without one
struct StagePalette {
    // not cleared when made (a draw made one for each stage, 1 KB of memset each, much of the render thread's time):
    // only ReadStagePalette sets it, whole, and only when va is not 0
    uint32_t colors[256];
    uint32_t va = 0;
    uint64_t hash = 0;
};
// a P8 texture is decoded with the stage's palette: 256 colors, fewer by the size code in the top two bits
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette);

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;
constexpr uint32_t kTaddressBorder = 4;

inline uint32_t SimpleState(const State& s, uint32_t method) { return s.simple[method >> 2]; }

constexpr uint32_t kQuadVertices = 6;  // a quad drawn as two triangles

// what kind of shaders the draw takes, into sh
void ClassifyShaders(const State& s, const Assembled& a, uint32_t count, ShaderChoice& sh);
// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s);
uint64_t VertexKey(const State& s, const Assembled& a, const ShaderChoice& sh);
// what the draw's vertex shader is made from, as shaders.rec keeps it
shader_record::VertexEntry MakeVertexEntry(const State& s, const Assembled& a, const ShaderChoice& sh);
// the draw's vertex program, empty for the fixed function pipeline
const std::vector<uint32_t>& DrawProgram(const State& s, const ShaderChoice& sh);
// the g_program_shading entry the draw's vertex program takes, 1 based, 0 none or off; after EnsureProgramHash
uint32_t DrawShading(const State& s, const ShaderChoice& sh);
// xc.y's clock: seconds the renderer has run as of the frame's start, a picture's own while frame interpolation
// replays one (ShadingReplay)
float ShadingClock();

// the stages the pixel shader reads: a combiner's by their texture modes (as MakePixelKey takes them), the fixed
// function's up to the first disabled one
uint32_t SampledStages(const State& s);
// the stages g_program_shading's entry (1 based) may read whatever the combiner does: those its GLSL names (texN,
// smpN, texsize[N]); 0 for none. With SampledStages, the stages a draw keys and binds (DrawTextures::kept)
uint32_t ShadingStages(uint32_t shading);

constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;

void KeyBlend(const State& s, PsoKey& k);
// g_program_shading's entry (1 based, 0 none) on k's blend: ProgramShading::premultiplied, after KeyBlend
void KeyShadingBlend(uint32_t shading, PsoKey& k);
constexpr float kDepth24Max = 16777215.0f;  // 2^24 minus 1: a 24 bit depth buffer's units per 1.0
void KeyDepthStencil(const State& s, const Assembled& a, PsoKey& k);
void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k);

// alpha test off: compare always, in CmpIndex terms like the enabled test
constexpr float kAlphaTestAlways = 7.0f;

void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c);
void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c);
// stage0: the sprite's coordinates go to stage 0 (FixedSprite), else to stage 3
void FillPointConstants(const State& s, bool vertex_program, bool stage0, DrawConstants& c);
void FillCombinerConstants(const State& s, DrawConstants& c);
// per stage: rt it samples a render target, exact one read where it lies (no half texel back), k Extension::Sample's,
// wide host texels per console texel of an upscaled target read through spreadtap (0 otherwise), box the console
// texels each of its taps averages (0: kGlowBoxTexels, the glow chain's shrinks)
void FillTextureConstants(const State& s, const bool rt[4], const bool exact[4], const float k[4],
                          const float wide[4], const float box[4], DrawConstants& c);
void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c);
// the draw's triangles are drawn as patches: its program's g_program_shading entry tessellates, and is on;
// before the draw is assembled (the shaders are chosen after)
bool TessellatedDraw(const State& s, uint32_t prim);
// hands a draw of a g_program_watch entry's program to it, ahead of everything else the draw does
void WatchDraw(const State& s, uint32_t start, uint32_t count, const uint8_t* indices);
// g_surface_depth takes the draw (one that blends and tests depth but doesn't write it): its depth goes after it
bool SurfaceDepth(const State& s, uint32_t start, uint32_t count, const uint8_t* indices);
// DrawConstants::xc and xs for the draw's g_program_shading entry, after taking its top constant into its run's largest
void FillShadingConstants(const State& s, uint32_t shading, DrawConstants& c);
// the top of the draw before the latest of the entry's in its run, -1 when the latest began one: after
// FillShadingConstants
float ShadingBefore(uint32_t shading);
// each present: the frame's runs' largest tops become the last frame's, xc.y's clock moves on and the watches
// hear of it
void EndShadingFrame();
// a frame drawn again (frame generation): begin keeps the frame's shading bookkeeping and starts it afresh, the clock t
// of the way from the frame before's; end puts the frame's back
void ShadingReplay(bool begin, float t = 1);
// the same clip w for every vertex: an orthographic projection, or vertices already on the screen (text, menus, full
// screen passes); pos_w is a vertex program's PositionWSource
bool ScreenSpace(const State& s, const Assembled& a, int pos_w);
void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c);

// frame captures: a draw's line without its textures, and a small draw's inputs and constants
void CaptureDrawLine(FILE* f, uint32_t index, uint32_t ds_data, const State& s, uint32_t prim, uint32_t count,
                     const PsoKey& k, const DrawConstants& c);
void CaptureInputs(FILE* f, const State& s, const Assembled& a, const DrawConstants& c);
// the vertex constants that differ from prev (the last captured draw's), which it then takes
void CaptureConstantChanges(FILE* f, const State& s, std::array<std::array<float, 4>, 192>& prev);
FILE* OpenFile(const std::filesystem::path& p, const char* mode);
// a top down 32 bit BMP of w x h BGRA pixels
void WriteBmp(const std::filesystem::path& p, const std::vector<uint8_t>& px, uint32_t w, uint32_t h);

// A small draw whose every float2 input lies in 0..1, see draw.cpp
bool UnitTexcoords(const State& s, const Assembled& a);

// XBE_TRACE_REPORTS: a draw inside a visibility test that never reaches the GPU leaves the test short of its pixels
void CountedSkip(const State& s, const char* why);

constexpr uint32_t kPrimPoints = 1;  // D3DPT_POINTLIST

// a fixed function point sprite whose stages end before stage 3 (draw.cpp), and its state as the console draws it
bool FixedSprite(const State& s, uint32_t prim);
void SpriteStage(State& s);

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
struct GuestRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct GuestPoint {
    int32_t x;
    int32_t y;
};

GuestRect ReadGuestRect(uint32_t rects, uint32_t i);
GuestPoint ReadGuestPoint(uint32_t points, uint32_t i);

// a drawn copy's rect in guest pixels: the source corners and where it lands
struct DrawnRect {
    float x0 = 0;
    float y0 = 0;
    float x1 = 0;
    float y1 = 0;
    float dx = 0;
    float dy = 0;
};

// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i);

// a guest coordinate read as unsigned, times the host scale
inline uint32_t ScaleUnsigned(int32_t v, float sc) { return uint32_t(uint32_t(v) * sc); }

// a drawn copy's taps round down a ratio a hair over a whole number
constexpr float kTapsSlack = 1e-3f;

}  // namespace gpu
