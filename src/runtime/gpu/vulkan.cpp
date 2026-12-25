// The title's Direct3D 8 calls drawn with Vulkan, on GLSL which glslang compiles to SPIR-V.
// Resources move between image layouts; a render pass begins
// lazily on the draw or clear that needs it and ends at the next barrier or copy.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define VOLK_IMPLEMENTATION
#include <volk.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include "gpu/dlss.h"
#include "gpu/dxgi_formats.h"
#include "gpu/fsr3.h"
#include "gpu/fsr3_fg.h"
#include "gpu/vulkan_polyfill.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <map>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include <imgui.h>
#ifndef IMGUI_IMPL_VULKAN_USE_VOLK
#define IMGUI_IMPL_VULKAN_USE_VOLK
#endif
#include <backends/imgui_impl_vulkan.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <smmintrin.h>
#else
#include <arm_neon.h>
#endif
#ifndef _WIN32
#include <dlfcn.h>
#endif

#include "app/app.h"
#include "app/screenshot.h"
#include "app/touch.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/draw.h"
#include "gpu/hud_split.h"
#include "gpu/step_times.h"
#include "gpu/interp.h"
#include "core/simd.h"
#include "gpu/openxr.h"
#include "gpu/room.h"
#include "gpu/sr_present.h"
#include "gpu/stereo.h"
#include "gpu/vulkan_win32.h"
#include "gpu/shader_gen.h"
#include "gpu/shader_record.h"
#include "gpu/glsl.h"
#include "gpu/shaders.h"
#include "gpu/lightmap_stage.h"
#include "gpu/post_glsl.h"
#include "gpu/crt_glsl.h"
#include "gpu/smaa_tex.h"
#include "gpu/cvd_glsl.h"
#include "gpu/fullscreen_glsl.h"
#include "gpu/fsr_glsl.h"
#include "gpu/texture.h"
#include "gpu/texture_pack.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"

namespace gpu {

namespace {

// a and b the same, byte for byte, as memcmp says; inline, 16 bytes at a time. Sizes past what the compiler inlines
// (a sampler's description, a draw's bindings) were a libc call each, some 17 a draw: 4% of a cutscene's render thread
template <typename T>
bool SameBytes(const T& a, const T& b) {
    static_assert(std::is_trivially_copyable_v<T>);
    const uint8_t* x = reinterpret_cast<const uint8_t*>(&a);
    const uint8_t* y = reinterpret_cast<const uint8_t*>(&b);
    size_t i = 0;
#if defined(__x86_64__) || defined(_M_X64)
    __m128i diff = _mm_setzero_si128();
    for (; i + 16 <= sizeof(T); i += 16)
        diff = _mm_or_si128(diff, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(x + i)),
                                                _mm_loadu_si128(reinterpret_cast<const __m128i*>(y + i))));
    if (!_mm_testz_si128(diff, diff)) return false;
#else
    uint8x16_t acc = vdupq_n_u8(0);
    for (; i + 16 <= sizeof(T); i += 16) acc = vorrq_u8(acc, veorq_u8(vld1q_u8(x + i), vld1q_u8(y + i)));
    if (vmaxvq_u8(acc)) return false;
#endif
    for (; i + 4 <= sizeof(T); i += 4) {
        uint32_t u, v;
        std::memcpy(&u, x + i, 4);
        std::memcpy(&v, y + i, 4);
        if (u != v) return false;
    }
    return i == sizeof(T) || std::memcmp(x + i, y + i, sizeof(T) - i) == 0;
}

constexpr int kFrames = 3;
constexpr uint32_t kMaxGen = 4;  // app::Settings::frame_generation's most: pictures per frame
constexpr uint64_t kStaleFrames = 8;  // frames a target may go unused and still be read back
constexpr uint64_t kUploadSize = 64ull << 20;
// a draw starting with less than this left in the frame's ring waits for the GPU and starts the ring over
constexpr uint64_t kUploadReserve = 8ull << 20;
constexpr uint64_t kCbAlign = 256;     // constants in the ring: past every device's minUniformBufferOffsetAlignment
constexpr uint64_t kPassCbBytes = 4096;  // a full screen pass's constants (g_world_effect's the most)
constexpr VkFormat kBgra = VK_FORMAT_B8G8R8A8_UNORM;
// Android says suboptimal on every present of a picture it turns itself (CreateSwapChain's preTransform), which is no
// reason to make the swap chain again; a new size still is (ResizeSwap)
#ifdef __ANDROID__
constexpr bool kSuboptimalRotated = true;
#else
constexpr bool kSuboptimalRotated = false;
#endif
// what a pipeline has static without extended dynamic state (VulkanBackend::eds_) besides the key's culling, depth and
// stencil: each vertex buffer's stride, and whether its topology is a strip. All zero with the extension
struct PipeExtra {
    uint32_t strides[16] = {};
    uint32_t strip = 0;
};
constexpr uint32_t kQueries = 8192;  // occlusion queries in flight, several frames of counted draws
constexpr uint32_t kNoQuery = ~0u;
constexpr size_t kSamplersKept = 2048;  // distinct stage samplers before the cache starts over

// the descriptor set every pipeline takes, pushed per draw: the shaders' b0 b1, t0 to t5 and s0 to s5 (CompileSpirv shifts
// the registers to these); t4 and s4 are a ProgramShading's field, t5 and s5 its copy of the screen, the dummy elsewhere
constexpr uint32_t kBindCb = 0;
constexpr uint32_t kBindTex = 2;
constexpr uint32_t kBindSampler = 8;
constexpr uint32_t kBindViews = kBindSampler - kBindTex;
constexpr uint32_t kBindings = 14;
// a vector's elements left as they are made by resize (no zero fill): the merged run's indices are all written over
// at once, and the fill was a memset of every draw's indices first
template <class T>
struct NoFillAllocator : std::allocator<T> {
    template <class U>
    struct rebind {
        using other = NoFillAllocator<U>;
    };
    NoFillAllocator() = default;
    template <class U>
    NoFillAllocator(const NoFillAllocator<U>&) {}
    template <class U>
    void construct(U* p) {
        ::new (static_cast<void*>(p)) U;
    }
    template <class U, class... A>
    void construct(U* p, A&&... a) {
        ::new (static_cast<void*>(p)) U(std::forward<A>(a)...);
    }
};
// past them, for a constants run's vertex shader alone (RunConstantsGlsl): its draws' registers and each vertex's draw,
// pushed as the run is drawn (FlushRun); the draws' pushes (PushRaw) leave them as they were
constexpr uint32_t kBindRunRegs = 14;
constexpr uint32_t kBindRunDraws = 15;
constexpr uint32_t kLayoutBindings = 16;

// layouts by use, a depth image's attachment layout aside
constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkImageLayout kSrc = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
constexpr VkImageLayout kDst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

// the sRGB formats encode what is written to them; the UNORM of the same channels holds it as it is
static bool IsSrgb(VkFormat f) {
    return f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}
static VkFormat UnormOf(VkFormat f) {
    return f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM
           : f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f;
}

const char* kBlitGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 uvrect; vec4 opts; vec4 opts2; };
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D lut;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
#ifdef XBE_STAGE_VS
layout(location = 0) out vec2 uv;
void main() {
    vec2 t = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(t * vec2(2.0, -2.0) + vec2(-1.0, 1.0), 0.0, 1.0);
    uv = uvrect.xy + t * uvrect.zw;
}
#else
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag;
// the brightness setting: black raised to b (b > 0) or b taken down to black (b < 0), white kept
vec3 Level(vec3 c, float b) { return b >= 0.0 ? b + c * (1.0 - b) : saturate((c + b) / (1.0 + b)); }
)" GPU_CVD_GLSL R"(
void main() {
    vec4 c = vec4(0.0);
    int n = max(int(opts.z), 1);
    vec2 px = fwidth(uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += SAMPLE_LOD(img, ls, uv + px * ((vec2(float(x), float(y)) + 0.5) / float(n) - 0.5), 0.0);
    c /= float(n * n);
    c.rgb *= opts.w;
    if (opts.x > 0.0) c.rgb = vec3(SAMPLE(lut, ps, vec2(c.r, 0.5)).r, SAMPLE(lut, ps, vec2(c.g, 0.5)).g, SAMPLE(lut, ps, vec2(c.b, 0.5)).b);
    if (opts2.y != 0.0) c.rgb = Level(c.rgb, opts2.y);
    if (opts2.x != 1.0) c.rgb = pow(saturate(c.rgb), vec3(opts2.x));
    c.rgb = CvdDisplay(c.rgb, opts2.z);
    frag = vec4(c.rgb, opts.y > 0.0 ? c.a : 1.0);
}
#endif
)";

// VR theater mode's screen: the eye's picture on the screen, as set (a strip along its width)
const char* kXrScreenGlsl = R"(#version 450
// b1: m[4] the rows taking a point of the screen (reference space, with w 1) to clip space; g (half width and height of
// the screen along its surface, the curve's radius (0 flat), its distance); h (the picture's left and right texture
// coordinate, the corner radius, 1 when corners are rounded); k.x 1 where the target is an sRGB format, which encodes
// what is written: the picture's own sRGB encoded colour is decoded first, to come out as it went in
layout(CBUF(1)) uniform B { vec4 m[4]; vec4 g; vec4 h; vec4 k; };
layout(TEXB(0)) uniform texture2D img;
layout(SMPB(0)) uniform sampler ls;
#ifdef XBE_STAGE_VS
const int kSegments = 64;
layout(location = 0) out vec2 uv;
layout(location = 1) out vec2 local;
void main() {
    const int corner[6] = int[6](0, 1, 2, 2, 1, 3);
    int id = gl_VertexIndex;
    int vert = corner[id % 6];
    int col = id / 6 + (vert & 1);
    int row = vert >> 1;  // 0 the top, 1 the bottom
    float s = float(col) / float(kSegments);
    float x = (s - 0.5) * 2.0 * g.x;
    float y = row == 0 ? g.y : -g.y;
    vec3 pos = vec3(x, y, -g.w);
    if (g.z > 0.0) {
        float a = x / g.z;
        pos.x = g.z * sin(a);
        pos.z = -g.w + g.z - g.z * cos(a);
    }
    vec4 q = vec4(pos, 1.0);
    gl_Position = vec4(dot(m[0], q), dot(m[1], q), dot(m[2], q), dot(m[3], q));
    uv = vec2(mix(h.x, h.y, s), float(row));
    local = vec2(x, y);
}
#else
layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 local;
layout(location = 0) out vec4 frag;
// a rounded rectangle on the surface, its edge a pixel wide, over the black the layer is cleared to
float Cover() {
    if (h.w <= 0.0) return 1.0;
    vec2 q = abs(local) - (g.xy - h.z);
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - h.z;
    return saturate(0.5 - d / max(fwidth(d), 1e-6));
}
#if defined(XBE_ENTRY_cover)
// the room's cover: where the screen is drawn, at depth 0 and no colour, so the room behind it is not shaded
void main() {
    if (Cover() - 1e-4 < 0.0) discard;
    gl_FragDepth = 0.0;
    frag = vec4(0.0);
}
#else
void main() {
    vec3 c = SAMPLE(img, ls, uv).rgb;
    if (k.x > 0.0) c = mix(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, lessThanEqual(c, vec3(0.04045)));
    float cover = Cover();
    if (cover - 1e-4 < 0.0) discard;
    c *= cover;
    frag = vec4(c, 1.0);
}
#endif
#endif
)";

// VR theater mode's room (the vr_room setting): the baked scene of gpu/room.h, walls to furniture, drawn before the
// screen. Each corner carries the light baked into it: every light but the screen's in one irradiance (its soft shadows
// and bounces in it), and the screen's in another, which the vertex shader tints by the colour the screen is showing
// (a few taps of the picture) as it plays. The shell's own surfaces (bit 64) are drawn by their material's pattern, a
// model's by its texture; a model's gloss (bits 1 and 2) takes a highlight from the lamp.
static const char* kXrRoomGlsl = R"(#version 450
// b1: m[4] the rows taking a point (world, w 1) to clip space; g (the lamp: position, w its brightness); h (its colour);
// k (the eye, then 1 where the target is an sRGB format, which encodes what is written)
layout(CBUF(1)) uniform B { vec4 m[4]; vec4 g; vec4 h; vec4 k; };
layout(TEXB(0)) uniform texture2D img;
layout(SMPB(0)) uniform sampler ls;
layout(TEXB(1)) uniform texture2D pic;
layout(SMPB(1)) uniform sampler ps1;
#ifdef XBE_STAGE_VS
layout(location = 0) in vec3 ipos;
layout(location = 1) in vec4 ib;
layout(location = 2) in vec2 iuv;
layout(location = 3) in vec4 ilit;
layout(location = 0) out vec3 wpos;
layout(location = 1) out vec3 nrm;
layout(location = 2) out vec2 uv;
layout(location = 3) flat out int bits;
layout(location = 4) out vec3 lit;
vec3 Linear(vec3 c) { return pow(c, vec3(2.2)); }
void main() {
    vec4 pp = vec4(ipos, 1.0);
    gl_Position = vec4(dot(m[0], pp), dot(m[1], pp), dot(m[2], pp), dot(m[3], pp));
    wpos = ipos;
    nrm = (ib.xyz * 255.0 - 128.0) / 127.0;
    uv = iuv;
    bits = int(ib.w * 255.0 + 0.5);
    // the light baked here: what is not the screen's, and the screen's by the colour it shows now (the mean of a grid
    // of taps of the picture, which is as the game drew it: sRGB encoded)
    vec3 tint = vec3(0.0);
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++)
            tint += Linear(textureLod(sampler2D(pic, ps1), vec2((float(i) + 0.5) / 4.0, (float(j) + 0.5) / 4.0), 0.0).rgb);
    tint *= 1.0 / 16.0;
    lit = ilit.rgb * ilit.rgb * 8.0 + ilit.a * ilit.a * 2.0 * tint * 2.2 + vec3(0.012, 0.011, 0.010);
}
#else
layout(location = 0) in vec3 wpos;
layout(location = 1) in vec3 nrm;
layout(location = 2) in vec2 uv;
layout(location = 3) flat in int bits;
layout(location = 4) in vec3 lit;
layout(location = 0) out vec4 frag;
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
// a box (its low and high corners) met by a ray: the near hit's distance and face normal
bool HitBox(vec3 o, vec3 d, vec3 lo, vec3 hi, out float t, out vec3 n) {
    vec3 inv = 1.0 / (d + vec3(1e-6) * vec3(d.x >= 0.0 ? 1.0 : -1.0, d.y >= 0.0 ? 1.0 : -1.0, d.z >= 0.0 ? 1.0 : -1.0));
    vec3 a = (lo - o) * inv, b = (hi - o) * inv;
    vec3 mn = min(a, b), mx = max(a, b);
    float tn = max(max(mn.x, mn.y), mn.z), tf = min(min(mx.x, mx.y), mx.z);
    t = tn;
    n = -sign(d) * step(mn.yzx, mn.xyz) * step(mn.zxy, mn.xyz);
    return tf >= max(tn, 0.0);
}
// the night outside the window, by the eye's ray: a horizon glow, stars, the moon, and three tower blocks (boxes 26, 48
// and 90 m out) whose faces are patterned with lit windows, which fade to their average where a pixel spans several
vec3 City(vec3 eye, vec3 wp) {
    vec3 d = normalize(wp - eye);
    float ang = length(fwidth(d));
    vec3 horizon = vec3(0.075, 0.05, 0.07);
    vec3 col = mix(horizon, vec3(0.008, 0.016, 0.045), smoothstep(-0.05, 0.55, d.y));
    vec2 sp = d.zy / max(d.x, 0.2) * 220.0;
    col += vec3(0.8, 0.85, 1.0) * step(0.99, hash(floor(sp))) * smoothstep(0.35, 0.0, length(fract(sp) - 0.5)) * smoothstep(0.05, 0.3, d.y) * 0.7;
    vec3 md = normalize(vec3(0.8, 0.42, 0.1));
    float mc = dot(d, md);
    col += vec3(0.9, 0.95, 1.1) * 2.4 * smoothstep(0.99935, 0.9997, mc) + vec3(0.2, 0.26, 0.4) * 0.12 * smoothstep(0.985, 1.0, mc);
    const float G = -16.0;
    float best = 1e9;
    for (int k = 0; k < 3; k++) {
        vec3 c = k == 0 ? vec3(26.0, 0.0, -13.0) : (k == 1 ? vec3(48.0, 0.0, -26.0) : vec3(90.0, 0.0, -48.0));
        vec3 hs = k == 0 ? vec3(4.0, 22.0, 3.5) : (k == 1 ? vec3(7.0, 38.0, 6.0) : vec3(9.0, 46.0, 8.0));
        float t;
        vec3 n;
        if (!HitBox(eye, d, vec3(c.x - hs.x, G, c.z - hs.z), vec3(c.x + hs.x, G + hs.y, c.z + hs.z), t, n) || t > best) continue;
        best = t;
        vec3 hit = eye + d * t;
        float haze = 1.0 - exp(-t / 110.0);
        vec3 body = mix(vec3(0.011, 0.013, 0.024), horizon * 0.8, haze * 0.8) * (n.x != 0.0 ? 1.0 : 0.6);
        vec3 win = vec3(0.0);
        if (n.y == 0.0) {
            vec2 cs = vec2(2.0, 3.2);
            vec2 loc = vec2(n.x != 0.0 ? hit.z : hit.x, hit.y - G) / cs;
            vec2 fr = fract(loc);
            vec2 id = floor(loc) + vec2(float(k) * 31.7 + (n.x != 0.0 ? 0.0 : 100.0), float(k));
            float lit = step(0.6, hash(id));
            float a = hash(id.yx + 3.7);
            vec3 lc = mix(vec3(1.0, 0.68, 0.32), vec3(0.55, 0.75, 1.0), step(0.78, a)) * (0.45 + 0.5 * a);
            float inwin = step(0.2, fr.x) * step(fr.x, 0.8) * step(0.25, fr.y) * step(fr.y, 0.75) * step(1.0, loc.y);
            win = mix(lc * lit * inwin, lc * 0.4 * 0.3, smoothstep(0.35, 1.0, ang * t / cs.x)) * (1.0 - haze * 0.6);
        }
        col = body + win;
    }
    return col;
}
// the shell's looks, by material: the base the baker lit them as, with a pattern about it
vec3 Shell(int mt, vec3 p, vec3 n, vec3 eye, out vec3 glow) {
    float alongZ = abs(n.x) > 0.5 ? p.z : p.x;
    vec3 col = vec3(0.2);
    glow = vec3(0.0);
    if (mt == 0) {
        col = vec3(0.33, 0.20, 0.13);
        if (p.y < -0.35) {
            col = vec3(0.17, 0.09, 0.055);
            col *= 0.85 + 0.15 * step(0.06, fract(alongZ / 0.45));
        }
    } else if (mt == 1) {
        float plank = floor(p.x / 0.16);
        float seg = floor(p.z * 0.45 + hash(vec2(plank, 1.0)) * 9.0);
        col = vec3(0.16, 0.08, 0.035) * (0.6 + 0.8 * hash(vec2(plank, seg)));
        col *= 0.8 + 0.2 * smoothstep(0.0, 0.05, fract(p.x / 0.16));
    } else if (mt == 2) {
        vec2 q = abs(p.xz - vec2(0.0, -0.6)) / vec2(1.7, 1.25);
        float e = max(q.x, q.y);
        col = vec3(0.12, 0.03, 0.03);
        float diamond = fract((q.x + q.y) * 5.0);
        col = mix(col, vec3(0.20, 0.10, 0.03), step(0.88, diamond) * step(e, 0.78));
        if (e > 0.78) col = vec3(0.02, 0.03, 0.07);
        if (e > 0.82 && e < 0.9) col = vec3(0.22, 0.16, 0.08);
        col *= 0.9 + 0.2 * hash(floor(p.xz * 60.0));
    } else if (mt == 4) {
        col = vec3(0.07, 0.03, 0.012) * (0.85 + 0.3 * (0.5 + 0.5 * sin(alongZ * 55.0 + p.y * 9.0)));
    } else if (mt == 5) {
        glow = vec3(1.0, 0.70, 0.40) * 1.8;
        col = vec3(0.0);
    } else if (mt == 9) {
        glow = City(eye, p);
        col = vec3(0.0);
    } else if (mt == 11) {
        col = vec3(0.012, 0.045, 0.025) * (0.85 + 0.3 * (0.5 + 0.5 * sin(alongZ * 40.0)));
    } else if (mt == 12) {
        col = vec3(0.30, 0.25, 0.20);
    } else {
        col = vec3(0.005, 0.005, 0.006);
    }
    return col;
}
void main() {
    vec3 n = normalize(nrm);
    vec3 eye = k.xyz;
    vec3 v = normalize(eye - wpos);
    vec3 albedo = vec3(0.5), glow = vec3(0.0);
    if ((bits & 64) != 0) {
        albedo = Shell(int(uv.x + 0.5), wpos, n, eye, glow);
    } else {
        vec4 t = SAMPLE(img, ls, uv);
        if ((bits & 16) != 0) {
            if (t.a < 0.5) discard;
            if (dot(n, v) < 0.0) n = -n;  // leaves are seen from both sides
        }
        if ((bits & 32) != 0) glow = t.rgb * 2.6, albedo = vec3(0.0);
        else albedo = t.rgb;
    }
    vec3 c = albedo * lit + glow;
    // a highlight of the lamp on glossy things, as far as that light reaches them
    float gloss = float(bits & 3) / 3.0;
    if (gloss > 0.0 && (bits & 64) == 0) {
        vec3 d = g.xyz - wpos;
        float r2 = dot(d, d);
        vec3 l = d * inversesqrt(r2);
        vec3 hv = normalize(l + v);
        float lum = dot(lit, vec3(0.3, 0.5, 0.2));
        float sp = pow(max(dot(n, hv), 0.0), mix(14.0, 110.0, gloss)) * gloss * smoothstep(0.0, 0.3, dot(n, l));
        c += h.rgb * sp * g.w * 0.5 * clamp(lum * 0.7, 0.0, 1.0) / (1.0 + 0.4 * r2);
    }
    c = 1.0 - exp(-c * 1.7);
    if (k.w < 0.5) c = pow(c, vec3(1.0 / 2.2));
    frag = vec4(c, 1.0);
    // the window's sky is behind everything outside it (the towers are real models out there): a depth just short of the far
    gl_FragDepth = ((bits & 64) != 0 && int(uv.x + 0.5) == 9) ? 0.99999 : gl_FragCoord.z;
}
#endif
)";

// the display calibration's test patterns (g_calibrate) in the picture's place, as a signal put through the brightness
// and gamma settings as the picture is (kBlitGlsl). p: the window's size, the pattern, the power; q.x the black level.
// 1 black level: squares a little above black; 2 gamma: a square at the grey that has half of white's light against
// lines of black and white, alike at gamma 2.2; 3 paper white: a white card over a grey scale; 4 (the peak) black here,
// kHdrGlsl draws it
const char* kCalibGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; };
)" GPU_FS_BEGIN R"(
float Level(float c, float b) { return b >= 0.0 ? b + c * (1.0 - b) : saturate((c + b) / (1.0 + b)); }
bool Box(vec2 v, vec2 at, vec2 half_size) { return all(lessThanEqual(abs(v - at), half_size)); }
float Pattern(vec2 px) {
    // in heights, from the top's middle; the patterns sit above the calibration panel
    vec2 v = vec2((px.x - p.x * 0.5) / p.y, px.y / p.y);
    const float y = 0.36;
    int mode = int(p.z);
    if (mode == 1) {
        const float steps[4] = float[4](0.02, 0.04, 0.07, 0.12);
        for (int k = 0; k < 4; k++)
            if (Box(v, vec2((float(k) - 1.5) * 0.2, y), vec2(0.06))) return steps[k];
        return 0.0;
    }
    if (mode == 2) {
        if (Box(v, vec2(0.0, y), vec2(0.08))) return pow(0.5, 1.0 / 2.2);
        if (Box(v, vec2(0.0, y), vec2(0.42, 0.18))) return (int(px.y) & 1) != 0 ? 1.0 : 0.0;
        return 0.0;
    }
    if (mode == 3) {
        if (Box(v, vec2(0.0, y - 0.07), vec2(0.3, 0.1))) return 1.0;
        if (Box(v, vec2(0.0, y + 0.13), vec2(0.55, 0.045))) return min(floor((v.x + 0.55) / 0.1), 10.0) / 10.0;
        return 0.05;
    }
    return 0.0;
}
vec4 ps() {
    float c = Pattern(gl_FragCoord.xy);
    if (q.x != 0.0) c = Level(c, q.x);
    c = pow(saturate(c), p.w);
    return vec4(c, c, c, 1.0);
}
#if defined(XBE_ENTRY_ps)
void main() { frag = ps(); }
#endif
)" GPU_FS_END R"(
)";

// stereoscopic 3D with no 3D display: the two eyes' pictures (t0 the left, t1 the right, each a rectangle of its
// texture: b1 the left's, the right's, then the mode) into one. 0 red-cyan glasses; 1 and 2 stand in for a lenticular
// display's weave, as a test of the weaver's plumbing: columns of one eye and the other, or slanted stripes
const char* kStereoMixGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 lrect; vec4 rrect; vec4 opts; vec4 opts2; vec4 opts3; };
layout(TEXB(0)) uniform texture2D left;
layout(TEXB(1)) uniform texture2D right;
layout(SMPB(0)) uniform sampler ls;
)" GPU_FS_BEGIN R"(
vec4 ps() {
    vec3 l = SAMPLE_LOD(left, ls, lrect.xy + uv * lrect.zw, 0.0).rgb;
    vec3 r = SAMPLE_LOD(right, ls, rrect.xy + uv * rrect.zw, 0.0).rgb;
    int mode = int(opts.x);
    if (mode == 0) {
        // red-cyan. opts.z picks how the colours are made: 0 Dubois' least squares matrices for a pair of typical filters
        // (each eye's picture is mixed from all three channels, so a red object shows in both eyes), 1 half colour (the
        // left eye's grey as the red, the right eye's green and blue), 2 grayscale (both eyes' greys, which leave no
        // colour for the eyes to disagree on)
        vec3 o;
        if (opts.z > 1.5) {
            o = vec3(dot(l, vec3(0.299, 0.587, 0.114)), dot(r, vec3(0.299, 0.587, 0.114)), 0.0);
            o.b = o.g;
        } else if (opts.z > 0.5) {
            o = vec3(dot(l, vec3(0.299, 0.587, 0.114)), r.g, r.b);
        } else {
            o = vec3(dot(l, vec3(0.437, 0.449, 0.164)) + dot(r, vec3(-0.011, -0.032, -0.007)),
                     dot(l, vec3(-0.062, -0.062, -0.024)) + dot(r, vec3(0.377, 0.761, 0.009)),
                     dot(l, vec3(-0.048, -0.050, -0.017)) + dot(r, vec3(-0.026, -0.093, 1.234)));
        }
        // the test pattern for the leaks, over a corner of the picture: the red eye's field is one grey, the cyan eye's
        // picture three squares (green, both, blue) on black. What the red lens shows of a square is its leak
        if (opts2.z > 0.5 && uv.x > 0.55 && uv.x < 0.97 && uv.y > 0.1 && uv.y < 0.5) {
            float t = (uv.x - 0.55) / 0.42 * 3.0;
            float cell = floor(t);
            float u = fract(t), v = (uv.y - 0.1) / 0.4;
            bool in_square = u > 0.1 && u < 0.9 && v > 0.1 && v < 0.9;
            o = vec3(0.73, 0.0, 0.0);  // linear 0.5
            if (in_square) o.gb = vec2(cell < 1.5 ? 1.0 : 0.0, cell > 0.5 ? 1.0 : 0.0);
        }
        // the channel gains, after the pattern, which they are to be seen on too
        o *= vec3(opts.y, opts3.x, opts.w);
        // each lens lets some of the other eye's light through: the red lens some of the cyan picture, the cyan lens some
        // of the red. What it adds is taken out of the picture its eye is shown, in linear light (a channel with too
        // little to take it from goes dark: the rest of the ghost cannot be removed)
        if (opts2.x > 0.0) {
            vec3 c = pow(clamp(o, 0.0, 1.0), vec3(2.2));
            float seen_red = opts2.x * 0.5 * (c.g + c.b);  // the ghost in the red eye
            float seen_cyan = opts2.x * c.r;               // the ghost in the cyan eye
            c.r = max(c.r - seen_red, 0.0);
            c.gb = max(c.gb - seen_cyan, 0.0);
            o = pow(c, vec3(1.0 / 2.2));
        }
        // what the settings above dimmed, brought back: the eyes' light together, so the ratio between them (which sets
        // how much of one shows in the other) stays. What goes past white rolls off softly instead of clipping, each eye
        // on its own (the red, and the green and blue together, so the cyan eye's colour is kept): up to the knee it is
        // as it was, and the top of the range (gain times white) is mapped onto white
        float gain = opts3.y;
        if (gain > 1.0) {
            vec3 c = min(pow(max(o, 0.0), vec3(2.2)) * gain, vec3(gain));
            const float knee = 0.5;
            float a = (gain - knee) / (1.0 - knee);
            float er = c.r, ec = max(c.g, c.b);
            if (er > knee) {
                float t = (er - knee) / (gain - knee);
                c.r = knee + (1.0 - knee) * a * t / (1.0 + (a - 1.0) * t);
            }
            if (ec > knee) {
                float t = (ec - knee) / (gain - knee);
                c.gb *= (knee + (1.0 - knee) * a * t / (1.0 + (a - 1.0) * t)) / ec;
            }
            o = pow(c, vec3(1.0 / 2.2));
        }
        return vec4(clamp(o, 0.0, 1.0), 1.0);
    }
    float phase = mode == 1 ? gl_FragCoord.x : gl_FragCoord.x + gl_FragCoord.y * (1.0 / 3.0);
    return vec4(fract(phase * 0.5) < 0.5 ? l : r, 1.0);
}
#if defined(XBE_ENTRY_ps)
void main() { frag = ps(); }
#endif
)" GPU_FS_END R"(
)";

const char* kDepthGlsl = R"(#version 450
layout(TEXB(0)) uniform texture2D img;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
#if defined(XBE_ENTRY_psmain)
void main() { gl_FragDepth = SAMPLE_LOD(img, ps, uv, 0.0).r; }
#endif
)" GPU_FS_END R"(
)";

// the picture behind the host menu, blurred (Redisplay): hblur takes the whole picture at t0 down to half its size and
// blurs it across, vblur blurs that down. b1: px the target's 1 / size, and the spread of a tap in its pixels (0: none)
const char* kMenuBlurGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; };
layout(TEXB(0)) uniform texture2D a;
layout(SMPB(0)) uniform sampler ls;
)" GPU_FS_BEGIN R"(
vec4 Blur(vec2 uv, vec2 dir) {
    vec4 sum = vec4(0.0);
    float weights = 0.0;
    for (int k = -4; k <= 4; k++) {
        float wt = exp(-float(k * k) / 8.0);
        sum += SAMPLE_LOD(a, ls, uv + dir * float(k), 0.0) * wt;
        weights += wt;
    }
    return sum / weights;
}
#if defined(XBE_ENTRY_hblur)
void main() { frag = Blur(uv, vec2(px.x * px.z, 0.0)); }
#elif defined(XBE_ENTRY_vblur)
void main() { frag = Blur(uv, vec2(0.0, px.y * px.z)); }
#endif
)" GPU_FS_END R"(
)";

// the welcome screen's backdrop (app::RunWelcome), a placeholder: a dark gradient with soft glows drifting over it,
// darker at the edges. b1: p.x the seconds since it showed, p.y the window's width over its height, p.z the fade
const char* kWelcomeGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; };
)" GPU_FS_BEGIN R"(
float Hash(vec2 q) { return fract(sin(dot(q, vec2(12.9898, 78.233))) * 43758.5453); }
float Glow(vec2 q, vec2 at, float reach) { vec2 d = q - at; return exp(-dot(d, d) * reach); }
vec4 ps() {
    float t = p.x;
    vec2 q = vec2((uv.x - 0.5) * p.y, uv.y - 0.5);
    vec3 c = mix(vec3(0.030, 0.026, 0.050), vec3(0.065, 0.035, 0.080), uv.y);
    c += vec3(0.95, 0.45, 0.12) * 0.22 * Glow(q, vec2(sin(t * 0.13) * 0.55, cos(t * 0.11) * 0.30), 5.0);
    c += vec3(0.15, 0.45, 0.85) * 0.18 * Glow(q, vec2(cos(t * 0.09 + 2.0) * 0.60, sin(t * 0.15 + 1.0) * 0.32), 4.0);
    c += vec3(0.55, 0.20, 0.70) * 0.14 * Glow(q, vec2(sin(t * 0.07 + 4.0) * 0.40, cos(t * 0.12 + 3.0) * 0.35), 6.0);
    c += 0.012 * sin(q.x * 6.0 + q.y * 4.0 + t * 0.4);
    c *= 1.0 - 0.55 * saturate(dot(q, q) / (0.25 * p.y * p.y + 0.25));
    c += (Hash(gl_FragCoord.xy + fract(t)) - 0.5) / 255.0;  // dithered, no banding in the dark
    return vec4(saturate(c) * p.z, 1.0);
}
#if defined(XBE_ENTRY_ps)
void main() { frag = ps(); }
#endif
)" GPU_FS_END R"(
)";

// a depth buffer's depth and stencil read pixel for pixel, the first sample of each when MS is defined: depth writes
// the depth, stencilbit keeps the pixels whose stencil has bit opts.x. A stencil view reads the stencil in its first
// channel (D3D12's in its second).
const char* kDepthStencilCopyGlsl = R"(#version 450
layout(CBUF(1)) uniform B { uvec4 opts; };
#ifdef MS
layout(TEXB(0)) uniform texture2DMS img;
layout(TEXB(1)) uniform utexture2DMS sten;
float depthat(ivec2 p) { return texelFetch(img, p, 0).x; }
uint stencilat(ivec2 p) { return texelFetch(sten, p, 0).x; }
#else
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform utexture2D sten;
float depthat(ivec2 p) { return texelFetch(img, p, 0).x; }
uint stencilat(ivec2 p) { return texelFetch(sten, p, 0).x; }
#endif
)" GPU_FS_BEGIN R"(
// opts.yz: source pixels per target pixel (as floats), nearest: 1 for a copy of the same size
ivec2 at() { return ivec2(gl_FragCoord.xy * uintBitsToFloat(opts.yz)); }
#if defined(XBE_ENTRY_depth)
void main() { gl_FragDepth = depthat(at()); }
#elif defined(XBE_ENTRY_stencilbit)
void main() { if (((stencilat(at()) >> opts.x) & 1u) == 0u) discard; }
#endif
)" GPU_FS_END R"(
)";


// D3DBLEND, the console uses GL values
VkBlendFactor Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 0x300: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
        case 0x301: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
        case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 0x306: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
        case 0x307: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

// D3DBLENDOP, GL values
VkBlendOp BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return VK_BLEND_OP_SUBTRACT;
        case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 0x8007: return VK_BLEND_OP_MIN;
        case 0x8008: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

VkCompareOp Cmp(uint32_t v) { return VkCompareOp(CmpIndex(v)); }

// D3DSTENCILOP, GL values
VkStencilOp StencilOp(uint32_t v) {
    switch (v) {
        case 0: return VK_STENCIL_OP_ZERO;
        case 0x1E01: return VK_STENCIL_OP_REPLACE;
        case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 0x150A: return VK_STENCIL_OP_INVERT;
        case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}

// D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 clamp to edge
VkSamplerAddressMode Address(uint32_t v) {
    switch (v) {
        case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

// the DXGI formats the pipeline key and Assemble name, as Vulkan's
VkFormat VkFormatOf(uint32_t dxgi) {
    switch (dxgi) {
        case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case DXGI_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
        case DXGI_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
        case DXGI_FORMAT_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
        case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
        case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16_SINT: return VK_FORMAT_R16_SINT;
        case DXGI_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
        case DXGI_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
        case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

// a color target's format as the pipeline key names it, D3D12's way, so shaders.rec serves both renderers
uint32_t DxgiOf(VkFormat f) { return f == kBgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_UNKNOWN; }

bool HasStencil(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }
bool IsDepth(VkFormat f) { return HasStencil(f) || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM; }
bool IsBlock(VkFormat f) {
    return f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC2_UNORM_BLOCK || f == VK_FORMAT_BC3_UNORM_BLOCK;
}
// bytes per texel, or per 4x4 block
uint32_t TexelBytes(VkFormat f) {
    if (f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK) return 8;
    if (IsBlock(f)) return 16;
    return 4;
}

// what the resources' destructors release through: one backend at a time
struct Handles {
    VkDevice dev = VK_NULL_HANDLE;
    VmaAllocator vma = nullptr;
} g_vk;

struct Image : std::enable_shared_from_this<Image> {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;              // null: the swap chain's
    VkDeviceMemory memory = VK_NULL_HANDLE;     // a texture of another device's, imported (win32::ImportTexture)
    VkImageView view = VK_NULL_HANDLE;          // every aspect: a color image sampled, any image as an attachment
    VkImageView depth_view = VK_NULL_HANDLE;    // a depth and stencil image's depth, sampled
    VkImageView stencil_view = VK_NULL_HANDLE;  // and its stencil
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t w = 1, h = 1, d = 1;
    uint32_t layers = 1;  // an array's: rendered to all at once (EnsureRendering), a shader picking the layer
    uint32_t base_layer = 0;  // the first layer a view of an array's covers (the XR screen's eye)
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // the last time it was made writable (Transition), no two images' alike: a copy made of it since is still its
    // picture while this hasn't moved, as reading it takes it out of the layouts it is written in
    uint64_t wrote = 0;
    ~Image() {
        for (VkImageView v : {view, depth_view, stencil_view}) {
            if (v) vkDestroyImageView(g_vk.dev, v, nullptr);
        }
        if (alloc) vmaDestroyImage(g_vk.vma, image, alloc);
        if (memory) {
            vkDestroyImage(g_vk.dev, image, nullptr);
            vkFreeMemory(g_vk.dev, memory, nullptr);
        }
    }
    // the view a shader samples
    VkImageView Sampled() const { return depth_view ? depth_view : view; }
};
using ImageRef = std::shared_ptr<Image>;

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0;
    ~Buffer() {
        if (alloc) vmaDestroyBuffer(g_vk.vma, buf, alloc);
    }
};
using BufferRef = std::shared_ptr<Buffer>;

// Vulkan objects released once the GPU is past the frame that last used them
struct Deferred {
    std::function<void()> release;
    ~Deferred() {
        if (release) release();
    }
};

struct ImageSpec {
    VkFormat fmt = kBgra;
    uint32_t w = 1, h = 1, d = 1, levels = 1, layers = 1;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
};

// a console surface the renderer draws into, ext.h's Target without the extension's parts
struct Target {
    ImageRef res;
    bool depth = false;
    uint32_t gw = 0, gh = 0, w = 0, h = 0;
    uint32_t data = 0, bytes = 0;
    uint64_t epoch = 0, sig = 0;  // last lock seen, guest memory as last matched
    bool drawn = false;           // the GPU wrote it since the last readback
    bool grab = false;            // made at the frame's size as the frame grab (FrameGrab)
    TextureDesc guest;            // a 32 bit color surface as guest memory lays it out (SyncAll); width 0 otherwise
    float boost = 1;              // its size past the render scale as made (TargetBoost)
    std::vector<uint8_t> read;    // what Sync left in guest memory
    ImageRef fb;                  // copy read by draws that sample the target they render to
    uint64_t fb_draw = 0;         // the draw fb was copied for, which its other stages reading the target share
    // the last draw that read fb, its pixel shader and writes_ then: the next draw, same shader, nothing between,
    // reads the same copy (Feedback's run)
    uint64_t fb_reader = 0, fb_writes = 0;
    uint32_t fb_ps = 0;
    // a depth target read as a 32 bit color texture: its bytes as color, R the top depth byte (DepthBytes)
    ImageRef zb;
    VkFormat fmt = kBgra;
    // multisampling (app::Settings::msaa): draws and clears go to ms, res takes them back before it is read
    ImageRef ms;
    bool ms_ahead = false;   // ms drawn since res last took it
    bool res_ahead = false;  // res written since ms last took it
    // res at 1 / wide_d of its size, each texel the mean of that many across and down, for a pass that averages it
    // over many texels a tap (WideSource); wide_of: res's Image::wrote when it was made
    ImageRef wide;
    uint64_t wide_of = 0;
    uint32_t wide_d = 0;
    // stereoscopic 3D (VulkanBackend::EyeShare): the right eye's pass it is the same in as in the left's, its draws
    // and clears left out there; and the working out of that, over the left pass's writes and reads
    uint64_t eye_shared = 0;
    uint64_t eye_stamp = 0;  // the left pass it was written in
    bool eye_cand = false, eye_dep = false, eye_read = false;
    const char* eye_why = "";  // XBE_EYE_TRACE: why it isn't shared
};

struct Tex {
    ImageRef res;
    TextureDesc d;
    uint32_t levels = 1;
    uint64_t sig = 0;
    uint64_t whole = 0;  // every byte hashed, as sig is at its last upload
    uint64_t frame = 0;
    uint64_t palette = 0;  // hash of the colors a P8 texture was decoded with
    uint8_t sign = 0;      // channels uploaded offset by 128 (OffsetSigned)
    Host dxt = Host::None;  // DXT blocks decoded to BGRA on upload, on a GPU without BC textures
    // a level's lightmap: a material's light layer (LightLayer, looked up again when its generation moves on) that a
    // draw multiplies in (MultipliesStage). Its smoothed larger copy, made by the lightmap worker and bound in its
    // place once there, dropped when the texture's bytes change
    bool lightmap = false;
    bool light_layer = false;
    uint32_t light_layers_gen = 0;
    std::shared_ptr<struct LightmapJob> lm_job;
    ImageRef lm;
    uint32_t lm_levels = 1;
    uint32_t lm_params = 0;  // LightmapParams lm or lm_job was made with
    // a glyph atlas drawn again from the player's font (FontAtlas): its picture, bound in the title's place
    ImageRef font;
    uint32_t font_levels = 1;
    uint64_t font_id = 0;   // FontAtlas::id it was made from
    uint64_t font_sig = 0;  // sig of the title's texels it was made over
    // a picture drawn in its place (Replacement), found by the texels' hash at each upload: its image once made
    int repl = -1;
    bool repl_checked = false;  // looked for since the last upload
    uint64_t repl_tags = 0;     // ReplacementTags when looked for
    ImageRef repl_img;
    uint32_t repl_levels = 1;
    // a picture drawn from its own texels changed (RedrawFn), found by pack_key: its image once made
    ImageRef redraw_img;
    uint32_t redraw_levels = 1;
    RedrawTrack redraw;
    // a texture pack's picture (gpu::pack), found by the texels' key at each upload: drawn in its place, shift levels
    // above the title's level 0
    ImageRef pack_img;
    uint32_t pack_levels = 1, pack_shift = 0;
    uint64_t pack_key = 0;
    bool pack_key_due = false;  // uploaded without a pack: the key worked out at a bind while a redraw is set
    bool pack_wait = false;  // the pack is making it: asked again at each bind
    // one the title writes again within seconds plays something (a movie, a scrolling sign): never replaced
    bool pack_dynamic = false;
    uint32_t uploads = 0;
    uint64_t last_upload = 0;
};

// one lightmap for the worker: level 0 as BGRA texels, or the DXT blocks it decodes first
struct LightmapJob {
    Host host = Host::BGRA8;
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0, scale = 1;
    float along = 5;
    // the smoother's picture with its levels (SmoothLightmapGpu), ready to sample; none where it failed, and the
    // title's lightmap stays
    ImageRef image;
    uint32_t image_levels = 0;
    std::atomic<bool> done{false};
};

// what a VkSampler is made from, hashed for the cache
struct SamplerDesc {
    uint32_t min = 0, mag = 0, mip = 0;  // VkFilter, VkFilter, VkSamplerMipmapMode
    uint32_t u = 0, v = 0, w = 0;        // VkSamplerAddressMode
    float bias = 0, min_lod = 0, max_lod = 0;
    uint32_t aniso = 1;    // 1: off
    uint32_t compare = 0;  // VkCompareOp + 1, 0: no comparison
    float border[4] = {};
};

// Blit's settings past the source and its rectangle
struct BlitOptions {
    bool gamma = false;       // through the gamma lookup
    bool alpha = false;       // the source's alpha, else 1
    uint32_t taps = 1;        // n x n box filter per pixel
    float mul = 1;            // color scale
    float power = 1;          // the color raised to it, after the gamma lookup
    float level = 0;          // the brightness setting's black level (kBlitGlsl Level), before power
    VkFormat rtv = kBgra;     // the target's format
    bool over = false;        // premultiplied over the target, which keeps its alpha
    uint32_t samples = 1;     // the target's
    uint32_t cvd = 0;         // a colour vision deficiency simulated (g_cvd_sim), the picture put on screen only
};

// Shrink's settings past the source and the size
struct ShrinkOptions {
    uint32_t taps = 1;
    ImageRef into;  // a copy from an earlier call to draw over again
    float mul = 1;
};

// a draw's four texture stages: BindStageTexturesAndTargets fills them, the constants, views and samplers read them
struct DrawTextures {
    TexInfo info[4];
    VkImageView view[4] = {};    // null: nothing bound, the stage reads a dummy of its kind
    Image* res[4] = {};
    uint32_t levels[4] = {1, 1, 1, 1};
    bool rt[4] = {};            // stage samples a render target
    uint32_t sampled = 0xF;     // bit per stage the pixel shader reads: the others are bound nothing
    // stages kept though the combiner doesn't read them: those the draw's shading names (ShadingStages); the other
    // stages it doesn't read keep no TexInfo and no texture, so the texture the title left bound there from an
    // earlier draw makes no pixel shader of its own (and no upload). All four outside Draw's paths
    uint32_t kept = 0xF;
    float k[4] = {1, 1, 1, 1};  // texels per render scale texel
    float wide[4] = {};         // host texels per console texel of a target read through spreadtap, 0 otherwise
    float box[4] = {};          // console texels each of those taps averages, 0 for the glow chain's 3
    bool exact[4] = {};         // stage samples a target where it lies, without the half texel back
    bool smooth[4] = {};        // stage samples a smoothed lightmap (Tex::lm): its levels are ours, filtered across
    uint32_t lod[4] = {};       // levels a texture pack's picture has above the title's level 0 (Tex::pack_img)
    VkImageView screen = VK_NULL_HANDLE;  // ProgramShading::screen's copy of the target, null without one
};

using Spirv = std::vector<uint32_t>;
using SpirvRef = std::shared_ptr<const Spirv>;

constexpr size_t kConstRegs = 192;  // State::vsc, the cbuffer c
// the registers of c read, a bit each. Same visits the set bits alone: a draw compares only the registers its shaders
// read, and a bitset's walk over all 192 to find them was most of that
struct ConstReads {
    std::array<uint64_t, kConstRegs / 64> w{};
    ConstReads& set() {
        w.fill(~0ull);
        return *this;
    }
    void set(size_t i) { w[i >> 6] |= 1ull << (i & 63); }
    bool operator[](size_t i) const { return w[i >> 6] >> (i & 63) & 1; }
    ConstReads& operator|=(const ConstReads& o) {
        for (size_t k = 0; k < w.size(); k++) w[k] |= o.w[k];
        return *this;
    }
    // the registers read, from src to dst (both laid out as c); all of them in one copy when it indexes c
    void Copy(void* dst, const std::array<float, 4>* src) const {
        bool all = true;
        for (uint64_t m : w) all &= m == ~0ull;
        if (all) {
            std::memcpy(dst, src, kConstRegs * 16);
            return;
        }
        for (size_t k = 0; k < w.size(); k++)
            for (uint64_t m = w[k]; m; m &= m - 1) {
                size_t i = k * 64 + size_t(__builtin_ctzll(m));
                std::memcpy(static_cast<uint8_t*>(dst) + i * 16, &src[i], 16);
            }
    }
    bool operator==(const ConstReads& o) const { return w == o.w; }
    // now and before hold the same in every register read
    bool Same(const std::array<float, 4>* now, const std::array<float, 4>* before) const {
        for (size_t k = 0; k < w.size(); k++)
            for (uint64_t m = w[k]; m; m &= m - 1) {
                size_t i = k * 64 + size_t(__builtin_ctzll(m));
                if (std::memcmp(&now[i], &before[i], sizeof(now[i])) != 0) return false;
            }
        return true;
    }
};

// a draw's shaders, and the SPIR-V Compile returned
struct DrawShaders : ShaderChoice {
    const Spirv* vs_code = nullptr;
    const Spirv* ps_code = nullptr;
    ConstReads reads;  // the registers of c the two read
};

// the registers of c an GLSL source reads: every one when it indexes c by anything but a number
ConstReads ReadsOf(const std::string& src) {
    ConstReads r;
    for (size_t p = src.find("c["); p != std::string::npos; p = src.find("c[", p + 2)) {
        if (p > 0 && (std::isalnum(static_cast<unsigned char>(src[p - 1])) || src[p - 1] == '_')) continue;  // pc[, tc[
        size_t q = p + 2;
        size_t n = 0;
        while (q < src.size() && std::isdigit(static_cast<unsigned char>(src[q])) && n < kConstRegs)
            n = n * 10 + size_t(src[q++] - '0');
        if (q == p + 2 || q >= src.size() || src[q] != ']') return r.set();
        if (n < kConstRegs) r.set(n);  // the declaration's c[192] is no read
    }
    return r;
}

// a full screen pass's pipeline past its shaders
struct FullScreenDesc {
    VkFormat color = VK_FORMAT_UNDEFINED;  // none: depth only
    bool depth = false;                    // a depth attachment
    VkFormat depth_format = VK_FORMAT_UNDEFINED;  // where not the renderer's own
    uint32_t samples = 1;
    int blend = 0;        // 1 premultiplied over the target, which keeps its alpha; 2 by the blend constant
    int ds = 0;           // 1 depth written, always passing; 3 depth tested and written; 2 stencil bit stencil_bit set where the shader keeps
    bool mesh = false;    // the room's vertices (room::Vertex) in vertex buffer 0
    bool no_color = false;  // writes no colour (a depth pass)
    bool foveated = false;  // shaded at the rate the pass's shading rate image says
    int stencil_bit = 0;
};

EShLanguage StageOf(const char* profile) {
    switch (profile[0]) {
        case 'v': return EShLangVertex;
        case 'g': return EShLangGeometry;
        case 'h': return EShLangTessControl;
        case 'd': return EShLangTessEvaluation;
        case 'c': return EShLangCompute;
        default: return EShLangFragment;
    }
}

// the GLSL to SPIR-V, any thread: registers bN, tN, sN at bindings kBindCb + N, kBindTex + N, kBindSampler + N; a
// vertex input at its register's location, what the stages hand on in declaration order
// SPIR-V 1.6 for a Vulkan 1.3 device, 1.3 for one on 1.1 or 1.2 (PickDevice sets it before any shader compiles)
bool g_spirv_1_6 = true;
// a GPU without geometry shaders (MoltenVK on macOS): points drawn as the API's own, sized by the vertex shader
// (XBE_POINTSIZE) and their sprites' corners read from the point coordinate (XBE_POINTCOORD); PickDevice sets it
bool g_point_size = false;
// the vertex stage's position declared invariant (SPIR-V's Invariant on BuiltIn Position): MoltenVK, whose Metal compiles
// with fast math and keeps two shaders' positions bit equal only for an invariant one ([[position, invariant]] and
// preserveInvariance). The motion pass's vertex shaders are the draw's own program again, tested EQUAL against the depth
// it wrote: without it the depths came a step apart over whole surfaces, in stripes and triangles, which kept no motion
bool g_invariant_position = false;

// Invariant after each BuiltIn Position decoration of a vertex or tessellation evaluation shader (glslang has no
// way to say it: precise only keeps a computation from being contracted)
void MarkPositionInvariant(Spirv& spv) {
    constexpr uint32_t kOpDecorate = 71, kOpMemberDecorate = 72, kBuiltIn = 11, kPosition = 0, kInvariant = 18;
    Spirv out;
    out.reserve(spv.size() + 8);
    size_t i = 0;
    for (; i < 5 && i < spv.size(); i++) out.push_back(spv[i]);
    while (i < spv.size()) {
        const uint32_t n = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (n == 0 || i + n > spv.size()) return;  // malformed: left as it is
        out.insert(out.end(), spv.begin() + std::ptrdiff_t(i), spv.begin() + std::ptrdiff_t(i + n));
        if (op == kOpDecorate && n == 4 && spv[i + 2] == kBuiltIn && spv[i + 3] == kPosition) {
            out.insert(out.end(), {(3u << 16) | kOpDecorate, spv[i + 1], kInvariant});
        } else if (op == kOpMemberDecorate && n == 5 && spv[i + 3] == kBuiltIn && spv[i + 4] == kPosition) {
            out.insert(out.end(), {(4u << 16) | kOpMemberDecorate, spv[i + 1], spv[i + 2], kInvariant});
        }
        i += n;
    }
    spv = std::move(out);
}
// spirv.bin's stamp past the compiler's version and the target: bump it when CompileSpirv makes other SPIR-V of the
// same source (its preamble, bindings, options)
constexpr uint32_t kSpirvRevision = 1;

bool CompileSpirv(const std::string& src, const char* entry, const char* profile, Spirv& out, std::string& err) {
    if (!glsl::IsGlsl(src)) {
        err = "not a GLSL source";
        return false;
    }
    glsl::Target target;  // the bindings Vulkan has: kBindCb, kBindTex, kBindSampler
    target.vulkan13 = g_spirv_1_6;
    target.cb = kBindCb, target.tex = kBindTex, target.smp = kBindSampler;
    // a GPU without geometry shaders: points as the API's own (the vertex shader sizes them, the pixel shader reads
    // the corner of the sprite from the point coordinate)
    if (g_point_size) target.defines = "#define XBE_POINT_SIZE\n";
    if (!glsl::Compile(src, entry, profile, target, out, err)) return false;
    const EShLanguage stage = StageOf(profile);
    if (g_invariant_position && (stage == EShLangVertex || stage == EShLangTessEvaluation)) MarkPositionInvariant(out);
    return true;
}

VKAPI_ATTR VkBool32 VKAPI_CALL DebugMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                            VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* d,
                                            void*) {
    static std::atomic<int> n{0};
    if (n++ >= 1000) return VK_FALSE;
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) LOGE("vulkan: %s", d->pMessage);
    else LOGW("vulkan: %s", d->pMessage);
    return VK_FALSE;
}

// the window's client area
VkExtent2D WindowExtent() {
    VkExtent2D e{};
    app::PixelSize(e.width, e.height);
    return e;
}

VkPrimitiveTopology PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    if (a.topology == Topology::Lines) return a.strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    if (a.topology == Topology::Patches) return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    return a.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// the pipeline's topology class; the draw sets the topology itself
VkPrimitiveTopology TopologyClass(uint32_t topo) {
    switch (topo) {
        case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case uint32_t(Topology::Patches): return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

SamplerDesc StageSampler(const State& s, int i, const DrawTextures& stages, bool clamp, uint32_t aniso) {
    SamplerDesc sd;
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter];
    uint32_t min = t[kTssMinFilter];
    uint32_t mip = t[kTssMipFilter];
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    sd.min = lin(min) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sd.mag = lin(mag) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sd.mip = mip == kTexfLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    uint32_t an = anisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    if (aniso && lin(min) && mip && stages.levels[i] > 1 && !stages.info[i].shadow) an = aniso;
    if (an > 1) {
        // D3D12's anisotropic filter is linear in every direction
        sd.min = sd.mag = VK_FILTER_LINEAR;
        sd.mip = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sd.aniso = std::min<uint32_t>(an, 16);
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap and border are read as clamp
    auto unit = [&](uint32_t m) { return clamp && (m == kTaddressWrap || m == kTaddressBorder) ? kTaddressClamp : m; };
    sd.u = Address(unit(t[kTssAddressU]));
    sd.v = Address(unit(t[kTssAddressV]));
    sd.w = Address(t[kTssAddressW]);
    sd.bias = Bits(t[kTssMipLodBias]);
    // a pack's picture: the title's largest level is past the picture's own larger ones
    sd.min_lod = float(t[kTssMaxMipLevel] ? t[kTssMaxMipLevel] + stages.lod[i] : 0);
    sd.max_lod = mip ? VK_LOD_CLAMP_NONE : sd.min_lod;
    Color(t[kTssBorderColor], sd.border);
    if (stages.smooth[i]) {
        // a smoothed lightmap's levels go from its larger size down: the title's own size is two levels in
        sd.min = sd.mag = VK_FILTER_LINEAR;
        sd.mip = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sd.bias = sd.min_lod = 0;
        sd.max_lod = VK_LOD_CLAMP_NONE;
        if (aniso > 1) sd.aniso = std::min<uint32_t>(aniso, 16);
    }
    if (stages.info[i].shadow) {
        // the console tests texel OP r, Vulkan tests r OP texel
        static const uint8_t swap[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        sd.min = sd.mag = lin(min) || lin(mag) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sd.mip = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sd.compare = swap[CmpIndex(s.rs[kRsShadowFunc])] + 1u;
        sd.aniso = 1;
    }
    return sd;
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.res && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height &&
           tx.d.depth == d.depth && tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

// XBE_MOTION_VIEW=1..3: motion vectors for the frame's pictures, shown over them (kMotionViewGlsl); 0 when unset
int MotionView() {
    static const int view = [] {
        const char* e = diag::Env("XBE_MOTION_VIEW");
        return e ? std::clamp(std::atoi(e), 0, 3) : 0;
    }();
    return view;
}

bool MotionWanted() { return MotionView() != 0; }

// the module's lines: what goes wrong or is missing is for the user's log, what runs as it should only for debug builds
void DlssLog(const char* line) {
    static const char* const trouble[] = {"failed", "refused", "isn't available", "no ", "missing", "too old", "not "};
    bool bad = false;
    for (const char* t : trouble) bad = bad || strstr(line, t);
    if (bad) LOGR("%s", line);
    else LOGI("%s", line);
}

// the DLSS module beside the executable (gpu/dlss.h), null when it isn't there or is of another version
const XbeDlssApi* LoadDlss() {
#ifdef _WIN32
    HMODULE m = LoadLibraryW((app::ExeDir() / L"xbe_dlss.dll").c_str());
    if (!m) {
        LOGR("dlss: no DLSS module beside the game (xbe_dlss.dll, error %lu)", GetLastError());
        return nullptr;
    }
    auto get = reinterpret_cast<PFN_xbe_dlss_api>(reinterpret_cast<void*>(GetProcAddress(m, XBE_DLSS_API_EXPORT)));
#else
    void* m = dlopen((app::ExeDir() / "libxbe_dlss.so").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m) {
        LOGR("dlss: no DLSS module beside the game (%s)", dlerror());
        return nullptr;
    }
    auto get = reinterpret_cast<PFN_xbe_dlss_api>(dlsym(m, XBE_DLSS_API_EXPORT));
#endif
    const XbeDlssApi* api = get ? get(XBE_DLSS_API_VERSION) : nullptr;
    if (!api) LOGW("dlss: the DLSS module beside the game is of another version");
    return api;
}

// the names the list has all of, among the extensions there are
bool HasAll(const std::vector<VkExtensionProperties>& there, uint32_t n, const char* const* names) {
    for (uint32_t i = 0; i < n; i++) {
        bool found = false;
        for (const VkExtensionProperties& e : there) found = found || std::strcmp(e.extensionName, names[i]) == 0;
        if (!found) {
            LOGR("dlss: %s missing", names[i]);
            return false;
        }
    }
    return true;
}

// names added to the list once each
void AddNames(std::vector<const char*>& list, uint32_t n, const char* const* names) {
    for (uint32_t i = 0; i < n; i++)
        if (std::none_of(list.begin(), list.end(), [&](const char* e) { return std::strcmp(e, names[i]) == 0; }))
            list.push_back(names[i]);
}

// Halton's sequence in base b at i, from 1: low discrepancy, the jitter's offsets
float Halton(uint32_t i, uint32_t b) {
    float f = 1, r = 0;
    for (; i; i /= b) {
        f /= float(b);
        r += f * float(i % b);
    }
    return r;
}

class VulkanBackend final : public Backend {
public:
    ~VulkanBackend() override;
    bool Init(uint32_t width, uint32_t height) override;
    // a GPU with what the renderer needs, asked before there is a window (VulkanUsable)
    bool Probe() { return CreateInstance() && PickDevice(); }
    // no target is made before the title's device: the scale follows the size at once
    void SetGuestSize(uint32_t width, uint32_t height) override {
        guest_w_ = width;
        guest_h_ = height;
        LoadSettings();
    }
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Changed(bool any) override { same_state_ = !any; }
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) override;
    void Present(const Surface& front) override;
    void Redisplay(bool blur) override;
    void ApplyFade();
    bool Due(std::chrono::steady_clock::time_point& at) override {
        if (held_.empty()) return false;
        TimeHeld(false);  // under the render thread's lock: Show submits
        const auto now = std::chrono::steady_clock::now();
        const Held& h = held_.front();
        // one not yet submitted whose frame the GPU is done with: due now (ShowDue shows only what is due, and the
        // render thread between batches never got to it, the frame's pictures going up together at the next frame);
        // the GPU not done with the first yet: looked at again shortly
        if (h.cmd && Completed() >= h.after) at = now;
        else at = h.after ? now + std::chrono::microseconds(500) : h.at;
        return true;
    }
    void Show() override;
    // adaptive frame interpolation (AutoInterp) may show fewer than the swap chain was made for
    // the pictures the frame's draws are drawn again for: one with FSR 3's frame generation (fg_on_), which makes the
    // picture between from the frame's own and the one before (FrameGenerate)
    uint32_t Pictures() override {
        return cap_ || !HaveChain() || minimised_ || fg_on_ ? 1 : std::clamp(interp_pics_, 1u, swap_gen_);
    }
    uint32_t PictureTimes(float* t, float& step) override;
    double InStep();
    bool Light() const override { return light_; }
    bool LightAhead();
    void Keep(const Surface& front, bool own) override;
    void Between(const Surface& front, uint32_t i) override;
    stereo::Cameras Stereo() override;
    void Eye(int eye) override {
        FlushRun();
        eye_ = eye;
        if (eye) EyeShare();
    }
    void BetweenRight(const Surface& front, uint32_t slot) override;
    void Replaying(bool on) override {
        FlushRun();
        if (on && !hud_.rolled) {  // the frame's draws again take its own boxes
            hud_.Roll(guest_w_);
            hud_.rolled = true;
        }
        if (!on && replay_) replay_draws_ = pass_serial_;  // the picture's draws, for its FinishFront (HudAt::total)
        replay_ = on;
        if (on) EyeBegin();
        pass_serial_ = skip_to_ = 0;
        kept_run_next_ = kept_draw_next_ = 0;
        as_drawn_ = false;
        // a picture drawn again is its slot's until the next one starts (its Between, its motion pass); its depth for
        // the motion pass kept afresh
        if (on) {
            pic_slot_ = replays_++;
            motion_late_ = motion_blocked_ = false;
        }
    }
    bool Skips() const override { return replay_ && pass_serial_ + 1 <= skip_to_; }  // as Draw's first check
    void AsDrawn(bool same) override { as_drawn_ = same; }
    void Uncounted() override { uncounted_ = true; }
    void Pass() override {
        if (replay_) pass_serial_++;
    }
    bool MotionInDraw() override;
    void MotionScale(uint32_t slot, float scale) override { vel_scale_[slot % kMaxGen] = scale; }
    void DrawWas(bool paired, const Before& was) override {
        was_in_ = &was;
        was_paired_ = paired;
    }
    bool MotionEyes() override;
    void StashMotion(int eye, uint32_t slot) override;
    uint32_t PicSlot() override { return pic_slot_; }
    // XBE_INTERP_RECORD: the pictures shown, kept at the console's size w x h, and F4's saving of them
    void RecordPictures(const std::vector<Image*>& sources, const std::vector<std::string>& notes, uint32_t w, uint32_t h);
    void SaveRecorded();
    void Sync(uint32_t data, uint32_t size) override;
    void SyncAll() override;
    void SyncLate(uint32_t data) override;
    bool DeliverLate(uint32_t data) override;
    void RecordLate(uint32_t data) override;
    void Flush() override {
        FlushRun();
        Submit(true);
    }
    void SetGamma(const uint8_t* ramp) override;
    void ClearReport() override { counted_.clear(); }
    void Note(const char* text) override {
        if (cap_) fprintf(cap_, "     note %s\n", text);
    }
    void PausePicture(bool keep, const Surface& target, bool shown) override;
    bool PausePictures() const override { return true; }
    // done once the commands being recorded, the next fence value, have run
    void GetReport(uint32_t report) override { reports_.push_back({report, counted_, fence_value_ + 1, query_ring_.Taken()}); }

private:
    // The descriptor sets a device without push descriptors (a Quest 2's driver, which is 1.3 without the extension)
    // takes in their place: each push a new set from pools reset with the command pool, the bindings it leaves alone
    // copied from the one before (PushGraphics)
    struct SetPool {
        std::vector<VkDescriptorPool> pools;
        size_t at = 0;
        VkDescriptorSet cur = VK_NULL_HANDLE;  // the last set bound
        uint32_t mask = 0;                     // the bindings of it that hold something
        void Reset(VkDevice dev) {
            for (size_t i = 0; i < pools.size() && i <= at; i++) vkResetDescriptorPool(dev, pools[i], 0);
            at = 0;
            cur = VK_NULL_HANDLE;
            mask = 0;
        }
        void Destroy(VkDevice dev) {
            for (VkDescriptorPool p : pools) vkDestroyDescriptorPool(dev, p, nullptr);
            pools.clear();
            at = 0;
            cur = VK_NULL_HANDLE;
            mask = 0;
        }
    };
    // the framebuffers a pass over these views needs, made as they are asked for and let go with the frame (pass_mode_)
    struct FbCache {
        struct Fb {
            VkRenderPass pass;
            VkImageView views[3];
            uint32_t w, h, layers;
            VkFramebuffer fb;
        };
        std::vector<Fb> list;
        void Destroy(VkDevice dev) {
            for (const Fb& f : list) vkDestroyFramebuffer(dev, f.fb, nullptr);
            list.clear();
        }
    };
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;      // the frame's draws
        SetPool sets;                              // without push descriptors
        FbCache fbs;                               // without dynamic rendering
        // its pictures into the swap chain, each after its image is acquired: one, or frame generation's
        VkCommandBuffer present[kMaxGen] = {};
        VkSemaphore acquired[kMaxGen] = {};
        BufferRef upload;
        uint64_t used = 0;
        uint64_t fence = 0;
        std::vector<std::shared_ptr<void>> garbage;
    };
    struct Alloc {
        VkBuffer buf;
        uint64_t off;
        uint8_t* cpu;
    };
    // the attachments a render pass draws into
    struct Attach {
        Image* color = nullptr;
        Image* depth = nullptr;
        Image* vel = nullptr;  // the picture's velocity beside the colour (MotionInDraw), drawn into with it
        bool operator==(const Attach&) const = default;
    };
    // what a draw's descriptors hold: b0 and b1, t0 to t5, s0 to s5
    struct Bindings {
        VkDescriptorBufferInfo cb[2] = {};
        VkImageView view[kBindViews] = {};  // left null: the dummy 2D image, and blit_[0]
        VkSampler smp[kBindViews] = {};
    };
    // what SetTextureViewsAndSamplers made the stages' views and samplers of, and made them: a draw in the same state
    // with the same clamp and anisotropy has the same ones (FastDraw)
    struct ViewsAndSamplers {
        bool ok = false;
        bool clamp = false;
        uint32_t aniso = 0, samplers_made = 0;
        float bias = 0;  // lod_bias_
        VkImageView view[4] = {};
        VkSampler smp[4] = {};
    };

    Alloc Upload(uint64_t size, uint64_t align = kCbAlign);
    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    void Retire(std::shared_ptr<void> p) { CurrentFrame().garbage.push_back(std::move(p)); }
    // a vector of images to n, any cut off retired (the GPU may still read them)
    void ResizeRetiring(std::vector<ImageRef>& v, size_t n) {
        for (size_t i = n; i < v.size(); i++)
            if (v[i]) Retire(std::move(v[i]));
        v.resize(n);
    }
    ImageRef NewImage(const ImageSpec& s);
    BufferRef NewBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback);
    // the commands' order: a layout change, a full memory barrier, the device's writes to the host
    void Transition(Image& im, VkImageLayout want);
    void Barrier();
    void HostBarrier();
    void ClearWhole(Image& im);
    // render passes: SetTargets names the attachments, EnsureRendering begins a pass on them when none is
    void SetTargets(Image* color, Image* depth, Image* vel = nullptr) { desired_ = {color, depth, vel}; }
    void EnsureRendering();
    // the target's color started as clear's, not loaded: a whole picture drawn over it (DrawFrame). On a tile-based GPU
    // (MoltenVK) LOAD reads the image back in and a clear drawn after is a pass over every pixel more
    void BeginClearedRendering(Image& target, const VkClearColorValue& clear);
    // the color and its depth cleared to 1, 0 (the VR screen: the void behind it is far)
    void BeginClearedRendering(Image& color, Image& depth, const VkClearColorValue& clear);
    const VkClearColorValue* clear_next_ = nullptr;
    bool clear_depth_next_ = false;
    void EndRendering();
    void SetViewport(float x, float y, float w, float h);
    void SetScissor(int32_t x0, int32_t y0, int32_t x1, int32_t y1);
    void SetFullViewport(uint32_t w, uint32_t h);
    void SetBlitTarget(Image& im, uint32_t w, uint32_t h);
    void Push(const Bindings& b);
    void PushRaw(const Bindings& b);
    bool FastDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices, bool patches);
    bool KeptConstants(const State& s, const Assembled* a);
    void KeepDraw(const Assembled& a, const DrawShaders& sh, const DrawTextures& stages, VkPipeline pso,
                  const Bindings& b, GuestExtent size);
    void BeginCommands(VkCommandBuffer cmd);
    void Begin();
    // the recorded commands to the GPU; wait: until they ran, then recording goes on in the same frame
    void Submit(bool wait, VkSemaphore wait_sem = VK_NULL_HANDLE, VkSemaphore signal_sem = VK_NULL_HANDLE);
    void WaitTimeline(uint64_t value);
    uint64_t Completed() const;
    void Blit(VkImageView src, const float uvrect[4], const BlitOptions& o);
    // smp3: stage 3's sampler in place of blit_[3] (a repeating one for a tiling texture)
    void DrawFullScreen(VkPipeline pso, const Alloc& cb, std::array<VkImageView, 4> views, VkSampler smp3 = VK_NULL_HANDLE,
                        uint64_t cb_bytes = kPassCbBytes, uint32_t vertices = 3);
    Image* Feedback(Target& t);
    Image* WideSource(Target& t, DrawTextures& stages, int stage);
    uint64_t write_clock_ = 0;  // Image::wrote
    Image* DepthBytes(Target& z, uint32_t format, Target* furred);
    void Pass(const char* glsl, const char* entry, VkFormat rtv, Image& target, uint32_t w, uint32_t h,
              const VkImageView src[3], const float* p, float blend, uint32_t floats = 8,
              VkImageView src3 = VK_NULL_HANDLE, VkSampler smp3 = VK_NULL_HANDLE, const VkRect2D* box = nullptr);
    VkPipeline EnsurePassPipeline(const char* glsl, const char* entry, VkFormat rtv, float blend);
    // the two eyes into the rendering target, as kStereoMixGlsl's mode says (each a rectangle of its view)
    void MixEyes(Image& target, VkImageView left, VkImageView right, const float lrect[4], const float rrect[4], int mode,
                  float red = 1, float green = 1, float blue = 1, float crosstalk = 0, int style = 0, bool test = false,
                  float brightness = 1);
    // the VR screen's: the eye picture on the screen's clip corners, with a depth attachment when there is one
    // cover: the screen's shape as a depth pass at depth 0, before the room, which its early depth test then skips there
    VkPipeline EnsureXrScreenPipeline(VkFormat color, VkFormat depth, bool cover = false);
    // VR theater mode's room: the box shell's and the models' pipelines (the formats of the headset's images), made with
    // the pack on the frame thread (BuildRoom, as a frame is begun, which the presenter's drawing waits for through
    // room_ready_ and room_value_) and drawn by either path
    VkPipeline EnsureXrRoomPipeline(VkFormat color, VkFormat depth);
    void BuildRoom();
    void PublishRoom();
    void XrRoomLoadViews();
    room::Scene room_scene_;
    std::vector<ImageRef> room_tex_;
    BufferRef room_vb_, room_ib_;
    VkSampler room_smp_ = VK_NULL_HANDLE;
    VkPipeline room_mesh_pso_ = VK_NULL_HANDLE;
    // an eye's shading rate image for the room's draw: full rate round where the eye looks ahead, coarser outward
    ImageRef room_rate_[2];
    void BuildRoomRate();
    bool room_rate_on_ = false;
    Image* rate_next_ = nullptr;  // the next pass begun reads this shading rate image (the room's, DrawScreen)
    bool room_built_ = false;    // the frame thread has made it (or tried to)
    bool room_pending_ = false;  // ... in the commands being recorded, not yet submitted
    std::atomic<bool> room_ready_{false};
    std::atomic<uint64_t> room_value_{0};  // the timeline value that is past its uploads
    // the effects over the 3D picture (kPostGlsl): once a frame, at the first screen space draw onto the frame-sized
    // target after a 3D one, else at Present
    bool PostWanted() const;
    bool HdrExpand() const { return swap_hdr_ && app::Get().hdr_highlights > 0; }
    // the HUD kept out of the upscaler: DLSS or FSR 3.1 take the picture's 3D as the 2D came to draw over it (the
    // highlights' copy, kept per picture by MakeHdrMask), and the 2D is laid back over what they make where the mask
    // says it drew (kHudApartGlsl), so it carries none of the 3D's motion and leaves no trails. XBE_HUD_SPLIT=0 off
    bool HudApart() const {
        static const bool off = [] {
            const char* e = diag::Env("XBE_HUD_SPLIT");
            return e && *e == '0';
        }();
        return (upscale_ || fg_on_) && !off && !MotionView();
    }
    // the 3D copy and the masks made: for the highlights or HudApart
    bool Keep3d() const { return HdrExpand() || HudApart(); }
    // the HUD drawn at the output's size: a picture's draws after its first copy (2D, the title's 3D after it: menu
    // text and models, markers, and its passes) drawn again over the upscaler's picture of the 3D before, at the
    // output's size (the frame's target and the 3D's depth, scaled up from the copy's moment, standing in at it,
    // BeginHud); a picture with no 3D, all its draws. Not after a surface copy or a CPU upload in the picture (then
    // HudApart's). XBE_HUD_NATIVE=0 off
    bool HudNativeWanted() const {
        static const bool off = [] {
            const char* e = diag::Env("XBE_HUD_NATIVE");
            return e && *e == '0';
        }();
        // not in the monitor's stereoscopic 3D: its upscaler takes the 2D with the picture, and recording every draw
        // after the copy, for each eye, is for nothing. In VR with frame generation each eye's picture keeps its own
        // (HudIdx), as the generator reads the 3D before the 2D and what came after is drawn over what it makes
        return HudApart() && !off && (!StereoOn() || (xr::Active() && fg_on_));
    }
    // the slot a picture's HUD records are kept in: the right eye's after the left's (VR frame generation has one
    // picture a frame, slot 0 and the middle one)
    static uint32_t HudIdx(uint32_t slot, int eye) { return (eye ? slot + kMaxGen / 2 : slot) % kMaxGen; }
    // the slot as the render thread's HUD drawing again takes it: the picture's, and the right eye's flagged
    static uint32_t HudDrawSlot(uint32_t slot, int eye) { return slot | (eye ? 0x100u : 0u); }
    bool HudNative() const { return HudNativeWanted() && hud_draw_; }
    void SetHudDraw(HudDraw draw, void* self) override {
        hud_draw_ = draw;
        hud_self_ = self;
    }
    void EndHud();
    void HudLost(const char* why);
    void KeepHdr3d(Target& t);
    void KeepGlow(Target& t);
    // PausePicture: the picture kept, and a keep asked for this frame
    std::array<ImageRef, 2> pause_pics_;  // each eye's in stereoscopic 3D, else the first
    bool pause_keep_ = false;
    void KeepPause(Target& t);
    void MakeHdrMask(Target& t, ImageRef& mask, ImageRef* copy = nullptr);
    bool HdrCompare(Target& t, ImageRef& dst);
    void HdrTrack(const State& s, bool flat);
    void SendHdrMetadata();
    int PosW(const State& s);
    bool ScreenSpaceDraw(const State& s, const Assembled& a);
    bool TextDraw(const State& s);
    bool ReadsTarget(const State& s);
    void TrackPost(const State& s, bool flat, bool can_copy = true);
    // FSR 3.1's reactive mask: the picture copied before the 3D that blends over it without writing depth (taken again
    // when such a draw follows one that writes depth), and at the occlusion (the 3D done, before the effects) AMD's
    // pass over how far the picture has come from it
    void Fsr3Opaque(const State& s, Target& rt, bool can_copy);
    void Fsr3Reactive();
    void ApplyPost(Target& t);
    void OutlinesAgain();
    void SmaaAgain(Target& t);
    bool choc_drawn_ = false;  // a depth-writing ALWAYS draw (the health chocolate) after the effects: SmaaAgain
    Surface choc_zs_{};
    ImageRef outline_tmp_;  // OutlinesAgain's copy of the frame
    // the ambient occlusion, first of the effects: the view and depth of the frame's 3D draws (g_view_constants), a
    // draw that reads the frame (the title's bloom and depth of field take their copies so), and the passes
    void TrackView(const State& s);
    bool ReadsFrame(const State& s);
    // a draw into the screen grab's target (g_grab_texture), whatever size it is made at; data the surface's own
    // (physical) address
    bool IntoGrab(uint32_t data);
    // ProgramShading::depth_alpha's shells onto the frame start the occlusion if nothing has yet; true when it ran
    bool FurOcclusion(const State& s, uint32_t shading);
    uint32_t grab_any_tex_ = 0, grab_any_data_ = 0;
    void ApplyOcclusion();
    // g_world_effect's pass over the frame, once a picture, with the occlusion's view and depth buffer
    void ApplyWorldEffect();
    // app::Settings::smooth_depth_of_field: the title's depth of field composite, its table this draw's
    // (NoteDepthOfField), drawn as a lens blur over the frame in its place; false when it can't be, the title's drawn
    bool SmoothDepthOfField(const State& s);
    // motion vectors (Motion): the frame's depth kept for the motion pass of the picture being drawn, as the 3D left
    // it; the sub-pixel offset of a picture slot's 3D draws (Jittering), in host pixels; the debug views
    // (XBE_MOTION_VIEW) over the pictures Present shows, their slots beside them
    void KeepMotionDepth(bool again = false);
    // XBE_MOTION=0: none under DLSS either (no motion pass, nor what it keeps), for finding what they bring out
    bool MotionOn() const {
        static const bool off = [] {
            const char* e = diag::Env("XBE_MOTION");
            return e && *e == '0';
        }();
        return !off && (MotionWanted() || upscale_ || fg_on_);
    }
    bool Jittering() const;
    std::array<float, 2> Jitter(uint32_t slot) const;
    // the frame's 3D, jittered for a temporal upscaler; never its 2D or the passes over it (bound_rt_ bound), nor
    // what is drawn again at the output's size after the upscaler (HudNative: the menus' 3D text shook)
    std::array<float, 2> DrawJitter(bool flat) const {
        if (flat || hud_replay_ || !bound_rt_ || bound_rt_->gw != guest_w_ || bound_rt_->gh != guest_h_) return {};
        return Jitter(pic_slot_);
    }
    void ShowMotion(std::vector<Image*>& shows, const std::vector<Image*>& sources,
                    const std::vector<uint32_t>& slots);
    // DLSS (app::Settings::upscaler): the module's extensions on the instance and device, whether it upscales the
    // frame to come (NGX started the first time it does), the size it upscales to, the render scale that takes, and
    // each picture upscaled in its place (last: the frame's own upscaled, for Redisplay)
    void AddDlssInstanceExtensions(std::vector<const char*>& exts);
    void AddDlssDeviceExtensions(std::vector<const char*>& exts);
    void UpdateUpscaler();
    VkExtent2D PictureExtent() const;
    // the upscaler's output (DLSS, FSR 3, and frame generation after it): the picture, in points on a screen of 1.5
    // pixels a point or more (Retina), DrawFrame bringing it to the screen's pixels
    VkExtent2D UpscaleExtent() const;
    app::Scale UpscaleScale();
    // app::Settings::upscaler_quality's Custom; the mode DLSS is made in for it (its model by the quality, and NGX's
    // settings), the nearest of its size
    static constexpr uint32_t kUpscaleCustom = 5;
    static uint32_t DlssQuality() {
        const app::Settings& s = app::Get();
        if (s.upscaler_quality != kUpscaleCustom) return std::min<uint32_t>(s.upscaler_quality, 4);
        const uint32_t p = s.upscaler_percent;
        return p >= 100 ? 0 : p >= 63 ? 1 : p >= 54 ? 2 : p >= 42 ? 3 : 4;
    }
    bool EnsureDlss(uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h, int eye = 0);
    // FSR 3.1's camera for the picture in slot (view_cam_)
    void Fsr3Camera(fsr3::Evaluate& e, uint32_t slot) const;
    void Upscale(std::vector<Image*>& shows, std::vector<Image*>& rights, ImageRef& last_right,
                 const std::vector<Image*>& sources, const std::vector<Image*>& copies,
                 const std::vector<Image*>& masks, const std::vector<Image*>& right_copies,
                 const std::vector<Image*>& right_masks, const std::vector<uint32_t>& slots, ImageRef& last);
    bool EnsureSmaaTextures();
    // Draw, in call order, each callee right after its caller
    bool DepthCopy(const State& s);
    VkPipeline EnsureDepthCopyPipeline();
    void DrawDepthCopy(Target& src, Target& dst, VkPipeline pso);
    // depth and stencil from src into the depth attachment dst: from_ms reads the first samples, samples is dst's
    VkPipeline EnsureDepthStencilCopyPipeline(bool from_ms, uint32_t samples, int bit);
    void CopyDepthStencil(Image& src, bool from_ms, Image& dst, uint32_t samples);
    bool AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                      Assembled& a, bool patches);
    bool BindTargets(const State& s);
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh);
    bool BindStageTexturesAndTargets(const State& s, DrawTextures& stages, bool screen = false);
    Image* BindTexture(const State& s, int stage, DrawTextures& stages);
    Image* BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, DrawTextures& stages);
    Image* BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                            DrawTextures& stages);
    bool CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key);
    void UploadTexture(Tex& tx, const TextureDesc& d, const uint8_t* p, const uint32_t* colors);
    void UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px, uint32_t pitch);
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh);
    void BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k);
    // extended dynamic state (VK_EXT_extended_dynamic_state, core in 1.3) on the device: culling, winding, the depth and
    // stencil tests, the topology and the vertex strides are set as drawn. Without it (XBE_NO_EXTENDED_DYNAMIC_STATE=1:
    // on any device) they are the pipeline's, a pipeline for each (PipelineKey keeps them, PipeExtra the rest)
    bool eds_ = true;
    PipeExtra ExtraFor(const Assembled& a, const PsoKey& k) const;
    bool StridesMatch(const Assembled& a, const PsoKey& k, const PipeExtra& ex) const;
    void CmdBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkBuffer* bufs,
                              const VkDeviceSize* offs, const VkDeviceSize* sizes, const VkDeviceSize* strides) const;
    void CmdSetTopology(VkCommandBuffer cmd, VkPrimitiveTopology topo) const;
    PsoKey KeyOfPipeline(const PsoKey& full) const { return eds_ ? PipelineKey(full) : full; }
    VkPipeline EnsurePipeline(const PsoKey& k, const PipeExtra& ex, const DrawShaders& sh);
    VkPipeline FindPipeline(const PsoKey& k, const PipeExtra& ex, const DrawShaders& sh);
    // any thread: a draw's pipeline, a point list's expanded by gs, patches tessellated by hs and ds
    // viewports: the motion pass's instanced draw takes one a picture
    VkPipeline CreateDrawPipeline(const PsoKey& k, const PipeExtra& ex, const Spirv& vs, const Spirv& ps, const Spirv* gs,
                                  const Spirv* hs = nullptr, const Spirv* dms = nullptr, uint32_t viewports = 1) const;
    VkPipeline CreateFullScreenPipeline(const Spirv& vs, const Spirv& ps, const FullScreenDesc& d) const;
    VkPipeline CreatePipeline(VkGraphicsPipelineCreateInfo& ci, const Spirv* const code[],
                              const VkShaderStageFlagBits stages[], uint32_t n) const;
    app::Scale PointScale() const;  // host pixels per console pixel of the bound target, across and down
    void UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                         GuestExtent size, DrawConstants& c, Bindings& b, bool vc = true);
    void CaptureDraw(const State& s, uint32_t prim, uint32_t count, const PsoKey& k, const DrawConstants& c,
                     const DrawTextures& stages);
    void CaptureTextures(const State& s, const DrawTextures& stages);
    void EndDrawCapture(const State& s, const Assembled& a, uint32_t count, const DrawConstants& c);
    void CaptureShaders(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
    void CaptureShader(const char* kind, uint64_t key, const std::string& src);
    void SetTextureViewsAndSamplers(const State& s, const Assembled& a, const DrawTextures& stages, Bindings& b,
                                    const ViewsAndSamplers* same_state = nullptr);
    VkSampler EnsureSampler(const SamplerDesc& sd);
    VkSampler FindSampler(const SamplerDesc& sd);
    VkSampler MakeSampler(const SamplerDesc& sd);
    void SetViewportScissor(const State& s, GuestExtent size);
    void ViewportScissorFor(const State& s, GuestExtent size, VkViewport& vp, VkRect2D& r);
    bool AlwaysSlice(const State& s);
    void SetBlendFactorStencilRef(const State& s);
    // a draw pipeline's dynamic state (CreateDrawPipeline) from the draw's whole key: its culling and winding, depth
    // test, write and compare, stencil test, ops and masks, set where they differ from what is set
    void SetDynamic(const PsoKey& k);
    void DrawGeometry(const Assembled& a);
    // a run of fast draws (FastDraw) in one state, drawn as one: whether a draw's geometry can join it, its joining,
    // and the run drawn (anything else that records ends it first)
    bool Mergeable(const Assembled& a) const;
    struct RunPso;
    void JoinRun(const Assembled& a, const RunPso* consts = nullptr, const State* s = nullptr);
    void FlushRun();
    // a frame drawn again: a run the frame drew starting at this draw, drawn from its geometry still in the ring
    bool ReuseRun(const State& s);
    void BindGeometry(const Assembled& a);
    void IssueGeometry(const Assembled& a);
    struct Geometry;
    // the shells around a draw, over its assembly (a) or its kept geometry (g, a null: ReuseDraw's)
    bool DrawBetweenShells(const State& s, const Assembled* a, uint32_t shading, const Bindings& b,
                           const Geometry* g = nullptr);
    void DrawBeyondShells(const State& s, const Assembled* a, uint32_t shading, const Bindings& b,
                          const Geometry* g = nullptr);
    void UploadVertexBuffers(const Assembled& a);
    // visibility tests
    bool EnsureQueries();
    uint32_t BeginCountedDraw(const State& s);
    void EndCountedDraw(uint32_t query);
    float SamplesPerPixel() const;
    void DeliverReports();
    // shaders by source hash: Compile returns the SPIR-V and sets hash
    const Spirv* Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash);
    // CompileSpirv through spirv.bin, any thread; hash is SourceHash's
    bool CompileCached(const std::string& src, const char* entry, const char* profile, uint64_t hash, Spirv& out,
                       std::string& err);
    // spirv.bin and pipelines.vkc in app::CacheDir, opened once the device is picked
    void OpenDiskCaches();
    void SavePipelineCache();
    // the shaders and pipelines shaders.rec lists, made on threads of their own while the title runs
    void StartWarmUp();
    shader_gen::Context WarmContext() const;
    void CheckWarmUp();
    void WarmUp(std::vector<shader_record::Entry> entries, shader_record::Programs programs, shader_gen::Context ctx);
    void AddBaseShaders(std::vector<shader_record::Entry>& entries, std::unordered_set<uint64_t>& ids,
                        uint32_t samples);
    struct WarmShader {
        uint64_t hash;
        SpirvRef code;
    };
    // entries made ahead, the shaders into made (by record id), logged as what
    void WarmEntries(const std::vector<shader_record::Entry>& entries, const shader_record::Programs& programs,
                     std::unordered_map<uint64_t, WarmShader>& made, const char* what);
    void WarmShaders(const std::vector<const shader_record::Entry*>& list, const shader_record::Programs& programs,
                     std::unordered_map<uint64_t, WarmShader>& made);
    size_t WarmPipelines(const std::vector<const shader_record::Entry*>& list,
                         const std::unordered_map<uint64_t, WarmShader>& made);
    // Blit's pipeline
    VkPipeline EnsureBlitPipeline(VkFormat rtv, bool over = false, uint32_t samples = 1);
    // Init, in order, each callee right after its caller
    bool CreateInstance();
    bool CreateSurface();
    bool PickDevice();
    bool CreateDevice();
    bool CreateSwapChain();
    // VR theater mode's: the XR swapchain in place of the window's, bb_ its images
    bool CreateXrChain();
    bool CreateLayout();
    bool CreateFrames();
    bool CreateDummies();
    bool CreateGammaLut();
    void CreateBlitSamplers();
    bool InitUi();
    void LoadSettings();
    // Present, in call order, each callee right after its caller; DrawFrame runs the two after it
    void FinishCapture(const Surface& front);
    void StartCapture();
    void ResizeSwap();
    void DropSurface();
    void UploadGammaRamp();
    void FinishFront(Target& t, ImageRef* mask = nullptr, ImageRef* copy = nullptr, int slot = -1);
    void EndPicture();
    bool KeepPicture(const Surface& front, uint32_t slot);
    bool AcquireImage(uint32_t& bi, VkSemaphore acquired);
    // into out, left in the layout after; eye: out is an eye's picture of the output (stereo), not the screen
    void DrawFrame(Image* picture, Image& out, VkImageLayout after, bool fsr = true, Image* mask = nullptr,
                   bool eye = false);
    // the screenshot (app/screenshot.h): the picture drawn once more at its size in the window into an image of its own,
    // copied to a buffer that is read a few frames later, when the GPU is done with it
    template <class Draw>
    void RecordShot(uint32_t w, uint32_t h, const Draw& draw);
    void ReadShot();
    ImageRef shot_image_;
    BufferRef shot_buffer_;
    uint32_t shot_w_ = 0, shot_h_ = 0;
    uint64_t shot_frame_ = 0;
    bool shot_wait_ = false;  // this picture is not the one to take (an in-between one comes first)
    void BuildUi();
    void DrawUi();
    // VR: the F1 menu on a floating panel (xr::kPanelWidth x kPanelHeight, a quad layer over the screen). While it is
    // up the overlay is laid out on the panel and drawn into one of these images by the frame thread, once a frame
    // (RecordPanel), then the presenter copies the latest into the quad's swapchain image on each of its XR frames.
    // The screen's pictures carry no overlay meanwhile (DrawUi). Three images: the one being drawn, the latest, and the
    // one the presenter is copying from.
    bool PanelImagesReady();
    void RecordPanel();
    void PublishPanel();
    int TakePanel(uint64_t& ready);
    void XrCopyPanel(VkCommandBuffer cmd, int image, uint32_t quad_image);
    void XrClearRay(VkCommandBuffer cmd, uint32_t ray_image);
    void XrFillHandle(VkCommandBuffer cmd);
    BufferRef handle_buf_;
    ImageRef panel_img_[3];
    std::atomic<int> panel_latest_{-1};  // the image last published, -1 none
    std::atomic<int> panel_busy_{-1};    // the one the presenter is copying from
    std::atomic<uint64_t> panel_ready_{0};  // the timeline value its drawing is submitted with, or a later one
    int panel_pending_ = -1;             // drawn in the command buffer being recorded, published once it is submitted
    bool panel_on_ = false;              // the overlay is on the panel this frame
    bool panel_pass_ = false;            // DrawUi is drawing the panel
    void QueuePresent(uint32_t bi);
    void ShowHeld();
    void CarryHeld();
    void ReleaseOldTextures();
    void ReportMemory();  // XBE_TRACE_MEM: g_mem_report's lines
    void ResetFrame();
    // pictures shown: a frame's own, and those frame generation adds
    void CountFps(uint32_t pictures);
    void CountShown(uint32_t queued) {
        const uint32_t n = PresentCounted() ? pw_.shown.exchange(0) : queued;
        pics_seen_ += n;
        CountFps(n);
    }
    // the pictures queued to the window (Show, ShowHeld, Redisplay) and those seen (CountShown: on time, or with vsync
    // the display's), for adaptive fur shading: frame generation's pictures missing the screen are frames missed too
    uint64_t pics_drawn_ = 0, pics_seen_ = 0;
    void ApplySettings();
    void RemakeTargets(app::Scale scale, app::Scale aside, uint32_t samples);
    ImageRef Shrink(Image& src, VkImageView view, uint32_t w, uint32_t h, const ShrinkOptions& o = {});
    bool ReadBack(Image& im, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    void CapStep(const Surface& rt);
    void CapAround(const State& s);
    // an image CapSave shrinks to w x h and writes, color times mul
    struct CapImage {
        Image* res;
        VkImageView view;
        uint32_t w;
        uint32_t h;
        float mul = 1;
    };
    void CapSave(const CapImage& img, const char* name);
    void CapSave(Target& t, const char* name);
    // a surface's place in targets_: its key, console size and entry, end when it has none
    struct TargetSlot {
        uint32_t data;
        uint64_t key;
        uint32_t gw;
        uint32_t gh;
        std::unordered_map<uint64_t, Target>::iterator it;
        bool sized;  // the entry is there at the surface's size
    };
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    // EnsureTarget's steps, in call order
    TargetSlot FindTargetSlot(const Surface& s, bool depth);
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    bool TargetStale(uint32_t data) const;
    void ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it);
    bool CreateTargetResource(Target& t);
    bool FrameGrab(uint32_t data);
    VkExtent2D FrameGrabExtent();
    uint32_t grab_tex_ = 0, grab_data_ = 0;  // FrameGrab's: g_frame_grab's header as last read, its data
    // multisampling: a frame-sized target's samples, and the copies that keep them and res the same picture
    uint32_t WantSamples() const;
    bool SamplesSupported(VkFormat f, VkImageUsageFlags usage, uint32_t samples) const;
    void CreateSampledTarget(Target& t);
    void ResolveSamples(Target& t);
    bool ResolveDepthPass(Target& t);
    void SpreadSamples(Target& t);
    // XBE_PERF: a resolve or spread timed as a pass of its own (kind 4 or 5) on these attachments, inner passes in it
    void StampBegin(Image* c, Image* z, uint32_t kind);
    void StampEnd();
    void WriteRes(Target& t, bool whole);
    // UploadTarget, then its step
    void UploadTarget(Target& t, const Surface& s);
    ImageRef CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h);
    // Clear's arguments past the state
    struct ClearArgs {
        uint32_t count;
        const uint8_t* rects;
        uint32_t flags;
        uint32_t color;
        float z;
        uint32_t stencil;
    };
    void ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<VkClearRect>& rs);
    // Copy's guest lists: count src_rects, dst_points 0 or one per rect
    struct CopyList {
        uint32_t count;
        uint32_t src_rects;
        uint32_t dst_points;
    };
    void CopyByDraw(const Target& src_t, Image& src, Target& dst_t, const CopyList& l);
    void CopyByRegion(const Target& src_t, Image& src, Target& dst_t, const CopyList& l);
    // the target as a guest sized BGRA copy source, and the shrunk copy that holds it when it is not one already
    struct CopySource {
        Image* res;
        ImageRef down;
    };
    CopySource PrepareCopySource(Target& t, const ShrinkOptions& o);
    // RecordLate's steps, under late_lock_
    struct Late;
    void ResetLate(Late& l, const Target& t);
    Image* PrepareLateSource(Target& t, Late& l);
    void RecordLateCopy(Late& l, uint32_t slot, Image& src);

    VkInstance inst_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props_{};
    uint32_t qfam_ = 0;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    // the pictures' presents, on a second queue of the drawing family where there is one (else queue_): on queue_ a
    // picture queued after the next frame's work was submitted waited for that work to finish. XBE_PRESENT_QUEUE=0:
    // queue_
    VkQueue present_queue_ = VK_NULL_HANDLE;
    bool present_apart_ = false;
    // VR: a queue of the drawing family for the runtime and the presenter thread alone (SteamVR submits to the session's
    // queue from inside xrWaitFrame and the like), so that the game's submissions never wait on a frame call. Null
    // where the family has no queue to spare: the one queue is then shared, queue_lock_ serializing the two
    VkQueue xr_queue_ = VK_NULL_HANDLE;
    int xr_queue_index_ = -1;
    std::unique_lock<std::mutex> XrQueueGuard() {
        std::unique_lock<std::mutex> lock(queue_lock_, std::defer_lock);
        if (!xr_queue_) lock.lock();
        return lock;
    }
    VmaAllocator vma_ = nullptr;
    // device features past the required ones
    bool aniso_ = false;
    bool non_solid_ = false;
    bool tess_ = false;  // ProgramShading::tess
    bool precise_ = false;
    bool geometry_ = true;       // geometry shaders; without them g_point_size
    bool large_points_ = false;  // points past a pixel, for g_point_size
    bool portability_ = false;   // VK_KHR_portability_subset (MoltenVK), which must be enabled where listed
    bool demote_ = false;  // shaderDemoteToHelperInvocation: GLSL's discard compile to it
    // phones' GPUs: most have no BC textures (DXT ones are decoded to BGRA on upload)
    bool bc_ = true;
    bool custom_border_ = false;
    bool dynamic_rendering_ext_ = false;
    // A driver of 1.1 without dynamic rendering (a Quest 2's): the passes are render passes made as they are begun, the
    // pipelines made for a compatible one
    bool pass_mode_ = false;
    struct RpKey {
        VkFormat color[2] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
        uint32_t colors = 0;
        VkFormat depth = VK_FORMAT_UNDEFINED;
        uint32_t samples = 1;
        bool clear_color = false, clear_depth = false;
        bool operator<(const RpKey& o) const {
            return std::tie(color[0], color[1], colors, depth, samples, clear_color, clear_depth) <
                   std::tie(o.color[0], o.color[1], o.colors, o.depth, o.samples, o.clear_color, o.clear_depth);
        }
    };
    mutable std::map<RpKey, VkRenderPass> render_passes_;
    VkRenderPass PassFor(const RpKey& key) const;
    // a pass over these attachments in place of vkCmdBeginRendering (pass_mode_); false when it can't be made
    bool BeginPass(VkCommandBuffer cmd, FbCache& cache, Image* color, Image* vel, Image* depth, uint32_t w, uint32_t h,
                   uint32_t layers, const VkClearColorValue* clear_color, bool clear_depth);
    // a pass the pipelines of these attachments are compatible with
    VkRenderPass CompatPass(const VkFormat* colors, uint32_t count, VkFormat depth, uint32_t samples) const {
        RpKey key;
        key.colors = count;
        for (uint32_t i = 0; i < count && i < 2; i++) key.color[i] = colors[i];
        key.depth = depth;
        key.samples = std::max(samples, 1u);
        return PassFor(key);
    }
    // Vulkan 1.3 core, or 1.1 with what the renderer takes from 1.2 and 1.3 as extensions
    uint32_t inst_api_ = VK_API_VERSION_1_3;
    bool core13_ = true;
    uint32_t dev_api_ = VK_API_VERSION_1_3;  // the device's, at most the instance's
    uint32_t custom_border_max_ = 0;
    uint32_t custom_borders_ = 0;
    VkFormat depth_fmt_ = VK_FORMAT_D24_UNORM_S8_UINT;  // targets'
    VkFormat shadow_fmt_ = VK_FORMAT_D32_SFLOAT;        // depth textures the title fills itself
    VkSwapchainKHR swap_ = VK_NULL_HANDLE;
    VkFormat swap_fmt_ = kBgra;
    bool swap_vsync_ = true;
    bool swap_mailbox_ = false;  // app::Settings::vsync_mailbox as the swap chain was made
    bool swap_hdr_want_ = false;  // app::Settings::hdr as the swap chain was made
    bool swap_scrgb_ = false;     // with swap_hdr_: linear extended sRGB in half floats (Android's own HDR), not PQ
    bool swap_hdr_ = false;       // HDR10: DrawFrame draws into hdr_frame_, then encodes it into the swap chain image
    VkFormat ui_fmt_ = kBgra;     // the overlay pipeline's target format
    ImageRef hdr_frame_;          // the game's picture, letterboxed, 8 bit
    ImageRef hdr_ui_;             // the overlay over transparent (premultiplied), when it draws anything
    // highlights (app::Settings::hdr_highlights): the 3D picture as the 2D came to draw over it (KeepHdr3d), taken
    // from hdr_3d_rt_ this picture (0 none); each shown picture's mask of where it still is (MakeHdrMask), null for
    // a picture without 3D
    ImageRef hdr_3d_;
    uint32_t hdr_3d_rt_ = 0;
    // the game's glow level at the copy (KeepGlow), as a weight; hdr_glow_ok_ when the depth's stencil gave it
    ImageRef hdr_glow_;
    bool hdr_glow_ok_ = false;
    ImageRef front_mask_, shown_mask_;
    // the title's own passes over the whole frame (its glow, reading a target) and 3D after the copy change the
    // picture under the 2D drawn so far: the mask so far is kept (hdr_part_[hdr_part_n_], -1 none) and the copy taken
    // again before the next 2D (hdr_stale_) or as the picture ends
    ImageRef hdr_part_[2];
    int hdr_part_n_ = -1;
    bool hdr_stale_ = false;
    std::vector<ImageRef> gen_masks_;
    // HudApart: each picture's 3D copy, the front buffer's alone and frame generation's per slot, as gen_masks_
    ImageRef front_3d_;
    std::vector<ImageRef> gen_3d_;
    // HudNative: the picture being drawn's copy (KeepHdr3d): the draw it came before (from, the end of the picture
    // when it came after them all), its target, whether the draws after can be drawn again at the output's size, the
    // picture's draws (total, at FinishFront); each picture slot's as its FinishFront left it
    // zs: the 3D's depth surface, its depth kept at the copy (hud_z_pic_, per slot hud_z_); whole: no copy, the
    // picture's draws all drawn again; first: the copy given the upscaler is the first (later ones were taken as 3D
    // came after 2D), so the picture is right only with its draws after it drawn again
    struct HudAt {
        uint32_t from = 0, rt = 0, total = 0, zs = 0;
        bool ok = false, whole = false, first = false;
        const char* lost = nullptr;  // why not, for XBE_HUD_NATIVE_TRACE
    };
    HudAt hud_pic_;
    std::array<HudAt, kMaxGen> hud_at_{};
    ImageRef hud_first_;  // the picture's first copy, when more came after it
    ImageRef hud_z_pic_;  // the picture's depth at its first copy
    std::array<ImageRef, kMaxGen> hud_z_;
    ImageRef hud_zout_;   // that depth at the output's size while the HUD is drawn again
    bool hud_unsafe_ = false;  // a copy or CPU upload in the picture: no whole picture drawn again
    void KeepHudDepth(Target& t);
    // HudNative: the HUD drawn again leaves out the draws into targets other than the frame's (the title's glow passes
    // after a 2D draw that came before them: a grenade's flash took the glow's shrunk copies and their blurs into the
    // HUD drawn again at the output's size, the GPU 3-4 ms more). The draws it keeps read those targets from copies
    // taken as the picture's own draw read them: the glow reuses its targets, a level drawn over the frame, then the
    // target drawn again for the next. Numbers: a draw 2 * its number in the frame + 1, a clear 2 * the draws before it
    struct HudSnap {
        Target* t = nullptr;  // compared, never followed
        uint32_t idx = 0;     // the first draw that read it
        uint32_t ver = 0;     // the target's last write then, ~0u none since the HUD's first draw
        ImageRef image;
    };
    std::vector<HudSnap> hud_snaps_;                      // the picture's, so far
    std::unordered_map<const Target*, uint32_t> hud_writes_;  // its last write to each target
    uint32_t hud_rec_n_ = 0, hud_rec_first_ = 0, hud_rec_last_ = ~0u;
    bool hud_snap_failed_ = false;
    struct HudKeep {
        std::vector<HudSnap> snaps;
        uint32_t rt = 0;
        bool ok = false;
    };
    std::array<HudKeep, kMaxGen> hud_keep_{};
    std::vector<ImageRef> hud_pool_;     // copies free for the next pictures
    const HudKeep* hud_skip_ = nullptr;  // BeginHud's slot's, while the HUD is drawn again
    uint32_t hud_draw_at_ = 0;           // HudDrawAt's
    void HudDrawAt(uint32_t draw) override { hud_draw_at_ = draw; }
    uint32_t HudWrites(const State& s, Target** w);
    void HudRecordDraw(const State& s);
    void HudRecordClear(const State& s, uint32_t flags);
    bool HudSkips(const State& s);
    bool HudSkipsClear(const State& s, uint32_t flags);
    Image* HudSnapFor(const Target& t);
    void HudKeepSafe(const HudAt& at, size_t slot);
    uint32_t hud_copies_ = 0;     // the picture's copies so far
    uint32_t replay_draws_ = 0;   // the draws of the picture drawn again last (Replaying(false) starts the count over)
    static constexpr uint32_t kHudAtEnd = ~0u;  // HudAt::from: the copy came after the picture's draws
    bool tracking_draw_ = false;  // TrackPost runs, for the draw pass_serial_ counts
    bool hud_replay_ = false;     // the HUD being drawn again at the output's size (BeginHud)
    HudDraw hud_draw_ = nullptr;  // Backend::SetHudDraw's
    void* hud_self_ = nullptr;
    struct HudSavedTarget {
        ImageRef res, ms, fb, zb;
        uint32_t w = 0, h = 0;
        bool ms_ahead = false, res_ahead = false;
        Target* t = nullptr;
    };
    // grabs: other targets the frame is shrunk into while the HUD is drawn again (HudGrab), standing in
    struct HudSaved {
        HudSavedTarget rt, zs;
        std::vector<HudSavedTarget> grabs;
        FILE* cap = nullptr;
    } hud_saved_;
    std::vector<ImageRef> hud_grab_pool_;  // HudGrab's images free again (render targets, unlike hud_pool_'s)
    static void HudStandIn(HudSavedTarget& sv, Target& t, ImageRef image);
    void HudPutBack(HudSavedTarget& sv);
    bool HudGrabbed(const Target& t) const;
    bool HudGrab(const State& s, Target& t);
    void HudTrace(uint32_t slot, bool split, bool native, const HudAt& at);
    bool BeginHud(const HudAt& at, uint32_t slot, ImageRef& out);
    bool hdr_metadata_ = false;  // VK_EXT_hdr_metadata
    float hdr_meta_sent_ = 0;    // the peak it last told the swap chain, 0 none yet
    uint32_t swap_gen_ = 1;    // the frame generation it has images for
    bool swap_stale_ = false;  // out of date or suboptimal: made again before the next frame
    const char* swap_why_ = "first";  // why the swap chain is made (again), for the log
    bool minimised_ = false;
    std::vector<ImageRef> bb_;
    // VR theater mode's projection layer: the color and depth image of each acquired image, an eye's view each
    std::vector<ImageRef> xr_color_[2], xr_depth_[2];
    uint32_t xr_render_w_ = 0, xr_render_h_ = 0;
    VkFormat xr_depth_fmt_ = VK_FORMAT_UNDEFINED;
    VkFormat xr_color_fmt_ = VK_FORMAT_UNDEFINED;  // the layer's color images' (maybe sRGB; swap_fmt_ is its UNORM)
    // VR: the game's pictures are composed here and shown by a thread of their own. The runtime's pacing (xrWaitFrame,
    // the image's acquire, xrEndFrame) is the display's time, 8.3 ms a picture at 120 Hz, and the game's drawing has to
    // go on while it passes. In one thread the two pictures a 60 Hz tick were submitted back to back and each waited out
    // its display frame, holding the tick at ~23 ms and the game at 43; here each is handed over composed and shown one
    // picture a display frame, as the held menu's redisplay is.
    static constexpr uint32_t kXrSlots = 4;  // composed pictures the presenter may have ahead of the display
    struct XrJob {
        Image* left = nullptr;  // the composed eye pictures (right null: the left's for both)
        Image* right = nullptr;
        uint64_t ready = 0;  // the timeline value the composition is submitted with
        uint32_t slot = 0;   // the slot's pictures belong to the job until it is shown
    };
    void XrPresentLoop();
    void XrPresent(XrJob& job);
    bool StartXrPresenter();
    void StopXrPresenter();
    bool XrSlotsReady(uint32_t w, uint32_t h);
    bool XrTakeSlot(uint32_t& slot);
    void XrReleaseSlot(uint32_t slot);
    void XrQueue(uint32_t slot, uint64_t ready, bool right);
    void XrQueueImages(Image* left, Image* right, uint64_t ready);
    void XrCompose(uint32_t slot, Image* left, Image* right, Image* mask, Image* right_mask, bool fsr = true);
    // XBE_EYE_DUMP=n: the first n of a pair (tag: left, right) to xrdump/, to see whether they are a stereo pair
    void DumpPair(Image* left, Image* right, const char* tag);
    void XrDrawScreen(VkCommandBuffer cmd, uint32_t eye, Image& color, Image* depth, Image* picture,
                      const xr::EyeView& view, float u0 = 0.0f, float u1 = 1.0f);
    struct XrPresenter {
        std::thread thread;
        std::mutex lock;
        std::condition_variable wake;
        std::deque<XrJob> jobs;
        std::deque<uint32_t> free;  // the slots no picture is being shown from
        bool stop = false;
        bool started = false;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        SetPool sets;  // without push descriptors
        FbCache fbs;   // without dynamic rendering
        VkFence fence = VK_NULL_HANDLE;
        BufferRef cb;  // the screen's corners and the picture's texture coordinates
        VkPipeline pso = VK_NULL_HANDLE;       // the screen pass, into the layer's color and depth
        VkPipeline pso_flat = VK_NULL_HANDLE;  // the same without a depth image
        VkPipeline pso_cover = VK_NULL_HANDLE;  // the room's cover (EnsureXrScreenPipeline)
    } xr_presenter_;
    std::mutex queue_lock_;  // vkQueueSubmit: the presenter's thread's and this one's
    ImageRef xr_slot_pic_[kXrSlots][2] = {};
    uint32_t xr_slot_w_ = 0, xr_slot_h_ = 0;
    std::vector<VkSemaphore> present_sem_;  // per swap chain image: its picture is drawn
    VkSemaphore timeline_ = VK_NULL_HANDLE;
    // timeline semaphores on the device (XBE_NO_TIMELINE_SEMAPHORES=1: not used on any device). Without them each
    // submission has a fence, kept in submission order, and a value is done when it and every one before it is
    // (vulkan_polyfill.h's Fences)
    bool timeline_ok_ = true;
    struct FenceEntry {
        uint64_t value;  // the timeline value the submission took, a held picture's the last one taken
        VkFence fence;
        bool dead;       // its submit failed: nothing will signal it
    };
    mutable std::mutex fence_lock_;
    mutable std::deque<FenceEntry> fences_;
    mutable std::vector<VkFence> fence_free_;
    mutable uint64_t fence_done_ = 0;
    void PollFences() const;  // fence_lock_ held
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    bool push_desc_ = true;  // VK_KHR_push_descriptor on the device (XBE_NO_PUSH=1: the sets' fallback on any device)
    // host query reset (core in 1.2, VK_EXT_host_query_reset before) on the device; without it (XBE_NO_QUERY_RESET=1:
    // on any device) the queries are reset by commands: the occlusion queries by query_ring_, the timestamps' pools
    // by the first command buffer of their frame (gpu_dirty_, pass_dirty_), see vulkan_polyfill.h
    bool host_query_reset_ = true;
    vkpoly::QueryRing query_ring_;
    void RecordQueryResets();
    bool gpu_dirty_[kFrames] = {}, pass_dirty_[kFrames] = {};
    void PushGraphics(SetPool& sp, VkCommandBuffer cmd, uint32_t n, VkWriteDescriptorSet* w);
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkDescriptorPool ui_pool_ = VK_NULL_HANDLE;
    bool ui_ = false;
    Attach desired_;
    Attach active_;
    bool rendering_ = false;
    std::unordered_map<uint64_t, SpirvRef> blobs_;
    struct ShaderSource {
        uint64_t hash;  // the source's, blobs_'s key
        uint64_t id;    // shader_record's
        ConstReads reads;
    };
    std::unordered_map<uint64_t, ShaderSource> shader_src_;  // vertex and pixel program keys
    // the constants last uploaded, and where; good until Begin
    std::array<std::array<float, 4>, kConstRegs> last_vsc_{};
    DrawConstants last_c_{};
    Alloc last_vc_{}, last_dc_{};
    bool last_vc_ok_ = false, last_dc_ok_ = false;
    // the fog constants of the last draw with the chip's fog on (ProgramShading::world_fog), and whether this frame
    // had one yet
    float world_fog_[4] = {};
    bool world_fog_seen_ = false;
    // what Draw last set on cmd_, which a draw setting the same leaves as it is; anything else that sets these
    // forgets it (ForgetDrawCmd)
    struct DrawCmd {
        VkPipeline pso = VK_NULL_HANDLE;
        bool bound = false;
        Bindings b;
        bool view = false;
        VkViewport vp{};
        VkRect2D sc{};
        bool fixed = false;
        float bf[4] = {};
        uint32_t sref = 0;
        int topo = -1;
        struct Dynamic {
            uint32_t cull = 0, front = 0, zen = 0, zwrite = 0, zfunc = 0, sten = 0;
            uint32_t fail = 0, pass = 0, zfail = 0, sfunc = 0, smask = 0, swmask = 0;
        } dyn;
        bool dyn_set = false;  // dyn is what the command buffer has, since the last pipeline without it
        // what the push descriptor set holds (PushRaw), which a shell's push between leaves drawn_.b behind on
        bool pushed_ok = false;
        Bindings pushed;
    };
    DrawCmd drawn_;
    // the lookups the draws before made, which a run of draws in one state repeats thousands of times a frame; the
    // maps they front never drop an entry (samplers_ does, and forgets these)
    struct LastShader {
        uint64_t key = 0;
        const ShaderSource* src = nullptr;
        const Spirv* code = nullptr;
    };
    LastShader last_vs_, last_ps_;
    PsoKey last_pso_key_{};
    PipeExtra last_pso_extra_{};
    VkPipeline last_pso_ = VK_NULL_HANDLE;
    bool last_pso_ok_ = false;
    struct LastSampler {
        SamplerDesc sd;
        VkSampler smp = VK_NULL_HANDLE;
    };
    std::array<LastSampler, 4> last_smp_{};
    uint32_t last_smp_next_ = 0;
    uint32_t samplers_made_ = 0;  // FindSampler's cache, each time it starts over: samplers from before may be gone
    ViewsAndSamplers filled_;
    void ForgetDrawCmd() { drawn_ = {}; }
    // the last draw that went the whole way, which a draw in the same state (Changed) takes up again: its shaders,
    // textures, pipeline and constants, past the vertices it assembles itself
    struct KeptDraw {
        bool ok = false;
        bool surface = false;  // blends and tests depth without writing it: a draw like it may be a g_surface_depth one
        bool solid = false;    // a 3D draw to the effects (TrackPost): one like it, in its state, is one too
        // a HUD draw g_hud_split placed: one like it is placed too (FastDraw), its place in its viewport
        bool hud = false;
        std::array<float, 2> jitter{};  // its viewport's offset (Jitter)
        ConstReads reads;
        bool quad = false;
        bool moving = false;  // it drew with the picture before's constants beside its own (MotionInDraw)
        DrawTextures stages{};
        VkPipeline pso = VK_NULL_HANDLE;
        Bindings b;
        ViewsAndSamplers filled;  // its stages', as SetTextureViewsAndSamplers made them
        GuestExtent size{};
        Target* rt = nullptr;  // bound as it drew
        Target* ds = nullptr;
        bool ms = false;
        uint16_t regs = 0;
        uint64_t decode = 0;
        Topology topology = Topology::Triangles;
        bool strip = false, pretransformed = false;
        std::array<VertexElement, 16> elements{};
        bool plain = false;  // no shading program: its registers feed the vertex shader alone (KeptConstants)
        PsoKey k{};          // its whole key: the dynamic state it drew with (SetDynamic)
        PipeExtra extra;     // what its pipeline has static without extended dynamic state
        ShaderChoice choice;              // its shaders' choice: a constants run's vertex shader is made again of it
        const Spirv* ps_code = nullptr;   // its pixel shader, for a constants run's pipeline
    };
    KeptDraw kept_;
    // A constants run's pipeline for a kept draw's (by its pipeline): its vertex shader reading each draw's registers
    // (RunConstantsGlsl) in regs' order, the pixel shader's reads (which stay the bound constants'); pso null when
    // it can't be made, or XBE_RUN_CONSTANTS=0
    struct RunPso {
        VkPipeline pso = VK_NULL_HANDLE;
        std::vector<uint16_t> regs;
        ConstReads ps_reads;
    };
    std::unordered_map<VkPipeline, RunPso> run_psos_;
    const RunPso* run_pick_ = nullptr;  // KeptConstants' choice for the draw FastDraw joins
    const RunPso* EnsureRunPso(const State& s, const Assembled& a);
    bool RunConstants(const State& s, const Assembled& a);
    bool same_state_ = false;  // Changed: nothing the kept draw drew with has changed since
    ProgramPerf::Why fast_why_ = ProgramPerf::kFast;  // XBE_PERF: why FastDraw turned the draw down
    std::unordered_map<uint64_t, VkPipeline> psos_;
    shader_record::Recorder record_;
    shader_record::SpirvCache spirv_;
    VkPipelineCache pcache_ = VK_NULL_HANDLE;
    bool pcache_write_ = false;  // a second instance on this PC reads the files only
    std::mutex pcache_save_;
    size_t pcache_saved_ = 0;    // the size written last
    // WarmUp's results by source hash and pipeline key, taken by Compile and EnsurePipeline as they first need them
    struct Warm {
        std::mutex lock;
        std::unordered_map<uint64_t, SpirvRef> blobs;
        std::unordered_map<uint64_t, VkPipeline> psos;
        std::atomic<bool> stop{false};
        std::atomic<bool> running{false};
        std::thread thread;
    } warm_;
    // the render thread's, for warming up again: shader_gen::Stamp of the last warm-up (0: none, or one stopped),
    // the frames until the settings are checked against it, and the recorded and since drawn vertex programs
    uint64_t warm_stamp_ = 0;
    int warm_check_ = 0;
    shader_record::Programs warm_programs_;
    // the lightmap worker: smooths the lightmaps the draws bind (Tex::lm_job), one at a time, off the render thread
    struct LightmapWorker {
        std::mutex lock;
        std::condition_variable wake;
        std::deque<std::shared_ptr<LightmapJob>> queue;
        bool stop = false;
        std::thread thread;
    } lmw_;
    void QueueLightmap(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p, const uint32_t* colors);
    void FinishLightmap(Tex& tx);
    void MakeFontAtlas(Tex& tx, const TextureDesc& d, const FontAtlas& a, const uint8_t* p, const uint32_t* colors);
    void MakeReplacement(Tex& tx, const Replacement& r);
    // the picture as an image of its own (img), with its levels; false where it can't be made
    bool UploadPicture(Tex& tx, const Replacement& r, ImageRef& img, uint32_t& levels);
    void MakePackImage(Tex& tx, const pack::Picture& r);
    // the lightmap smoother: compute shaders on a queue of their own that make a lightmap's larger picture and its
    // levels in an image of its own, one lightmap at a time under its lock (the lightmap worker's). With bc7 the
    // picture and its levels are made in scratch, an RGBA8 image kept for every lightmap, encoded into BC7 blocks
    // in blocks and copied into the lightmap's own image: a quarter of the video memory (a 2048 lightmap 5.6 MB
    // with its levels, 22 MB uncompressed)
    struct LightmapSmoother {
        int family = -1;
        uint32_t index = 0;
        VkQueue queue = VK_NULL_HANDLE;
        std::mutex lock;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkDescriptorSetLayout smooth_set = VK_NULL_HANDLE, down_set = VK_NULL_HANDLE;
        VkPipelineLayout smooth_layout = VK_NULL_HANDLE, down_layout = VK_NULL_HANDLE;
        VkPipeline smooth = VK_NULL_HANDLE, down = VK_NULL_HANDLE;
        BufferRef img, tensor;
        bool bc7 = false;
        VkDescriptorSetLayout bc7_set = VK_NULL_HANDLE;
        VkPipelineLayout bc7_layout = VK_NULL_HANDLE;
        VkPipeline bc7_pipe = VK_NULL_HANDLE;
        ImageRef scratch;                         // square, its side a power of two, every level
        std::vector<VkImageView> scratch_views;  // one a level
        BufferRef blocks;
        std::atomic<bool> ready{false};
    } lms_;
    bool InitLightmapSmoother();
    void DestroyLightmapSmoother();
    // the larger picture of a lightmap (PrepareLightmap's field, w by h) in a new image, w * scale by h * scale and
    // every level down to 1x1, ready to sample
    ImageRef SmoothLightmapGpu(const LightmapField& f, uint32_t w, uint32_t h, uint32_t scale, uint32_t& levels);
    std::unordered_map<uint64_t, VkSampler> samplers_;
    VkSampler blit_[4] = {};  // linear at s0, point at s1 to s3, all clamped
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;  // target address to the frame it was last used
    std::unordered_map<uint64_t, Tex> textures_;  // by data address, a P8 texture's with its palette's above
    std::unordered_map<uint64_t, VkPipeline> blit_psos_;
    // stages with nothing bound read these, by kind
    ImageRef dummy_2d_, dummy_3d_, dummy_cube_, dummy_depth_;
    // ProgramShading::field's image by its field (entries handing the same share it), and the version it holds
    struct FieldImage {
        ImageRef im;
        uint64_t version = 0;
        uint32_t levels = 0;
    };
    std::unordered_map<ShadingField (*)(), FieldImage> fields_;
    VkSampler wrap_3d_ = VK_NULL_HANDLE;  // linear, repeating on every axis: g_world_effect's noise
    VkSampler field_wrap_ = VK_NULL_HANDLE;  // linear, anisotropic, x repeating, y clamped: a field's that wraps
    VkImageView FieldView(uint32_t shading);
    VkImageView FieldImageView(FieldImage& fi, const ShadingField& f);  // f into fi, uploaded when its version moved
    // one frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
    FILE* cap_ = nullptr;
    std::filesystem::path cap_dir_;
    uint32_t cap_i_ = 0;
    bool cap_after_ = false;  // the last draw matched XBE_CAPTURE_VS
    uint32_t cap_more_ = 0;   // frames still to capture after this one (XBE_CAPTURE_FRAMES)
    uint32_t cap_seq_ = 0;    // the frame's number in its run of captures
    uint32_t cap_rt_ = 0;
    std::unordered_set<uint32_t> cap_seen_;
    // Shadow silhouettes: small targets the casters are drawn into black, multiplied onto the ground under them (F3
    // capture 150902_0: Conker's 028B8980, 512x384 at 1440p, read by 0303). Drawn without anti-aliasing at about the
    // size they cover on the screen, their edge was a staircase the title's one texel blur didn't hide. Once a draw
    // multiplies one onto the frame its target is made again SilhouetteSupersample() times larger, and its reads
    // average that back down (BindTargetTexture)
    std::unordered_set<uint32_t> silhouettes_;
    static float SilhouetteSupersample() {
        static const float n = [] {
            const char* v = diag::Env("XBE_SHADOW_SS");  // 1 leaves them at the render scale, for an A/B
            return v ? std::clamp(float(std::atof(v)), 1.0f, 4.0f) : 2.0f;
        }();
        return n;
    }
    // The targets the title shrinks its whole frame into, a draw reading it through spreadtap's box (the glow's and
    // the depth of field's 256x256, four taps of the frame each over 3 console texels): what they hold is blurred
    // over a dozen of the frame's pixels, nothing the render scale's density shows, so they are made at
    // ShrinkScale() of it. At 2560x1440 the 1024x768 shrinks took 2 ms of each picture's GPU time, 36 reads a tap
    std::unordered_set<uint32_t> shrinks_;
    std::unordered_set<uint32_t> not_shrinks_;  // drawn otherwise too: at the render scale for good, never made again
    static float ShrinkScale() {
        static const float n = [] {
            const char* v = diag::Env("XBE_SHRINK_SCALE");  // 1 leaves them at the render scale, for an A/B
            return v ? std::clamp(float(std::atof(v)), 0.25f, 1.0f) : 0.5f;
        }();
        return n;
    }
    // the silhouettes' size past the render scale: smooth_character_shadows, the factor XBE_SHADOW_SS (2 unset); the
    // frame's shrinks' under it
    float TargetBoost(const Target& t) const {
        if (t.depth) return 1.0f;
        if (app::Get().smooth_character_shadows && silhouettes_.count(t.data)) return SilhouetteSupersample();
        return shrinks_.count(t.data) ? ShrinkScale() : 1.0f;
    }
    std::unordered_set<uint64_t> cap_sh_;
    std::array<std::array<float, 4>, 192> cap_vsc_{};  // the vertex constants at the last captured draw
    decltype(DrawConstants::pc) cap_pc_{};              // the pixel constants at the last captured draw
    struct CapTex {
        ImageRef res;
        VkImageView view;
        uint32_t data;
        uint32_t w;
        uint32_t h;
    };
    std::vector<CapTex> cap_tex_;
    ImageRef lut_;
    // the title's gamma ramp, identity until it sets one: a fade (g_fade) uploads it before any title did, and the
    // zeros it started as made every picture black
    std::array<uint8_t, 768> ramp_ = [] {
        std::array<uint8_t, 768> r{};
        for (int i = 0; i < 768; i++) r[size_t(i)] = uint8_t(i % 256);
        return r;
    }();
    bool ramp_dirty_ = false;
    float fade_ = 1.0f;  // g_fade as the gamma ramp has it
    bool gamma_ = false;
    Target* bound_rt_ = nullptr;
    Target* bound_ds_ = nullptr;
    bool bound_ms_ = false;  // the bound attachments are the targets' multisampled ones
    uint32_t msaa_ = 1;      // samples of the targets made with them
    Target* draw_rt_ = nullptr;  // the draw's targets, the bound ones go when a texture's copy is drawn
    Target* draw_ds_ = nullptr;
    uint32_t guest_w_ = 640;
    uint32_t guest_h_ = 480;
    uint32_t bb_w_ = 0;
    uint32_t bb_h_ = 0;
    // what DrawFrame draws in: the window, or in stereoscopic 3D an eye's picture of it
    uint32_t view_w_ = 0, view_h_ = 0;
    app::Scale scale_{1, 1};  // host pixels per console pixel across and down (app::RenderScale)
    // a target not of the frame's size (a menu's text panel, glow buffers, shadow silhouettes, lighting maps): under an
    // upscaler, the output's scale, as without one (AsideScale). The upscaler rebuilds the frame from its jitter and
    // history; a target drawn smaller is a texture with its detail gone (the MP character select's text, drawn into a
    // 256x256 target textured onto 3D panels, came out at 205x154 at 20%)
    app::Scale aside_{1, 1};
    // host pixels per console pixel at the window's picture: what the upscaler's output or, without one, the render size
    // at 100 % has (kHudNative draws in these, whatever the render size)
    app::Scale OutputScale() {
        if (upscale_) return AsideScale(scale_);
        const float k = std::max(app::RenderPercent(), 1u) / 100.0f;
        return {scale_.x / k, scale_.y / k};
    }
    app::Scale AsideScale(app::Scale frame) {
        if (!upscale_ || !guest_w_ || !guest_h_) return frame;
        const VkExtent2D out = UpscaleExtent();
        return {float(out.width) / float(guest_w_), float(out.height) / float(guest_h_)};
    }
    // surfaces locked without a wait: copies in flight, the newest finished one goes to guest memory
    struct Late {
        BufferRef rb[kFrames];
        ImageRef down;
        uint64_t fence[kFrames] = {};
        uint64_t frame[kFrames] = {};
        uint64_t delivered = 0;
        uint32_t gw = 0;
        uint32_t gh = 0;
        uint32_t next = 0;
    };
    std::unordered_map<uint32_t, Late> late_;
    std::mutex late_lock_;                    // DeliverLate runs on the title's thread
    std::atomic<uint64_t> presents_seen_{0};  // presents_ for DeliverLate
    Assembled asm_;  // kept between draws for its buffers
    // visibility tests: an occlusion query per counted draw, summed into report memory once the GPU is done
    struct Query {
        uint32_t index;
        float samples_per_pixel;  // host samples one console pixel covers
    };
    struct Report {
        uint32_t va;
        std::vector<Query> queries;
        uint64_t fence;
        uint64_t taken;  // query_ring_'s Taken() when it was made
    };
    VkQueryPool query_pool_ = VK_NULL_HANDLE;
    std::vector<uint64_t> query_use_;  // per query, the fence value of the submission that last used it (0 none)
    uint64_t query_done_ = 0;          // Completed() as last asked for them: asked again only for a query past it
    bool queries_failed_ = false;
    uint32_t query_next_ = 0;
    std::vector<Query> counted_;  // since the last ClearReport
    std::deque<Report> reports_;
    uint32_t frame_draws_ = 0, frame_opaque_ = 0, frame_counted_ = 0;  // for the optional per-frame summary
    // the effects over the 3D picture: the frame-sized target 3D was drawn to this frame (0 for none), whether they
    // were drawn, the copies they read, and each vertex program's PositionWSource by hash
    uint32_t post_rt_ = 0;
    bool post_done_ = false;
    // the occlusion: drawn this frame, the frame's surfaces and its last 3D draw's view (vp: g_view_constants'
    // viewport scale and offset, pr: the projection's rows), its copy of the picture and its occlusion and blur
    bool occlusion_done_ = false, view_ok_ = false;
    bool world_done_ = false;  // g_world_effect drawn over this picture (ApplyWorldEffect)
    Surface post_surf_{}, post_zs_{};
    float post_zscale_ = 0;
    std::array<float, 4> view_vp_[2]{}, view_pr_[4]{};
    // the same view as FSR 3.1 takes it (fsr3::Evaluate::depth_to_view) by picture slot, the frame it was seen in
    // (presents_ + 1 while drawing), and the latest of any slot
    struct ViewCamera {
        float depth_to_view[4] = {};
        uint64_t frame = 0;
    };
    std::array<ViewCamera, kMaxGen> view_cam_{};
    ViewCamera view_cam_last_{};
    // FSR 3.1's reactive mask (Fsr3Opaque, Fsr3Reactive): by picture slot the copy before what blends and the mask, the
    // frame the mask was made in (presents_ + 1 while drawing); this picture's copies, whether depth was written
    // since the last, and whether the picture gave up on one (too many copies, or a copy wanted where it can't be)
    std::array<ImageRef, kMaxGen> fsr_opaque_, fsr_reactive_;
    std::array<uint64_t, kMaxGen> fsr_reactive_frame_{};
    uint32_t fsr_copies_ = 0;
    bool fsr_solid_since_ = false, fsr_gave_up_ = false;
    ImageRef occlusion_tmp_[3];
    ImageRef world_tmp_;  // g_world_effect's copy of the frame
    ImageRef world_vol_;  // its volume pass's result, half the frame's size
    ImageRef world_noise_;  // its noise (WorldEffect::noise), made once
    VkFormat world_warm_fmt_ = VK_FORMAT_UNDEFINED;  // the frame format its pipelines were made for ahead of a blast
    ImageRef dof_tmp_[5];  // SmoothDepthOfField's: the frame's copy, the half size picture, near h and v, the gather
    FieldImage dof_table_;  // and FocusField's table
    // XBE_POST_TRACE: what the picture's draws did to the effects, logged in FinishFront when it changes
    struct PostTrace {
        uint32_t solid = 0, other = 0, other_rt = 0, ow = 0, oh = 0;  // 3D draws on the frame's size, on others
        uint32_t flat_elsewhere = 0, flat_reads = 0, no_target = 0;
        const char* applied = nullptr;  // where ApplyPost was called
        const char* outcome = nullptr;  // how it ended
        // g_outlines: what the outline pass did, the draws carrying a mark (d3d::OutlineMark), and the 3D and marked
        // draws onto the frame after the effects were drawn (which they miss)
        const char* outline = nullptr;
        uint32_t marked = 0, solid_after = 0, marked_after = 0;
    } post_trace_;
    std::string post_trace_key_;
    uint32_t post_trace_lines_ = 0;
    // XBE_VR_FG_DUMP: the left eye's draws of the picture, how each was classed (draw_trace_), the last picture's kept
    // at FinishFront for the dump to log
    std::vector<std::string> draw_trace_, draw_trace_last_;
    void PostTraceEnd(const Target& front);
    // the copy of the picture, SMAA's result when grade follows, its edges and weights, the motion blur's result when
    // more follows, the outlines' when more follows
    ImageRef post_tmp_[6];
    // the motion blur's camera (g_view_constants.camera): its view (rows of view space's axes), the frame it came in
    // (seen: any yet), and the one of the frame before; the picture's 3D draws went through more than one viewport (a
    // split screen), which the blur leaves alone
    std::array<float, 4> cam_[3]{}, cam_before_[3]{};
    uint32_t cam_frame_ = 0, cam_before_frame_ = 0;
    bool cam_seen_ = false, cam_before_seen_ = false, many_views_ = false;
    bool MotionBlurWay(float d[12]) const;
    ImageRef smaa_area_, smaa_search_;  // SMAA's lookups (gpu/smaa_tex.h)
    std::unordered_map<uint64_t, int> pos_w_;
    uint64_t presents_ = 0;
    uint64_t draw_serial_ = 0;  // draws so far, Target::fb_draw
    uint64_t writes_ = 0;       // clears, uploads, copies and passes into images so far, Target::fb_writes
    uint64_t fur_marked_ = ~0ull;  // the frame_ a draw last marked fur in its target's alpha (ProgramShading::unsharpened)
    // the target a ProgramShading::glow_capped draw last went into, and the frame_ it did (kTexFurGlow)
    const Target* fur_glow_rt_ = nullptr;
    uint64_t fur_glow_frame_ = ~0ull;
    State sprite_;              // a fixed function point sprite's state as the console draws it (SpriteStage)
    double fps_ = 0;
    // frame generation (app::Settings::frame_generation): the frame's pictures (Keep, Between), its own last, and a
    // bit for each taken this frame; whether the draws are the frame's again (Replaying); the pictures past a frame's
    // first, held until their time (Due, Show); the time between frames, smoothed, which the pictures share out
    std::vector<ImageRef> gen_pics_;
    // stereoscopic 3D (gpu/stereo.h): the output the swap chain was made for (off when LeiaSR's failed), whose eye the
    // draws are, the right eye's picture in each slot of gen_pics_ (which then holds the left's) with its highlights'
    // mask and a bit for each taken, and the last one shown. EyeFrame draws each eye's picture and the overlay into
    // eye_pics_, ShowPicture puts them on screen
    stereo::Output stereo_out_ = stereo::Output::kOff;
    std::string swap_stereo_;  // the setting as the swap chain was made
    int eye_ = 0;
    std::vector<ImageRef> right_pics_, right_masks_, right_3d_;  // right_3d_: the 3D alone, for VR frame generation
    uint32_t right_taken_ = 0;
    ImageRef shown_right_, shown_right_mask_;
    std::array<ImageRef, 2> eye_pics_;
    bool StereoOn() const { return stereo_out_ != stereo::Output::kOff; }
    // What both eyes see alike is drawn once. A draw's projection moves to an eye only onto a target of the frame's
    // shape (stereo::ToEye); the rest, shadow silhouettes and their blurs, light and environment maps, came out the
    // same picture in each eye's pass, drawn twice a picture: in Conker's levels most of the GPU's time for an eye.
    // The left eye's pass notes each state's targets and the targets it reads (EyeNote), and before the right eye's
    // (Eye(1)) EyeShare works out which targets end that pass with what the right eye's pass would draw into them at
    // every point it reads them: not of the frame's shape, drawn from nothing that differs by eye, and not written
    // again once a draw that stays has read them. The right eye's pass leaves their draws and clears out
    struct EyeEvent {
        Target *rt = nullptr, *ds = nullptr;
        std::array<Target*, 6> reads{};
        uint8_t n = 0;
        bool other = false;  // written some other way than by a draw or a clear: never shared
    };
    std::vector<EyeEvent> eye_log_;
    bool eye_log_ok_ = false;   // the log holds the whole pass so far, its targets all still there
    uint64_t eye_stamp_ = 1;    // the pass being noted
    uint64_t eye_share_ = 1;    // the right eye's pass Target::eye_shared is for
    std::array<Target*, 6> eye_reads_{};  // the draw's being bound
    uint8_t eye_reads_n_ = 0;
    struct {
        uint64_t share = 0;
        uint32_t rt = 0, rt_header = 0, zs = 0, zs_header = 0;
        bool z = false, shared = false;
    } eye_last_;  // EyeShared's last answer
    bool EyeNoting() const { return eye_ == 0 && eye_log_ok_ && !hud_replay_ && !cap_ && StereoOn(); }
    void EyeBegin();
    void EyeForget();
    void EyeRead(Target& t) {
        if (eye_reads_n_ < eye_reads_.size()) eye_reads_[eye_reads_n_++] = &t;
        else eye_log_ok_ = false;
    }
    void EyeNote(Target* rt, Target* ds, bool other = false);
    void EyeShare();
    bool EyeShared(const State& s);
    bool EyeSharedTarget(const Target& t) const { return eye_ && replay_ && t.eye_shared == eye_share_; }
    // the frame's draws are drawn again: for the pictures between two frames, or for the other eye
    bool DrawnAgain() { return Pictures() > 1 || StereoOn(); }
    bool HaveChain() const {
#ifdef _WIN32
        if (sr_) return true;
#endif
        if (xr::Active()) return true;
        return swap_ != VK_NULL_HANDLE;
    }
#ifdef _WIN32
    // LeiaSR: the runtime's side, in place of swap_; bb_ then holds its shared textures, both eyes side by side in each
    std::unique_ptr<SrPresenter> sr_;
    uint32_t sr_next_ = 0;
    int sr_turn_ = -1;  // the next submission draws into this one of them
    bool CreateSrChain(VkExtent2D ext);
    bool sr_sharing_ = false;  // the device has the extensions its textures need
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    // LeiaSR on Linux (gpu/sr_present.h): the runtime's Vulkan weaver beside the swap chain, kept while the setting is
    // on; each picture's two eyes side by side in srw_in_, woven into the swap chain image through srw_pass_ and a
    // framebuffer of each image (srw_fbs_, made with the swap chain)
    std::unique_ptr<LeiaWeaver> srw_;
    VkCommandPool srw_pool_ = VK_NULL_HANDLE;  // the weaver's own, for its uploads
    VkRenderPass srw_pass_ = VK_NULL_HANDLE;
    VkFormat srw_pass_fmt_ = VK_FORMAT_UNDEFINED;
    std::vector<VkFramebuffer> srw_fbs_;
    ImageRef srw_in_;
    bool srw_failed_ = false;  // not tried again until the setting is turned off and on
    bool StartSrWeaver();
    void SrFramebuffers();
    void DropSrFramebuffers();
    void DropSrWeaver();
    void WeaveSr(Image& in, Image& bb, uint32_t bi);
    // XBE_SR_FAKE=1 (columns) or 2 (slanted stripes): a weaver of this renderer's own for a PC with no LeiaSR runtime or
    // display, to run the weaver's whole path: the side by side picture, the swap chain's framebuffers, the pass
    bool FakeWeave(uint64_t framebuffer);
#endif
    void DropSwapChain();
    void SetUiFormat();
    void SubmitPicture(uint32_t bi, VkSemaphore acquired);
    // the automatic convergence (stereo::FromSettings): how far from the camera the nearest of the picture is, read
    // off the depth the 3D leaves, a few frames late and eased in; 0 until one was read
    void ReadNearest();
    struct NearRead {
        BufferRef buf;
        bool ready = false;
        bool cut = false;  // another shot than the frame's before
    };
    std::array<NearRead, kFrames> near_reads_;
    ImageRef near_img_;
    float nearest_ = 0;
    std::chrono::steady_clock::time_point near_at_{};
    float NearestSeen() const { return nearest_; }
    stereo::AutoConvergence convergence_;  // app::Settings::stereo_dynamic_convergence's, from the same reading
    stereo::View near_view_{};             // the camera of the last frame read
    bool near_view_seen_ = false;
    void ShowPicture(Image* left, Image* right, uint32_t bi, bool fsr, Image* mask, Image* right_mask);
    // the eye pictures drawn into eye_pics_ (stereoscopic 3D), false when they couldn't be made
    bool RenderEyePictures(Image* left, Image* right, bool fsr, Image* mask, Image* right_mask);
    // VR theater mode: the eye pictures on the virtual screen, a projection layer's eye each
    void ShowProjection(Image* left, Image* right, uint32_t bi, bool fsr, Image* mask, Image* right_mask);
    // a side by side picture on the screen (FSR 3's frame generation makes the one between), an eye's half each
    void ShowProjectionSbs(Image& sbs, uint32_t bi);
    // an XR image as the runtime wants it back after xrReleaseSwapchainImage: the attachment layout it was drawn in
    void ReleaseLayout(Image& im) {
        EndRendering();
        Transition(im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    void DrawScreen(Image& color, Image* depth, Image* picture, const xr::EyeView& view, float u0 = 0.0f,
                    float u1 = 1.0f);
    // FSR 3's picture between the game's frames, made from the two eyes side by side (one history, no eye mixing)
    bool XrFrameGenerate(uint32_t slot);
    bool BuildSbs();
    bool BuildSbsMotion(Image& depth, Image& velocity);
    ImageRef xr_sbs_color_, xr_sbs_prev_, xr_sbs_depth_, xr_sbs_motion_;
    std::array<ImageRef, fsr3::kMaxBetween> xr_sbs_outs_;
    // FSR 3's pictures between in VR, an eye each: its own history, its own colour, and the frame's depth and motion
    // (the left eye's, the only ones the renderer draws: what a surface's motion is, is the same for both eyes to within
    // the eye separation). The pictures are the slot's, so they live as long as the picture that made them
    std::unique_ptr<fsr3::FrameGenerator> xr_fg_gen_[2];
    std::array<uint32_t, 4> xr_fg_made_[2] = {};  // render and display sizes each was made for (0: none)
    ImageRef xr_fg_prev_[2];                       // the eye's picture before, a copy of the one made last
    ImageRef xr_fg_out_[kXrSlots][2][fsr3::kMaxBetween];
    // what is composed of each: the picture made with the frame's own 2D laid back over it where the mask says it
    // drew (xr_fg_mix_), else the picture made itself. The generator sees the whole picture, and the menu's text and
    // the HUD, which have no motion, would ghost in what it makes
    ImageRef xr_fg_mix_[kXrSlots][2][fsr3::kMaxBetween];
    Image* xr_fg_show_[kXrSlots][2][fsr3::kMaxBetween] = {};
    bool XrPrepareFrameGen(uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh);
    bool XrGenerateEye(uint32_t eye, Image& current, Image* mask, Image* flat, Image* drawn, uint32_t out_slot, uint32_t pic_slot,
                       float picture_ms);
    void ReleaseXrFrameGen();
    bool xr_fg_reset_ = true;
    std::chrono::steady_clock::time_point xr_fg_last_{};
    ImageRef shown_;  // the picture Present showed last, for Redisplay
    // Redisplay blurs it more the longer the title is held, from kBlurSeconds after the first; the half size targets
    // it goes through
    std::chrono::steady_clock::time_point held_since_{};
    ImageRef menu_blur_[3];  // the pass between, and each eye's (the first the one picture's)
    ImageRef fsr_easu_;
    ImageRef crt_glow_;  // the CRT filter's glow (a quarter of the output's size) and its picture (DrawFrame)
    ImageRef crt_out_;
    ImageRef fsr_rcas_;  // DrawFrame: an upscaler's picture smaller than the screen, sharpened at its own size
    uint32_t gen_taken_ = 0;
    // the frame's pictures came from Keep and Between (not the front buffer alone); the time between two of them, in
    // frames; in step with the refresh (InStep), the next picture's time from the start of the frame after this one
    bool gen_frame_ = false, gen_own_ = true;
    double gen_step_ = 1.0;
    double gen_next_ = 1.0;
    bool light_ = false;  // the frame being drawn, drawn light (LightAhead)
    bool replay_ = false;
    // g_hud_split: the HUD's elements, and the draw's remap (SetViewportScissor)
    HudSplit hud_;
    struct Run {
        uint32_t first = 0, last = 0;  // pass_serial_ of its first and last draws
        uint32_t draws = 0, vertices = 0, buffers = 0;
        int topo = 0;
        std::array<uint32_t, 16> strides{};
        std::array<std::vector<uint8_t>, 16> data;
        std::vector<uint32_t, NoFillAllocator<uint32_t>> indices;
        // a run of one buffer: its vertices straight in the ring (data unused), the ring's last allocation as it
        // grows. Through data, a cutscene's 25 MB of vertices a frame were copied twice
        bool direct = false;
        Alloc vb{};
        uint64_t bytes = 0;  // the vertices', without the slack after them
        // a constants run: its draws differ in the registers the vertex shader reads, drawn with pso, each draw's
        // registers (RunPso::regs) in regs and each vertex's draw in draw_of
        const RunPso* consts = nullptr;
        std::vector<std::array<float, 4>> regs;
        std::vector<uint32_t> draw_of;
    };
    Run run_;
    bool GrowRun(const VertexBuffer& b);
    // the frame's runs as drawn, for its drawing again: their draws, their geometry in the ring, the stage bindings
    // they had; good until the ring starts over (a waiting Submit) or the frame ends
    struct KeptRun {
        uint32_t first = 0, last = 0, buffers = 0, count = 0;
        int topo = 0;
        VkBuffer bufs[16];
        VkDeviceSize offs[16], sizes[16], strides[16];
        VkBuffer ib = VK_NULL_HANDLE;
        VkDeviceSize ioff = 0;
        VkImageView view[kBindViews];
        VkSampler smp[kBindViews];
    };
    std::vector<KeptRun> kept_runs_;
    size_t kept_run_next_ = 0;
    // the geometry the last draw bound (UploadVertexBuffers, BindGeometry), in the ring
    struct Geometry {
        uint32_t buffers = 0;
        VkBuffer bufs[16];
        VkDeviceSize offs[16], sizes[16], strides[16];
        int topo = 0;
        VkBuffer ib = VK_NULL_HANDLE;
        VkDeviceSize ioff = 0;
        VkIndexType itype = VK_INDEX_TYPE_UINT16;
        uint32_t index_count = 0, draw_count = 0;
        int32_t base_vertex = 0;
    };
    Geometry geom_;
    // the frame's draws that went the whole way, for its drawing again (ReuseDraw): the draw kept as it drew, its
    // shaders and pipeline key for its constants, and its geometry in the ring; good as long as kept_runs_
    struct KeptOne {
        uint32_t serial = 0;  // its pass_serial_
        bool flat = false;    // its ScreenSpaceDraw, for TrackPost
        KeptDraw kept;
        DrawShaders sh;
        PsoKey k;
        Geometry g;
        // a draw no FastDraw follows (a shading's, fur, its shells between and beyond it drawn again with it; a depth
        // pass of its own, zpso): drawn again whole, kept_ left unkept
        bool whole = false;
        VkPipeline zpso = VK_NULL_HANDLE;
        PsoKey zk{};  // zpso's whole key (SetDynamic)
    };
    std::vector<KeptOne> kept_draws_;
    void FillKept(KeptDraw& k, const Assembled& a, const DrawShaders& sh, const DrawTextures& stages, VkPipeline pso,
                  const Bindings& b, GuestExtent size);
    size_t kept_draw_next_ = 0;
    bool as_drawn_ = false;  // AsDrawn, for the next Draw
    bool uncounted_ = false;  // Uncounted, for the next Draw
    bool ReuseDraw(const State& s);
    void FillViewsAndSamplers(const State& s, const DrawTextures& stages, bool clamp, uint32_t aniso);
    uint32_t pass_serial_ = 0;  // Draw calls in this pass: the frame's, or a drawing again
    uint32_t skip_to_ = 0;      // drawing again: the last draw of a reused run
    struct Recorded {
        ImageRef im;
        uint32_t w = 0, h = 0;
        std::string note;
    };
    // motion vectors (Motion): the picture slot the draws are for (Pictures() - 1 the frame's own, else the drawing
    // again's turn, replays_ so far this frame); per slot, the frame-sized target its 3D drew to, its depth as the 3D
    // left it (taken: presents_ + 1 of the frame it was taken in), the motion pass's velocity over it in UV units and
    // the frame it drew it in (drawn, presents_ + 1); the motion pass under way and its slot. The frame's 3D target and
    // depth as TrackPost saw them; the motion pass's shaders and pipelines by key; the jitter the draw takes. The debug
    // views' pictures, the last picture shown and its jitter; the pictures shown before this frame's (Jitter's count)
    uint32_t pic_slot_ = 0, replays_ = 0;
    struct MotionSlot {
        uint32_t rt = 0;
        ImageRef depth, velocity;
        ImageRef velocity_ms;  // MotionInDraw into multisampled targets: the samples of velocity (the first one is read)
        uint64_t ms_drawn = 0; // the frame (as drawn + 1) its draws wrote velocity_ms
        uint64_t taken = 0, drawn = 0;
        // MotionInDraw: the picture's draws wrote the velocity (from_draw, the frame as drawn + 1), and what no draw
        // wrote is filled from the camera's motion and the depth once it is read (resolved)
        uint64_t from_draw = 0, resolved = 0;
    };
    std::array<MotionSlot, kMaxGen> motion_;
    // MotionInDraw (Backend): each 3D draw into the frame writes its motion as a second output, into the picture's
    // velocity image (bound_vel_ while the frame's target is bound, cleared at the picture's first draw to a value
    // past 60000 that says no draw's). A draw that stands still, or moves as the camera does, writes that value too
    // where it writes depth, so what it covers lets go of a moving draw's motion under it; ResolveVelocity, where the
    // velocity is first read, fills those pixels from the depth and the camera's rows
    Image* bound_vel_ = nullptr;
    const Before* was_in_ = nullptr;  // DrawWas: where the next draw was in the picture before (paired: a tag found it)
    bool was_paired_ = false;
    uint32_t vel_target_ = 0;   // the presented target the picture's velocity belongs to
    uint32_t vel_clean_ = 0, vel_jumped_ = 0;  // its draws found without a jump, and those found past one
    bool vel_fresh_ = false;    // its velocity cleared since the target was
    uint32_t vel_ms_checked_ = 0;
    bool vel_ms_ok_ = false;
    ImageRef vel_copy_;         // the velocity as the draws wrote it, read while it is filled in
    struct VelCamera {
        bool have = false;
        std::array<float, 4> now[3] = {}, was[3] = {};  // the camera's rows, and the picture before's
    } vel_cam_;
    static constexpr float kNoVelocity = 65504.0f;
    std::array<float, kMaxGen> vel_scale_ = [] {
        std::array<float, kMaxGen> a;
        a.fill(1.0f);
        return a;
    }();
    // whether a kept draw's pipeline has the velocity attachment as the targets bound now do
    bool VelMatches(const PsoKey& k) const { return bool(k.wmask & kWmaskVel) == (bound_vel_ != nullptr); }
    Image* VelocityFor(const State& s, Target& rt, bool ms);
    void NoteCamera(const State& s, const Before& was);
    void ResolveVelocity(uint32_t slot);
    // whether a draw moves of itself: a register or transform of it beside the camera's rows differs from the picture
    // before's (a draw not found there is taken as standing in the world)
    bool DrawMoves(bool paired, const Before* was) const {
        if (!paired || !was) return false;
        if (!was->xf.empty()) return true;
        const int cam = g_view_constants.camera;
        for (const auto& [r, v] : was->vsc)
            if (cam < 0 || r < uint32_t(cam) || r >= uint32_t(cam) + 4) return true;
        return false;
    }
    // VR frame generation: each eye's own depth and vectors for the picture being presented (StashMotion)
    MotionSlot xr_motion_[2];
    Surface motion_rs_{}, motion_zs_{};
    bool motion_z_ = false;
    // 3D drawn onto the frame after its depth was kept (a character after a 2D draw among the 3D): kept again at the
    // next 2D draw onto the frame, or at the motion pass; blocked, the depth was cleared since it was kept, and what
    // comes after is drawn over that (a 3D HUD model), not the world
    bool motion_late_ = false, motion_blocked_ = false;
    // A fur character's shells are one draw each of the same vertices and indices (a model's, 121 draws and three
    // quarters of a frame's vertices in the frontend bar), each copied into the upload ring on its own. A shell draw
    // (ProgramShading with a top register) takes the copy the shell before it made when its vertices and indices are
    // the same place, size and (by a sample of the bytes) content, in the same command buffer. XBE_SHELL_UPLOAD=0
    // copies them all
    struct SameUpload {
        uint32_t ring = 0, buffers = 0;
        const uint8_t* src[16] = {};
        uint32_t bytes[16] = {}, stride[16] = {};
        uint64_t sample[16] = {};
        VkBuffer bufs[16] = {};
        VkDeviceSize offs[16] = {}, sizes[16] = {};
        const void* isrc = nullptr;
        uint32_t icount = 0, ibytes = 0;
        uint64_t isample = 0;
        VkBuffer ib = VK_NULL_HANDLE;
        VkDeviceSize ioff = 0;
    } same_up_;
    bool shell_upload_ = false, shell_remember_ = false;  // the draw being recorded is a shell's (Draw), UploadVertexBuffers may share
    // the frame's own draw serial (its pass_serial_) kept for drawing again, when its geometry is the one a assembles;
    // and kept geometry bound and drawn
    void BindKeptGeometry(const Geometry& g);
    void IssueKeptGeometry(const Geometry& g);
    static bool FurReuse();
    // the motion constants last uploaded (both banks and mwvp) and where, for a draw reading the same in its registers
    std::array<std::array<float, 4>, kConstRegs> mc_now_{}, mc_was_{};
    float mc_wvp_[16] = {};
    Alloc mc_last_{};
    bool mc_ok_ = false;
    uint32_t mc_ring_ = 0;
    uint32_t ring_gen_ = 0;
    std::array<std::array<float, 4>, kConstRegs> mc_tmp_{};
    ConstReads mc_reads_;  // the registers mc_now_ and mc_was_ hold
    void MotionConstants(const State& s, const Before& before, const DrawShaders& sh, const ConstReads& reads,
                         const float* wvp, GuestExtent size, Bindings& b);
    std::array<float, 2> jitter_{};
    std::array<ImageRef, kMaxGen> motion_view_;
    ImageRef motion_before_;
    std::array<float, 2> motion_before_jitter_{};
    uint64_t shown_base_ = 0;
    uint32_t jitter_phases_ = 16;  // Jitter's cycle
    // DLSS: the module, whether the device has its extensions, NGX started (1) or failed to (-1), whether the frame's
    // pictures are upscaled, the upscaler as made (w, h, out w, out h, quality + 1, all 0 for none), the pictures it
    // made, what a picture without 3D reads for depth and motion, a picture's next evaluation starting afresh, and the
    // texture LOD bias the render size takes
    const XbeDlssApi* dlss_ = nullptr;
    bool dlss_device_ = false;
    // FSR 3.1 (gpu/fsr3.h): made with the device when the GPU can run it, its shaders compiled when first asked for;
    // whether it is the upscaler of the frame's pictures rather than DLSS, and when the last pictures were upscaled
    std::unique_ptr<fsr3::Upscaler> fsr3_;
    std::unique_ptr<fsr3::Upscaler> fsr3_right_;  // the right eye's in stereoscopic 3D: a history of its own
    bool fsr3_on_ = false;
    // FSR 3's frame generation (app::Settings::frame_generator "fsr3", frame_generation 2 to 4): on for the frames to come
    // (UpdateFrameGen), its pictures the frame's own and the one before (fg_prev_, a copy of what the frame before
    // showed), the pictures between in fg_outs_; fg_made_ the sizes it was made for (render, display) and fg_reset_ no
    // picture before this one
    std::unique_ptr<fsr3::FrameGenerator> fg_;
    bool fg_on_ = false, fg_ready_ = false, fg_reset_ = true, fg_failed_ = false;
    // frame generation by NVIDIA's (NGX, in the DLSS module) instead of AMD's: the one running (fg_ngx_), the one made
    // (fg_made_ngx_, in fg_made_fmt_), and NGX's refusal (dg_failed_)
    bool fg_ngx_ = false, fg_made_ngx_ = false, dg_failed_ = false;
    VkFormat fg_made_fmt_ = VK_FORMAT_UNDEFINED;
    ImageRef fg_prev_;
    std::array<ImageRef, fsr3::kMaxBetween> fg_outs_, fg_mixs_;  // the pictures between, and with the HUD over them
    uint32_t fg_between_ = 1;  // how many it makes: frame_generation less one
    Image* fg_raw_right_ = nullptr;  // the same for the right eye (VR)
    Image* fg_raw_ = nullptr;  // this Present's upscaled 3D without the HUD (Upscale), when it made one
    std::chrono::steady_clock::time_point fg_last_{};
    std::array<uint32_t, 4> fg_made_{};
    void UpdateFrameGen();
    bool EnsureFrameGen(uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh, VkFormat format);
    bool EnsureNgx();
    bool FrameGenerate(std::vector<Image*>& shows, std::vector<Image*>& masks, const std::vector<Image*>& copies,
                       const std::vector<Image*>& sources, const std::vector<uint32_t>& slots);
    std::chrono::steady_clock::time_point fsr3_last_{};
    // VK_KHR_fragment_shading_rate's pipelineFragmentShadingRate (ProgramShading::coarse), and the most samples a
    // coarse pixel may cover (its size times the target's samples)
    bool shading_rate_ = false;
    uint32_t rate_samples_ = 0;
    // ... and its attachment form, the room's fixed foveation (VR theater mode only): the image's texel size, the
    // largest coarse pixel the GPU shades, and an eye's rate image
    bool rate_attach_ = false;
    uint32_t rate_texel_ = 16;
    VkExtent2D rate_max_{1, 1};
    // the GPU's time a frame (GpuStamp): timestamps either side of each of the frame's own command buffers (not the
    // pictures' into the swap chain, which wait for an image), per frame in flight, summed once its fence has passed
    // (GpuFrameDone). 0 queries made: none yet; failed: the queue has no timestamps
    static constexpr uint32_t kGpuStamps = 64;
    VkQueryPool gpu_pool_[kFrames] = {};
    uint32_t gpu_stamps_[kFrames] = {};
    bool gpu_open_ = false, gpu_failed_ = false;
    double gpu_ns_per_tick_ = 0;
    // XBE_PERF: each render pass's GPU time (PassStamp), by its attachments' size and format, logged once a second
    // ('perf: gpu passes'). A pair of stamps a pass, its key and draws beside them, per frame in flight
    static constexpr uint32_t kPassStamps = 4096;
    struct PassKey {
        uint32_t w, h, fmt, depth_only, samples;
        uint64_t draws;
        uint64_t prog = 0;  // the program of the pass's first draw, as 'perf: programs' names it
        uint32_t kind = 0;  // 0 the frame's, 1 drawing again, 2 the HUD at the output's size, 3 motion, 4 msaa resolve,
                            // 5 msaa spread, 6 an FSR 3 pass (FsrStamp)
        const char* name = nullptr;  // the FSR 3 pass's
        auto Tie() const { return std::tie(w, h, fmt, depth_only, samples, prog, kind, name); }
        bool operator<(const PassKey& o) const { return Tie() < o.Tie(); }
    };
    bool pass_prog_set_ = false;
    bool fsr_open_ = false;  // FsrStamp's first stamp written, its second not
    bool in_draw_ = false;     // inside Draw, past its count: a pass it begins counts it and takes its program
    uint64_t draw_prog_ = 0;   // that draw's program
    VkQueryPool pass_pool_[kFrames] = {};
    std::vector<PassKey> pass_keys_[kFrames];
    uint32_t pass_stamps_[kFrames] = {};
    bool pass_open_ = false, pass_failed_ = false;
    uint32_t stamp_kind_ = 0;  // StampBegin's kind while its stamp is open
    uint32_t pass_slot_ = 0;
    void PassStamp(bool start);
    // XBE_PERF: a stamp before an FSR 3 pass's dispatch (its name) or after it (null), as PassStamp's
    void FsrStamp(const char* pass);
    fsr3::Timer FsrTimer() {
        if (!diag::Perf()) return {};
        return {[](void* self, const char* pass) { static_cast<VulkanBackend*>(self)->FsrStamp(pass); }, this};
    }
    void PassFrameDone(uint32_t slot);
    // Adaptive fur shading (dlss_fur_auto, AutoFurRate): the rate in use (0 full, 1 half, 2 quarter); the GPU's time
    // of the last frame measured, smoothed; frames over and under budget in a row; frames before it may try a finer
    // rate again (doubling after each try that fails, back to its least after one that holds); the frames since the
    // last step finer (a step back within kFurTrial of it is a failed try); the time between frames (GpuFrameDone's
    // calls, one a frame), the last and smoothed: whether the game holds its target
    uint32_t fur_auto_ = 0;
    double gpu_ms_ = 0, gpu_ms_smooth_ = 0;
    double frame_ms_ = 0, frame_ms_smooth_ = 0;
    std::chrono::steady_clock::time_point frame_done_t_{};
    uint32_t fur_over_ = 0, fur_under_ = 0, fur_hold_ = 0, fur_hold_least_ = 60, fur_since_finer_ = ~0u;
    uint32_t fur_settle_ = 0;  // frames before it may step again (kFurSettle)
    // a try finer from a rate that failed: the smoothed GPU time at that rate when it tried (by the rate tried from),
    // no try from it again until the GPU's time there is clearly under it (a lighter scene) or kFurHoldMost frames on
    double fur_tried_gpu_ = 0, fur_failed_gpu_[3] = {};
    // pictures queued and seen a frame (pics_drawn_, pics_seen_), smoothed, and the counts at the last frame
    double fur_drawn_ = 0, fur_seen_ = 0;
    uint64_t fur_drawn_at_ = 0, fur_seen_at_ = 0;
    // Whether the game keeps up (UpdatePace, once a frame): the one answer adaptive fur shading and adaptive frame
    // interpolation go by. The game's frames a second (smoothed) and its target (the fps cap, or the display's rate a
    // frame's pictures take with vsync); the pictures the screen got a second (CountShown: with present waits the
    // display's own count) and those the target gives (its frames times a frame's pictures, or the refresh in step
    // with it); the share of the time between frames the GPU and the render thread were busy (the last frame's);
    // behind, either rate short of its target; ahead, both at it; game_behind and game_ahead, the game's frames alone
    // (adaptive fur shading's measure: the in-between pictures go first). No target (uncapped, no vsync): none of them
    struct Pace {
        double game_rate = 0, game_target = 0, shown_rate = 0, shown_target = 0;
        double gpu_share = 0, render_share = 0;
        bool behind = false, ahead = false, game_behind = false, game_ahead = false;
    } pace_;
    uint64_t render_wait_at_ = 0;  // gpu::g_render_wait_ns at the last frame
    // the rates over the last second (kPaceWindow), not smoothed a frame at a time: the pictures a frame are counted
    // as their waits end, 1, 2 or 3 at 2 a frame, and an average of them dipped under the target's often enough that a
    // second ahead in a row never came. Each frame: when, and the pictures seen by then. Emptied when the pictures a
    // frame change (the target with them)
    struct PaceSample {
        std::chrono::steady_clock::time_point at;
        uint64_t seen;
    };
    std::deque<PaceSample> pace_window_;
    void UpdatePace();
    void Adapt();  // UpdatePace, then the two that go by it
    // Adaptive frame interpolation (app::Settings::adaptive_interp, AutoInterp): the pictures a frame now, at most the
    // swap chain's; frames behind and ahead; frames before another step (after one down); frames before a try up
    // again (doubling after each that fails); frames since the last step up; and the step down's test: frames left,
    // the game's rate when it stepped, and frames before another step down after one that didn't help (doubling)
    uint32_t interp_pics_ = 1;
    uint32_t interp_over_ = 0, interp_under_ = 0, interp_settle_ = 0, interp_hold_ = 0, interp_hold_least_ = 60;
    uint32_t interp_since_up_ = ~0u, interp_test_ = 0, interp_down_hold_ = 0, interp_down_hold_least_ = 60;
    double interp_test_rate_ = 0;
    void AutoInterp();
    // XBE_ACQUIRE_TRACE=1: swap chain images waited for past 20 ms, the picture counts a frame, each step of the count
    uint64_t trace_main_ = 0;
    std::string trace_images_;  // image@submit for each picture of the frame
    static bool AcquireTrace() {
        static const bool on = diag::Env("XBE_ACQUIRE_TRACE") != nullptr;
        return on;
    }
    bool InterpAdapting() const;
    uint32_t fur_failed_age_[3] = {};
    void GpuStamp(bool start);
    void GpuFrameDone();
    void AutoFurRate();
    uint32_t FurRate() const { return app::Get().dlss_fur_auto ? fur_auto_ : 0; }
    bool dlss_missing_ = false;  // no module beside the game (LoadDlss)
    int dlss_init_ = 0;
    bool upscale_ = false;
    std::array<uint32_t, 7> dlss_made_{};  // and 1 DLSS, 2 FSR 3.1
    std::array<uint32_t, 7> dlss_made_right_{};  // the right eye's (stereoscopic 3D)
    std::array<ImageRef, kMaxGen> dlss_out_;
    std::array<ImageRef, kMaxGen> dlss_out_right_;
    std::array<Image*, kMaxGen> dlss_src_right_{};
    std::array<ImageRef, kMaxGen> dlss_raw_, dlss_raw_right_;  // HudApart: the upscaler's own, before the 2D goes over it into dlss_out_
    std::array<Image*, kMaxGen> dlss_src_{};  // the picture each was made from, for its fur mark; this Present's only
    ImageRef dlss_still_depth_, dlss_still_motion_;
    bool dlss_reset_ = true;
    float lod_bias_ = 0;
    std::vector<Recorded> recorded_;  // a ring, the next written at recorded_next_
    uint64_t recorded_next_ = 0;
    // without vsync a picture past the frame's first has its time from when the GPU finished the first (after, its
    // timeline value; 0 once seen, at then set): the first waits for the GPU, a later one timed from its submission
    // went up right behind it, and an immediate or mailbox swap chain showed the later one alone
    struct Held {
        uint32_t bi;
        std::chrono::steady_clock::time_point at;
        uint64_t after = 0;
        std::chrono::steady_clock::duration offset{};
        // defer_presents_: its command buffer recorded, not yet submitted (after: the frame's own command buffer's
        // timeline value), waiting on wait (its image's acquire), its frame's slot to keep until it is done
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkSemaphore wait = VK_NULL_HANDLE;
        uint32_t slot = 0;
        // XBE_PRESENT_TRACE: its own timeline value, when it was submitted, and when the GPU was seen done with the
        // one it is timed from (none: not timed from the GPU, or not seen yet)
        uint64_t value = 0;
        std::chrono::steady_clock::time_point made{}, timed{};
    };
    void TracePlan(const Held& h, bool flushed);
    // submit: held pictures not yet submitted go once their frame is done (SubmitHeld); not from Due, which runs under
    // the render thread's lock (MoltenVK's submit may wait for a drawable)
    void TimeHeld(bool submit = true);
    // MoltenVK takes a swap chain image's drawable when it encodes the command buffer drawing into it, in
    // vkQueueSubmit, and holds it until the picture leaves the screen; of three, the frame's pictures took theirs
    // before the frame's own GPU work (the upscaler's 14 ms on an M3) had started, and the submit blocked in
    // nextDrawable for 15 ms a frame with the GPU idle a third of the time: 48 FPS, two pictures a frame at 120 Hz,
    // whatever the render size. Here the pictures' command buffers are submitted once the frame's is done on the GPU
    // (TimeHeld, polled by Due), or before the next submit or show, whichever comes first. XBE_DEFER_PRESENT=0 submits
    // them at once, as elsewhere
    bool defer_presents_ = false;
    bool submitting_held_ = false;
    void SubmitHeld();
    // timeline: signals the next timeline value (returned); a held picture's doesn't (SubmitHeld), 0 returned
    uint64_t SubmitCmd(VkCommandBuffer cmd, VkSemaphore wait_sem, VkSemaphore signal_sem, bool timeline = true);
    std::deque<Held> held_;
    std::chrono::steady_clock::time_point gen_last_{};
    double gen_period_ = 1.0 / 60;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
    uint64_t fps_n_ = 0;
    // The FPS counter counts the pictures the display showed (VK_KHR_present_wait): a picture queued on time can
    // still miss the screen, the compositor taking a later one in its place when the pictures come bunched, and one
    // queued late (ShowHeld, the next frame come) is on screen until the next picture is done. Each present carries an
    // id; a thread waits on them in turn, and a picture shown is one whose wait ends gap or more after the one
    // before's (one passed over ends with the picture that took its place): with vsync half a refresh, without a
    // quarter of the time a frame's pictures are meant to be apart (SetWatchGap)
    struct PresentWatch {
        std::thread thread;
        std::mutex lock;
        std::condition_variable wake;
        VkSwapchainKHR swap = VK_NULL_HANDLE;  // null: nothing to wait on
        uint64_t queued = 0, waited = 0;       // the swap chain's last present id, and the last one done
        bool busy = false, stop = false;
        std::atomic<int64_t> gap_ns{0};
        std::chrono::steady_clock::time_point last{};
        std::atomic<uint32_t> shown{0};
        // XBE_PRESENT_TRACE=1: when each id was queued (by id % 64) and a line per wait done
        bool trace = false;
        std::chrono::steady_clock::time_point queued_at[64]{};
    } pw_;
    bool present_wait_ = false;  // the device has present ids and waits
    bool PresentCounted() const { return present_wait_ && pw_.swap; }
    void SetWatchGap(double spacing_s);
    void WatchSwap(VkSwapchainKHR sc);
    void WatchPresents();
};

bool VulkanBackend::Init(uint32_t width, uint32_t height) {
    guest_w_ = width;
    guest_h_ = height;
    static std::once_flag glslang_once;
    std::call_once(glslang_once, [] { glslang::InitializeProcess(); });
    if (!CreateInstance() || !CreateSurface() || !PickDevice() || !CreateDevice()) return false;
    OpenDiskCaches();
    pack::Start();
    stereo::g_supported = true;
    // VR theater mode: the session on the device and queue just made; its swapchain is the screen below
    if (xr::Wanted() && !xr::StartSession(inst_, phys_, dev_, qfam_, uint32_t(std::max(xr_queue_index_, 0)))) {
        LOGE("vulkan: no OpenXR session, drawing to the window");
    }
    if (!CreateSwapChain() || !CreateLayout() || !CreateFrames()) return false;
    if (xr::Active()) app::ApplyDisplay();  // the window is a plain one in VR (display_mode is for the monitor)
    BeginCommands(frames_[0].cmd);
    Begin();
    RecordQueryResets();
    if (!CreateDummies() || !CreateGammaLut()) return false;
    CreateBlitSamplers();
    if (!InitUi()) return false;
    LoadSettings();
    LOGI("vulkan: %ux%u guest, %ux%u window, render scale %.3f x %.3f, %ux msaa", width, height, bb_w_, bb_h_, scale_.x,
         scale_.y, msaa_);
    StartWarmUp();
    g_lightmap_smoothing = InitLightmapSmoother();
    g_font_atlases = true;
    return true;
}

VulkanBackend::~VulkanBackend() {
    stereo::g_supported = false;
    g_lightmap_smoothing = false;
    DestroyLightmapSmoother();
    warm_.stop = true;
    if (warm_.thread.joinable()) warm_.thread.join();
    {
        std::lock_guard<std::mutex> g(lmw_.lock);
        lmw_.stop = true;
        lmw_.queue.clear();
    }
    lmw_.wake.notify_all();
    if (lmw_.thread.joinable()) lmw_.thread.join();
    {
        std::unique_lock<std::mutex> g(pw_.lock);
        pw_.stop = true;
        pw_.swap = VK_NULL_HANDLE;
    }
    pw_.wake.notify_all();
    if (pw_.thread.joinable()) pw_.thread.join();
    StopXrPresenter();
    ReleaseXrFrameGen();
    if (dev_) vkDeviceWaitIdle(dev_);
    if (dlss_ && dlss_init_ > 0) dlss_->shutdown();
    fsr3_.reset();
    fsr3_right_.reset();
    fg_.reset();
    if (ui_) ImGui_ImplVulkan_Shutdown();
    if (cap_) fclose(cap_);
    // every image and buffer before the allocator
    targets_.clear();
    textures_.clear();
    late_.clear();
    cap_tex_.clear();
    bb_.clear();
    for (auto& eye : xr_color_) eye.clear();
    for (auto& eye : xr_depth_) eye.clear();
    room_tex_.clear();
    for (ImageRef& r : room_rate_) r.reset();
    room_vb_.reset();
    room_ib_.reset();
    xr_sbs_color_.reset();
    xr_sbs_prev_.reset();
    xr_sbs_depth_.reset();
    xr_sbs_motion_.reset();
    for (auto& out : xr_sbs_outs_) out.reset();
    xr::Stop();  // the session and its swapchain's images, after the views the backend made of them
    for (ImageRef* im : {&hdr_frame_, &hdr_ui_, &hdr_3d_, &hdr_glow_, &front_mask_, &shown_mask_, &front_3d_, &shown_right_, &shown_right_mask_})
        im->reset();
    eye_pics_ = {};
    pause_pics_ = {};
    right_pics_.clear();
    right_masks_.clear();
    right_3d_.clear();
    near_img_.reset();
    near_reads_ = {};
#ifdef _WIN32
    sr_.reset();  // after the images of its textures
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    DropSrWeaver();
#endif
    gen_masks_.clear();
    gen_3d_.clear();
    dummy_2d_.reset();
    dummy_3d_.reset();
    dummy_cube_.reset();
    dummy_depth_.reset();
    lut_.reset();
    motion_ = {};
    motion_view_ = {};
    motion_before_.reset();
    dlss_out_ = {};
    dlss_out_right_ = {};
    dlss_raw_ = {};
    dlss_raw_right_ = {};
    dlss_still_depth_.reset();
    dlss_still_motion_.reset();
    fsr_opaque_ = {};
    fsr_reactive_ = {};
    for (auto& f : frames_) {
        f.garbage.clear();
        f.upload.reset();
        for (VkSemaphore a : f.acquired) {
            if (a) vkDestroySemaphore(dev_, a, nullptr);
        }
        f.sets.Destroy(dev_);
        f.fbs.Destroy(dev_);
        if (f.pool) vkDestroyCommandPool(dev_, f.pool, nullptr);
    }
    for (auto* m : {&psos_, &blit_psos_, &warm_.psos}) {
        for (auto& [key, p] : *m) {
            if (p) vkDestroyPipeline(dev_, p, nullptr);
        }
    }
    for (auto& [kept, r] : run_psos_) {
        if (r.pso) vkDestroyPipeline(dev_, r.pso, nullptr);
    }
    SavePipelineCache();
    if (pcache_) vkDestroyPipelineCache(dev_, pcache_, nullptr);
    for (auto& [key, s] : samplers_) vkDestroySampler(dev_, s, nullptr);
    for (VkSampler s : blit_) {
        if (s) vkDestroySampler(dev_, s, nullptr);
    }
    if (field_wrap_) vkDestroySampler(dev_, field_wrap_, nullptr);
    if (room_smp_) vkDestroySampler(dev_, room_smp_, nullptr);
    for (VkSemaphore s : present_sem_) vkDestroySemaphore(dev_, s, nullptr);
    if (query_pool_) vkDestroyQueryPool(dev_, query_pool_, nullptr);
    for (VkQueryPool q : gpu_pool_)
        if (q) vkDestroyQueryPool(dev_, q, nullptr);
    if (timeline_) vkDestroySemaphore(dev_, timeline_, nullptr);
    for (const FenceEntry& e : fences_) vkDestroyFence(dev_, e.fence, nullptr);
    for (VkFence f : fence_free_) vkDestroyFence(dev_, f, nullptr);
    if (ui_pool_) vkDestroyDescriptorPool(dev_, ui_pool_, nullptr);
    if (layout_) vkDestroyPipelineLayout(dev_, layout_, nullptr);
    if (dsl_) vkDestroyDescriptorSetLayout(dev_, dsl_, nullptr);
    for (auto& [key, pass] : render_passes_) vkDestroyRenderPass(dev_, pass, nullptr);
    render_passes_.clear();
    if (swap_) vkDestroySwapchainKHR(dev_, swap_, nullptr);
    if (vma_) vmaDestroyAllocator(vma_);
    if (dev_) vkDestroyDevice(dev_, nullptr);
    if (surface_) vkDestroySurfaceKHR(inst_, surface_, nullptr);
    if (messenger_) vkDestroyDebugUtilsMessengerEXT(inst_, messenger_, nullptr);
    if (inst_) vkDestroyInstance(inst_, nullptr);
    g_vk = {};
}

// XBE_VULKAN_DEBUG: the validation layer, its messages in the log
bool VulkanBackend::CreateInstance() {
    // the library SDL loaded for the window when it names one (macOS: MoltenVK beside the game), else the loader
    if (void* gipa = app::VulkanLoaderProc()) volkInitializeCustom(reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa));
    else if (volkInitialize() != VK_SUCCESS) {
        LOGE("vulkan: no Vulkan loader");
        return false;
    }
    if (volkGetInstanceVersion() < VK_API_VERSION_1_1) {
        LOGE("vulkan: the loader is older than Vulkan 1.1");
        return false;
    }
    const uint32_t loader = volkGetInstanceVersion();
    inst_api_ = loader >= VK_API_VERSION_1_3   ? VK_API_VERSION_1_3
                : loader >= VK_API_VERSION_1_2 ? VK_API_VERSION_1_2
                                               : VK_API_VERSION_1_1;
    // VR theater mode: the XR instance before the Vulkan one; enable2 makes the Vulkan instance through the runtime
    if (xr::Wanted() && !xr::StartInstance()) xr::Stop();
    std::vector<const char*> exts = app::VulkanExtensions();  // the SDL window's surface ones
    bool messages = false;  // VK_EXT_debug_utils listed by the loader
    {
        // the HDR color spaces a surface may list (CreateSwapChain), where the loader has them
        uint32_t n = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> have(n);
        vkEnumerateInstanceExtensionProperties(nullptr, &n, have.data());
        for (const VkExtensionProperties& e : have) {
            if (!std::strcmp(e.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME))
                exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
            // the driver's own errors (MoltenVK's Metal compiler messages behind a pipeline's -3) into the log
            if (!std::strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) messages = true;
        }
    }
    AddDlssInstanceExtensions(exts);
    bool debug = diag::Env("XBE_VULKAN_DEBUG") != nullptr;
    const char* validation = "VK_LAYER_KHRONOS_validation";
    if (debug || messages) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = app::kGame.log;
    ai.pEngineName = "xbe_recomp";
    ai.apiVersion = inst_api_;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = uint32_t(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    ci.enabledLayerCount = debug ? 1 : 0;
    ci.ppEnabledLayerNames = &validation;
    // VR theater mode's instance comes from the runtime (XR_KHR_vulkan_enable2 adds its extensions); without it, the
    // app's own, as ever
    auto makeInstance = [&]() -> VkResult {
        if (xr::Wanted()) {
            if (xr::CreateVulkanInstance(reinterpret_cast<void*>(vkGetInstanceProcAddr), &ci,
                                         reinterpret_cast<void**>(&inst_)))
                return VK_SUCCESS;
            xr::Stop();
        }
        return vkCreateInstance(&ci, nullptr, &inst_);
    };
    VkResult r = makeInstance();
    if (r != VK_SUCCESS && debug) {
        LOGW("vulkan: no validation layer (%d), going on without it", int(r));
        debug = false;
        if (!messages) exts.pop_back();
        ci.enabledExtensionCount = uint32_t(exts.size());
        ci.enabledLayerCount = 0;
        r = makeInstance();
    }
    if (r != VK_SUCCESS) {
        LOGE("vulkan: no instance (%d)", int(r));
        return false;
    }
    volkLoadInstance(inst_);
    if (debug || messages) {
        // without XBE_VULKAN_DEBUG errors only: the driver's own, there being no validation layer
        VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mi.messageSeverity = debug ? VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT
                                   : VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        mi.pfnUserCallback = DebugMessage;
        vkCreateDebugUtilsMessengerEXT(inst_, &mi, nullptr, &messenger_);
        if (debug) LOGI("vulkan: validation on");
    }
    return true;
}

bool VulkanBackend::CreateSurface() {
#ifdef __ANDROID__
    // a headset's screen is the OpenXR runtime's: the app's window has no surface to show (or none yet) and the renderer
    // draws without one
    if (xr::Wanted()) {
        if (!app::VulkanSurface(inst_, &surface_)) {
            surface_ = VK_NULL_HANDLE;
            LOGR("vulkan: no surface for the window, drawing to the headset alone");
        }
        return true;
    }
#endif
    if (!app::VulkanSurface(inst_, &surface_)) {
        LOGE("vulkan: no surface for the window");
        return false;
    }
    return true;
}

bool HasExtension(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (const auto& e : list) {
        if (!std::strcmp(e.extensionName, name)) return true;
    }
    return false;
}

// a Vulkan 1.3 GPU, or a 1.1 one with the extensions for what came later, that presents to the window and has what the renderer needs, a discrete one first
bool VulkanBackend::PickDevice() {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst_, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst_, &n, devs.data());
    int best_score = 0;
    Adapters().clear();
    // VR theater mode: the GPU the runtime composites on, whichever one the renderer would have picked
    VkPhysicalDevice xr_dev = VK_NULL_HANDLE;
    if (xr::Wanted()) {
        xr_dev = static_cast<VkPhysicalDevice>(xr::RuntimeDevice(inst_));
        if (!xr_dev) {
            LOGE("vulkan: the OpenXR runtime's GPU isn't here, VR theater mode is off");
            xr::Stop();
        }
    }
    for (VkPhysicalDevice d : devs) {
        if (xr_dev && d != xr_dev) continue;
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(d, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> exts(en);
        vkEnumerateDeviceExtensionProperties(d, nullptr, &en, exts.data());
        const uint32_t api = std::min(p.apiVersion, inst_api_);
        const bool core13 = api >= VK_API_VERSION_1_3;
        const bool core12 = api >= VK_API_VERSION_1_2;
        auto has = [&](const char* name) { return HasExtension(exts, name); };
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
        // before 1.3: what 1.2 and 1.3 made core, from extensions. Dynamic rendering is not asked for (a driver without
        // it draws with render passes: pass_mode_), and so neither are the two extensions it depends on, render pass 2
        // and depth stencil resolve: the resolve of the samples' depth is the pass's own with dynamic rendering, and
        // draws without it (ResolveDepthPass), multisampling needs no more
        // Extended dynamic state is not asked for either: without it the pipelines hold the state (vulkan_polyfill.h)
        // Nor timeline semaphores: without them a fence of each submission says what the GPU is done with
        const bool tl_ext = core12 || has(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
        // host query reset is not asked for: without it the queries are reset by commands (vulkan_polyfill.h)
        const bool hq_ext = core12 || has(VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
        VkPhysicalDeviceDynamicRenderingFeaturesKHR dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
                                                            has(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) ? &dr : nullptr};
        VkPhysicalDeviceTimelineSemaphoreFeatures tl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
                                                     has(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)
                                                         ? static_cast<void*>(&eds)
                                                         : has(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) ? static_cast<void*>(&dr) : nullptr};
        void* const after_hq = tl_ext ? static_cast<void*>(&tl) : tl.pNext;
        VkPhysicalDeviceHostQueryResetFeatures hq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, after_hq};
        bool eds_ok = core13;  // extended dynamic state, from its extension before 1.3
        bool dr_ok = false;  // dynamic rendering from its extension, with the two it depends on before 1.2
        if (core13) {
            vkGetPhysicalDeviceFeatures2(d, &f);
        } else if (api >= VK_API_VERSION_1_1) {
            f.pNext = hq_ext ? static_cast<void*>(&hq) : after_hq;
            vkGetPhysicalDeviceFeatures2(d, &f);
            f12.timelineSemaphore = tl_ext && tl.timelineSemaphore;
            f12.hostQueryReset = hq_ext && hq.hostQueryReset;
            eds_ok = has(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) && eds.extendedDynamicState;
            dr_ok = has(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) && dr.dynamicRendering &&
                    (core12 || (has(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME) && has(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME)));
            f13.shaderDemoteToHelperInvocation = VK_FALSE;  // SPIR-V 1.3's discard is OpKill
        }
        const char* lacks = nullptr;
        if (api < VK_API_VERSION_1_1) lacks = "Vulkan 1.1";
        else if (!has(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) lacks = "a swap chain";
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, qs.data());
        int family = -1;
        for (uint32_t i = 0; i < qn && family < 0; i++) {
            VkBool32 present = surface_ ? VK_FALSE : VK_TRUE;  // no surface yet: the probe takes any
#ifdef __ANDROID__
            if (surface_ && !xr::Wanted()) vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surface_, &present);
            else present = VK_TRUE;  // the headset's screen is not the window's
#else
            if (surface_) vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surface_, &present);
#endif
            if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) family = int(i);
        }
        if (!lacks && family < 0) lacks = "a queue that draws and presents to the window";
        if (lacks) {
            LOGI("vulkan: %s left out, no %s", p.deviceName, lacks);
            continue;
        }
        Adapters().push_back(p.deviceName);
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
                    : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (app::Get().gpu == p.deviceName) score += 10;  // the one the settings name
        if (score <= best_score) continue;
        best_score = score;
        phys_ = d;
        props_ = p;
        qfam_ = uint32_t(family);
        aniso_ = f.features.samplerAnisotropy;
        non_solid_ = f.features.fillModeNonSolid;
        tess_ = f.features.tessellationShader;
        precise_ = f.features.occlusionQueryPrecise;
        geometry_ = f.features.geometryShader;
        large_points_ = f.features.largePoints;
        portability_ = HasExtension(exts, "VK_KHR_portability_subset");
        push_desc_ = HasExtension(exts, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) && !diag::Env("XBE_NO_PUSH");
        host_query_reset_ = f12.hostQueryReset && !diag::Env("XBE_NO_QUERY_RESET");
        eds_ = eds_ok && !diag::Env("XBE_NO_EXTENDED_DYNAMIC_STATE");
        timeline_ok_ = f12.timelineSemaphore && !diag::Env("XBE_NO_TIMELINE_SEMAPHORES");
        demote_ = f13.shaderDemoteToHelperInvocation;
        bc_ = f.features.textureCompressionBC;
        custom_border_ = HasExtension(exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
        hdr_metadata_ = HasExtension(exts, VK_EXT_HDR_METADATA_EXTENSION_NAME);
        dynamic_rendering_ext_ = dr_ok;
        // XBE_NO_DYNAMIC_RENDERING=1: render passes on any device
        pass_mode_ = (!core13 && !dynamic_rendering_ext_) || diag::Env("XBE_NO_DYNAMIC_RENDERING");
        core13_ = core13;
        dev_api_ = api;
    }
    if (!phys_) {
        LOGE("vulkan: no GPU the renderer can use");
        return false;
    }
#ifdef _WIN32
    // Intel's 7th to 10th generation graphics (Kaby Lake to Comet Lake) crash on boot with a driver older than 31.0.101.2145:
    // igvk64.dll's vkCmdBeginRendering sets a "depth/stencil attachment present" flag for a pass that has one and never
    // clears it, so a later pass with a color attachment alone has the driver read a depth view from an attachment slot
    // nothing filled in, a null pointer (access violation at igvk64.dll+5CFAB2 in 2135). 2145 clears the flag at the start
    // of each call.
    // (Intel packs the version's last two parts into driverVersion: 101 << 14 | 2145)
    {
        const uint32_t id = props_.deviceID, id_hi = id >> 8;
        const bool gen9_5 = id_hi == 0x59 || id_hi == 0x3E || id_hi == 0x9B || (id & 0xFFF0) == 0x87C0;
        const uint32_t kMinDriver = (101u << 14) | 2145u;
        if (props_.vendorID == 0x8086 && gen9_5 && props_.driverVersion < kMinDriver) {
            // the whole version as Windows has it; Vulkan's holds the last two parts, so without it only those are said
            const uint64_t full = app::GpuDriverVersion(props_.vendorID, props_.deviceID);
            std::wstring version;
            if (full) {
                for (int shift = 48; shift >= 0; shift -= 16) {
                    version += std::to_wstring(unsigned((full >> shift) & 0xFFFF));
                    if (shift) version += L'.';
                }
            } else {
                version = L"..." + std::to_wstring(props_.driverVersion >> 14) + L"." + std::to_wstring(props_.driverVersion & 0x3FFF);
            }
            LOGR("vulkan: %s has Intel driver %ls, older than 31.0.101.2145", props_.deviceName, version.c_str());
            wchar_t name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
            for (int i = 0; i < VK_MAX_PHYSICAL_DEVICE_NAME_SIZE; i++) name[i] = wchar_t((unsigned char)props_.deviceName[i]);
            app::Alert(std::wstring(L"Your Intel graphics driver is too old.\n\nGPU: ") + name +
                       L"\nInstalled driver: " + version +
                       L"\nRequired: 31.0.101.2145 or newer"
                       L"\n\nDrivers for Intel HD and UHD Graphics before this version are known to crash the game on start."
                       L"\n\nPlease update your Intel graphics driver.");
            return false;
        }
    }
#endif
    g_spirv_1_6 = core13_;
    g_point_size = !geometry_;
    g_invariant_position = portability_;
    if (g_invariant_position) LOGR("vulkan: vertex positions invariant (MoltenVK: the motion pass's depths equal the draws')");
    if (g_point_size)
        LOGR("vulkan: no geometry shaders: points drawn at their own size%s", large_points_ ? "" : " (one pixel: no large points)");
    // the driver's name: core in 1.2, an extension before
    VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    bool driver_known = dev_api_ >= VK_API_VERSION_1_2;
    if (!driver_known) {
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> exts(en);
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, exts.data());
        driver_known = HasExtension(exts, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
    }
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, driver_known ? &dp : nullptr};
    vkGetPhysicalDeviceProperties2(phys_, &p2);
    LOGR("Vulkan device: %s (%s %s, Vulkan %u.%u.%u%s)", props_.deviceName, dp.driverName, dp.driverInfo,
         VK_API_VERSION_MAJOR(props_.apiVersion), VK_API_VERSION_MINOR(props_.apiVersion),
         VK_API_VERSION_PATCH(props_.apiVersion), core13_ ? "" : ", 1.3's features from extensions");
    // targets' depth: D24S8 like the console where the GPU has it (AMD's don't)
    auto supports = [&](VkFormat f, VkFormatFeatureFlags want) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(phys_, f, &fp);
        return (fp.optimalTilingFeatures & want) == want;
    };
    VkFormatFeatureFlags target = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    depth_fmt_ = supports(VK_FORMAT_D24_UNORM_S8_UINT, target) ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    if (!supports(depth_fmt_, target)) {
        LOGE("vulkan: no depth and stencil format to draw into");
        return false;
    }
    // depth textures sampled with a comparison need a depth format
    VkFormatFeatureFlags shadow = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    shadow_fmt_ = supports(VK_FORMAT_D32_SFLOAT, shadow) ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32_SFLOAT;
    if (depth_fmt_ != VK_FORMAT_D24_UNORM_S8_UINT) LOGI("vulkan: targets' depth is 32 bit float, no D24S8");
    if (!geometry_) LOGR("Vulkan: no geometry shaders, point lists are not drawn");
    if (!bc_) LOGR("Vulkan: no BC textures, DXT ones are decoded on upload");
    return true;
}

bool VulkanBackend::CreateDevice() {
    // the lightmap smoother's queue (LightmapSmoother), at the lowest priority: a family that computes and doesn't
    // draw (the GPU's async compute) else a second queue of the drawing one, else another family that computes, else
    // none and baked shadows aren't smoothed
    const float priorities[3] = {1, 0, 1};
    const float xr_priorities[3] = {1, 1, 1};
    VkDeviceQueueCreateInfo qis[2]{{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}, {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}};
    VkDeviceQueueCreateInfo& qi = qis[0];
    qi.queueFamilyIndex = qfam_;
    qi.queueCount = 1;
    qi.pQueuePriorities = priorities;
    uint32_t queue_infos = 1;
    present_apart_ = false;
    static const float both[2] = {1, 1};
    {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, qs.data());
        lms_.family = -1;
        for (uint32_t i = 0; i < qn && lms_.family < 0; i++)
            if ((qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && qs[i].queueCount)
                lms_.family = int(i);
        if (lms_.family >= 0) {
            qis[1].queueFamilyIndex = uint32_t(lms_.family);
            qis[1].queueCount = 1;
            qis[1].pQueuePriorities = &priorities[1];
            queue_infos = 2;
            lms_.index = 0;
        } else if (qfam_ < qn && qs[qfam_].queueCount >= 2) {
            lms_.family = int(qfam_);
            qi.queueCount = 2;
            lms_.index = 1;
        } else {
            // another family that computes, drawing too: MoltenVK lists four such families of one queue each (its
            // compute-only one only with MVK_CONFIG_SPECIALIZED_QUEUE_FAMILIES), each queue a Metal command queue
            for (uint32_t i = 0; i < qn && lms_.family < 0; i++)
                if (i != qfam_ && (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && qs[i].queueCount) lms_.family = int(i);
            if (lms_.family >= 0) {
                qis[1].queueFamilyIndex = uint32_t(lms_.family);
                qis[1].queueCount = 1;
                qis[1].pQueuePriorities = &priorities[1];
                queue_infos = 2;
                lms_.index = 0;
            }
        }
    }
    {
        const char* e = diag::Env("XBE_PRESENT_QUEUE");
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &qn, qs.data());
        // not where the lightmap smoother has the family's second queue
        if (!(e && *e == '0') && qfam_ < qn && qs[qfam_].queueCount >= 2 && lms_.family != int(qfam_)) {
            qi.queueCount = 2;
            qi.pQueuePriorities = both;
            present_apart_ = true;
        }
        // VR theater mode: a queue of the drawing family for the runtime's session and the presenter thread, after the
        // others, at the drawing queue's priority (the smoother's is the family's second, at the lowest)
        if (xr::Wanted() && qfam_ < qn && qs[qfam_].queueCount > qi.queueCount) {
            xr_queue_index_ = int(qi.queueCount++);
            qi.pQueuePriorities = lms_.family == int(qfam_) ? priorities : xr_priorities;
        }
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border_have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, custom_border_ ? &border_have : nullptr};
    vkGetPhysicalDeviceFeatures2(phys_, &have);
    custom_border_ = custom_border_ && border_have.customBorderColors && border_have.customBorderColorWithoutFormat;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    border.customBorderColors = VK_TRUE;
    border.customBorderColorWithoutFormat = VK_TRUE;
    void* border_next = custom_border_ ? &border : nullptr;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, border_next};
    f13.dynamicRendering = VK_TRUE;
    // glslang writes discard as OpDemoteToHelperInvocation, which a shader may only use with the feature on
    f13.shaderDemoteToHelperInvocation = demote_;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    f12.timelineSemaphore = timeline_ok_;
    f12.hostQueryReset = host_query_reset_;
    // before 1.3, the same from the extensions' own structures
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR, border_next};
    dr.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
                                                        pass_mode_ ? border_next : static_cast<void*>(&dr)};
    eds.extendedDynamicState = VK_TRUE;
    VkPhysicalDeviceTimelineSemaphoreFeatures tl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
                                                 eds_ ? static_cast<void*>(&eds) : eds.pNext};
    tl.timelineSemaphore = VK_TRUE;
    void* const after_hq = timeline_ok_ ? static_cast<void*>(&tl) : tl.pNext;
    VkPhysicalDeviceHostQueryResetFeatures hq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, after_hq};
    hq.hostQueryReset = VK_TRUE;
    VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                core13_ ? static_cast<void*>(&f12) : host_query_reset_ ? static_cast<void*>(&hq) : after_hq};
    f.features.geometryShader = geometry_;
    f.features.largePoints = !geometry_ && large_points_;
    f.features.textureCompressionBC = bc_;
    f.features.samplerAnisotropy = aniso_;
    f.features.fillModeNonSolid = non_solid_;
    f.features.tessellationShader = tess_;
    f.features.occlusionQueryPrecise = precise_;
    std::vector<const char*> exts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (push_desc_) exts.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    // a portability implementation (MoltenVK) must be told the application knows it is one
    if (portability_) exts.push_back("VK_KHR_portability_subset");
    // a pipeline's own shading rate (ProgramShading::coarse): 1.2 for the render pass 2 it needs, without the extension
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    if (dev_api_ >= VK_API_VERSION_1_2) {
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> list(en);
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, list.data());
        if (HasExtension(list, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME)) {
            VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate_have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
            VkPhysicalDeviceFeatures2 h2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &rate_have};
            vkGetPhysicalDeviceFeatures2(phys_, &h2);
            VkPhysicalDeviceFragmentShadingRatePropertiesKHR rp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &rp};
            vkGetPhysicalDeviceProperties2(phys_, &p2);
            shading_rate_ = rate_have.pipelineFragmentShadingRate && rp.maxFragmentSize.width >= 2 &&
                            rp.maxFragmentSize.height >= 2;
            rate_samples_ = rp.maxFragmentShadingRateCoverageSamples;
            // the room's foveation, in VR theater mode alone: a rate image the draw reads
            rate_attach_ = shading_rate_ && xr::Wanted() && rate_have.attachmentFragmentShadingRate &&
                           rp.minFragmentShadingRateAttachmentTexelSize.width <= 32 &&
                           rp.minFragmentShadingRateAttachmentTexelSize.height <= 32;
            rate_max_ = rp.maxFragmentSize;
            rate_texel_ = std::max({16u, rp.minFragmentShadingRateAttachmentTexelSize.width,
                                    rp.minFragmentShadingRateAttachmentTexelSize.height});
            rate_texel_ = std::min({rate_texel_, rp.maxFragmentShadingRateAttachmentTexelSize.width,
                                    rp.maxFragmentShadingRateAttachmentTexelSize.height});
        }
    }
    if (shading_rate_) {
        rate.pipelineFragmentShadingRate = VK_TRUE;
        rate.attachmentFragmentShadingRate = rate_attach_ ? VK_TRUE : VK_FALSE;
        rate.pNext = f.pNext;
        f.pNext = &rate;
        exts.push_back(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
    }
    if (custom_border_) exts.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (hdr_metadata_) exts.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);
#ifdef _WIN32
    {
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> list(en);
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, list.data());
        sr_sharing_ = true;
        for (const char* e : win32::SharingExtensions()) sr_sharing_ = sr_sharing_ && HasExtension(list, e);
        if (sr_sharing_)
            for (const char* e : win32::SharingExtensions()) exts.push_back(e);
    }
#endif
    // ImGui looks its functions up by the extension's names
    if (dynamic_rendering_ext_ && !pass_mode_) {
        exts.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        if (dev_api_ < VK_API_VERSION_1_2) {  // the extensions it depends on, which also resolve the samples' depth
            exts.push_back(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
            exts.push_back(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
        }
    }
    if (!core13_) {
        if (eds_) exts.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
        if (dev_api_ < VK_API_VERSION_1_2) {
            if (timeline_ok_) exts.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
            if (host_query_reset_) exts.push_back(VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
        }
    }
    // present ids and waits, for the FPS counter with vsync (PresentWatch)
    VkPhysicalDevicePresentIdFeaturesKHR pid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    VkPhysicalDevicePresentWaitFeaturesKHR pwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, &pid};
    {
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> list(en);
        vkEnumerateDeviceExtensionProperties(phys_, nullptr, &en, list.data());
        if (HasExtension(list, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
            HasExtension(list, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
            VkPhysicalDevicePresentIdFeaturesKHR id_have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
            VkPhysicalDevicePresentWaitFeaturesKHR wait_have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,
                                                             &id_have};
            VkPhysicalDeviceFeatures2 h2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &wait_have};
            vkGetPhysicalDeviceFeatures2(phys_, &h2);
            // XBE_PRESENT_WAIT=0 leaves them off (the FPS counter and pacing count the pictures queued on time)
            const char* e = diag::Env("XBE_PRESENT_WAIT");
            // and on a portability implementation (MoltenVK), whose waits stand on Metal's own presented handlers
            present_wait_ = id_have.presentId && wait_have.presentWait && !(e && *e == '0') && !portability_;
        }
    }
    if (present_wait_) {
        pid.presentId = VK_TRUE;
        pwait.presentWait = VK_TRUE;
        pid.pNext = f.pNext;
        f.pNext = &pwait;
        exts.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        exts.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    }
    LOGI("vulkan: present waits %s (the FPS counter counts %s)", present_wait_ ? "on" : "unsupported",
         present_wait_ ? "the pictures the display showed" : "the pictures queued on time");
    AddDlssDeviceExtensions(exts);
    VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f};
    ci.queueCreateInfoCount = queue_infos;
    ci.pQueueCreateInfos = qis;
    ci.enabledExtensionCount = uint32_t(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    // VR theater mode's device comes from the runtime too (enable2 adds its extensions and features); when it can't,
    // the monitor's own device is made as ever
    if (xr::Wanted() && !xr::CreateVulkanDevice(reinterpret_cast<void*>(vkGetInstanceProcAddr), phys_, &ci,
                                                reinterpret_cast<void**>(&dev_))) {
        LOGE("vulkan: the OpenXR runtime made no Vulkan device, VR theater mode is off");
        xr::Stop();
    }
    if (!dev_) {
        if (VkResult r = vkCreateDevice(phys_, &ci, nullptr, &dev_); r != VK_SUCCESS) {
            LOGE("vulkan: no device (%d)", int(r));
            return false;
        }
    }
    volkLoadDevice(dev_);
    // a driver may hand out the function without the extension on: the passes that need it (FSR 3's) look for null
    if (!push_desc_) {
        vkCmdPushDescriptorSetKHR = nullptr;
        LOGR("vulkan: no push descriptors on this device, the draws' descriptors are sets made as they are drawn");
    }
    if (!eds_) {  // a call to them would be a bug: the pipelines hold what they set
        vkCmdSetPrimitiveTopology = nullptr;
        vkCmdBindVertexBuffers2 = nullptr;
        vkCmdSetCullMode = nullptr;
        vkCmdSetFrontFace = nullptr;
        vkCmdSetDepthTestEnable = nullptr;
        vkCmdSetDepthWriteEnable = nullptr;
        vkCmdSetDepthCompareOp = nullptr;
        vkCmdSetStencilTestEnable = nullptr;
        vkCmdSetStencilOp = nullptr;
        LOGR("vulkan: no extended dynamic state on this device, the pipelines have culling, depth, stencil and strides");
    }
    if (core13_ && pass_mode_) {  // forced (XBE_NO_DYNAMIC_RENDERING=1): a call to them would be a bug
        vkCmdBeginRendering = nullptr;
        vkCmdEndRendering = nullptr;
        LOGR("vulkan: dynamic rendering is off, the passes are render passes");
    }
    if (!core13_) {
        // the core names the renderer calls, from the extensions' (a device before 1.3 or 1.2 has no core ones)
        if (!pass_mode_) {
            vkCmdBeginRendering = vkCmdBeginRenderingKHR;
            vkCmdEndRendering = vkCmdEndRenderingKHR;
        } else {
            vkCmdBeginRendering = nullptr;
            vkCmdEndRendering = nullptr;
            LOGR("vulkan: no dynamic rendering on this device, the passes are render passes");
        }
        if (eds_) {
            vkCmdSetPrimitiveTopology = vkCmdSetPrimitiveTopologyEXT;
            vkCmdBindVertexBuffers2 = vkCmdBindVertexBuffers2EXT;
            vkCmdSetCullMode = vkCmdSetCullModeEXT;
            vkCmdSetFrontFace = vkCmdSetFrontFaceEXT;
            vkCmdSetDepthTestEnable = vkCmdSetDepthTestEnableEXT;
            vkCmdSetDepthWriteEnable = vkCmdSetDepthWriteEnableEXT;
            vkCmdSetDepthCompareOp = vkCmdSetDepthCompareOpEXT;
            vkCmdSetStencilTestEnable = vkCmdSetStencilTestEnableEXT;
            vkCmdSetStencilOp = vkCmdSetStencilOpEXT;
        }
        if (dev_api_ < VK_API_VERSION_1_2) {
            if (timeline_ok_) {
                vkWaitSemaphores = vkWaitSemaphoresKHR;
                vkSignalSemaphore = vkSignalSemaphoreKHR;
                vkGetSemaphoreCounterValue = vkGetSemaphoreCounterValueKHR;
            }
            vkResetQueryPool = vkResetQueryPoolEXT;
        }
        if ((!vkCmdBeginRendering && !pass_mode_) ||
            (eds_ && (!vkCmdSetPrimitiveTopology || !vkCmdSetCullMode || !vkCmdSetStencilOp)) ||
            (timeline_ok_ && !vkWaitSemaphores) || (host_query_reset_ && !vkResetQueryPool)) {
            LOGE("vulkan: the device's extension functions are missing");
            return false;
        }
    }
    if (!timeline_ok_) {  // a call to them would be a bug: the fences say what the GPU is done with
        vkWaitSemaphores = nullptr;
        vkSignalSemaphore = nullptr;
        vkGetSemaphoreCounterValue = nullptr;
        LOGR("vulkan: no timeline semaphores on this device, a fence of each submission says what the GPU is done with");
    }
    if (!host_query_reset_) {
        // a call to it would be a bug: the feature is off
        vkResetQueryPool = nullptr;
        LOGR("vulkan: no host query reset on this device, the queries are reset by commands");
    }
    vkGetDeviceQueue(dev_, qfam_, 0, &queue_);
    present_queue_ = queue_;
    if (present_apart_) vkGetDeviceQueue(dev_, qfam_, 1, &present_queue_);
    LOGR("vulkan: presents on %s", present_apart_ ? "a queue of their own" : "the drawing queue");
    if (xr_queue_index_ >= 0) vkGetDeviceQueue(dev_, qfam_, uint32_t(xr_queue_index_), &xr_queue_);
    if (lms_.family >= 0) vkGetDeviceQueue(dev_, uint32_t(lms_.family), lms_.index, &lms_.queue);
    if (custom_border_) {
        VkPhysicalDeviceCustomBorderColorPropertiesEXT bp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &bp};
        vkGetPhysicalDeviceProperties2(phys_, &p2);
        custom_border_max_ = bp.maxCustomBorderColorSamplers;
    }
    VmaVulkanFunctions fn{};
    fn.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    fn.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo ai{};
    ai.vulkanApiVersion = core13_ ? VK_API_VERSION_1_3 : dev_api_ >= VK_API_VERSION_1_2 ? VK_API_VERSION_1_2 : VK_API_VERSION_1_1;
    ai.physicalDevice = phys_;
    ai.device = dev_;
    ai.instance = inst_;
    ai.pVulkanFunctions = &fn;
    if (vmaCreateAllocator(&ai, &vma_) != VK_SUCCESS) {
        LOGE("vulkan: no memory allocator");
        return false;
    }
    g_vk = {dev_, vma_};
    {
        const char* e = diag::Env("XBE_DEFER_PRESENT");
        defer_presents_ = portability_ && !(e && *e == '0');
        if (defer_presents_) LOGR("vulkan: pictures submitted once their frame is done on the GPU (MoltenVK drawables)");
    }
    fsr3_ = fsr3::Upscaler::Make(phys_, dev_, vma_);
    g_fsr3_state = fsr3_ ? 1 : 0;
    fg_ = fsr3::FrameGenerator::Make(phys_, dev_, vma_);
    g_fsr3_fg_state = fg_ ? 1 : 0;
    if (!timeline_ok_) return true;
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
    return vkCreateSemaphore(dev_, &si, nullptr, &timeline_) == VK_SUCCESS;
}

// VR theater mode: the XR swapchain the runtime's screen is made of, its images drawn into as the window's would be.
// The picture is two eye pictures side by side (kSideBySideFull), each the eye target's size; the screen's height is
// the setting's, its width 16:9 like the frame.
bool VulkanBackend::CreateXrChain() {
    // Init makes this before the frames and command buffers exist: no Flush (Submit) here, the device is idle
    vkDeviceWaitIdle(dev_);
    DropSwapChain();
    // the game's eye picture: the setting's height at 16:9; the projection layer is at the runtime's recommended eye
    // size, the screen projected into it
    const uint32_t eye_h = std::clamp<uint32_t>(app::Get().vr_height, 360, 2160);
    const uint32_t eye_w = std::max<uint32_t>(uint32_t(float(eye_h) * (16.0f / 9.0f) + 0.5f), 1u);
    uint32_t made_w = 0, made_h = 0, count = 0;
    int color_format = 0, depth_format = 0;
    if (!xr::CreateSwapchain(eye_w, eye_h, made_w, made_h, color_format, depth_format, count)) return false;
    swap_vsync_ = false;
    swap_stereo_ = app::Get().stereo_output;
    // the eye pictures are two side by side at their own width: sbs_full, whatever the setting said
    stereo_out_ = stereo::Output::kSideBySideFull;
    // the game's interpolated pictures a frame: 2 at frame_rate 120, each drawn for both eyes and submitted as its own
    // XR frame (the headset's 120 Hz paces them, the game's ticks stay 60)
    swap_gen_ = std::clamp<uint32_t>(app::Get().frame_generation, 1, kMaxGen);
    interp_pics_ = swap_gen_;
    swap_hdr_want_ = swap_hdr_ = false;
    // the runtime's layer image may be sRGB, which encodes on write; the pictures composed for it are drawn encoded
    // already, in the UNORM of the same channels, and the screen pass decodes them as it writes
    xr_color_fmt_ = VkFormat(color_format);
    swap_fmt_ = UnormOf(xr_color_fmt_);
    xr_depth_fmt_ = VkFormat(depth_format);
    xr_render_w_ = made_w;
    xr_render_h_ = made_h;
    bb_w_ = eye_w * 2;
    bb_h_ = eye_h;
    view_w_ = eye_w;
    view_h_ = eye_h;
    minimised_ = false;
    swap_stale_ = false;
    for (ImageRef* im : {&hdr_frame_, &hdr_ui_})
        if (*im) Retire(std::exchange(*im, nullptr));
    hdr_meta_sent_ = 0;
    SetUiFormat();
    // the projection layer's images: a view of each layer of the color and depth arrays, an eye's each
    VkImageAspectFlags depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (xr_depth_fmt_ != VK_FORMAT_UNDEFINED && HasStencil(xr_depth_fmt_))
        depth_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    for (int eye = 0; eye < 2; eye++) {
        xr_color_[eye].clear();
        xr_depth_[eye].clear();
        for (uint32_t i = 0; i < count; i++) {
            auto make = [&](void* image, VkFormat fmt, VkImageAspectFlags aspect) -> ImageRef {
                if (!image) return nullptr;
                auto im = std::make_shared<Image>();
                im->image = static_cast<VkImage>(image);
                im->format = fmt;
                im->w = xr_render_w_;
                im->h = xr_render_h_;
                im->aspect = aspect;
                im->layers = 1;
                im->base_layer = uint32_t(eye);
                VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                vi.image = im->image;
                vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                vi.format = fmt;
                vi.subresourceRange = {aspect, 0, 1, uint32_t(eye), 1};
                if (vkCreateImageView(dev_, &vi, nullptr, &im->view) != VK_SUCCESS) return nullptr;
                return im;
            };
            if (ImageRef c = make(xr::SwapchainImage(i), xr_color_fmt_, VK_IMAGE_ASPECT_COLOR_BIT))
                xr_color_[eye].push_back(std::move(c));
            if (xr_depth_fmt_ != VK_FORMAT_UNDEFINED) {
                if (ImageRef d = make(xr::DepthSwapchainImage(i), xr_depth_fmt_, depth_aspect))
                    xr_depth_[eye].push_back(std::move(d));
            }
        }
        if (xr_color_[eye].size() != count ||
            (xr_depth_fmt_ != VK_FORMAT_UNDEFINED && xr_depth_[eye].size() != count)) {
            LOGE("vulkan: the XR screen's %s images could not be viewed", eye ? "right eye's" : "left eye's");
            DropSwapChain();
            xr::Stop();
            return false;
        }
    }
    LOGI("vulkan: XR screen %ux%u, %u images (color %d, depth %d), an eye %ux%u, %u pictures a frame", xr_render_w_,
         xr_render_h_, count, int(swap_fmt_), int(xr_depth_fmt_), view_w_, view_h_, swap_gen_);
    return true;
}

// the swap chain at the window's size, or none while it has no size; the old one is idle
bool VulkanBackend::CreateSwapChain() {
    if (xr::Wanted()) {
        if (CreateXrChain()) return true;
        LOGE("vulkan: no XR screen swapchain, the window's");
        xr::Stop();
        if (!surface_) return false;  // a headset without a window's surface (CreateSurface)
    }
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys_, surface_, &caps) != VK_SUCCESS) {
        LOGE("vulkan: the surface's capabilities can't be read");
        return false;
    }
    VkExtent2D ext = caps.currentExtent.width == UINT32_MAX ? WindowExtent() : caps.currentExtent;
    swap_vsync_ = app::Vsync(app::Get());
    swap_mailbox_ = app::Get().vsync_mailbox;
    swap_stereo_ = app::Get().stereo_output;
    stereo_out_ = stereo::Wanted();
    swap_gen_ = std::clamp<uint32_t>(app::Get().frame_generation, 1, kMaxGen);
    interp_pics_ = swap_gen_;  // the setting's count again, adaptive interpolation stepping down from there
    pace_window_.clear();
    interp_over_ = interp_under_ = interp_settle_ = interp_hold_ = interp_test_ = interp_down_hold_ = 0;
    interp_since_up_ = ~0u;
    swap_stale_ = false;
    minimised_ = !ext.width || !ext.height;
    if (minimised_) return true;
#ifdef _WIN32
    if (stereo_out_ == stereo::Output::kLeiaSr && CreateSrChain(ext)) return true;
    if (sr_) DropSwapChain();  // its swap chain off the window before another is made for it
    constexpr bool weaving = false;
#elif defined(__linux__) && !defined(__ANDROID__)
    // the weaver beside an ordinary swap chain, made while the device is idle (it waits for the queue)
    if (stereo_out_ != stereo::Output::kLeiaSr) DropSrWeaver();
    const bool weaving = stereo_out_ == stereo::Output::kLeiaSr && StartSrWeaver();
#else
    constexpr bool weaving = false;
#endif
    if (stereo_out_ == stereo::Output::kLeiaSr && !weaving) {  // the runtime isn't there: one picture, the menu says why
        stereo_out_ = stereo::Output::kOff;
        stereo::g_sr_state = 3;
    }
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &n, formats.data());
    if (formats.empty()) {
        LOGE("vulkan: the surface offers no formats");
        return false;
    }
    VkSurfaceFormatKHR fmt = formats[0];
    for (VkFormat want : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
        auto it = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) {
            return f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        });
        if (it != formats.end()) {
            fmt = *it;
            break;
        }
    }
    // HDR10: 10 bit PQ in Rec.2020, which DrawFrame encodes to (kHdrGlsl) when the setting is on
    // the same format each time, whichever order the surface lists them in: the list's order follows the compositor's
    // format feedback (a scanout plane's preference arrives after the first frames), and a swap chain made again in
    // the other format makes the compositor take the window off the plane and put it back
    auto hdr = formats.end();
    for (VkFormat want : {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32}) {
        hdr = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) {
            return f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && f.format == want;
        });
        if (hdr != formats.end()) break;
    }
    // Android: linear extended sRGB in half floats, 1.0 the system's SDR white, which follows the brightness slider and
    // leaves the highlights' headroom to the system, in place of PQ's absolute nits through its own tone mapping
    // (XBE_HDR_PQ=1 keeps PQ)
    swap_scrgb_ = false;
#ifdef __ANDROID__
    if (!diag::Env("XBE_HDR_PQ")) {
        auto sc = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) {
            return f.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && f.format == VK_FORMAT_R16G16B16A16_SFLOAT;
        });
        if (sc != formats.end()) {
            hdr = sc;
            swap_scrgb_ = true;
        }
    }
#endif
    SetHdrAvailable(hdr != formats.end());
    swap_hdr_want_ = app::Get().hdr;
    swap_hdr_ = swap_hdr_want_ && hdr != formats.end();
    if (!swap_hdr_) swap_scrgb_ = false;
#if defined(__linux__) && !defined(__ANDROID__)
    if (srw_) swap_hdr_ = false, swap_scrgb_ = false;  // the weaver takes 8 bit pictures, as on Windows
#endif
    if (swap_hdr_) app::ReadDisplayHdr();  // an auto HDR compositor may have turned the display's HDR on for it
    if (swap_hdr_) fmt = *hdr;
    if (swap_hdr_want_ && !swap_hdr_) LOG_FIRST(1, "vulkan: HDR is on but the surface offers no HDR10 format, SDR");
    LOGI("vulkan: %s swap chain (format %d, %ux%u, %s)", swap_scrgb_ ? "HDR scRGB" : swap_hdr_ ? "HDR10" : "SDR", int(fmt.format), ext.width,
         ext.height, swap_why_);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys_, surface_, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys_, surface_, &n, modes.data());
    auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    // without vsync the frame tears in as soon as it is done, as D3D12's tearing does
    if (!swap_vsync_) mode = has(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                             : has(VK_PRESENT_MODE_MAILBOX_KHR) ? VK_PRESENT_MODE_MAILBOX_KHR : mode;
    g_mailbox_offered = has(VK_PRESENT_MODE_MAILBOX_KHR);
    if (swap_vsync_ && swap_mailbox_ && has(VK_PRESENT_MODE_MAILBOX_KHR)) mode = VK_PRESENT_MODE_MAILBOX_KHR;
    {
        auto name = [](VkPresentModeKHR m) {
            return m == VK_PRESENT_MODE_IMMEDIATE_KHR      ? "immediate"
                   : m == VK_PRESENT_MODE_MAILBOX_KHR      ? "mailbox"
                   : m == VK_PRESENT_MODE_FIFO_KHR         ? "fifo"
                   : m == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "fifo relaxed"
                                                           : "other";
        };
        std::string offered;
        for (VkPresentModeKHR m : modes) offered += std::string(offered.empty() ? "" : ", ") + name(m);
        LOGR("vulkan: present mode %s (V-Sync %s; the surface offers %s)", name(mode), swap_vsync_ ? "on" : "off",
             offered.c_str());
    }
    // a frame's pictures past the first are held acquired while the next is drawn: an image more for each. And the
    // next frame acquires all of its own at its Present while the last ones before are still held, queued or on screen
    // (the compositor gives one back once the one after it was shown): without room for a whole frame's more, the
    // last acquire waited for the frame before's last picture to be shown, two thirds of a frame and a refresh on, and
    // that held three pictures a frame a little under the refresh rate, with or without VRR
    uint32_t count = std::max<uint32_t>(caps.minImageCount, kFrames) + 2 * (swap_gen_ - 1);
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
    LOGI("vulkan: swap chain of %u images (the surface's least %u, most %u) for %u pictures a frame", count,
         caps.minImageCount, caps.maxImageCount, swap_gen_);
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = count;
    ci.imageFormat = fmt.format;
    ci.imageColorSpace = fmt.colorSpace;
    ci.imageExtent = {std::clamp(ext.width, caps.minImageExtent.width, caps.maxImageExtent.width),
                      std::clamp(ext.height, caps.minImageExtent.height, caps.maxImageExtent.height)};
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
#ifdef __ANDROID__
    // the picture is drawn upright for the landscape window, and the compositor turns it to the panel, which phones
    // mount in portrait (currentTransform would ask the renderer to turn it itself)
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#endif
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ci.compositeAlpha)) {
        ci.compositeAlpha = VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    }
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = swap_;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    if (VkResult r = vkCreateSwapchainKHR(dev_, &ci, nullptr, &sc); r != VK_SUCCESS) {
        LOGE("vulkan: no swap chain (%d)", int(r));
        return false;
    }
    DropSwapChain();
    swap_ = sc;
    if (present_wait_) WatchSwap(sc);
    swap_fmt_ = fmt.format;
    bb_w_ = ci.imageExtent.width;
    bb_h_ = ci.imageExtent.height;
    view_w_ = std::max(uint32_t(float(bb_w_) * stereo::EyeShareX(stereo_out_)), 1u);
    view_h_ = std::max(uint32_t(float(bb_h_) * stereo::EyeShareY(stereo_out_)), 1u);
    for (ImageRef* im : {&hdr_frame_, &hdr_ui_})
        if (*im) Retire(std::exchange(*im, nullptr));
    hdr_meta_sent_ = 0;
    if (swap_hdr_) {
        for (ImageRef* im : {&hdr_frame_, &hdr_ui_})
            *im = NewImage({.fmt = kBgra, .w = view_w_, .h = view_h_,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!hdr_frame_ || !hdr_ui_) swap_hdr_ = false;
    }
    SetUiFormat();
    vkGetSwapchainImagesKHR(dev_, swap_, &n, nullptr);
    std::vector<VkImage> images(n);
    vkGetSwapchainImagesKHR(dev_, swap_, &n, images.data());
    for (VkImage image : images) {
        auto im = std::make_shared<Image>();
        im->image = image;
        im->format = swap_fmt_;
        im->w = bb_w_;
        im->h = bb_h_;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = swap_fmt_;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(dev_, &vi, nullptr, &im->view);
        bb_.push_back(std::move(im));
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore s = VK_NULL_HANDLE;
        vkCreateSemaphore(dev_, &si, nullptr, &s);
        present_sem_.push_back(s);
    }
#if defined(__linux__) && !defined(__ANDROID__)
    if (srw_) SrFramebuffers();
#endif
    return true;
}

// the swap chain gone, whichever it is, the device idle
void VulkanBackend::DropSwapChain() {
#if defined(__linux__) && !defined(__ANDROID__)
    DropSrFramebuffers();  // before the images' views they hold
#endif
    StopXrPresenter();  // its thread's pictures are views of the images this drops
    ReleaseXrFrameGen();

    bb_.clear();
    for (auto& eye : xr_color_) eye.clear();
    for (auto& eye : xr_depth_) eye.clear();
    xr_sbs_color_.reset();
    xr_sbs_prev_.reset();
    xr_sbs_depth_.reset();
    xr_sbs_motion_.reset();
    for (auto& out : xr_sbs_outs_) out.reset();
    xr_fg_reset_ = true;
    for (VkSemaphore s : present_sem_)
        if (s) vkDestroySemaphore(dev_, s, nullptr);
    present_sem_.clear();
    WatchSwap(VK_NULL_HANDLE);  // the watch off it before it goes
    if (swap_) vkDestroySwapchainKHR(dev_, swap_, nullptr);
    swap_ = VK_NULL_HANDLE;
#ifdef _WIN32
    sr_.reset();
#endif
}

void VulkanBackend::SetUiFormat() {
    // the overlay draws where the frame is drawn: the 8 bit picture HDR encodes from, else the swap chain image
    if (VkFormat ui = swap_hdr_ ? kBgra : swap_fmt_; ui != ui_fmt_) {
        ui_fmt_ = ui;
        if (ui_) {
            ImGui_ImplVulkan_PipelineInfo pi{};
            pi.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
            pi.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            pi.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
            pi.PipelineRenderingCreateInfo.pColorAttachmentFormats = &ui_fmt_;
            ImGui_ImplVulkan_CreateMainPipeline(&pi);
        }
    }
}

#if defined(__linux__) && !defined(__ANDROID__)
// LeiaSR's weaver for the window (gpu/sr_present.h), made once while the setting stays on and kept across swap chains;
// false when the runtime or the device can't, why in the log, and not asked again until the setting is turned off
namespace {
// what XBE_SR_FAKE puts in the runtime's place: always a display, and the weave a callback of the renderer's own
class FakeWeaver final : public LeiaWeaver {
public:
    explicit FakeWeaver(std::function<bool(uint64_t)> weave) : weave_(std::move(weave)) {}
    bool Display() override { return true; }
    bool Weave(void*, uint64_t, int32_t, int32_t, int32_t, uint64_t framebuffer, int32_t, int32_t, int32_t) override {
        return weave_(framebuffer);
    }

private:
    std::function<bool(uint64_t)> weave_;
};
}  // namespace

bool VulkanBackend::StartSrWeaver() {
    if (srw_) return true;
    if (srw_failed_) return false;
    if (diag::Env("XBE_SR_FAKE")) {
        srw_ = std::make_unique<FakeWeaver>([this](uint64_t fb) { return FakeWeave(fb); });
        LOGR("leiasr: XBE_SR_FAKE: the renderer's own stand-in weaves, no runtime is used");
        return true;
    }
    srw_failed_ = true;
    bool wayland = false;
    const uint64_t window = app::LinuxWindow(&wayland);
    // its own pool on the renderer's queue family: it records its uploads in it, on this thread
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = qfam_;
    if (!srw_pool_ && vkCreateCommandPool(dev_, &pi, nullptr, &srw_pool_) != VK_SUCCESS) {
        srw_pool_ = VK_NULL_HANDLE;
        LOGR("vulkan: no command pool for LeiaSR's weaver");
        return false;
    }
    srw_ = LeiaWeaver::Make(dev_, phys_, queue_, reinterpret_cast<void*>(srw_pool_), window, wayland);
    if (!srw_) {
        vkDestroyCommandPool(dev_, srw_pool_, nullptr);
        srw_pool_ = VK_NULL_HANDLE;
        return false;
    }
    srw_failed_ = false;
    LOGR("vulkan: LeiaSR output (%s window)", wayland ? "Wayland" : "X11");
    return true;
}

// a framebuffer of each swap chain image for the weaver to draw into, through a pass of one color attachment of the
// swap chain's format: compatible with the weaver's own pass, as its header asks
void VulkanBackend::SrFramebuffers() {
    DropSrFramebuffers();
    if (srw_pass_ && srw_pass_fmt_ != swap_fmt_) {
        vkDestroyRenderPass(dev_, srw_pass_, nullptr);
        srw_pass_ = VK_NULL_HANDLE;
    }
    if (!srw_pass_) {
        VkAttachmentDescription a{};
        a.format = swap_fmt_;
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pixel woven
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo ri{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        ri.attachmentCount = 1;
        ri.pAttachments = &a;
        ri.subpassCount = 1;
        ri.pSubpasses = &sub;
        if (vkCreateRenderPass(dev_, &ri, nullptr, &srw_pass_) != VK_SUCCESS) {
            srw_pass_ = VK_NULL_HANDLE;
            LOGR("vulkan: no render pass for LeiaSR's weaver: the picture is shown flat");
            return;
        }
        srw_pass_fmt_ = swap_fmt_;
    }
    for (const ImageRef& im : bb_) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = srw_pass_;
        fi.attachmentCount = 1;
        fi.pAttachments = &im->view;
        fi.width = im->w;
        fi.height = im->h;
        fi.layers = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (vkCreateFramebuffer(dev_, &fi, nullptr, &fb) != VK_SUCCESS) fb = VK_NULL_HANDLE;
        srw_fbs_.push_back(fb);
    }
}

// the device idle
void VulkanBackend::DropSrFramebuffers() {
    for (VkFramebuffer fb : srw_fbs_)
        if (fb) vkDestroyFramebuffer(dev_, fb, nullptr);
    srw_fbs_.clear();
}

// the weaver and what is its gone, the device idle; the next time the setting is on it is tried again
void VulkanBackend::DropSrWeaver() {
    srw_failed_ = false;
    DropSrFramebuffers();
    srw_in_.reset();
    srw_.reset();
    if (srw_pass_) vkDestroyRenderPass(dev_, srw_pass_, nullptr);
    srw_pass_ = VK_NULL_HANDLE;
    srw_pass_fmt_ = VK_FORMAT_UNDEFINED;
    if (srw_pool_) vkDestroyCommandPool(dev_, srw_pool_, nullptr);
    srw_pool_ = VK_NULL_HANDLE;
}

// the fake weave into the image the framebuffer was made of (SrFramebuffers), from srw_in_: the one the weaver would
// have been given. False where either isn't there, as a weaver that refused
bool VulkanBackend::FakeWeave(uint64_t framebuffer) {
    const auto it = std::find(srw_fbs_.begin(), srw_fbs_.end(), reinterpret_cast<VkFramebuffer>(uintptr_t(framebuffer)));
    if (it == srw_fbs_.end() || !srw_in_) return false;
    const size_t bi = size_t(it - srw_fbs_.begin());
    if (bi >= bb_.size()) return false;
    Image& bb = *bb_[bi];
    static const int mode = [] {
        const int m = std::atoi(diag::Env("XBE_SR_FAKE"));
        return m == 2 ? 2 : 1;
    }();
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    static constexpr float kLeft[4] = {0, 0, 0.5f, 1}, kRight[4] = {0.5f, 0, 0.5f, 1};
    BeginClearedRendering(bb, kBlack);
    SetViewport(0, 0, float(bb.w), float(bb.h));
    SetScissor(0, 0, int32_t(bb.w), int32_t(bb.h));
    MixEyes(bb, srw_in_->view, srw_in_->view, kLeft, kRight, mode);
    return true;
}

// the picture of both eyes (in, side by side) woven into swap chain image bi for the 3D display, left ready to show;
// with no 3D display answering the runtime, the left eye alone over the whole image, flat, as on Windows
void VulkanBackend::WeaveSr(Image& in, Image& bb, uint32_t bi) {
    const bool display = srw_->Display();
    const int state = display ? 1 : 2;
    if (stereo::g_sr_state.exchange(state) != state)
        LOGR("leiasr: %s", display ? "weaving for the 3D display" : "no 3D display answers the runtime, the picture is shown flat");
    if (display && bi < srw_fbs_.size() && srw_fbs_[bi]) {
        Transition(in, kRead);
        Transition(bb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const bool woven = srw_->Weave(cmd_, uint64_t(reinterpret_cast<uintptr_t>(in.view)), int32_t(in.w), int32_t(in.h),
                                       int32_t(in.format), uint64_t(reinterpret_cast<uintptr_t>(srw_fbs_[bi])),
                                       int32_t(bb.w), int32_t(bb.h), int32_t(bb.format));
        ForgetDrawCmd();  // its pipeline, descriptors, viewport and scissor were its own
        if (woven) {
            Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);  // its pass left it as it found it
            return;
        }
    }
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    BeginClearedRendering(bb, kBlack);
    SetViewport(0, 0, float(bb.w), float(bb.h));
    SetScissor(0, 0, int32_t(bb.w), int32_t(bb.h));
    const float uv[4] = {0, 0, 1, 1};
    Blit(eye_pics_[0]->view, uv, {.rtv = bb.format});
    Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}
#endif

#ifdef _WIN32
// LeiaSR's in place of a swap chain (gpu/sr_present.h): as many of its shared textures as a swap chain would have
// images, an eye's picture the window's size in each half. False when the runtime or the device can't
bool VulkanBackend::CreateSrChain(VkExtent2D ext) {
    if (!sr_sharing_) {
        LOGR("vulkan: LeiaSR needs shared textures, which this GPU's driver has none of");
        return false;
    }
    DropSwapChain();
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vkGetPhysicalDeviceProperties2(phys_, &p2);
    const uint32_t count = kFrames + 1 + 2 * (swap_gen_ - 1);
    if (id.deviceLUIDValid) sr_ = SrPresenter::Make(app::NativeWindow(), id.deviceLUID, ext.width, ext.height, count);
    if (!sr_) return false;
    for (uint32_t i = 0; i < count; i++) {
        auto im = std::make_shared<Image>();
        im->format = VK_FORMAT_R8G8B8A8_UNORM;
        im->w = 2 * ext.width;
        im->h = ext.height;
        if (!win32::ImportTexture(phys_, dev_, sr_->Image(i), im->w, im->h, im->image, im->memory)) {
            DropSwapChain();
            return false;
        }
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im->image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = im->format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(dev_, &vi, nullptr, &im->view);
        bb_.push_back(std::move(im));
    }
    present_sem_.assign(count, VK_NULL_HANDLE);  // the textures' keyed mutexes do their work
    sr_next_ = 0;
    sr_turn_ = -1;
    swap_fmt_ = VK_FORMAT_R8G8B8A8_UNORM;
    swap_hdr_ = false;  // the weaver takes 8 bit pictures
    swap_hdr_want_ = app::Get().hdr;
    g_mailbox_offered = false;  // its Present shows every picture in turn (V-Sync on): no mode for the menu to offer
    bb_w_ = view_w_ = ext.width;
    bb_h_ = view_h_ = ext.height;
    for (ImageRef* im : {&hdr_frame_, &hdr_ui_})
        if (*im) Retire(std::exchange(*im, nullptr));
    SetUiFormat();
    LOGR("vulkan: LeiaSR output (%ux%u, %u images, %s)", ext.width, ext.height, count, swap_why_);
    return true;
}
#endif

// one push descriptor set for every pipeline: b0 b1, t0 to t5, s0 to s5
bool VulkanBackend::CreateLayout() {
    VkDescriptorSetLayoutBinding b[kLayoutBindings] = {};
    for (uint32_t i = 0; i < kLayoutBindings; i++) {
        b[i].binding = i;
        b[i].descriptorType = i < kBindTex       ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                              : i < kBindSampler ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                              : i < kBindings    ? VK_DESCRIPTOR_TYPE_SAMPLER
                                                 : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = i < kBindings ? VK_SHADER_STAGE_ALL_GRAPHICS : VK_SHADER_STAGE_VERTEX_BIT;
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if (push_desc_) li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = kLayoutBindings;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev_, &li, nullptr, &dsl_) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &dsl_;
    return vkCreatePipelineLayout(dev_, &pl, nullptr, &layout_) == VK_SUCCESS;
}

constexpr VkBufferUsageFlags kUploadUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

bool VulkanBackend::CreateFrames() {
    for (auto& f : frames_) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = qfam_;
        if (vkCreateCommandPool(dev_, &pi, nullptr, &f.pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = f.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1 + kMaxGen;
        VkCommandBuffer cbs[1 + kMaxGen];
        if (vkAllocateCommandBuffers(dev_, &ai, cbs) != VK_SUCCESS) return false;
        f.cmd = cbs[0];
        std::copy(cbs + 1, cbs + 1 + kMaxGen, f.present);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (VkSemaphore& a : f.acquired) {
            if (vkCreateSemaphore(dev_, &si, nullptr, &a) != VK_SUCCESS) return false;
        }
        f.upload = NewBuffer(kUploadSize, kUploadUsage, false);
        if (!f.upload) return false;
    }
    return true;
}

// 1 x 1 images of each kind a stage declares, cleared, for stages with nothing bound
bool VulkanBackend::CreateDummies() {
    ImageSpec sp;
    dummy_2d_ = NewImage(sp);
    sp.type = VK_IMAGE_VIEW_TYPE_3D;
    dummy_3d_ = NewImage(sp);
    sp.type = VK_IMAGE_VIEW_TYPE_CUBE;
    sp.layers = 6;
    dummy_cube_ = NewImage(sp);
    ImageSpec ds;
    ds.fmt = depth_fmt_;
    ds.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    dummy_depth_ = NewImage(ds);
    for (ImageRef* im : {&dummy_2d_, &dummy_3d_, &dummy_cube_, &dummy_depth_}) {
        if (!*im) return false;
        ClearWhole(**im);
        Transition(**im, kRead);
    }
    return true;
}

// gamma ramp as a 256 x 1 lookup
bool VulkanBackend::CreateGammaLut() {
    ImageSpec sp;
    sp.w = 256;
    lut_ = NewImage(sp);
    if (!lut_) return false;
    ClearWhole(*lut_);
    Transition(*lut_, kRead);
    return true;
}

// four clamp samplers: linear at s0, point at s1 to s3
void VulkanBackend::CreateBlitSamplers() {
    SamplerDesc sd;
    sd.u = sd.v = sd.w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sd.max_lod = VK_LOD_CLAMP_NONE;
    for (int i = 0; i < 4; i++) {
        sd.min = sd.mag = i == 0 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sd.mip = i == 0 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        blit_[i] = MakeSampler(sd);
    }
    sd.min = sd.mag = VK_FILTER_LINEAR;
    sd.mip = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sd.u = sd.v = sd.w = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    wrap_3d_ = MakeSampler(sd);
    sd.v = sd.w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sd.u = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sd.aniso = 8;  // a polar field's texels are long and thin near its middle
    field_wrap_ = MakeSampler(sd);
}

bool VulkanBackend::InitUi() {
    // ImGui's backend (1.92 on) binds a texture and its sampler as two sets, a sampled image and a sampler: a pool
    // without those types fails the allocation on a strict driver (MoltenVK), which lost the overlay and with it the
    // frame's picture; other drivers let it pass
    const VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16},
                                       {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16},
                                       {VK_DESCRIPTOR_TYPE_SAMPLER, 16}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pi.maxSets = 32;
    pi.poolSizeCount = uint32_t(std::size(ps));
    pi.pPoolSizes = ps;
    if (vkCreateDescriptorPool(dev_, &pi, nullptr, &ui_pool_) != VK_SUCCESS) return false;
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = core13_ ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1;  // before 1.3 it takes the KHR dynamic rendering
    ii.Instance = inst_;
    ii.PhysicalDevice = phys_;
    ii.Device = dev_;
    ii.QueueFamily = qfam_;
    ii.Queue = queue_;
    ii.DescriptorPool = ui_pool_;
    ii.MinImageCount = 2;
    // its vertex buffers go round per draw: one per picture, kMaxGen a frame with frame generation, kFrames in flight,
    // and each picture twice in stereoscopic 3D
    ii.ImageCount = std::max<uint32_t>(uint32_t(bb_.size()), 2 * kFrames * kMaxGen + 1);
    ii.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    if (pass_mode_) {
        // its pipeline is made for a render pass the overlay's passes are compatible with: one color, no depth
        ii.UseDynamicRendering = false;
        ii.PipelineInfoMain.RenderPass = CompatPass(&ui_fmt_, 1, VK_FORMAT_UNDEFINED, 1);
        ii.PipelineInfoMain.Subpass = 0;
    } else {
        ii.UseDynamicRendering = true;
        ii.PipelineInfoMain.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ii.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
        ii.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &ui_fmt_;
    }
    ui_ = ImGui_ImplVulkan_Init(&ii);
    if (!ui_) LOGE("vulkan: the overlay could not start");
    return ui_;
}

void VulkanBackend::LoadSettings() {
    UpdateUpscaler();
    const app::Scale upscaled = UpscaleScale();
    scale_ = upscaled.x > 0 ? upscaled : app::RenderScale(guest_w_, guest_h_);
    aside_ = AsideScale(scale_);
    msaa_ = WantSamples();
}

ImageRef VulkanBackend::NewImage(const ImageSpec& s) {
    auto im = std::make_shared<Image>();
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = s.type == VK_IMAGE_VIEW_TYPE_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = s.type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = s.fmt;
    ci.extent = {s.w, s.h, s.d};
    ci.mipLevels = s.levels;
    ci.arrayLayers = s.layers;
    ci.samples = s.samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = s.usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(vma_, &ci, &ai, &im->image, &im->alloc, nullptr) != VK_SUCCESS) {
        LOG_FIRST(8, "vulkan: no memory for a %ux%u image of format %d", s.w, s.h, int(s.fmt));
        return nullptr;
    }
    im->format = s.fmt;
    im->w = s.w;
    im->h = s.h;
    im->d = s.d;
    im->layers = s.layers;
    im->samples = s.samples;
    bool depth = IsDepth(s.fmt);
    bool stencil = HasStencil(s.fmt);
    im->aspect = depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                       : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im->image;
    vi.viewType = s.type;
    vi.format = s.fmt;
    vi.subresourceRange = {im->aspect, 0, s.levels, 0, s.layers};
    vkCreateImageView(dev_, &vi, nullptr, &im->view);
    // a shader samples one aspect of a depth and stencil image at a time
    if (stencil && (s.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCreateImageView(dev_, &vi, nullptr, &im->depth_view);
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        vkCreateImageView(dev_, &vi, nullptr, &im->stencil_view);
    }
    return im;
}

// mapped host memory: the GPU reads it where the frame's upload ring is, readback writes it back
BufferRef VulkanBackend::NewBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback) {
    auto b = std::make_shared<Buffer>();
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    ai.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                            : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    if (!readback) ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vma_, &ci, &ai, &b->buf, &b->alloc, &info) != VK_SUCCESS) {
        LOG_FIRST(8, "vulkan: no memory for a %llu byte buffer", (unsigned long long)size);
        return nullptr;
    }
    b->map = static_cast<uint8_t*>(info.pMappedData);
    b->size = size;
    return b;
}

void VulkanBackend::BeginCommands(VkCommandBuffer cmd) {
    cmd_ = cmd;
    ForgetDrawCmd();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_, &bi);
}

// a new command buffer's state: nothing bound, the dynamic states a pipeline may read set
void VulkanBackend::Begin() {
    // a new command buffer: the ring may have started over
    last_vc_ok_ = last_dc_ok_ = false;
    ring_gen_++;
    ForgetDrawCmd();
    float zero[4] = {};
    vkCmdSetBlendConstants(cmd_, zero);
    vkCmdSetStencilReference(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    bound_rt_ = bound_ds_ = nullptr;
    desired_ = active_ = {};
    rendering_ = false;
}

void VulkanBackend::Submit(bool wait, VkSemaphore wait_sem, VkSemaphore signal_sem) {
    EndRendering();
    GpuStamp(false);
    vkEndCommandBuffer(cmd_);
    if (!submitting_held_) SubmitHeld();  // the pictures held back go first, in queue order
    const uint64_t value = SubmitCmd(cmd_, wait_sem, signal_sem);
    Frame& f = CurrentFrame();
    f.fence = value;
    if (wait) {
        WaitTimeline(value);
        vkResetCommandPool(dev_, f.pool, 0);
        if (!push_desc_) f.sets.Reset(dev_);
        f.fbs.Destroy(dev_);
        f.garbage.clear();
        f.used = 0;
        kept_runs_.clear();  // their geometry was in the ring
        kept_draws_.clear();
        BeginCommands(f.cmd);
        Begin();
        GpuStamp(true);
        RecordQueryResets();
    }
}

uint64_t VulkanBackend::SubmitCmd(VkCommandBuffer cmd, VkSemaphore wait_sem, VkSemaphore signal_sem, bool timeline) {
    uint64_t value = timeline ? ++fence_value_ : 0;
    VkSemaphore signals[2] = {timeline_, signal_sem};
    uint64_t values[2] = {value, 0};
    uint64_t wait_value = 0;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    ts.waitSemaphoreValueCount = wait_sem ? 1 : 0;
    ts.pWaitSemaphoreValues = &wait_value;
    ts.signalSemaphoreValueCount = signal_sem ? 2 : 1;
    ts.pSignalSemaphoreValues = values;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, &ts};
    si.waitSemaphoreCount = wait_sem ? 1 : 0;
    si.pWaitSemaphores = &wait_sem;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = signal_sem ? 2 : 1;
    si.pSignalSemaphores = signals;
    if (!timeline || !timeline_ok_) {  // the binary semaphores alone
        si.pNext = nullptr;
        si.signalSemaphoreCount = signal_sem ? 1 : 0;
        si.pSignalSemaphores = &signals[1];
    }
#ifdef _WIN32
    win32::TextureTurn turn{};
    if (const int i = std::exchange(sr_turn_, -1); i >= 0 && size_t(i) < bb_.size()) {
        turn.memory = bb_[size_t(i)]->memory;
        turn.acquire = SrPresenter::kRenderKey;
        turn.release = SrPresenter::kWeaveKey;
        turn.timeout = 1000;
        si.pNext = turn.Chain(si.pNext);
    }
#endif
    VkResult r = VK_SUCCESS;
    {
        std::lock_guard lock(queue_lock_);  // the presenter thread's submissions too
        // without timeline semaphores a fence says when this one is done, kept with the others in submission order
        VkFence fence = VK_NULL_HANDLE;
        if (!timeline_ok_) {
            std::lock_guard fl(fence_lock_);
            if (!fence_free_.empty()) {
                fence = fence_free_.back();
                fence_free_.pop_back();
            } else {
                VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                if (vkCreateFence(dev_, &fi, nullptr, &fence) != VK_SUCCESS) fence = VK_NULL_HANDLE;
            }
        }
        // VR without its presenter thread: the frame's own submissions go where the runtime reads the image from
        r = vkQueueSubmit(xr_queue_ && xr::Active() && !xr_presenter_.started ? xr_queue_ : queue_, 1, &si, fence);
        if (!timeline_ok_ && fence) {
            std::lock_guard fl(fence_lock_);
            fences_.push_back({timeline ? value : fence_value_, fence, r != VK_SUCCESS});
        }
    }
    if (r != VK_SUCCESS) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 8)
            LOGE("vulkan: a submit failed (%d: %s)", int(r),
                 r == VK_ERROR_DEVICE_LOST          ? "device lost"
                 : r == VK_ERROR_OUT_OF_DEVICE_MEMORY ? "out of device memory"
                 : r == VK_ERROR_OUT_OF_HOST_MEMORY   ? "out of host memory"
                                                      : "other");
    }
    return value;
}

// the held pictures' command buffers not yet submitted, in order, each shown its spacing after now (its frame done on
// the GPU, they go up at once). They take no timeline value: submitted while the next frame is recorded, one would
// pass the value that frame's occlusion reports and queries were given (fence_value_ + 1), and the reports were read
// before their draws were done, 0 pixels: characters culled after a while. Their slot (pool, uploads, garbage) is kept
// until the next timeline submission is done, which comes after them in queue order
void VulkanBackend::SubmitHeld() {
    const auto now = std::chrono::steady_clock::now();
    submitting_held_ = true;
    for (Held& h : held_) {
        if (!h.cmd) continue;
        SubmitCmd(h.cmd, h.wait, present_sem_[h.bi], false);
        Frame& f = frames_[h.slot];
        f.fence = std::max(f.fence, fence_value_ + 1);
        h.at = now + h.offset;
        h.after = 0;
        h.cmd = VK_NULL_HANDLE;
    }
    submitting_held_ = false;
}

// the submissions the GPU is done with, from the first: their fences taken back, the last one's value the one done
void VulkanBackend::PollFences() const {
    while (!fences_.empty()) {
        const FenceEntry& e = fences_.front();
        if (!e.dead && vkGetFenceStatus(dev_, e.fence) != VK_SUCCESS) break;
        fence_done_ = std::max(fence_done_, e.value);
        vkResetFences(dev_, 1, &e.fence);
        fence_free_.push_back(e.fence);
        fences_.pop_front();
    }
}

void VulkanBackend::WaitTimeline(uint64_t value) {
    if (!timeline_ok_) {
        std::lock_guard lock(fence_lock_);
        for (;;) {
            PollFences();
            // (a value no submission has taken yet is not waited for: nothing would end it)
            if (fence_done_ >= value || fences_.empty()) return;
            if (vkWaitForFences(dev_, 1, &fences_.front().fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return;
        }
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline_;
    wi.pValues = &value;
    vkWaitSemaphores(dev_, &wi, UINT64_MAX);
}

uint64_t VulkanBackend::Completed() const {
    if (!timeline_ok_) {
        std::lock_guard lock(fence_lock_);
        PollFences();
        return fence_done_;
    }
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(dev_, timeline_, &v);
    return v;
}

// the viewport D3D12 would have: y down, the bottom edge first and the height negative
void VulkanBackend::SetViewport(float x, float y, float w, float h) {
    ForgetDrawCmd();
    VkViewport vp{x, y + h, w, -h, 0, 1};
    vkCmdSetViewport(cmd_, 0, 1, &vp);
}

void VulkanBackend::SetScissor(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    ForgetDrawCmd();
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    VkRect2D r{{x0, y0}, {uint32_t(std::max(x1 - x0, 0)), uint32_t(std::max(y1 - y0, 0))}};
    vkCmdSetScissor(cmd_, 0, 1, &r);
}

void VulkanBackend::SetFullViewport(uint32_t w, uint32_t h) {
    SetViewport(0, 0, float(w), float(h));
    SetScissor(0, 0, int32_t(w), int32_t(h));
}

// one w x h color target for a Blit, the draw's bound targets forgotten
void VulkanBackend::SetBlitTarget(Image& im, uint32_t w, uint32_t h) {
    SetTargets(&im, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    SetFullViewport(w, h);
}

VulkanBackend::Alloc VulkanBackend::Upload(uint64_t size, uint64_t align) {
    Frame& f = CurrentFrame();
    g_perf.upload += size;
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) {
        f.used = o + size;
        return {f.upload->buf, o, f.upload->map + o};
    }
    // too big for the ring: a buffer of its own, released with the frame
    g_perf.overflow++;
    BufferRef b = NewBuffer(size, kUploadUsage, false);
    if (!b) {
        // nothing to put it in: the ring's start takes it, and draws already recorded there read it
        LOG_FIRST(4, "vulkan: upload of %llu bytes overwrites the ring", (unsigned long long)size);
        return {f.upload->buf, 0, f.upload->map};
    }
    Retire(b);
    return {b->buf, 0, b->map};
}

void VulkanBackend::Transition(Image& im, VkImageLayout want) {
    if (im.layout == want) return;
    EndRendering();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = im.layout;
    b.newLayout = want;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.image;
    b.subresourceRange = {im.aspect, 0, VK_REMAINING_MIP_LEVELS, im.base_layer, im.layers};
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    im.layout = want;
    if (want != kRead && want != kSrc && want != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) im.wrote = ++write_clock_;
}

// everything recorded before done before anything after: between passes on the same image, and around copies
void VulkanBackend::Barrier() {
    EndRendering();
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0,
                         nullptr, 0, nullptr);
}

// copies into readback buffers seen by the CPU once the fence is past them
void VulkanBackend::HostBarrier() {
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    m.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, nullptr, 0,
                         nullptr);
}

// color to 0, depth to 1 and stencil to 0, as D3D12 clears a new target
void VulkanBackend::ClearWhole(Image& im) {
    Transition(im, kDst);
    Barrier();
    VkImageSubresourceRange r{im.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (im.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
        VkClearDepthStencilValue v{1, 0};
        vkCmdClearDepthStencilImage(cmd_, im.image, kDst, &v, 1, &r);
    } else {
        VkClearColorValue c{};
        vkCmdClearColorImage(cmd_, im.image, kDst, &c, 1, &r);
    }
}

// a render pass of these attachments (pass_mode_): the layouts the attachments are in while drawn to, kept as they are
// (the explicit barriers, as with dynamic rendering, do the rest; the dependencies are the heavy ones to match)
VkRenderPass VulkanBackend::PassFor(const RpKey& key) const {
    if (auto it = render_passes_.find(key); it != render_passes_.end()) return it->second;
    VkAttachmentDescription at[3] = {};
    VkAttachmentReference cref[2] = {}, dref{};
    uint32_t n = 0;
    for (uint32_t i = 0; i < key.colors; i++) {
        at[n].format = key.color[i];
        at[n].samples = VkSampleCountFlagBits(key.samples);
        at[n].loadOp = i == 0 && key.clear_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        at[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at[n].initialLayout = at[n].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        cref[i] = {n, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        n++;
    }
    const bool depth = key.depth != VK_FORMAT_UNDEFINED;
    if (depth) {
        at[n].format = key.depth;
        at[n].samples = VkSampleCountFlagBits(key.samples);
        at[n].loadOp = key.clear_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        at[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        // the stencil as the depth: one rendering info held both
        at[n].stencilLoadOp = HasStencil(key.depth) ? at[n].loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at[n].stencilStoreOp = HasStencil(key.depth) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at[n].initialLayout = at[n].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        dref = {n, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        n++;
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = key.colors;
    sub.pColorAttachments = key.colors ? cref : nullptr;
    sub.pDepthStencilAttachment = depth ? &dref : nullptr;
    VkSubpassDependency dep[2] = {};
    constexpr VkAccessFlags kWrites = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags kAll = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[0] = {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
              VK_ACCESS_MEMORY_WRITE_BIT, kAll | VK_ACCESS_SHADER_READ_BIT, 0};
    dep[1] = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
              kWrites, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0};
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = n;
    ci.pAttachments = at;
    ci.subpassCount = 1;
    ci.pSubpasses = &sub;
    ci.dependencyCount = 2;
    ci.pDependencies = dep;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(dev_, &ci, nullptr, &pass) != VK_SUCCESS) {
        LOG_FIRST(4, "vulkan: a render pass could not be made");
        return VK_NULL_HANDLE;
    }
    render_passes_[key] = pass;
    return pass;
}

bool VulkanBackend::BeginPass(VkCommandBuffer cmd, FbCache& cache, Image* color, Image* vel, Image* depth, uint32_t w,
                              uint32_t h, uint32_t layers, const VkClearColorValue* clear_color, bool clear_depth) {
    RpKey key;
    VkImageView views[3];
    uint32_t n = 0;
    VkClearValue clears[3] = {};
    uint32_t samples = 1;
    if (color) {
        key.color[key.colors++] = color->format;
        clears[n].color = clear_color ? *clear_color : VkClearColorValue{};
        views[n++] = color->view;
        samples = color->samples;
        if (vel) {
            key.color[key.colors++] = vel->format;
            views[n++] = vel->view;
        }
    }
    if (depth) {
        key.depth = depth->format;
        clears[n].depthStencil = {1.0f, 0};
        views[n++] = depth->view;
        if (!color) samples = depth->samples;
    }
    key.samples = samples;
    key.clear_color = clear_color != nullptr;
    key.clear_depth = clear_depth;
    const VkRenderPass pass = PassFor(key);
    if (!pass) return false;
    VkFramebuffer fb = VK_NULL_HANDLE;
    for (const FbCache::Fb& f : cache.list)
        if (f.pass == pass && f.w == w && f.h == h && f.layers == layers && std::equal(views, views + n, f.views)) {
            fb = f.fb;
            break;
        }
    if (!fb) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = pass;
        fi.attachmentCount = n;
        fi.pAttachments = views;
        fi.width = w;
        fi.height = h;
        fi.layers = layers;
        if (vkCreateFramebuffer(dev_, &fi, nullptr, &fb) != VK_SUCCESS) return false;
        FbCache::Fb entry{pass, {}, w, h, layers, fb};
        std::copy(views, views + n, entry.views);
        cache.list.push_back(entry);
    }
    // the clear values go in attachment order: each attachment's own, the loads ignoring theirs
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = pass;
    bi.framebuffer = fb;
    bi.renderArea = {{0, 0}, {w, h}};
    bi.clearValueCount = n;
    bi.pClearValues = clears;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    return true;
}

void VulkanBackend::EnsureRendering() {
    if (rendering_ && active_ == desired_) return;
    EndRendering();
    Image* c = desired_.color;
    Image* z = desired_.depth;
    Image* v = c ? desired_.vel : nullptr;
    if (!c && !z) return;
    if (c) Transition(*c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (v) Transition(*v, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (z) Transition(*z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    Barrier();
    VkRenderingAttachmentInfo ca[2]{{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO},
                                    {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
    VkRenderingAttachmentInfo za{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    for (VkRenderingAttachmentInfo* a : {&ca[0], &ca[1], &za}) {
        a->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (const VkClearColorValue* clear = std::exchange(clear_next_, nullptr); clear && c) {
        ca[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca[0].clearValue.color = *clear;
    }
    if (std::exchange(clear_depth_next_, false) && z) {
        za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        za.clearValue.depthStencil = {1.0f, 0};
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    uint32_t w = c ? c->w : z->w;
    uint32_t h = c ? c->h : z->h;
    if (c) {
        ca[0].imageView = c->view;
        ca[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = ca;
        if (v) {
            ca[1].imageView = v->view;
            ca[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ri.colorAttachmentCount = 2;
        }
    }
    if (z) {
        za.imageView = z->view;
        za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        ri.pDepthAttachment = &za;
        if (z->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &za;
        w = std::min(w, z->w);
        h = std::min(h, z->h);
    }
    ri.renderArea = {{0, 0}, {w, h}};
    if (v) {
        w = std::min(w, v->w);
        h = std::min(h, v->h);
        ri.renderArea = {{0, 0}, {w, h}};
    }
    ri.layerCount = c && z ? std::min(c->layers, z->layers) : c ? c->layers : z->layers;
    VkRenderingFragmentShadingRateAttachmentInfoKHR sr{VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR};
    if (Image* rate = std::exchange(rate_next_, nullptr)) {
        sr.imageView = rate->view;
        sr.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        sr.shadingRateAttachmentTexelSize = {rate_texel_, rate_texel_};
        ri.pNext = &sr;
    }
    if (pass_mode_) {
        if (!BeginPass(cmd_, CurrentFrame().fbs, c, v, z, ri.renderArea.extent.width, ri.renderArea.extent.height,
                       ri.layerCount, ca[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? &ca[0].clearValue.color : nullptr,
                       za.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR))
            return;
    } else {
        vkCmdBeginRendering(cmd_, &ri);
    }
    rendering_ = true;
    active_ = desired_;
    if (diag::Perf() && !stamp_kind_) PassStamp(true);
}

// XBE_CAPTURE_AT=N: the capture an F3 would make, started at the Nth present, for the frames before there is a key to press (the boot screen)
static bool BootCaptureDue() {
    static const long at = [] {
        const char* e = diag::Env("XBE_CAPTURE_AT");
        return e ? std::strtol(e, nullptr, 10) : 0l;
    }();
    static long presents = 0;
    return at > 0 && ++presents == at;
}

void VulkanBackend::BeginClearedRendering(Image& target, const VkClearColorValue& clear) {
    SetTargets(&target, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    EndRendering();
    clear_next_ = &clear;
    EnsureRendering();
    clear_next_ = nullptr;
}

void VulkanBackend::BeginClearedRendering(Image& color, Image& depth, const VkClearColorValue& clear) {
    SetTargets(&color, &depth);
    bound_rt_ = bound_ds_ = nullptr;
    EndRendering();
    clear_next_ = &clear;
    clear_depth_next_ = true;
    EnsureRendering();
    clear_next_ = nullptr;
}

void VulkanBackend::EndRendering() {
    if (!rendering_) return;
    FlushRun();
    if (pass_mode_) vkCmdEndRenderPass(cmd_);
    else vkCmdEndRendering(cmd_);
    rendering_ = false;
    if (pass_open_ && !stamp_kind_) PassStamp(false);
}

void VulkanBackend::StampBegin(Image* c, Image* z, uint32_t kind) {
    if (!diag::Perf()) return;
    EndRendering();
    active_ = {c, z};  // only read by PassStamp: rendering_ is false, so the next pass sets it again
    stamp_kind_ = kind;
    PassStamp(true);
    if (!pass_open_) stamp_kind_ = 0;
}

void VulkanBackend::StampEnd() {
    if (!stamp_kind_) return;
    EndRendering();
    stamp_kind_ = 0;
    if (pass_open_) PassStamp(false);
}

// XBE_PERF: a stamp after a render pass begins (true, its attachments taken as its key) or after it ends
void VulkanBackend::PassStamp(bool start) {
    if (pass_failed_ || gpu_failed_ || !gpu_pool_[0]) return;  // GpuStamp makes its pools first and finds the period
    if (!pass_pool_[0]) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = kPassStamps;
        for (VkQueryPool& q : pass_pool_) {
            if (vkCreateQueryPool(dev_, &qi, nullptr, &q) != VK_SUCCESS) {
                pass_failed_ = true;
                return;
            }
            if (host_query_reset_) vkResetQueryPool(dev_, q, 0, kPassStamps);
        }
        if (!host_query_reset_) std::fill(std::begin(pass_dirty_), std::end(pass_dirty_), true);
    }
    if (start) {
        const uint32_t slot = uint32_t(frame_ % kFrames);
        if (pass_dirty_[slot] || pass_stamps_[slot] + 2 > kPassStamps) return;  // dirty: reset by the next GpuStamp(true)
        const Image* c = active_.color;
        const Image* z = active_.depth;
        const Image* a = c ? c : z;
        vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pass_pool_[slot], pass_stamps_[slot]);
        pass_keys_[slot].push_back({a->w, a->h, uint32_t(a->format), c ? 0u : 1u, uint32_t(a->samples),
                                    draw_serial_ - (in_draw_ ? 1 : 0), in_draw_ ? draw_prog_ : 0,
                                    stamp_kind_    ? stamp_kind_
                                    : hud_replay_  ? 2u
                                    : replay_      ? 1u
                                                   : 0u});
        pass_prog_set_ = in_draw_;
        pass_slot_ = slot;
        pass_open_ = true;
    } else {
        const uint32_t slot = pass_slot_;
        vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pass_pool_[slot], pass_stamps_[slot] + 1);
        pass_stamps_[slot] += 2;
        pass_keys_[slot].back().draws = draw_serial_ - pass_keys_[slot].back().draws;
        pass_open_ = false;
    }
}

void VulkanBackend::FsrStamp(const char* pass) {
    if (pass_open_ && pass) return;  // inside a render pass's stamps: not expected, outside a render pass
    if (pass) {
        if (!pass_pool_[0]) {
            // the pools PassStamp makes: a pass's first stamp makes them (nothing drawn yet: FSR's not timed)
            return;
        }
        const uint32_t slot = uint32_t(frame_ % kFrames);
        if (pass_dirty_[slot] || pass_stamps_[slot] + 2 > kPassStamps) return;
        vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pass_pool_[slot], pass_stamps_[slot]);
        PassKey k{};
        k.kind = 6;
        k.name = pass;
        k.draws = draw_serial_;
        pass_keys_[slot].push_back(k);
        pass_slot_ = slot;
        fsr_open_ = true;
    } else if (fsr_open_) {
        const uint32_t slot = pass_slot_;
        vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pass_pool_[slot], pass_stamps_[slot] + 1);
        pass_stamps_[slot] += 2;
        pass_keys_[slot].back().draws = 0;
        fsr_open_ = false;
    }
}

// the frame in flight that last used this slot is done: its passes' times added up by key, logged once a second
void VulkanBackend::PassFrameDone(uint32_t slot) {
    if (!pass_pool_[slot]) return;
    if (pass_open_ && pass_slot_ == slot) return;  // a pass still open in it: read next time round
    const uint32_t n = pass_stamps_[slot];
    std::vector<PassKey>& keys = pass_keys_[slot];
    struct Sum {
        double ms = 0;
        double passes = 0, draws = 0;
    };
    static std::map<PassKey, Sum> sums;
    static uint32_t frames = 0;
    static double total = 0;
    static auto since = std::chrono::steady_clock::now();
    if (n >= 2) {
        std::vector<uint64_t> t(n);
        const VkResult r = vkGetQueryPoolResults(dev_, pass_pool_[slot], 0, n, n * sizeof(uint64_t), t.data(),
                                                 sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (r == VK_SUCCESS) {
            for (uint32_t i = 0; i + 1 < n && i / 2 < keys.size(); i += 2) {
                const PassKey& k = keys[i / 2];
                const double ms = t[i + 1] > t[i] ? double(t[i + 1] - t[i]) * gpu_ns_per_tick_ / 1e6 : 0.0;
                PassKey key = k;
                key.draws = 0;
                Sum& s = sums[key];
                s.ms += ms;
                s.passes++;
                s.draws += double(k.draws);
                total += ms;
            }
            frames++;
        }
    }
    if (host_query_reset_) vkResetQueryPool(dev_, pass_pool_[slot], 0, kPassStamps);
    else pass_dirty_[slot] = true;
    pass_stamps_[slot] = 0;
    keys.clear();
    const auto now = std::chrono::steady_clock::now();
    if (now - since < std::chrono::seconds(1) || !frames) return;
    std::vector<std::pair<PassKey, Sum>> list(sums.begin(), sums.end());
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    std::string line;
    static const char* const kKinds[] = {"frame", "again", "hud", "motion", "resolve", "spread", "fsr", "?"};
    for (size_t i = 0; i < list.size() && i < 24; i++) {
        const auto& [k, s] = list[i];
        char part[200];
        if (k.name) {
            std::snprintf(part, sizeof(part), "%sfsr %s %.2f ms (%.1f passes)", i ? ", " : "", k.name, s.ms / frames,
                          s.passes / frames);
            line += part;
            continue;
        }
        std::snprintf(part, sizeof(part), "%s%ux%u fmt %u%s x%u %s %llX %.2f ms (%.1f passes, %.0f draws)",
                      i ? ", " : "", k.w, k.h, k.fmt, k.depth_only ? " depth" : "", k.samples, kKinds[k.kind & 7],
                      (unsigned long long)k.prog, s.ms / frames, s.passes / frames, s.draws / frames);
        line += part;
    }
    LOGR("perf: gpu passes %.2f ms a frame in %zu kinds: %s", total / frames, list.size(), line.c_str());
    sums.clear();
    frames = 0;
    total = 0;
    since = now;
}

// vkCmdPushDescriptorSetKHR of the draw's layout; without the extension, a set of its own with the writes, and what
// the last one held that these leave alone copied over (the draws' pushes leave the run's registers, the run's push the
// draw's textures: the layout's bindings are one set)
void VulkanBackend::PushGraphics(SetPool& sp, VkCommandBuffer cmd, uint32_t n, VkWriteDescriptorSet* w) {
    if (push_desc_) {
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, n, w);
        return;
    }
    // sets of 2 uniform buffers, 6 images, 6 samplers and 2 storage buffers, the layout's
    constexpr uint32_t kSets = 2048;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl_;
    for (int tries = 0; tries < 2 && !set; tries++) {
        if (sp.at >= sp.pools.size()) {
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * kSets},
                                                  {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kBindViews * kSets},
                                                  {VK_DESCRIPTOR_TYPE_SAMPLER, kBindViews * kSets},
                                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * kSets}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = kSets;
            pi.poolSizeCount = 4;
            pi.pPoolSizes = sizes;
            VkDescriptorPool pool = VK_NULL_HANDLE;
            if (vkCreateDescriptorPool(dev_, &pi, nullptr, &pool) != VK_SUCCESS) break;
            sp.pools.push_back(pool);
        }
        ai.descriptorPool = sp.pools[sp.at];
        if (vkAllocateDescriptorSets(dev_, &ai, &set) != VK_SUCCESS) {
            set = VK_NULL_HANDLE;
            sp.at++;  // full: the next one, made when there is none
        }
    }
    if (!set) {
        LOG_FIRST(4, "vulkan: no descriptor set for a draw, it uses the last ones");
        return;
    }
    uint32_t written = 0;
    for (uint32_t i = 0; i < n; i++) {
        w[i].dstSet = set;
        written |= 1u << w[i].dstBinding;
    }
    // runs of the bindings to keep, split where the descriptor type changes (a copy spans bindings of one type)
    auto type_of = [](uint32_t b) { return b < kBindTex ? 0 : b < kBindSampler ? 1 : b < kBindRunRegs ? 2 : 3; };
    VkCopyDescriptorSet cp[kLayoutBindings];
    uint32_t nc = 0;
    const uint32_t keep = sp.mask & ~written;
    for (uint32_t b = 0; b < kLayoutBindings;) {
        if (!(keep >> b & 1)) {
            b++;
            continue;
        }
        const uint32_t first = b;
        while (b < kLayoutBindings && (keep >> b & 1) && type_of(b) == type_of(first)) b++;
        cp[nc++] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, sp.cur, first, 0, set, first, 0, b - first};
    }
    vkUpdateDescriptorSets(dev_, n, w, nc, cp);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    sp.cur = set;
    sp.mask = keep | written;
}

void VulkanBackend::Push(const Bindings& b) {
    ForgetDrawCmd();
    PushRaw(b);
}

// The bindings that differ from what the set holds pushed alone: push descriptors are updated incrementally, and a
// draw's constants are at another place in the ring each time while its textures stay, so most pushes are of b0 and
// b1 alone; all 14 each time were much of recording a draw. A command buffer begun or a set disturbed
// (ForgetDrawCmd) pushes them all. XBE_PUSH_ALL=1: all 14 every push, as before
void VulkanBackend::PushRaw(const Bindings& b) {
    static const bool all = diag::Env("XBE_PUSH_ALL") != nullptr;
    const bool part = drawn_.pushed_ok && !all;
    const Bindings& was = drawn_.pushed;
    VkDescriptorImageInfo ii[kBindViews];
    VkDescriptorImageInfo si[kBindViews];
    VkWriteDescriptorSet w[kBindings];  // each made in write(): the whole array zeroed was a memset a draw
    uint32_t n = 0;
    auto write = [&](uint32_t binding, VkDescriptorType type) -> VkWriteDescriptorSet& {
        VkWriteDescriptorSet& x = w[n++];
        x = VkWriteDescriptorSet{};
        x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        x.dstBinding = binding;
        x.descriptorCount = 1;
        x.descriptorType = type;
        return x;
    };
    for (uint32_t i = 0; i < 2; i++) {
        if (part && SameBytes(b.cb[i], was.cb[i])) continue;
        write(kBindCb + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).pBufferInfo = &b.cb[i];
    }
    for (uint32_t i = 0; i < kBindViews; i++) {
        if (!part || b.view[i] != was.view[i]) {
            ii[i] = {VK_NULL_HANDLE, b.view[i] ? b.view[i] : dummy_2d_->view, kRead};
            write(kBindTex + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &ii[i];
        }
        if (!part || b.smp[i] != was.smp[i]) {
            si[i] = {b.smp[i] ? b.smp[i] : blit_[0], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            write(kBindSampler + i, VK_DESCRIPTOR_TYPE_SAMPLER).pImageInfo = &si[i];
        }
    }
    if (n) PushGraphics(CurrentFrame().sets, cmd_, n, w);
    drawn_.pushed = b;
    drawn_.pushed_ok = true;
}

// a resized target gives back its resources once the GPU is past them
void VulkanBackend::ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it) {
    if (bound_rt_ == &it->second || bound_ds_ == &it->second) bound_rt_ = bound_ds_ = nullptr;
    EyeForget();
    for (ImageRef* r : {&it->second.res, &it->second.fb, &it->second.zb, &it->second.ms, &it->second.wide}) {
        if (*r) Retire(*r);
    }
    targets_.erase(it);
}

// XBE_GRAB_TRACE=1: the frame grab's target sizes and the HUD drawn again's way with it, each kind of line at most
// every 2 s, 400 lines in all
static void GrabTrace(int kind, const char* fmt, ...) {
    static const bool on = diag::Env("XBE_GRAB_TRACE") != nullptr;
    if (!on) return;
    static std::chrono::steady_clock::time_point last[8];
    static uint32_t lines = 0;
    const auto now = std::chrono::steady_clock::now();
    if (lines >= 400 || now - last[kind & 7] < std::chrono::seconds(2)) return;
    last[kind & 7] = now;
    lines++;
    char b[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    LOGR("grab: %s", b);
}

// the target the title shrinks its whole frame into (gpu::g_frame_grab), data its target's address
bool VulkanBackend::FrameGrab(uint32_t data) {
    const uint32_t tex = g_frame_grab.load(std::memory_order_relaxed);
    if (!tex) return false;
    if (tex != grab_tex_) {
        TextureDesc d;
        grab_tex_ = tex;
        grab_data_ = Describe(tex, d) ? d.data : 0;
        GrabTrace(0, "texture %08X, its target %08X (%ux%u fmt %X)", tex, grab_data_, d.width, d.height, d.format);
    }
    return grab_data_ && data == grab_data_;
}

// the size the frame grab is made at: the frame's as drawn, the render size under an upscaler too, so the shrink into
// it copies pixel for pixel (into_grab). At the upscaler's output it was larger than the frame and the shrink read it
// through the 3 console texel box: 0.54 ms a draw at 2560x1440, 8.6 ms of the GPU's frame in the drone view (log
// 16:39). The HUD drawn again at the output's size makes its own at that size (HudGrab)
VkExtent2D VulkanBackend::FrameGrabExtent() {
    return {std::max(1u, uint32_t(std::lround(guest_w_ * scale_.x))),
            std::max(1u, uint32_t(std::lround(guest_h_ * scale_.y)))};
}

// the image of a new target at render scale, cleared (t.data set: the frame grab's is the frame's size)
bool VulkanBackend::CreateTargetResource(Target& t) {
    const app::Scale& sc = t.gw == guest_w_ && t.gh == guest_h_ ? scale_ : aside_;
    const float boost = TargetBoost(t);
    t.boost = boost;
    t.w = std::max(1u, uint32_t(std::lround(t.gw * sc.x * boost)));
    t.h = std::max(1u, uint32_t(std::lround(t.gh * sc.y * boost)));
    t.grab = false;
    if (!t.depth && FrameGrab(t.data)) {
        const VkExtent2D e = FrameGrabExtent();
        t.w = e.width;
        t.h = e.height;
        t.grab = true;
        GrabTrace(1, "target %08X (%ux%u) made at %ux%u", t.data, t.gw, t.gh, t.w, t.h);
    }
    ImageSpec sp;
    sp.fmt = t.depth ? depth_fmt_ : t.fmt;
    sp.w = t.w;
    sp.h = t.h;
    sp.usage = (t.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    t.res = NewImage(sp);
    if (!t.res) return false;
    ClearWhole(*t.res);
    return true;
}

// msaa samples, 1 when off
uint32_t VulkanBackend::WantSamples() const {
    // the motion pass tests the depth a pixel at a time
    if (MotionOn()) return 1;
    uint32_t n = app::Get().msaa;
    return n == 2 || n == 4 || n == 8 ? n : 1;
}

bool VulkanBackend::SamplesSupported(VkFormat f, VkImageUsageFlags usage, uint32_t samples) const {
    VkImageFormatProperties p{};
    if (vkGetPhysicalDeviceImageFormatProperties(phys_, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &p) !=
        VK_SUCCESS) {
        return false;
    }
    return (p.sampleCounts & samples) != 0;
}

// a target the size of the title's frame gets msaa_ samples, cleared; none when the format can't
void VulkanBackend::CreateSampledTarget(Target& t) {
    if (msaa_ < 2 || t.gw != guest_w_ || t.gh != guest_h_) return;
    ImageSpec sp;
    sp.fmt = t.depth ? depth_fmt_ : t.fmt;
    sp.w = t.w;
    sp.h = t.h;
    sp.samples = VkSampleCountFlagBits(msaa_);
    sp.usage = (t.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!SamplesSupported(sp.fmt, sp.usage, msaa_)) {
        LOG_FIRST(4, "vulkan: %ux multisampling of format %d unsupported", msaa_, int(sp.fmt));
        return;
    }
    t.ms = NewImage(sp);
    if (t.ms) ClearWhole(*t.ms);
}

// res takes what was drawn to the samples since: color averaged, depth and stencil the first sample's
void VulkanBackend::ResolveSamples(Target& t) {
    if (!t.ms_ahead) return;
    t.ms_ahead = false;
    StampBegin(t.depth ? nullptr : t.ms.get(), t.depth ? t.ms.get() : nullptr, 4);
    if (t.depth) {
        if (!ResolveDepthPass(t)) {
            Transition(*t.ms, kRead);
            CopyDepthStencil(*t.ms, true, *t.res, 1);
        }
        StampEnd();
        return;
    }
    Transition(*t.ms, kSrc);
    Transition(*t.res, kDst);
    Barrier();
    VkImageResolve r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t.w, t.h, 1};
    vkCmdResolveImage(cmd_, t.ms->image, kSrc, t.res->image, kDst, 1, &r);
    StampEnd();
}

// the samples' depth and stencil into res by the pass's own resolve (sample zero, which Vulkan 1.2's depth stencil
// resolve always has for both): one empty pass in place of CopyDepthStencil's clear and nine full-screen draws.
// XBE_DS_RESOLVE=0 draws them again, for an A/B. Not on Qualcomm's Adreno, whose tiler may skip a pass that draws
// nothing: with MSAA on, a Retroid Pocket Nova (Adreno 740) showed shadows and depth of field flickering in
// cutscenes, as if what reads the resolved depth found it stale; the draws are taken there instead
bool VulkanBackend::ResolveDepthPass(Target& t) {
    static const bool off = [] {
        const char* e = diag::Env("XBE_DS_RESOLVE");
        return e && e[0] == '0';
    }();
    if (off || props_.vendorID == 0x5143 || pass_mode_) return false;
    constexpr VkImageLayout kAttach = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    Transition(*t.ms, kAttach);
    Transition(*t.res, kAttach);
    Barrier();
    VkRenderingAttachmentInfo za{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    za.imageView = t.ms->view;
    za.imageLayout = kAttach;
    za.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    za.resolveImageView = t.res->view;
    za.resolveImageLayout = kAttach;
    za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {t.w, t.h}};
    ri.layerCount = 1;
    ri.pDepthAttachment = &za;
    if (t.ms->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &za;
    vkCmdBeginRendering(cmd_, &ri);
    vkCmdEndRendering(cmd_);
    return true;
}

// the samples take what was written to res since, every sample of a pixel the same
void VulkanBackend::SpreadSamples(Target& t) {
    if (!t.res_ahead) return;
    t.res_ahead = false;
    StampBegin(t.depth ? nullptr : t.ms.get(), t.depth ? t.ms.get() : nullptr, 5);
    Transition(*t.res, kRead);
    if (t.depth) {
        CopyDepthStencil(*t.res, false, *t.ms, msaa_);
        StampEnd();
        return;
    }
    SetBlitTarget(*t.ms, t.w, t.h);
    float uv[4] = {0, 0, 1, 1};
    Blit(t.res->view, uv, {.alpha = true, .rtv = t.fmt, .samples = msaa_});
    StampEnd();
}

// before res is written other than by a draw: whole, nothing drawn to the samples stays; they take res before the next
void VulkanBackend::WriteRes(Target& t, bool whole) {
    if (!t.ms) return;
    if (whole) t.ms_ahead = false;
    else ResolveSamples(t);
    t.res_ahead = true;
}

// a smaller depth surface laid on the depth buffer's memory is a target of its own
uint64_t VulkanBackend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    bool small_depth = depth && (gw != guest_w_ || gh != guest_h_);
    if (!small_depth) return key;
    return key | uint64_t(gw) << kKeyWidthShift | uint64_t(gh) << kKeyHeightShift;
}

VulkanBackend::TargetSlot VulkanBackend::FindTargetSlot(const Surface& s, bool depth) {
    TargetSlot slot;
    slot.data = mem::VirtualFromPhysical(s.data);
    SurfaceSize(s, slot.gw, slot.gh);
    slot.key = SizedTargetKey(slot.data, depth, slot.gw, slot.gh);
    slot.it = targets_.find(slot.key);
    slot.sized = slot.it != targets_.end() && slot.it->second.gw == slot.gw && slot.it->second.gh == slot.gh;
    return slot;
}

// the surface's target at its size, null when there is none
Target* VulkanBackend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth);
    if (!slot.sized) return nullptr;
    target_used_[slot.data] = frame_;
    return &slot.it->second;
}

// the surface's target, made again at its size when that changed
Target* VulkanBackend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth);
    target_used_[slot.data] = frame_;
    if (slot.sized) {
        // the frame grab made before the game named it, or at another frame size, or made at the frame's size and
        // no longer the grab (sharp_drone_view turned off): made again (it is drawn whole each time it is read)
        Target& have = slot.it->second;
        // standing in while the HUD is drawn again (HudGrab, at the output's size, not the grab's): kept, its saved
        // image goes back after; made again, hud_saved_ held the freed target (a segfault launching the drone)
        if (depth || HudGrabbed(have)) return &have;
        if (!FrameGrab(slot.data)) {
            // a silhouette or a shrink of the frame found since it was made, smooth_character_shadows switched, or no
            // longer a shrink: made again at its size (the title clears it before drawing it, or draws it whole)
            const bool resize_due = TargetBoost(have) != have.boost &&
                                    have.w != std::max(1u, uint32_t(std::lround(have.gw * aside_.x * TargetBoost(have))));
            if (!have.grab && !resize_due) return &have;
        } else {
            const VkExtent2D e = FrameGrabExtent();
            if (have.w == e.width && have.h == e.height) return &have;
        }
    }
    if (slot.it != targets_.end()) ReleaseTarget(slot.it);
    Target t;
    t.depth = depth;
    t.gw = slot.gw;
    t.gh = slot.gh;
    t.data = slot.data;
    if (TextureDesc d; !depth && DescribeSurface(s, d) && d.width == slot.gw && d.height == slot.gh) {
        if (Bgra32(d.format)) t.guest = d;
    }
    if (!CreateTargetResource(t)) return nullptr;
    g_perf.targets++;
    CreateSampledTarget(t);
    t.data = slot.data;
    t.bytes = GuestPitch(slot.gw) * slot.gh;
    if (depth) t.bytes = slot.gw * slot.gh * 4;
    t.epoch = DirtyEpoch(slot.data);
    t.sig = MemSig(slot.data, t.bytes);
    auto& ref = targets_[slot.key] = std::move(t);
    return &ref;
}

// a pass to note starts: the frame's own draws, or a picture's drawn again
void VulkanBackend::EyeBegin() {
    eye_log_.clear();
    eye_log_ok_ = true;
    eye_stamp_++;
}

// a target went: the log points at it, and what was worked out for this pass no longer holds
void VulkanBackend::EyeForget() {
    eye_log_.clear();
    eye_log_ok_ = false;
    eye_share_++;
}

// the left eye's pass writes rt and ds, reading eye_reads_
void VulkanBackend::EyeNote(Target* rt, Target* ds, bool other) {
    if (!EyeNoting() || (!rt && !ds)) return;
    EyeEvent e;
    e.rt = rt;
    e.ds = ds;
    e.other = other;
    if (!other) {
        e.n = eye_reads_n_;
        std::copy(eye_reads_.begin(), eye_reads_.begin() + e.n, e.reads.begin());
    }
    if (!eye_log_.empty()) {  // a run of draws in one state's targets and textures: once
        const EyeEvent& b = eye_log_.back();
        if (b.rt == e.rt && b.ds == e.ds && b.other == e.other && b.n == e.n && b.reads == e.reads) return;
    }
    if (eye_log_.size() >= 16384) {
        eye_log_ok_ = false;
        return;
    }
    eye_log_.push_back(e);
}

// before the right eye's pass: the targets its draws and clears are left out for, marked with the pass (eye_share_)
void VulkanBackend::EyeShare() {
    eye_share_++;
    static const bool off = [] {
        const char* e = diag::Env("XBE_EYE_SHARE");
        return e && *e == '0';
    }();
    if (off || !eye_log_ok_ || !StereoOn() || cap_ || eye_log_.empty()) return;
    auto frame_shaped = [&](const Target& t) { return t.gw == guest_w_ && t.gh == guest_h_; };
    auto written = [&](const Target& t) { return t.eye_stamp == eye_stamp_; };
    for (const EyeEvent& e : eye_log_)
        for (Target* t : {e.rt, e.ds})
            if (t && !written(*t)) {
                t->eye_stamp = eye_stamp_;
                t->eye_dep = frame_shaped(*t);
                t->eye_cand = !t->eye_dep;
                t->eye_why = t->eye_dep ? "of the frame's shape" : "";
            }
    // what differs by eye: a target of the frame's shape, or one drawn from one that differs or tested against one
    auto differs = [&](const Target& t) { return written(t) ? t.eye_dep : frame_shaped(t); };
    for (bool changed = true; changed;) {
        changed = false;
        for (const EyeEvent& e : eye_log_)
            for (Target* t : {e.rt, e.ds})
                if (t) t->eye_read = false;
        for (const EyeEvent& e : eye_log_) {
            const char* why = e.other ? "copied or uploaded into" : nullptr;
            bool dep = e.other;
            for (Target* t : {e.rt, e.ds})
                if (!dep && t && t->eye_dep) dep = true, why = "drawn with a target that differs by eye";
            for (uint8_t i = 0; i < e.n && !dep; i++)
                if (differs(*e.reads[i])) dep = true, why = "drawn from a target that differs by eye";
            // the draw stays in the right eye's pass unless every target of its is shared
            bool stays = dep;
            for (Target* t : {e.rt, e.ds}) {
                if (!t || (t->eye_cand && !t->eye_read)) continue;
                stays = true;
                if (!why) why = t->eye_cand ? "written after a draw that stays read it" : "drawn with a target that stays";
            }
            if (!stays) continue;
            for (Target* t : {e.rt, e.ds}) {
                if (!t) continue;
                if (dep && !t->eye_dep) t->eye_dep = true, changed = true;
                if (t->eye_cand) t->eye_cand = false, t->eye_why = why, changed = true;
            }
            // what it reads has to be, by then, what the left eye's pass had there
            for (uint8_t i = 0; i < e.n; i++)
                if (written(*e.reads[i])) e.reads[i]->eye_read = true;
        }
    }
    for (const EyeEvent& e : eye_log_)
        for (Target* t : {e.rt, e.ds})
            if (t && t->eye_cand) t->eye_shared = eye_share_;
    // XBE_EYE_TRACE=1: each target the pass wrote and whether the right eye's pass shares it, every few seconds
    static const bool trace = diag::Env("XBE_EYE_TRACE") != nullptr;
    if (!trace) return;
    static auto last = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - last < std::chrono::seconds(3)) return;
    last = std::chrono::steady_clock::now();
    LOGR("eye share: %zu states in the left eye's pass", eye_log_.size());
    for (const EyeEvent& e : eye_log_)
        for (Target* t : {e.rt, e.ds})
            if (t) t->eye_read = false;
    for (const EyeEvent& e : eye_log_)
        for (Target* t : {e.rt, e.ds}) {
            if (!t || t->eye_read) continue;
            t->eye_read = true;  // once each; the flag is the working out's, done with
            LOGR("eye share: %s %08X %ux%u (%ux%u) %s%s", t->depth ? "depth" : "color", t->data, t->gw, t->gh, t->w, t->h,
                 t->eye_cand ? "shared" : "not shared: ", t->eye_cand ? "" : t->eye_why);
        }
}

// the draw's targets are all shared (EyeShare): it is left out of the right eye's pass
bool VulkanBackend::EyeShared(const State& s) {
    const bool z = s.rs[kRsZEnable] || s.rs[kRsStencilEnable];
    auto& l = eye_last_;
    if (l.share == eye_share_ && l.rt == s.rt.data && l.rt_header == s.rt.header && l.zs == s.zs.data &&
        l.zs_header == s.zs.header && l.z == z)
        return l.shared;
    Target* rt = FindTarget(s.rt, false);
    Target* ds = z ? FindTarget(s.zs, true) : nullptr;
    // a surface with no target yet is made by the draw: not left out
    const bool missing = (s.rt.header && !rt) || (z && s.zs.header && !ds);
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;  // as BindTargets
    l.share = eye_share_;
    l.rt = s.rt.data, l.rt_header = s.rt.header, l.zs = s.zs.data, l.zs_header = s.zs.header, l.z = z;
    l.shared = !missing && (rt || ds) && (!rt || rt->eye_shared == eye_share_) && (!ds || ds->eye_shared == eye_share_);
    return l.shared;
}

bool VulkanBackend::BindTargets(const State& s) {
    Target* rt = EnsureTarget(s.rt, false);
    Target* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;
    if (!rt && !ds) return false;
    if (rt && !hud_replay_ && LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);
    // multisampled when every target has samples, else into res
    bool ms = (!rt || rt->ms) && (!ds || ds->ms);
    for (Target* t : {rt, ds}) {
        if (!t) continue;
        if (ms) {
            SpreadSamples(*t);
            t->ms_ahead = true;
        } else {
            WriteRes(*t, false);
        }
        t->drawn = true;
    }
    // MotionInDraw: the frame's own target takes the picture's velocity beside its colour
    Image* vel = rt && MotionInDraw() ? VelocityFor(s, *rt, ms) : nullptr;
    if (rt != bound_rt_ || ds != bound_ds_ || ms != bound_ms_ || vel != bound_vel_) {
        Image* color = rt ? (ms ? rt->ms.get() : rt->res.get()) : nullptr;
        Image* depth = ds ? (ms ? ds->ms.get() : ds->res.get()) : nullptr;
        SetTargets(color, depth, vel);
        bound_rt_ = rt;
        bound_ds_ = ds;
        bound_ms_ = ms;
        bound_vel_ = vel;
    }
    return true;
}

constexpr uint64_t kDepthCopyKey = ~0ull;  // DepthCopy's pipeline in blit_psos_

// DepthCopy's pipeline, kept in blit_psos_: writes depth only, always passing; null when it can't be made
VkPipeline VulkanBackend::EnsureDepthCopyPipeline() {
    auto& pso = blit_psos_[kDepthCopyKey];
    if (pso) return pso;
    uint64_t h;
    const Spirv* vs = Compile(kDepthGlsl, "vs", "vs_5_0", h);
    const Spirv* ps = Compile(kDepthGlsl, "psmain", "ps_5_0", h);
    if (!vs || !ps) return VK_NULL_HANDLE;
    pso = CreateFullScreenPipeline(*vs, *ps, {.depth = true, .ds = 1});
    return pso;
}

// src's depth drawn into dst's depth buffer
void VulkanBackend::DrawDepthCopy(Target& src, Target& dst, VkPipeline pso) {
    if (cap_) fprintf(cap_, "%04u depth copy %08X to %08X\n", cap_i_++, src.data, dst.data);
    EyeNote(dst.depth ? nullptr : &dst, dst.depth ? &dst : nullptr, true);
    ResolveSamples(src);
    WriteRes(dst, true);
    Transition(*src.res, kRead);
    SetTargets(nullptr, dst.res.get());
    SetFullViewport(dst.w, dst.h);
    DrawFullScreen(pso, Upload(kPassCbBytes), {src.res->Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE});
    dst.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

// CopyDepthStencil's pipelines, kept in blit_psos_: bit < 0 writes depth, else that stencil bit; null when they fail
VkPipeline VulkanBackend::EnsureDepthStencilCopyPipeline(bool from_ms, uint32_t samples, int bit) {
    uint64_t seed = uint64_t(from_ms ? 1 : 0) | uint64_t(samples) << 1 | uint64_t(bit + 1) << 8;
    auto& pso = blit_psos_[Hash(kDepthStencilCopyGlsl, std::strlen(kDepthStencilCopyGlsl), seed)];
    if (pso) return pso;
    // the define goes after #version, which must come first (a source that doesn't start with it is not GLSL)
    std::string src = kDepthStencilCopyGlsl;
    if (from_ms) src.insert(src.find('\n') + 1, "#define MS 1\n");
    uint64_t h;
    const Spirv* vs = Compile(src, "vs", "vs_5_0", h);
    const Spirv* ps = Compile(src, bit < 0 ? "depth" : "stencilbit", "ps_5_0", h);
    if (!vs || !ps) return VK_NULL_HANDLE;
    // the reference has every bit set: a pixel the shader keeps gets this one
    pso = CreateFullScreenPipeline(*vs, *ps,
                                   {.depth = true, .samples = samples, .ds = bit < 0 ? 1 : 2, .stencil_bit = bit});
    return pso;
}

// src's depth and stencil drawn over the depth attachment dst, each dst pixel the nearest src one (scaled when the
// sizes differ); src readable by shaders. No stencil export: the stencil is cleared, then each bit drawn on its own.
void VulkanBackend::CopyDepthStencil(Image& src, bool from_ms, Image& dst, uint32_t samples) {
    constexpr int kStencilBits = 8;
    VkPipeline depth = EnsureDepthStencilCopyPipeline(from_ms, samples, -1);
    if (!depth) return;
    std::array<VkImageView, 4> views = {src.depth_view, src.stencil_view, VK_NULL_HANDLE, VK_NULL_HANDLE};
    const float sx = float(src.w) / float(dst.w), sy = float(src.h) / float(dst.h);
    auto cbuf = [&](int bit) {
        Alloc cb = Upload(kPassCbBytes);
        uint32_t c[4] = {uint32_t(bit), 0, 0, 0};
        std::memcpy(&c[1], &sx, 4);
        std::memcpy(&c[2], &sy, 4);
        std::memcpy(cb.cpu, c, sizeof(c));
        return cb;
    };
    SetTargets(nullptr, &dst);
    SetFullViewport(dst.w, dst.h);
    EnsureRendering();
    VkClearAttachment ca{VK_IMAGE_ASPECT_STENCIL_BIT};
    ca.clearValue.depthStencil = {1, 0};
    VkClearRect cr{{{0, 0}, {dst.w, dst.h}}, 0, 1};
    vkCmdClearAttachments(cmd_, 1, &ca, 1, &cr);
    DrawFullScreen(depth, cbuf(0), views);
    ForgetDrawCmd();
    vkCmdSetStencilReference(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    for (int bit = 0; bit < kStencilBits; bit++) {
        VkPipeline pso = EnsureDepthStencilCopyPipeline(from_ms, samples, bit);
        if (!pso) break;
        DrawFullScreen(pso, cbuf(bit), views);
    }
    bound_rt_ = bound_ds_ = nullptr;
}

// a depth buffer drawn as color into another depth buffer's memory: copied as depth
bool VulkanBackend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube ||
        d.depth != 1) {
        return false;
    }
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    VkPipeline pso = EnsureDepthCopyPipeline();
    if (!pso) return false;
    DrawDepthCopy(si->second, di->second, pso);
    return true;
}

// BGRA pixels into a new w x h texture, left readable by shaders
ImageRef VulkanBackend::CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h) {
    ImageRef tex = NewImage({.w = w, .h = h});
    if (!tex) return nullptr;
    uint32_t row = w * 4;
    Alloc a = Upload(uint64_t(row) * h, 16);
    for (uint32_t y = 0; y < h; y++) std::memcpy(a.cpu + size_t(y) * row, &px[size_t(y) * pitch], row);
    Transition(*tex, kDst);
    VkBufferImageCopy r{};
    r.bufferOffset = a.off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd_, a.buf, tex->image, kDst, 1, &r);
    Transition(*tex, kRead);
    return tex;
}

// CPU pixels of a color surface into its host target, scaled
void VulkanBackend::UploadTarget(Target& t, const Surface& s) {
    if (hud_copies_) HudLost("the CPU wrote a target after the copy");
    if (!hud_replay_) hud_unsafe_ = true;
    EyeNote(t.depth ? nullptr : &t, t.depth ? &t : nullptr, true);
    g_perf.rtups++;
    writes_++;
    TextureDesc d;
    if (!Describe(s.header, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    // after a Sync only the pixels the CPU changed go over the picture, which stays at render scale
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        LOG_FIRST(4, "vulkan: CPU pixels drawn over target %08X", t.data);
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    ImageRef tex = CreatePixelTexture(px, pitch, d.width, d.height);
    if (!tex) return;
    WriteRes(t, !over);
    SetBlitTarget(*t.res, t.w, t.h);
    float uv[4] = {0, 0, 1, 1};
    Blit(tex->view, uv, {.alpha = true, .rtv = t.fmt, .over = over});
    Retire(tex);
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
}

// the full screen triangle: cb at b0 and b1, views at t0 to t3 (a 2D dummy for none), the blit samplers
void VulkanBackend::DrawFullScreen(VkPipeline pso, const Alloc& cb, std::array<VkImageView, 4> views, VkSampler smp3,
                                   uint64_t cb_bytes, uint32_t vertices) {
    if (!pso) return;
    EnsureRendering();
    ForgetDrawCmd();
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
    Bindings b;
    b.cb[0] = b.cb[1] = {cb.buf, cb.off, cb_bytes};
    for (int i = 0; i < 4; i++) {
        b.view[i] = views[size_t(i)] ? views[size_t(i)] : dummy_2d_->view;
        b.smp[i] = blit_[i];
    }
    if (smp3) b.smp[3] = smp3;
    Push(b);
    vkCmdDraw(cmd_, vertices, 1, 0, 0);
}

void VulkanBackend::Blit(VkImageView src, const float uvrect[4], const BlitOptions& o) {
    Alloc cb = Upload(kPassCbBytes);
    float c[12] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3],
                   o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f, float(o.taps), o.mul,
                   o.power, o.level, float(o.cvd), 0.0f};
    std::memcpy(cb.cpu, c, sizeof(c));
    DrawFullScreen(EnsureBlitPipeline(o.rtv, o.over, o.samples), cb, {src, lut_->view, VK_NULL_HANDLE, VK_NULL_HANDLE});
}

// set when this thread compiled a shader (a spirv.bin miss) or a pipeline the driver's cache didn't have: the warm-up
// clears it before each record and tells the overlay (shader_record::g_work_real)
thread_local bool t_compiled = false;

const Spirv* VulkanBackend::Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash) {
    hash = SourceHash(src, entry, profile);
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.get();
    {
        std::lock_guard<std::mutex> lock(warm_.lock);
        auto w = warm_.blobs.find(hash);
        if (w != warm_.blobs.end()) {
            const Spirv* code = (blobs_[hash] = std::move(w->second)).get();
            warm_.blobs.erase(w);
            return code;
        }
    }
    Spirv code;
    std::string err;
    PerfScope perf_compile{g_perf.compile};
    g_perf.shaders++;
    auto t = std::chrono::steady_clock::now();
    bool ok = CompileCached(src, entry, profile, hash, code, err);
    // a compile runs on the frame that first needs the shader: log the ones long enough to be seen as a hitch
    if (double ms = SinceMs(t); ms > 20) LOGR("vulkan: %s compile took %.0f ms (%zu bytes of source)", profile, ms, src.size());
    if (!ok) {
        LOGE("vulkan: %s compile failed: %s", profile, err.c_str());
        LOGE("%s", src.c_str());
        blobs_[hash] = nullptr;
        return nullptr;
    }
    auto ref = std::make_shared<const Spirv>(std::move(code));
    blobs_[hash] = ref;
    return ref.get();
}

VkPipeline VulkanBackend::CreatePipeline(VkGraphicsPipelineCreateInfo& ci, const Spirv* const code[],
                                         const VkShaderStageFlagBits stages[], uint32_t n) const {
    VkShaderModule modules[4] = {};
    VkPipelineShaderStageCreateInfo si[4] = {};
    bool made = true;
    for (uint32_t i = 0; i < n; i++) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code[i]->size() * sizeof(uint32_t);
        mi.pCode = code[i]->data();
        made = made && vkCreateShaderModule(dev_, &mi, nullptr, &modules[i]) == VK_SUCCESS;
        si[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        si[i].stage = stages[i];
        si[i].module = modules[i];
        si[i].pName = "main";
    }
    VkPipeline p = VK_NULL_HANDLE;
    ci.stageCount = n;
    ci.pStages = si;
    ci.layout = layout_;
    // whether the driver found it in pipelines.vkc (1.3's creation feedback); without one it counts as compiled
    VkPipelineCreationFeedback fb{};
    VkPipelineCreationFeedbackCreateInfo fi{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
    fi.pPipelineCreationFeedback = &fb;
    const void* next = ci.pNext;
    if (core13_) {
        fi.pNext = ci.pNext;
        ci.pNext = &fi;
    }
    if (made && vkCreateGraphicsPipelines(dev_, pcache_, 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    ci.pNext = next;
    if (made && !(fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT &&
                  fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT))
        t_compiled = true;
    for (VkShaderModule m : modules) {
        if (m) vkDestroyShaderModule(dev_, m, nullptr);
    }
    return p;
}

// a full screen pass's pipeline: solid, no culling, one color target or a depth one
VkPipeline VulkanBackend::CreateFullScreenPipeline(const Spirv& vs, const Spirv& ps, const FullScreenDesc& d) const {
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkVertexInputBindingDescription room_bind{0, sizeof(room::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription room_attr[4] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(room::Vertex, p)},
        {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(room::Vertex, b)},
        {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(room::Vertex, uv)},
        {3, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(room::Vertex, lit)}};
    if (d.mesh) {
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &room_bind;
        vi.vertexAttributeDescriptionCount = 4;
        vi.pVertexAttributeDescriptions = room_attr;
    }
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VkSampleCountFlagBits(d.samples);
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (d.ds == 1) {
        ds.depthTestEnable = VK_TRUE;
        ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    } else if (d.ds == 3) {
        ds.depthTestEnable = VK_TRUE;
        ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_LESS;
    } else if (d.ds == 2) {
        ds.stencilTestEnable = VK_TRUE;
        ds.front = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFF,
                    1u << d.stencil_bit, 0};
        ds.back = ds.front;
    }
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = d.no_color ? 0 : 0xF;
    if (d.blend == 1) {
        // premultiplied color, the target keeps its alpha
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    } else if (d.blend == 2) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
        ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    }
    ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = d.color ? 1 : 0;
    cb.pAttachments = &ba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                            VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = uint32_t(std::size(dyn));
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = d.color ? 1 : 0;
    ri.pColorAttachmentFormats = &d.color;
    const VkFormat depth = d.depth_format != VK_FORMAT_UNDEFINED ? d.depth_format : depth_fmt_;
    ri.depthAttachmentFormat = d.depth ? depth : VK_FORMAT_UNDEFINED;
    ri.stencilAttachmentFormat = d.depth && HasStencil(depth) ? depth : VK_FORMAT_UNDEFINED;
    // a pipeline without this state ignores the rate image (its own rate is 1x1, the combiners keep it)
    VkPipelineFragmentShadingRateStateCreateInfoKHR rate{VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
    rate.fragmentSize = {1, 1};
    rate.combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
    rate.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
    if (d.foveated && rate_attach_) ri.pNext = &rate;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    if (pass_mode_) {
        // a render pass of these attachments in place of the rendering info (the rate state alone stays chained)
        ci.pNext = ri.pNext;
        ci.renderPass = CompatPass(&d.color, d.color ? 1 : 0, d.depth ? depth : VK_FORMAT_UNDEFINED, d.samples);
    }
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    const Spirv* code[3] = {&vs, &ps, nullptr};
    const VkShaderStageFlagBits stages[3] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                             VK_SHADER_STAGE_GEOMETRY_BIT};
    return CreatePipeline(ci, code, stages, 2);
}

VkPipeline VulkanBackend::EnsureBlitPipeline(VkFormat rtv, bool over, uint32_t samples) {
    auto& pso = blit_psos_[uint64_t(rtv) | uint64_t(over) << 32 | uint64_t(samples - 1) << 33];
    if (pso) return pso;
    uint64_t h;
    const Spirv* vs = Compile(kBlitGlsl, "vs", "vs_5_0", h);
    const Spirv* ps = Compile(kBlitGlsl, "psmain", "ps_5_0", h);
    if (!vs || !ps) return VK_NULL_HANDLE;
    pso = CreateFullScreenPipeline(*vs, *ps, {.color = rtv, .samples = samples, .blend = over ? 1 : 0});
    return pso;
}

// Pass's pipeline for the shader, kept in blit_psos_; null when it can't be made
VkPipeline VulkanBackend::EnsurePassPipeline(const char* glsl, const char* entry, VkFormat rtv, float blend) {
    uint64_t seed = uint64_t(rtv) << 1 | (blend >= 0 ? 1 : 0);
    uint64_t source_seed = Hash(glsl, std::strlen(glsl), seed);
    auto& pso = blit_psos_[Hash(entry, std::strlen(entry), source_seed)];
    if (pso) return pso;
    uint64_t h;
    const Spirv* vs = Compile(glsl, "vs", "vs_5_0", h);
    const Spirv* ps = Compile(glsl, entry, "ps_5_0", h);
    if (!vs || !ps) return VK_NULL_HANDLE;
    pso = CreateFullScreenPipeline(*vs, *ps, {.color = rtv, .blend = blend >= 0 ? 2 : 0});
    return pso;
}

VkPipeline VulkanBackend::EnsureXrScreenPipeline(VkFormat color, VkFormat depth, bool cover) {
    // a key off the blit pipelines' (which keep their formats in the low bits)
    const uint64_t key = 0x8000000000000000ull | uint64_t(cover) << 60 | uint64_t(color) << 20 | uint64_t(depth);
    auto& pso = blit_psos_[key];
    if (pso) return pso;
    uint64_t h;
    const Spirv* vs = Compile(kXrScreenGlsl, "vs", "vs_5_0", h);
    const Spirv* ps = Compile(kXrScreenGlsl, cover ? "cover" : "ps", "ps_5_0", h);
    if (!vs || !ps) return VK_NULL_HANDLE;
    pso = CreateFullScreenPipeline(*vs, *ps, {.color = color,
                                              .depth = depth != VK_FORMAT_UNDEFINED,
                                              .depth_format = depth,
                                              .samples = 1,
                                              .ds = depth != VK_FORMAT_UNDEFINED ? 1 : 0,
                                              .no_color = cover});
    return pso;
}

// the room's, with a depth test of its own (the screen is drawn over it, whatever it is)
VkPipeline VulkanBackend::EnsureXrRoomPipeline(VkFormat color, VkFormat depth) {
    if (depth == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
    const uint64_t key = 0xE000000000000000ull | uint64_t(room_rate_on_) << 60 | uint64_t(color) << 20 | uint64_t(depth);
    auto& pso = blit_psos_[key];
    if (pso) return pso;
    uint64_t h;
    const std::string src = kXrRoomGlsl;
    const Spirv* vs = Compile(src, "vs", "vs_5_0", h);
    const Spirv* ps = Compile(src, "ps", "ps_5_0", h);
    if (!vs || !ps) return VK_NULL_HANDLE;
    pso = CreateFullScreenPipeline(*vs, *ps, {.color = color, .depth = true, .depth_format = depth, .samples = 1, .ds = 3,
                                              .mesh = true, .foveated = room_rate_on_});
    return pso;
}

// the room's foveation: per eye, an image of the coarse pixels it is shaded in, full rate within 14 degrees of the way
// the eye looks ahead (no eye tracking), 2x2 to 28, 4x4 beyond (the room is small and close: its detail is lost on the periphery). Only the room's pipeline reads
// it; the screen over it is drawn at full rate. XBE_XR_FOVEATION=0 leaves it out.
void VulkanBackend::BuildRoomRate() {
    const char* e = diag::Env("XBE_XR_FOVEATION");
    if (!rate_attach_ || (e && *e == '0') || xr_render_w_ == 0 || xr_render_h_ == 0) return;
    xr::EyeView v[2] = {{{0, 0, 0}, {0, 0, 0, 1}, -0.9f, 0.8f, 0.8f, -0.9f}, {{0, 0, 0}, {0, 0, 0, 1}, -0.8f, 0.9f, 0.8f, -0.9f}};
    xr::EyeViews(v, 2);
    const uint32_t t = rate_texel_;
    const uint32_t tw = (xr_render_w_ + t - 1) / t, th = (xr_render_h_ + t - 1) / t;
    auto exponent = [](uint32_t n) { return n >= 4 ? 2u : n >= 2 ? 1u : 0u; };
    const uint32_t max_w = exponent(rate_max_.width), max_h = exponent(rate_max_.height);
    uint32_t counts[3] = {};
    for (int eye = 0; eye < 2; eye++) {
        ImageRef im = NewImage({.fmt = VK_FORMAT_R8_UINT, .w = tw, .h = th,
                                .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!im) {
            for (ImageRef& r : room_rate_) r.reset();
            return;
        }
        Alloc a = Upload(tw * th, 16);
        const float tl = std::tan(v[eye].angleLeft), tr = std::tan(v[eye].angleRight);
        const float tu = std::tan(v[eye].angleUp), td = std::tan(v[eye].angleDown);
        for (uint32_t y = 0; y < th; y++) {
            for (uint32_t x = 0; x < tw; x++) {
                const float u = std::min((float(x) + 0.5f) * float(t) / float(xr_render_w_), 1.0f);
                const float w = std::min((float(y) + 0.5f) * float(t) / float(xr_render_h_), 1.0f);
                const float px = tl + u * (tr - tl), py = tu + w * (td - tu);
                const float degrees = std::atan(std::hypot(px, py)) * (180.0f / 3.14159265f);
                const uint32_t level = degrees < 14.0f ? 0u : degrees < 28.0f ? 1u : 2u;
                counts[level]++;
                a.cpu[y * tw + x] = uint8_t((std::min(level, max_w) << 2) | std::min(level, max_h));
            }
        }
        VkBufferImageCopy r{};
        r.bufferOffset = a.off;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {tw, th, 1};
        Transition(*im, kDst);
        vkCmdCopyBufferToImage(cmd_, a.buf, im->image, kDst, 1, &r);
        Transition(*im, VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR);
        room_rate_[eye] = std::move(im);
    }
    room_rate_on_ = true;
    LOGI("vulkan: the VR room is foveated: %ux%u tiles of %u, %.0f%% full rate, %.0f%% half, %.0f%% quarter", tw, th, t,
         100.0f * counts[0] / float(counts[0] + counts[1] + counts[2]),
         100.0f * counts[1] / float(counts[0] + counts[1] + counts[2]),
         100.0f * counts[2] / float(counts[0] + counts[1] + counts[2]));
}

// VR theater mode's room, once, on the frame thread with the commands being recorded: the pack decoded, its textures
// and vertices on the GPU, the pipelines. A pack that does not decode leaves the box shell alone.
void VulkanBackend::BuildRoom() {
    if (room_built_ || !xr::Active() || xr_depth_fmt_ == VK_FORMAT_UNDEFINED) return;
    room_built_ = true;
    const auto t0 = std::chrono::steady_clock::now();
    if (!room::Load(room_scene_)) room_scene_ = {};
    if (!room_scene_.groups.empty()) {
        BuildRoomRate();
        room_mesh_pso_ = EnsureXrRoomPipeline(xr_color_fmt_, xr_depth_fmt_);
        SamplerDesc sd{};
        sd.mag = sd.min = VK_FILTER_LINEAR;
        sd.mip = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sd.u = sd.v = sd.w = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sd.max_lod = 12.0f;
        sd.aniso = 4;
        room_smp_ = MakeSampler(sd);
        const VkDeviceSize vb = room_scene_.vertices.size() * sizeof(room::Vertex), ib = room_scene_.indices.size() * 4;
        room_vb_ = NewBuffer(vb, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false);
        room_ib_ = NewBuffer(ib, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, false);
        bool ok = room_vb_ && room_ib_ && room_vb_->map && room_ib_->map && room_mesh_pso_ && room_smp_;
        if (ok) {
            std::memcpy(room_vb_->map, room_scene_.vertices.data(), vb);
            std::memcpy(room_ib_->map, room_scene_.indices.data(), ib);
            for (const room::Texture& t : room_scene_.textures) {
                ImageRef im = NewImage({.fmt = VK_FORMAT_R8G8B8A8_SRGB, .w = t.w, .h = t.h, .levels = t.levels});
                if (!im) {
                    ok = false;
                    break;
                }
                uint64_t bytes = 0;
                for (uint32_t l = 0; l < t.levels; l++) bytes += (uint64_t(std::max(t.w >> l, 1u)) * std::max(t.h >> l, 1u) * 4 + 15) & ~uint64_t(15);
                Alloc a = Upload(bytes, 16);
                VkBufferImageCopy r[16] = {};
                uint64_t at = 0, src = 0;
                for (uint32_t l = 0; l < t.levels; l++) {
                    const uint32_t lw = std::max(t.w >> l, 1u), lh = std::max(t.h >> l, 1u);
                    const size_t size = size_t(lw) * lh * 4;
                    std::memcpy(a.cpu + at, t.texels.data() + src, size);
                    r[l].bufferOffset = a.off + at;
                    r[l].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
                    r[l].imageExtent = {lw, lh, 1};
                    at += (size + 15) & ~size_t(15);
                    src += size;
                }
                Transition(*im, kDst);
                vkCmdCopyBufferToImage(cmd_, a.buf, im->image, kDst, t.levels, r);
                Transition(*im, kRead);
                room_tex_.push_back(std::move(im));
            }
        }
        if (!ok) {
            LOGE("vulkan: the room could not be put on the GPU; the screen is shown in the void");
            room_scene_.groups.clear();
            room_tex_.clear();
        }
        for (room::Texture& t : room_scene_.textures) std::vector<uint8_t>().swap(t.texels);
    }
    room_pending_ = true;
    LOGI("vulkan: the VR room: %zu groups, %zu textures, %zu vertices, %.0f ms", room_scene_.groups.size(), room_tex_.size(),
         room_scene_.vertices.size(), SinceMs(t0));
}

// once the commands holding the room's uploads are submitted: the presenter may draw it, after the timeline value
void VulkanBackend::PublishRoom() {
    if (!room_pending_) return;
    room_pending_ = false;
    room_value_.store(fence_value_);
    room_ready_.store(true);
}

void VulkanBackend::MixEyes(Image& target, VkImageView left, VkImageView right, const float lrect[4], const float rrect[4],
                            int mode, float red, float green, float blue, float crosstalk, int style, bool test,
                            float brightness) {
    const float c[20] = {lrect[0], lrect[1], lrect[2], lrect[3], rrect[0], rrect[1], rrect[2], rrect[3], float(mode), red,
                         float(style), blue, crosstalk, 0, test ? 1.0f : 0.0f, 0,
                         green, brightness, 0, 0};
    Alloc cb = Upload(kPassCbBytes);
    std::memcpy(cb.cpu, c, sizeof(c));
    DrawFullScreen(EnsurePassPipeline(kStereoMixGlsl, "ps", target.format, -1), cb, {left, right, VK_NULL_HANDLE, VK_NULL_HANDLE});
}

// a full screen pass into target: src are t0 to t2, p's floats (8 unless said) are b1, blend >= 0 blends by that factor
void VulkanBackend::Pass(const char* glsl, const char* entry, VkFormat rtv, Image& target, uint32_t w, uint32_t h,
                         const VkImageView src[3], const float* p, float blend, uint32_t floats, VkImageView src3,
                         VkSampler smp3, const VkRect2D* box) {
    writes_++;
    VkPipeline pso = EnsurePassPipeline(glsl, entry, rtv, blend);
    if (!pso) return;
    // past kPassCbBytes only for constants that need it (g_world_effect's)
    const uint64_t bytes = std::max<uint64_t>(kPassCbBytes, (uint64_t(floats) * sizeof(float) + 255) & ~uint64_t(255));
    Alloc cb = Upload(bytes);
    std::memcpy(cb.cpu, p, floats * sizeof(float));
    SetTargets(&target, nullptr);
    SetFullViewport(w, h);
    if (box)
        SetScissor(box->offset.x, box->offset.y, box->offset.x + int32_t(box->extent.width),
                   box->offset.y + int32_t(box->extent.height));
    if (blend >= 0) {
        float f[4] = {blend, blend, blend, blend};
        ForgetDrawCmd();
        vkCmdSetBlendConstants(cmd_, f);
    }
    DrawFullScreen(pso, cb, {src[0], src[1], src[2], src3}, smp3, bytes);
    bound_rt_ = bound_ds_ = nullptr;
}

// the depth target's bytes as color, drawn again each time a draw reads them; null when there is no memory for it.
// furred, when set, is the frame with fur's mark in its alpha, for fur to lend its depth (kDepthBytesGlsl)
Image* VulkanBackend::DepthBytes(Target& z, uint32_t format, Target* furred) {
    if (!z.zb) {
        z.zb = NewImage({.w = z.w, .h = z.h,
                         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT});
        if (!z.zb) return nullptr;
    }
    uint32_t at = cap_i_;
    if (cap_) fprintf(cap_, "%04u depth bytes %08X format %X\n", cap_i_++, z.data, format);
    ResolveSamples(z);
    Transition(*z.res, kRead);
    VkImageView src[3] = {z.res->depth_view, z.res->stencil_view, VK_NULL_HANDLE};
    float p[8] = {};
    DepthByteOrder(format, p);
    p[7] = g_outlines.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
    if (furred && furred->res && furred != &z && z.w && z.gw) {
        ResolveSamples(*furred);
        Transition(*furred->res, kRead);
        src[2] = furred->res->view;
        p[4] = 1;
        p[5] = float(furred->w) / float(z.w);
        p[6] = std::max(float(z.w) / float(z.gw), 1.0f);
    }
    Pass(kDepthBytesGlsl, "psmain", kBgra, *z.zb, z.w, z.h, src, p, -1);
    Transition(*z.zb, kRead);
    // the bytes as the draw reads them, at the target's own size (alpha kept: the 32 bit BMP holds it)
    if (cap_) {
        char name[48];
        snprintf(name, sizeof(name), "%04u_zbytes_%08X_%X", at, z.data, format);
        CapSave({.res = z.zb.get(), .view = z.zb->view, .w = z.w, .h = z.h}, name);
    }
    return z.zb.get();
}

// a copy of the target to read while drawing to it
Image* VulkanBackend::Feedback(Target& t) {
    if (!t.fb) {
        t.fb = NewImage({.fmt = t.fmt, .w = t.w, .h = t.h});
        if (!t.fb) return nullptr;
    }
    ResolveSamples(t);
    Transition(*t.res, kSrc);
    Transition(*t.fb, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t.w, t.h, 1};
    vkCmdCopyImage(cmd_, t.res->image, kSrc, t.fb->image, kDst, 1, &r);
    Transition(*t.fb, kRead);
    return t.fb.get();
}

VkPipeline VulkanBackend::CreateDrawPipeline(const PsoKey& k, const PipeExtra& ex, const Spirv& vs, const Spirv& ps,
                                             const Spirv* gs, const Spirv* hs, const Spirv* dms, uint32_t viewports) const {
    // vertex attributes at their registers' locations, each buffer's stride set as it is bound
    VkVertexInputAttributeDescription attr[16];
    VkVertexInputBindingDescription bind[16];
    uint32_t na = 0;
    uint32_t nb = 0;
    uint32_t seen = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        uint32_t e = k.elements[r];
        uint32_t buffer = (e >> 8) & 0xFF;
        attr[na++] = {r, buffer, VkFormatOf(e & 0xFF), e >> 16};
        if (!((seen >> buffer) & 1)) {
            seen |= 1u << buffer;
            bind[nb++] = {buffer, eds_ ? 0 : ex.strides[buffer & 15], VK_VERTEX_INPUT_RATE_VERTEX};
        }
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = nb;
    vi.pVertexBindingDescriptions = bind;
    vi.vertexAttributeDescriptionCount = na;
    vi.pVertexAttributeDescriptions = attr;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = TopologyClass(k.topo);
    if (!eds_) {  // the draw's own: a strip or a list of its class
        if (k.topo == uint32_t(Topology::Lines)) ia.topology = ex.strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        else if (ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && ex.strip) ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    }
#ifdef __APPLE__
    // Metal always restarts strips at the all-ones index and MoltenVK warns on every strip draw when the pipeline says
    // otherwise; the topology is dynamic, so say it here
    ia.primitiveRestartEnable = VK_TRUE;
#endif
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = viewports;
    // a point is drawn as its whole console pixel by the geometry shader, solid, front facing and never culled
    bool points = k.topo == uint32_t(Topology::Points);
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = k.fill == kFillWireframe && non_solid_ && !points ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    // culling, winding, depth and stencil are dynamic (SetDynamic): the pipeline is the same for every object
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    if (!eds_) {  // as SetDynamic would set them
        rs.cullMode = k.cull && !points ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        rs.frontFace = k.ccw && !points ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    }
    rs.depthBiasEnable = k.zbias || k.zslope ? VK_TRUE : VK_FALSE;
    rs.depthBiasConstantFactor = float(k.zbias);
    rs.depthBiasSlopeFactor = k.zslope;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VkSampleCountFlagBits(std::max(k.samples, 1u));
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (!eds_) {  // as SetDynamic would set them (the masks and the reference stay dynamic)
        ds.depthTestEnable = k.zen;
        ds.depthWriteEnable = k.zwrite;
        ds.depthCompareOp = Cmp(k.zfunc);
        ds.stencilTestEnable = k.sten;
        ds.front = {StencilOp(k.sfail), StencilOp(k.spass), StencilOp(k.szfail), Cmp(k.sfunc), 0, 0, 0};
        ds.back = ds.front;
    }
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = k.blend;
    ba.srcColorBlendFactor = Blend(k.src, false);
    ba.dstColorBlendFactor = Blend(k.dst, false);
    ba.colorBlendOp = BlendOp(k.op);
    ba.srcAlphaBlendFactor = Blend(k.src, true);
    ba.dstAlphaBlendFactor = Blend(k.dst, true);
    ba.alphaBlendOp = BlendOp(k.op);
    ba.colorWriteMask = k.wmask & 0xF;  // RGBA bits, as KeyBlend packs them
    if (k.wmask & kWmaskAlphaMax) {
        if (!k.blend) {
            ba.blendEnable = VK_TRUE;
            ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            ba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            ba.colorBlendOp = VK_BLEND_OP_ADD;
        }
        ba.srcAlphaBlendFactor = ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;  // MAX ignores them
        ba.alphaBlendOp = VK_BLEND_OP_MAX;
    }
    // the velocity beside the colour (kWmaskVel): no blend, the pixel shader's second output where it writes it
    VkPipelineColorBlendAttachmentState attachments[2] = {ba, {}};
    attachments[1].colorWriteMask = k.wmask & kWmaskVelWrite ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT : 0;
    const bool velocity = k.has_rt && (k.wmask & kWmaskVel);
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = k.has_rt ? (velocity ? 2 : 1) : 0;
    cb.pAttachments = attachments;
    // the strides only with buffers to bind: a draw without vertex inputs binds none to set them
    // without extended dynamic state the first nine (the last of them the strides) are in the pipeline: the three before
    // them stay, the stencil masks and the reference too
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT,           VK_DYNAMIC_STATE_SCISSOR,
                            VK_DYNAMIC_STATE_BLEND_CONSTANTS,    VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                            VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_CULL_MODE,
                            VK_DYNAMIC_STATE_FRONT_FACE,         VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                            VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = eds_ ? uint32_t(std::size(dyn)) - (nb ? 0 : 1) : 6;  // the strides only with buffers to bind
    dy.pDynamicStates = dyn;
    VkFormat color[2] = {VkFormatOf(k.rtfmt), VK_FORMAT_R16G16_SFLOAT};
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = k.has_rt ? (velocity ? 2 : 1) : 0;
    ri.pColorAttachmentFormats = color;
    ri.depthAttachmentFormat = k.has_ds ? depth_fmt_ : VK_FORMAT_UNDEFINED;
    ri.stencilAttachmentFormat = k.has_ds && HasStencil(depth_fmt_) ? depth_fmt_ : VK_FORMAT_UNDEFINED;
    // shaded once per 2x1 or 2x2 pixels (kWmaskCoarseWide / kWmaskCoarseTall), where the GPU covers that many samples
    VkPipelineFragmentShadingRateStateCreateInfoKHR rate{VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
    rate.fragmentSize = {k.wmask & kWmaskCoarseWide ? 2u : 1u, k.wmask & kWmaskCoarseTall ? 2u : 1u};
    rate.combinerOps[0] = rate.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
    const uint32_t coarse = rate.fragmentSize.width * rate.fragmentSize.height;
    if (shading_rate_ && coarse > 1 && coarse * std::max(k.samples, 1u) <= rate_samples_) ri.pNext = &rate;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    if (pass_mode_) {
        ci.pNext = ri.pNext;
        ci.renderPass = CompatPass(color, ri.colorAttachmentCount, ri.depthAttachmentFormat, std::max(k.samples, 1u));
    }
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    bool patches = k.topo == uint32_t(Topology::Patches);
    VkPipelineTessellationStateCreateInfo ts{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO};
    ts.patchControlPoints = 3;
    if (patches) {
        if (!hs || !dms) return VK_NULL_HANDLE;
        ci.pTessellationState = &ts;
        const Spirv* code[4] = {&vs, &ps, hs, dms};
        const VkShaderStageFlagBits stages[4] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                 VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                                 VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT};
        return CreatePipeline(ci, code, stages, 4);
    }
    const Spirv* code[3] = {&vs, &ps, gs};
    const VkShaderStageFlagBits stages[3] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                             VK_SHADER_STAGE_GEOMETRY_BIT};
    return CreatePipeline(ci, code, stages, points && gs ? 3 : 2);
}

app::Scale VulkanBackend::PointScale() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw || !t->gh) return {1, 1};
    return {float(t->w) / float(t->gw), float(t->h) / float(t->gh)};
}

PipeExtra VulkanBackend::ExtraFor(const Assembled& a, const PsoKey& k) const {
    PipeExtra ex;
    if (eds_) return ex;
    ex.strip = a.strip ? 1 : 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        const uint32_t buffer = (k.elements[r] >> 8) & 0xFF;
        if (buffer < 16 && buffer < a.buffer_count) ex.strides[buffer] = a.buffers[buffer].stride;
    }
    return ex;
}

// a draw's strides are the ones its kept draw's pipeline has
bool VulkanBackend::StridesMatch(const Assembled& a, const PsoKey& k, const PipeExtra& ex) const {
    if (eds_) return true;
    const PipeExtra now = ExtraFor(a, k);
    return std::memcmp(now.strides, ex.strides, sizeof(now.strides)) == 0;
}

void VulkanBackend::CmdBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkBuffer* bufs,
                                         const VkDeviceSize* offs, const VkDeviceSize* sizes,
                                         const VkDeviceSize* strides) const {
    if (eds_) vkCmdBindVertexBuffers2(cmd, first, n, bufs, offs, sizes, strides);
    else vkCmdBindVertexBuffers(cmd, first, n, bufs, offs);  // the strides are the pipeline's
}

void VulkanBackend::CmdSetTopology(VkCommandBuffer cmd, VkPrimitiveTopology topo) const {
    if (eds_) vkCmdSetPrimitiveTopology(cmd, topo);  // else the pipeline's
}

VkPipeline VulkanBackend::EnsurePipeline(const PsoKey& full, const PipeExtra& ex, const DrawShaders& sh) {
    const PsoKey k = KeyOfPipeline(full);
    if (last_pso_ok_ && std::memcmp(&k, &last_pso_key_, sizeof(k)) == 0 &&
        std::memcmp(&ex, &last_pso_extra_, sizeof(ex)) == 0)
        return last_pso_;
    last_pso_ = FindPipeline(k, ex, sh);
    last_pso_key_ = k;
    last_pso_extra_ = ex;
    last_pso_ok_ = true;
    return last_pso_;
}

// k: PipelineKey's
VkPipeline VulkanBackend::FindPipeline(const PsoKey& k, const PipeExtra& ex, const DrawShaders& sh) {
    uint64_t h = Hash(&k, sizeof(k));
    if (!eds_) h = Hash(&ex, sizeof(ex), h);
    auto it = psos_.find(h);
    if (it != psos_.end()) return it->second;
    // not recorded without extended dynamic state: a record keeps the key without its culling, depth and stencil, and
    // the pipelines made from it ahead (WarmPipelines) would be other ones
    if (eds_) {
        PipelineEntry e = MakePipelineEntry(k, sh);
        record_.Add(shader_record::kPipeline, &e, sizeof(e));
    }
    VkPipeline pso = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(warm_.lock);
        auto w = warm_.psos.find(h);
        if (w != warm_.psos.end()) {
            pso = w->second;
            warm_.psos.erase(w);
        }
    }
    if (!pso) {
        uint64_t gh;
        const Spirv* gs = k.topo == uint32_t(Topology::Points) && !g_point_size
                              ? Compile(PointGlsl(), "main", "gs_5_0", gh)
                              : nullptr;
        // a point list needs the geometry shader that sizes its points, or the vertex shader's size (g_point_size)
        if (k.topo == uint32_t(Topology::Points) && !gs && !g_point_size) {
            psos_[h] = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        const Spirv *hs = nullptr, *ds = nullptr;
        if (k.topo == uint32_t(Topology::Patches)) {
            std::string tess = TessGlsl(sh.shading);
            hs = Compile(tess, "hs", "hs_5_0", gh);
            ds = Compile(tess, "ds", "ds_5_0", gh);
        }
        g_perf.psos++;
        auto t = std::chrono::steady_clock::now();
        pso = CreateDrawPipeline(k, ex, *sh.vs_code, *sh.ps_code, gs, hs, ds);
        if (!pso) LOGE("vulkan: pipeline creation failed");
        if (double ms = SinceMs(t); ms > 20) LOGR("vulkan: pipeline creation took %.0f ms", ms);
    }
    psos_[h] = pso;
    return pso;
}

bool VulkanBackend::CompileCached(const std::string& src, const char* entry, const char* profile, uint64_t hash,
                                  Spirv& out, std::string& err) {
    if (spirv_.Find(hash, out)) return true;
    t_compiled = true;
    if (!CompileSpirv(src, entry, profile, out, err)) return false;
    spirv_.Add(hash, out);
    return true;
}

void VulkanBackend::OpenDiskCaches() {
    const std::filesystem::path dir = app::CacheDir();
    pcache_write_ = app::Instance() <= 1;
    // spirv.bin: g_spirv_1_6 is set by now (PickDevice)
    const glslang::Version gv = glslang::GetVersion();
    const uint32_t flags = (g_spirv_1_6 ? 1u : 0u) | (g_point_size ? 2u : 0u) | (g_invariant_position ? 4u : 0u);
    const uint32_t stamp_in[5] = {kSpirvRevision, flags, uint32_t(gv.major), uint32_t(gv.minor), uint32_t(gv.patch)};
    spirv_.Open(dir, Hash(stamp_in, sizeof(stamp_in)), pcache_write_);
    // pipelines.vkc: handed to the driver only when its header names this device, as some drivers trust it blindly.
    // Not on MoltenVK (a portability implementation): its vkCreatePipelineCache sat over 12 s on a 28 MB one (a black
    // window at start), and the system's Metal cache keeps the GPU's code; it is neither read nor saved there, and
    // one from runs before is removed
    std::vector<uint8_t> b;
    if (portability_) {
        std::error_code ec;
        if (std::filesystem::remove(dir / "pipelines.vkc", ec)) LOGR("vulkan: pipelines.vkc of runs before removed (MoltenVK)");
    } else {
        b = shader_record::ReadFile(dir / "pipelines.vkc");
    }
    bool usable = false;
    if (b.size() >= 16 + VK_UUID_SIZE) {
        uint32_t h[4];
        std::memcpy(h, b.data(), sizeof(h));
        usable = h[0] >= 16 + VK_UUID_SIZE && h[0] <= b.size() && h[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                 h[2] == props_.vendorID && h[3] == props_.deviceID &&
                 !std::memcmp(b.data() + 16, props_.pipelineCacheUUID, VK_UUID_SIZE);
    }
    if (!b.empty() && !usable) LOGI("vulkan: pipelines.vkc is from another device or driver, starting it over");
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (usable) {
        ci.initialDataSize = b.size();
        ci.pInitialData = b.data();
    }
    if (vkCreatePipelineCache(dev_, &ci, nullptr, &pcache_) != VK_SUCCESS) {
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        if (vkCreatePipelineCache(dev_, &ci, nullptr, &pcache_) != VK_SUCCESS) pcache_ = VK_NULL_HANDLE;
        usable = false;
    }
    pcache_saved_ = usable ? b.size() : 0;
    LOGI("vulkan: pipeline cache %s (%zu KB)", usable ? "loaded" : "empty", usable ? b.size() / 1024 : size_t(0));
}

// pipelines.vkc as the driver's cache now is; the warm-up's thread and the destructor, when it grew
void VulkanBackend::SavePipelineCache() {
    if (!pcache_ || !pcache_write_ || portability_) return;  // not on MoltenVK (OpenDiskCaches)
    std::lock_guard<std::mutex> g(pcache_save_);
    size_t n = 0;
    if (vkGetPipelineCacheData(dev_, pcache_, &n, nullptr) != VK_SUCCESS || !n || n == pcache_saved_) return;
    std::vector<uint8_t> data(n);
    if (vkGetPipelineCacheData(dev_, pcache_, &n, data.data()) != VK_SUCCESS) return;
    if (shader_record::WriteFile(app::CacheDir() / "pipelines.vkc", data.data(), n)) pcache_saved_ = n;
    else LOGW("vulkan: can't write pipelines.vkc");
}

void VulkanBackend::StartWarmUp() {
    // a second instance on this PC shares the files: it reads them only
    record_.Open(app::CacheDir(), RecordLayout(), app::Instance() <= 1);
    std::vector<shader_record::Entry> entries = record_.TakeEntries();
    warm_programs_ = record_.TakePrograms();
    if (!app::Get().shader_warmup) return;
    const shader_gen::Context ctx = WarmContext();
    warm_stamp_ = shader_gen::Stamp(ctx);
    warm_.running = true;
    warm_.thread = std::thread([this, e = std::move(entries), p = warm_programs_, ctx]() mutable {
        WarmUp(std::move(e), std::move(p), ctx);
        warm_.running = false;
    });
}

// what the disc's records depend on (gpu/shader_gen.h): the frame's targets and what the device can do
shader_gen::Context VulkanBackend::WarmContext() const {
    shader_gen::Context ctx;
    ctx.samples = msaa_;
    ctx.tess = tess_;
    ctx.vrs = shading_rate_;
    return ctx;
}

// the warm-up again once the settings menu has shut on settings that draw with other shaders (MSAA, fog, a shading on
// or off), so they are made now and not as first drawn. A few frames after, for ApplySettings to have settled; one
// still running for the old settings is stopped, and waited for over further frames
void VulkanBackend::CheckWarmUp() {
    if (shader_record::g_settings_closed.exchange(false)) warm_check_ = 3;
    if (!warm_check_ || (warm_check_ > 1 && --warm_check_)) return;
    const shader_gen::Context ctx = WarmContext();
    const uint64_t stamp = shader_gen::Stamp(ctx);
    if (!app::Get().shader_warmup || stamp == warm_stamp_) {
        warm_check_ = 0;
        return;
    }
    if (warm_.running) {
        warm_.stop = true;
        warm_stamp_ = 0;
        return;
    }
    if (warm_.thread.joinable()) warm_.thread.join();
    warm_.stop = false;
    warm_check_ = 0;
    warm_stamp_ = stamp;
    warm_.running = true;
    LOGR("shaders: the settings changed, warming up again");
    warm_.thread = std::thread([this, p = warm_programs_, ctx]() mutable {
        // shaders.rec as it now is, this run's records too (one half written ends the read)
        std::vector<shader_record::Entry> entries;
        shader_record::ReadRecords(app::CacheDir() / "shaders.rec", RecordLayout(), entries);
        WarmUp(std::move(entries), std::move(p), ctx);
        warm_.running = false;
    });
}

void VulkanBackend::WarmUp(std::vector<shader_record::Entry> entries, shader_record::Programs programs,
                           shader_gen::Context ctx) {
    struct Done {
        ~Done() { shader_record::SetWork(shader_record::Work::None); }
    } done;
    shader_record::AddDiscPrograms(programs);  // the recorded vertex programs this machine hasn't run yet
    // the disc's records beside the recorded ones: kept from a run before, or made after those are (a first run)
    std::unordered_set<uint64_t> ids;
    for (const auto& e : entries) ids.insert(e.id);
    AddBaseShaders(entries, ids, ctx.samples);
    std::vector<shader_record::Entry> disc;
    const bool kept = shader_gen::Load(ctx, false, warm_.stop, disc);
    for (auto& e : disc)
        if (ids.insert(e.id).second) entries.push_back(std::move(e));
    std::unordered_map<uint64_t, WarmShader> made;
    WarmEntries(entries, programs, made, kept ? "recorded and disc" : "recorded");
    if (kept || warm_.stop) return;
    shader_record::SetWork(shader_record::Work::Generating);
    if (!shader_gen::Load(ctx, true, warm_.stop, disc)) return;
    std::vector<shader_record::Entry> fresh;
    for (auto& e : disc)
        if (ids.insert(e.id).second) fresh.push_back(std::move(e));
    WarmEntries(fresh, programs, made, "disc");
}

// app::GameInfo::base_shaders, those not among ids yet. They are recorded at one sample: with multisampling each of
// their pipelines is also made at the frame's samples, as one of them may draw to the frame
void VulkanBackend::AddBaseShaders(std::vector<shader_record::Entry>& entries, std::unordered_set<uint64_t>& ids,
                                   uint32_t samples) {
    std::vector<shader_record::Entry> base;
    if (!app::kGame.base_shaders) return;
    if (!shader_record::ReadRecords(app::kGame.base_shaders, app::kGame.base_shaders_size, kRecordLayout, base)) {
        LOGR("shaders: the shipped records are of another layout, left out");
        return;
    }
    const size_t before = entries.size();
    for (auto& e : base) {
        if (samples > 1 && e.kind == shader_record::kPipeline && e.bytes.size() == sizeof(PipelineEntry)) {
            PipelineEntry p;
            std::memcpy(&p, e.bytes.data(), sizeof(p));
            if (p.k.samples == 1) {
                p.k.samples = samples;
                const uint64_t id = shader_record::Id(e.kind, &p, sizeof(p));
                if (ids.insert(id).second) {
                    const auto* b = reinterpret_cast<const uint8_t*>(&p);
                    entries.push_back({e.kind, id, std::vector<uint8_t>(b, b + sizeof(p))});
                }
            }
        }
        if (ids.insert(e.id).second) entries.push_back(std::move(e));
    }
    LOGR("shaders: %zu of %zu shipped records added", entries.size() - before, base.size());
}

void VulkanBackend::WarmEntries(const std::vector<shader_record::Entry>& entries,
                                const shader_record::Programs& programs,
                                std::unordered_map<uint64_t, WarmShader>& made, const char* what) {
    if (entries.empty()) return;
    auto t = std::chrono::steady_clock::now();
    std::vector<const shader_record::Entry*> shaders, pipelines;
    for (const auto& e : entries)
        (e.kind == shader_record::kPipeline || e.kind == shader_record::kMotionPipeline ? pipelines : shaders)
            .push_back(&e);
    const size_t before = made.size();
    shader_record::SetWork(shader_record::Work::Compiling, uint32_t(entries.size()));
    WarmShaders(shaders, programs, made);
    size_t psos = WarmPipelines(pipelines, made);
    if (!warm_.stop) SavePipelineCache();
    LOGR("shaders: made %zu of %zu %s shaders and %zu of %zu pipelines ahead in %.0f ms%s", made.size() - before,
         shaders.size(), what, psos, pipelines.size(), SinceMs(t), warm_.stop ? ", stopped" : "");
}

// vertex shaders of programs this machine has not run yet are left out: shader_programs.bin has no words for them
void VulkanBackend::WarmShaders(const std::vector<const shader_record::Entry*>& list,
                                const shader_record::Programs& programs,
                                std::unordered_map<uint64_t, WarmShader>& made) {
    std::mutex made_lock;
    ParallelFor(list.size(), warm_.stop, [&](size_t i) {
        // counted for the overlay however it ends
        struct Tick {
            Tick() { t_compiled = false; }
            ~Tick() {
                if (t_compiled) shader_record::g_work_real.store(true, std::memory_order_relaxed);
                shader_record::g_work_done.fetch_add(1, std::memory_order_relaxed);
            }
        } tick;
        const shader_record::Entry& e = *list[i];
        static const std::vector<uint32_t> none;
        std::string src;
        const char* profile = "vs_5_0";
        if (e.kind == shader_record::kVertex && e.bytes.size() == sizeof(shader_record::VertexEntry)) {
            shader_record::VertexEntry v;
            std::memcpy(&v, e.bytes.data(), sizeof(v));
            if (v.shading > g_program_shading.size()) return;
            auto p = programs.find(v.program);
            if (v.program && p == programs.end()) return;
            src = VertexGlsl(v, v.program ? p->second : none);
        } else if (e.kind == shader_record::kPixel && e.bytes.size() == sizeof(PixelKey)) {
            PixelKey pk;
            std::memcpy(&pk, e.bytes.data(), sizeof(pk));
            if (pk.shading > g_program_shading.size()) return;
            src = PixelGlsl(pk);
            profile = "ps_5_0";
        } else {
            return;
        }
        Spirv code;
        std::string err;
        uint64_t hash = SourceHash(src, "main", profile);
        if (!CompileCached(src, "main", profile, hash, code, err)) return;
        auto ref = std::make_shared<const Spirv>(std::move(code));
        {
            std::lock_guard<std::mutex> lock(warm_.lock);
            warm_.blobs.emplace(hash, ref);
        }
        std::lock_guard<std::mutex> lock(made_lock);
        made[e.id] = {hash, std::move(ref)};
    });
}

// the pipelines whose shaders WarmShaders made, how many were made
size_t VulkanBackend::WarmPipelines(const std::vector<const shader_record::Entry*>& list,
                                    const std::unordered_map<uint64_t, WarmShader>& made) {
    if (!eds_) return 0;  // the records have no culling, depth or stencil in their keys (FindPipeline)
    Spirv gs;
    std::string err;
    const std::string point_src = PointGlsl();
    bool have_gs = !g_point_size &&
                   CompileCached(point_src, "main", "gs_5_0", SourceHash(point_src, "main", "gs_5_0"), gs, err);
    std::atomic<size_t> n{0};
    ParallelFor(list.size(), warm_.stop, [&](size_t i) {
        // counted for the overlay however it ends
        struct Tick {
            Tick() { t_compiled = false; }
            ~Tick() {
                if (t_compiled) shader_record::g_work_real.store(true, std::memory_order_relaxed);
                shader_record::g_work_done.fetch_add(1, std::memory_order_relaxed);
            }
        } tick;
        const shader_record::Entry& e = *list[i];
        if (e.bytes.size() != sizeof(PipelineEntry)) return;
        PipelineEntry p;
        std::memcpy(&p, e.bytes.data(), sizeof(p));
        auto vs = made.find(p.vs_id);
        auto ps = made.find(p.ps_id);
        if (vs == made.end() || ps == made.end()) return;
        PsoKey k;
        std::memcpy(&k, &p.k, sizeof(k));  // padding included, as EnsurePipeline hashes it
        k.vs = vs->second.hash;
        k.ps = ps->second.hash;
        bool points = k.topo == uint32_t(Topology::Points);
        if (points && !have_gs && !g_point_size) return;
        if (k.topo == uint32_t(Topology::Patches)) return;  // made as drawn: the record keeps no shading entry
        VkPipeline pso = CreateDrawPipeline(k, {}, *vs->second.code, *ps->second.code, points && have_gs ? &gs : nullptr);
        if (!pso) return;
        std::lock_guard<std::mutex> lock(warm_.lock);
        if (!warm_.psos.emplace(Hash(&k, sizeof(k)), pso).second) {
            vkDestroyPipeline(dev_, pso, nullptr);
            return;
        }
        n++;
    });
    return n;
}

Image* VulkanBackend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t,
                                        DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    if (EyeNoting()) EyeRead(t);
    if (&t == draw_ds_) return nullptr;
    bool feedback = &t == draw_rt_;
    if (!t.depth && LatchCpuWrite(t)) {
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    stages.rt[stage] = true;
    Target* rt = FindTarget(s.rt, false);
    // half a texel back only for a target read at its own size: a pass resizing it (Conker's depth of field shrinks
    // the frame twice and stretches it back) lines up as drawn, half a texel per pass leaving the blur pixels off
    // The frame grab (g_frame_grab) is made at the frame's size: the frame shrunk into it is read pixel for pixel, as at
    // its own size, and not averaged (the glow's 3 console texel box per tap blurred it back to the console's 256x256)
    const bool into_grab = rt && rt != &t && !rt->depth && rt->w == t.w && rt->h == t.h && FrameGrab(rt->data);
    stages.exact[stage] = rt && (t.gw != rt->gw || t.gh != rt->gh) && !into_grab;
    // a pass shrinking it averages each tap over a console texel, else upscaled taps skip texels and ghost
    float k = std::max(float(t.w) / t.gw, float(t.h) / t.gh) / stages.k[stage];  // the denser axis
    if (!t.depth && k > kUpscaledMin && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh) && !into_grab) {
        stages.wide[stage] = k;
        info.flags |= kTexWide;
        // the frame shrunk into a target of its own smaller every way: made at ShrinkScale() from the next frame
        if (t.gw == guest_w_ && t.gh == guest_h_ && !rt->depth && !rt->grab && rt->gw < guest_w_ &&
            rt->gh < guest_h_ && ShrinkScale() < 1.0f && !silhouettes_.count(rt->data) &&
            !not_shrinks_.count(rt->data) && shrinks_.insert(rt->data).second)
            LOG_FIRST(16, "vulkan: %08X (%ux%u) a shrink of the frame, made at %g of the render scale from the next "
                      "frame", rt->data, rt->gw, rt->gh, ShrinkScale());
    }
    // a shadow silhouette (silhouettes_): multiplied onto the frame (DST_COLOR * src + ZERO, or ZERO + SRC_COLOR *
    // dst) from a small target of its own
    auto sm = [&](uint32_t method) { return s.simple[method >> 2]; };
    const bool multiplies = sm(kMBlendEnable) && ((sm(kMSrcBlend) == 0x306 && sm(kMDestBlend) == 0) ||
                                                  (sm(kMSrcBlend) == 0 && sm(kMDestBlend) == 0x300));
    const bool off_frame = t.gw != guest_w_ || t.gh != guest_h_;
    if (!t.depth && multiplies && off_frame && rt && rt != &t && rt->gw == guest_w_ && rt->gh == guest_h_ &&
        app::Get().smooth_character_shadows && SilhouetteSupersample() > 1.0f && silhouettes_.insert(t.data).second)
        LOG_FIRST(16, "vulkan: shadow silhouette %08X (%ux%u) drawn %gx larger from the next frame", t.data, t.gw,
                  t.gh, SilhouetteSupersample());
    const float boost = TargetBoost(t);
    if (boost > 1.0f && k > kUpscaledMin && !t.grab) {
        if (feedback) {
            // its softening (0x3EB67B, draws 0024 and 0025 of 150902_0) reads four stages a console texel apart; each
            // tap averages its console texel, as the console's read it, else the edge came out four sharp copies
            stages.wide[stage] = k;
            stages.box[stage] = 1;
            info.flags |= kTexWide;
        } else if (multiplies) {
            // laid onto the ground: each tap averages the boost's texels, one render scale texel, so the edge is
            // anti-aliased, no softer than drawn at the render scale
            stages.wide[stage] = k;
            stages.box[stage] = boost / k;
            info.flags |= kTexWide;
        }
    }
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    if (!t.depth && &t == fur_glow_rt_ && fur_glow_frame_ == frame_) info.flags |= kTexFurGlow;  // kept on stage 0 alone
    // left bound but never read (particles over a pass that read the frame): the same shader, no copy or resolve
    if (!((stages.sampled >> stage) & 1)) return nullptr;
    // the HUD drawn again: another target as the picture's own draw read it (HudRecordDraw's copy)
    if (hud_replay_ && hud_skip_ && !t.depth && t.data != hud_skip_->rt)
        if (Image* snap = HudSnapFor(t)) {
            stages.view[stage] = snap->view;
            return snap;
        }
    // the console reads the pixels it is about to overwrite: give the draw a copy, one for all its stages. A run of
    // draws of one pixel shader reading it, nothing else drawn or written between, shares the first one's: a jet's
    // exhaust ripples (CHAREFFECTS_TYPE_PERTURBATION, ~40 quads an aircraft) each read the frame's alpha, and a copy
    // of the whole upscaled frame apiece, the pass ended and the samples resolved, took the GPU 15-25 ms a frame
    // with two aircraft in view. Each misses only the ripples before it in the run, where they overlap
    if (feedback) {
        // XBE_FB_NOCOPY=1: no copy, the stage left unbound (the draw reads black), to weigh the copies' GPU time
        static const bool no_copy = diag::Env("XBE_FB_NOCOPY") != nullptr;
        if (no_copy) return nullptr;
        uint32_t ps = s.ps ? s.ps->handle : 0;
        if (!t.fb || t.fb_draw != draw_serial_) {
            bool run = t.fb && t.fb_reader + 1 == draw_serial_ && t.fb_writes == writes_ && t.fb_ps == ps;
            if (diag::Perf()) {
                if (run) g_perf.fb_shared++;
                else if (!t.fb) g_perf.fb_first++;
                else if (t.fb_reader + 1 != draw_serial_) g_perf.fb_gap++;
                else if (t.fb_writes != writes_) g_perf.fb_writes++;
                else g_perf.fb_ps++;
                if (!run && hud_replay_) g_perf.fb_hud++;
            }
            t.fb_draw = draw_serial_;
            if (!run && !Feedback(t)) return nullptr;
        }
        t.fb_reader = draw_serial_;
        t.fb_writes = writes_;
        t.fb_ps = ps;
        stages.view[stage] = t.fb->view;
        return t.fb.get();
    }
    ResolveSamples(t);
    Transition(*t.res, kRead);
    if ((info.flags & kTexWide) && !t.depth)
        if (Image* wide = WideSource(t, stages, stage)) {
            stages.view[stage] = wide->view;
            return wide;
        }
    stages.view[stage] = t.res->Sampled();
    return t.res.get();
}

// A stage read through spreadtap averages a box of the target's texels a tap: the glow chain's first pass, the frame
// shrunk into 256x256, takes 18 texels of a 4K frame across each way, 81 linear fetches a tap and four taps a pixel,
// and with its other passes came to 2 to 3 ms of the GPU for every picture drawn (each eye's, each picture between).
// The same means are had from a copy of the target made smaller first, each of its texels the mean of 2, 4 or 8
// across and down, read with the few fetches the box then takes: the copy for the stage's box when it is worth one,
// stages.wide then the copy's texels a console texel, as FillTexelConstants counts the fetches by; else null
Image* VulkanBackend::WideSource(Target& t, DrawTextures& stages, int stage) {
    static const bool off = [] {
        const char* e = diag::Env("XBE_WIDE_COPY");
        return e && *e == '0';
    }();
    if (off || cap_ || !t.res || t.res->samples != VK_SAMPLE_COUNT_1_BIT) return nullptr;
    constexpr float kGlowBox = 3.0f;  // FillTexelConstants' kGlowBoxTexels
    const float across = (stages.box[stage] > 0 ? stages.box[stage] : kGlowBox) * stages.wide[stage];
    // the box still four texels of the copy across: its edges land within a texel of where they did
    uint32_t d = 1;
    while (d < 8 && across / float(d * 2) >= 4.0f) d *= 2;
    if (d == 1) return nullptr;
    const uint32_t w = std::max((t.w + d - 1) / d, 1u), h = std::max((t.h + d - 1) / d, 1u);
    if (t.wide && (t.wide->w != w || t.wide->h != h || t.wide->format != t.fmt)) Retire(std::exchange(t.wide, nullptr));
    if (!t.wide) {
        t.wide = NewImage({.fmt = t.fmt, .w = w, .h = h,
                           .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!t.wide) return nullptr;
        t.wide_of = 0;
    }
    if (!t.wide_of || t.wide_of != t.res->wrote || t.wide_d != d) {
        // a linear fetch at the middle of 2x2 texels is their mean: d / 2 of them across for a texel of the copy
        SetBlitTarget(*t.wide, w, h);
        const float uv[4] = {0, 0, 1, 1};
        Blit(t.res->view, uv, {.alpha = true, .taps = d / 2, .rtv = t.fmt});
        t.wide_of = t.res->wrote;
        t.wide_d = d;
        g_perf.wide_copies++;
    }
    Transition(*t.wide, kRead);
    stages.wide[stage] /= float(d);
    return t.wide.get();
}

// false when the texture could not be made, its entry dropped
bool VulkanBackend::CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key) {
    g_perf.newtex++;
    if (tx.res) Retire(tx.res);
    if (tx.lm) Retire(tx.lm);
    if (tx.font) Retire(tx.font);
    if (tx.repl_img) Retire(tx.repl_img);
    if (tx.redraw_img) Retire(tx.redraw_img);
    if (tx.pack_img) Retire(tx.pack_img);
    tx = Tex{};
    tx.d = d;
    // a DXT texture smaller than a block keeps its size: padded to 4x4, texcoords 0..1 would stretch over the
    // padding (the multiplayer menu's 2x2 scanline mask faded out halfway)
    uint32_t w = d.width;
    uint32_t h = d.height;
    tx.levels = d.levels;
    ImageSpec sp;
    if (!bc_ && (fi.host == Host::BC1 || fi.host == Host::BC2 || fi.host == Host::BC3)) tx.dxt = fi.host;
    switch (tx.dxt != Host::None ? Host::BGRA8 : fi.host) {
        case Host::BC1: sp.fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
        case Host::BC2: sp.fmt = VK_FORMAT_BC2_UNORM_BLOCK; break;
        case Host::BC3: sp.fmt = VK_FORMAT_BC3_UNORM_BLOCK; break;
        case Host::R32F: sp.fmt = shadow_fmt_; break;
        default: sp.fmt = kBgra; break;
    }
    sp.w = w;
    sp.h = h;
    sp.d = d.depth > 1 ? d.depth : 1;
    sp.levels = tx.levels;
    sp.layers = d.cube ? 6 : 1;
    sp.type = d.cube ? VK_IMAGE_VIEW_TYPE_CUBE : d.depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    tx.res = NewImage(sp);
    if (!tx.res) {
        textures_.erase(key);
        return false;
    }
    return true;
}

// one face's level: the decoded rows, cut or zero filled to the level's
void VulkanBackend::UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px,
                                       uint32_t pitch) {
    const Image& im = *tx.res;
    uint32_t w = std::max(1u, im.w >> l);
    uint32_t h = std::max(1u, im.h >> l);
    uint32_t slices = std::max(1u, im.d >> l);
    bool block = IsBlock(im.format);
    uint32_t rows = block ? (h + 3) / 4 : h;
    uint64_t row_size = uint64_t(block ? (w + 3) / 4 : w) * TexelBytes(im.format);
    Alloc a = Upload(row_size * rows * slices, 16);
    size_t src_rows = pitch ? px.size() / pitch / slices : 0;
    for (uint32_t z = 0; z < slices; z++) {
        for (uint32_t y = 0; y < rows; y++) {
            uint8_t* dst = a.cpu + (size_t(z) * rows + y) * row_size;
            size_t n = y < src_rows ? std::min<size_t>(pitch, row_size) : 0;
            if (n) std::memcpy(dst, &px[(size_t(z) * src_rows + y) * pitch], n);
            std::memset(dst + n, 0, size_t(row_size - n));
        }
    }
    VkBufferImageCopy r{};
    r.bufferOffset = a.off;
    r.imageSubresource = {VkImageAspectFlags(im.aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT), l, f, 1};
    r.imageExtent = {w, h, slices};
    vkCmdCopyBufferToImage(cmd_, a.buf, im.image, kDst, 1, &r);
}

void VulkanBackend::UploadTexture(Tex& tx, const TextureDesc& d, const uint8_t* p, const uint32_t* colors) {
    Transition(*tx.res, kDst);
    uint32_t faces = d.cube ? 6 : 1;
    std::vector<uint8_t> px, up, texels;
    // a signed texture's levels down to 32 texels are made here, a box over the level above offset by 128: the title's
    // own hold spikes along the zeros of the lens drops' bump map (-60 beside 0 at the centre of the 64 level), a dotted
    // cross through a drop drawn large. The smaller ones stay the title's: a drop's trail squeezes the map into a strip a
    // few pixels wide, and the offset down their centre column is what keeps the trail under its drop
    const bool remip = tx.sign && !d.cube && d.depth == 1;
    uint32_t uw = 0, uh = 0;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch;
            if (remip && l && std::max(uw, uh) >= 64) {
                uint32_t w = std::max(uw >> 1, 1u), h = std::max(uh >> 1, 1u);
                pitch = w * 4;
                px.resize(size_t(pitch) * h);
                for (uint32_t y = 0; y < h; y++)
                    for (uint32_t x = 0; x < w; x++)
                        for (uint32_t c = 0; c < 4; c++) {
                            uint32_t x0 = std::min(x * 2, uw - 1), x1 = std::min(x * 2 + 1, uw - 1);
                            uint32_t y0 = std::min(y * 2, uh - 1), y1 = std::min(y * 2 + 1, uh - 1);
                            uint32_t sum = up[(size_t(y0) * uw + x0) * 4 + c] + up[(size_t(y0) * uw + x1) * 4 + c] +
                                           up[(size_t(y1) * uw + x0) * 4 + c] + up[(size_t(y1) * uw + x1) * 4 + c];
                            px[(size_t(y) * w + x) * 4 + c] = uint8_t((sum + 2) / 4);
                        }
                UploadTextureLevel(tx, f, l, px, pitch);
                up.swap(px);
                uw = w;
                uh = h;
                continue;
            }
            DecodeLevel(d, l, f, p, colors, px, pitch);
            if (tx.dxt != Host::None) {
                DecodeDxt(tx.dxt, std::max(1u, tx.res->w >> l), std::max(1u, tx.res->h >> l), px, pitch, texels, pitch);
                px.swap(texels);
            }
            if (tx.sign) {
                // r g b a to the bytes of a B G R A texel
                uint8_t x[4] = {uint8_t(tx.sign & 4 ? 0x80 : 0), uint8_t(tx.sign & 2 ? 0x80 : 0), uint8_t(tx.sign & 1 ? 0x80 : 0),
                                uint8_t(tx.sign & 8 ? 0x80 : 0)};
                for (size_t i = 0; i < px.size(); i++) px[i] ^= x[i & 3];
            }
            UploadTextureLevel(tx, f, l, px, pitch);
            if (remip) {
                up = px;
                uw = pitch / 4;
                uh = uint32_t(px.size() / pitch);
            }
        }
    }
    Transition(*tx.res, kRead);
}

// a texture in guest memory: made again when its layout changed, uploaded again when its bytes did
Image* VulkanBackend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                       DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    Tex& tx = textures_[key];
    uint32_t total = TotalSize(d);
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi, key)) return nullptr;
    // cheap change check once per frame: lock epochs plus a sample of the bytes. A texture back after a frame or more
    // unbound has every byte hashed: the title may have loaded another in its place, unlocked, and a sample misses
    // one alike but for a corner (Berri's blink atlas, clean, kept the bloodied one's picture from a later level)
    const uint8_t sign = OffsetSigned(d.format, s.tss[size_t(stage)][kTssColorSign]);
    if (tx.frame != presents_ + 1 || !same || tx.palette != palette.hash || tx.sign != sign) {
        bool idle = tx.frame != presents_;
        tx.frame = presents_ + 1;
        tx.palette = palette.hash;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        auto perf_t = PerfClock::now();
        uint64_t mark = DirtyEpoch(d.data) ^ palette.hash;
        uint64_t sig = MemSig(d.data, total) ^ mark;
        uint64_t whole = total > kSigWholeMax && idle && same ? BulkHash(p, total) ^ mark : 0;
        g_perf.sig += PerfMs(perf_t);
        if (sig != tx.sig || (whole && whole != tx.whole) || !same || tx.sign != sign) {
            PerfScope perf_up{g_perf.texup};
            g_perf.texups++;
            g_perf.texup_bytes += total;
            tx.sig = sig;
            tx.whole = total > kSigWholeMax ? BulkHash(p, total) ^ mark : 0;
            tx.sign = sign;
            UploadTexture(tx, d, p, palette.va ? palette.colors : nullptr);
            tx.repl_checked = false;
            // new bytes: the pack's picture for them looked up again
            if (tx.pack_img) Retire(tx.pack_img);
            tx.pack_img.reset();
            tx.pack_wait = false;
            tx.pack_key = 0;
            tx.pack_key_due = false;
            if (!sign && pack::Keyable(d)) {
                constexpr uint64_t kRewriteFrames = 180;
                if (tx.uploads++ && presents_ - tx.last_upload < kRewriteFrames) tx.pack_dynamic = true;
                tx.last_upload = presents_;
                if (!tx.pack_dynamic && pack::Active()) {
                    tx.pack_key = pack::Key(d, p, palette.hash);
                    tx.pack_wait = true;
                } else if (!tx.pack_dynamic) {
                    tx.pack_key_due = true;  // a recolouring keys by it too, packs or not
                }
            }
            // new bytes: the smoothed copy is of the old ones
            if (tx.lm) Retire(tx.lm);
            tx.lm.reset();
            tx.lm_job.reset();
        }
    }
    if (fi.depth) info.shadow = ShadowDepthKind(d.format);
    info.sign = sign;
    // a picture drawn in its place (a game's redrawn HUD art), once made; the title's texture until then
    if ((AnyReplacement() || tx.repl >= 0) && !sign && !fi.depth) {
        if (const uint64_t tags = ReplacementTags(); !tx.repl_checked || tx.repl_tags != tags) {
            tx.repl_checked = true;
            tx.repl_tags = tags;
            const int repl = FindReplacement(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)));
            if (repl != tx.repl && tx.repl_img) {
                Retire(tx.repl_img);
                tx.repl_img.reset();
            }
            tx.repl = repl;
        }
        if (tx.repl >= 0 && !tx.repl_img)
            if (const std::shared_ptr<const Replacement> r = ReplacementPicture(tx.repl)) MakeReplacement(tx, *r);
        if (tx.repl_img) {
            stages.view[stage] = tx.repl_img->view;
            stages.levels[stage] = tx.repl_levels;
            stages.smooth[stage] = true;
            return tx.repl_img.get();
        }
    }
    // a picture drawn from its own texels changed (a game's recolouring), once made; the title's texture until then,
    // and the last one made while a newer is
    if ((AnyRedraw() || tx.redraw_img) && !sign && !fi.depth) {
        const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        if (tx.pack_key_due && AnyRedraw()) {
            tx.pack_key = pack::Key(d, guest, palette.hash);
            tx.pack_key_due = false;
        }
        TrackRedraw(
            tx.redraw, tx.pack_dynamic ? 0 : tx.pack_key, d, guest, palette.va ? palette.colors : nullptr,
            bool(tx.redraw_img),
            [&] {
                Retire(tx.redraw_img);
                tx.redraw_img.reset();
            },
            [&](const Replacement& r) { return UploadPicture(tx, r, tx.redraw_img, tx.redraw_levels); });
        if (tx.redraw_img) {
            stages.view[stage] = tx.redraw_img->view;
            stages.levels[stage] = tx.redraw_levels;
            stages.smooth[stage] = true;
            return tx.redraw_img.get();
        }
    }
    // a texture pack's picture, once made; the title's texture until then
    if (tx.pack_wait) {
        pack::PictureRef r;
        const pack::State st = pack::Find(tx.pack_key, d, r);
        if (st != pack::State::Pending) tx.pack_wait = false;
        if (st == pack::State::Ready) MakePackImage(tx, *r);
    }
    if (tx.pack_img && app::Get().texture_pack) {
        stages.view[stage] = tx.pack_img->view;
        stages.levels[stage] = tx.pack_levels;
        stages.lod[stage] = tx.pack_shift;
        return tx.pack_img.get();
    }
    // a glyph atlas drawn again from the player's font: its picture in the title's place, filtered across our levels
    if (AnyFontAtlas() || tx.font) {
        std::shared_ptr<const FontAtlas> atlas;
        if (!d.cube && d.depth == 1 && !fi.compressed && !fi.depth && fi.host == Host::BGRA8 && !sign)
            atlas = FontAtlasFor(d.data);
        if (atlas && (atlas->w != d.width || atlas->h != d.height)) atlas.reset();
        if (!atlas && tx.font) {
            Retire(tx.font);
            tx.font.reset();
        }
        if (atlas && (!tx.font || tx.font_id != atlas->id || tx.font_sig != tx.sig))
            MakeFontAtlas(tx, d, *atlas, static_cast<const uint8_t*>(kernel::HostPtr(d.data)),
                          palette.va ? palette.colors : nullptr);
        if (atlas && tx.font) {
            stages.view[stage] = tx.font->view;
            stages.levels[stage] = tx.font_levels;
            stages.smooth[stage] = true;
            return tx.font.get();
        }
    }
    // a level's lightmap: its smoothed copy once the worker has made it, the title's until then
    constexpr uint32_t kLightmapMin = 16, kLightmapMax = 512;
    if (app::Get().smooth_lightmaps && lms_.ready.load(std::memory_order_acquire) && !d.cube && d.depth == 1 && !fi.depth && !sign && !d.linear &&
        (fi.host == Host::BGRA8 || fi.host == Host::BC1 || fi.host == Host::BC2 || fi.host == Host::BC3) &&
        std::min(d.width, d.height) >= kLightmapMin && std::max(d.width, d.height) <= kLightmapMax) {
        if (const uint32_t gen = LightLayersGeneration(); tx.light_layers_gen != gen) {
            tx.light_layers_gen = gen;
            tx.light_layer = LightLayer(d.data);
            if (!tx.light_layer) tx.lightmap = false;
        }
        if (!tx.lightmap && tx.light_layer && MultipliesStage(s, stage)) tx.lightmap = true;
        if (tx.lightmap) {
            if ((tx.lm || tx.lm_job) && tx.lm_params != LightmapParams(app::Get())) {
                if (tx.lm) Retire(tx.lm);
                tx.lm.reset();
                tx.lm_job.reset();
            }
            if (!tx.lm && !tx.lm_job)
                QueueLightmap(tx, d, fi, static_cast<const uint8_t*>(kernel::HostPtr(d.data)),
                              palette.va ? palette.colors : nullptr);
            // a failed one (no image) stays as the job, done, so the texture isn't queued again until it changes
            if (tx.lm_job && tx.lm_job->done.load(std::memory_order_acquire) && tx.lm_job->image) FinishLightmap(tx);
            if (tx.lm) {
                stages.view[stage] = tx.lm->view;
                stages.levels[stage] = tx.lm_levels;
                stages.smooth[stage] = true;
                return tx.lm.get();
            }
        }
    }
    stages.view[stage] = tx.res->view;
    stages.levels[stage] = tx.levels;
    return tx.res.get();
}

// level 0 of a lightmap to the worker, which makes it larger and smooth
void VulkanBackend::QueueLightmap(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p,
                                  const uint32_t* colors) {
    auto job = std::make_shared<LightmapJob>();
    job->host = fi.host;
    job->w = d.width;
    job->h = d.height;
    // lightmap_size texels across at most: at 512, 128 four times its size, 256 twice, 512 smoothed at its own
    const app::Settings& set = app::Get();
    job->scale = std::max(set.lightmap_size / std::max(d.width, d.height), 1u);
    job->along = float(set.lightmap_smoothing);
    tx.lm_params = LightmapParams(set);
    uint32_t pitch;
    DecodeLevel(d, 0, 0, p, colors, job->px, pitch);
    if (fi.host == Host::BGRA8 && pitch != d.width * 4) {
        for (uint32_t y = 0; y < d.height && size_t(y + 1) * pitch <= job->px.size(); y++)
            std::memmove(&job->px[size_t(y) * d.width * 4], &job->px[size_t(y) * pitch], d.width * 4);
    }
    if (fi.host == Host::BGRA8) job->px.resize(size_t(d.width) * 4 * d.height);
    tx.lm_job = job;
    {
        std::lock_guard<std::mutex> g(lmw_.lock);
        lmw_.queue.push_back(job);
        if (!lmw_.thread.joinable())
            lmw_.thread = std::thread([this] {
                for (;;) {
                    std::shared_ptr<LightmapJob> j;
                    {
                        std::unique_lock<std::mutex> g(lmw_.lock);
                        lmw_.wake.wait(g, [&] { return lmw_.stop || !lmw_.queue.empty(); });
                        if (lmw_.stop) return;
                        j = std::move(lmw_.queue.front());
                        lmw_.queue.pop_front();
                    }
                    // a texture whose bytes changed, or that went, before its turn holds the only other reference
                    if (j.use_count() == 1) continue;
                    if (j->host != Host::BGRA8) {
                        std::vector<uint8_t> px;
                        DecodeBlocks(j->host, j->px.data(), j->w, j->h, px);
                        j->px.swap(px);
                    }
                    // on the GPU, straight into the image it is sampled from
                    if (lms_.ready.load(std::memory_order_acquire)) {
                        LightmapField f;
                        PrepareLightmap(j->px, j->w, j->h, j->along, f);
                        uint32_t levels = 0;
                        j->image = SmoothLightmapGpu(f, j->w, j->h, j->scale, levels);
                        j->image_levels = levels;
                    }
                    j->px = {};
                    j->done.store(true, std::memory_order_release);
                }
            });
    }
    lmw_.wake.notify_one();
}

// the worker's lightmap and its levels as the texture's smoothed copy
void VulkanBackend::FinishLightmap(Tex& tx) {
    std::shared_ptr<LightmapJob> job = std::move(tx.lm_job);
    tx.lm = std::move(job->image);
    tx.lm_levels = job->image_levels;
}

// the player's font's picture of a glyph atlas (ComposeFontAtlas over the title's level 0), each level after a box
// over the one before; none where the image can't be made, and the title's atlas stays
void VulkanBackend::MakeFontAtlas(Tex& tx, const TextureDesc& d, const FontAtlas& a, const uint8_t* p,
                                  const uint32_t* colors) {
    PerfScope perf_up{g_perf.texup};
    if (tx.font) Retire(tx.font);
    tx.font.reset();
    tx.font_id = a.id;
    tx.font_sig = tx.sig;
    std::vector<uint8_t> px, up;
    uint32_t pitch;
    DecodeLevel(d, 0, 0, p, colors, px, pitch);
    if (pitch != d.width * 4)
        for (uint32_t y = 0; y < d.height && size_t(y + 1) * pitch <= px.size(); y++)
            std::memmove(&px[size_t(y) * d.width * 4], &px[size_t(y) * pitch], d.width * 4);
    px.resize(size_t(d.width) * 4 * d.height);
    ComposeFontAtlas(a, px, up);
    ImageSpec sp;
    sp.w = a.w * a.scale;
    sp.h = a.h * a.scale;
    sp.levels = FontAtlasLevels(a);
    tx.font = NewImage(sp);
    if (!tx.font) return;
    tx.font_levels = sp.levels;
    Transition(*tx.font, kDst);
    uint32_t uw = sp.w, uh = sp.h;
    // UploadTextureLevel writes the texture's res: point it at the picture for the while
    std::swap(tx.res, tx.font);
    UploadTextureLevel(tx, 0, 0, up, uw * 4);
    for (uint32_t l = 1; l < sp.levels; l++) {
        const uint32_t w = std::max(uw >> 1, 1u), h = std::max(uh >> 1, 1u);
        px.resize(size_t(w) * 4 * h);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t x0 = std::min(x * 2, uw - 1), x1 = std::min(x * 2 + 1, uw - 1);
                const uint32_t y0 = std::min(y * 2, uh - 1), y1 = std::min(y * 2 + 1, uh - 1);
                for (uint32_t c = 0; c < 4; c++) {
                    const uint32_t sum = up[(size_t(y0) * uw + x0) * 4 + c] + up[(size_t(y0) * uw + x1) * 4 + c] +
                                         up[(size_t(y1) * uw + x0) * 4 + c] + up[(size_t(y1) * uw + x1) * 4 + c];
                    px[(size_t(y) * w + x) * 4 + c] = uint8_t((sum + 2) / 4);
                }
            }
        UploadTextureLevel(tx, 0, l, px, w * 4);
        up.swap(px);
        uw = w;
        uh = h;
    }
    std::swap(tx.res, tx.font);
    Transition(*tx.font, kRead);
}

// a replacement's picture (Replacement) as the image bound in the texture's place, with its levels
void VulkanBackend::MakeReplacement(Tex& tx, const Replacement& r) {
    if (!UploadPicture(tx, r, tx.repl_img, tx.repl_levels)) {
        tx.repl = -1;  // the title's texture stays, until its bytes change
        return;
    }
    LOGI("textures: %08X drawn as its replacement, %ux%u", tx.d.data, r.w, r.h);
}

bool VulkanBackend::UploadPicture(Tex& tx, const Replacement& r, ImageRef& img, uint32_t& levels) {
    PerfScope perf_up{g_perf.texup};
    ImageSpec sp;
    sp.w = r.w;
    sp.h = r.h;
    sp.levels = uint32_t(r.levels.size());
    img = NewImage(sp);
    if (!img) return false;
    levels = sp.levels;
    Transition(*img, kDst);
    // UploadTextureLevel writes the texture's res: point it at the picture for the while
    std::swap(tx.res, img);
    for (uint32_t l = 0; l < sp.levels; l++) UploadTextureLevel(tx, 0, l, r.levels[l], std::max(r.w >> l, 1u) * 4);
    std::swap(tx.res, img);
    Transition(*img, kRead);
    return true;
}

// a texture pack's picture as the image bound in the texture's place: BC1 or BC3, its levels
void VulkanBackend::MakePackImage(Tex& tx, const pack::Picture& r) {
    PerfScope perf_up{g_perf.texup};
    ImageSpec sp;
    sp.fmt = r.alpha ? VK_FORMAT_BC3_UNORM_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    sp.w = r.width;
    sp.h = r.height;
    sp.levels = r.levels;
    ImageRef im = NewImage(sp);
    if (!im) return;  // the title's texture stays, until its bytes change
    Transition(*im, kDst);
    // UploadTextureLevel writes the texture's res: point it at the picture for the while
    std::swap(tx.res, im);
    for (uint32_t l = 0; l < r.levels; l++)
        UploadTextureLevel(tx, 0, l, r.mips[l], ((std::max(r.width >> l, 1u) + 3) / 4) * (r.alpha ? 16 : 8));
    std::swap(tx.res, im);
    Transition(*im, kRead);
    tx.pack_img = std::move(im);
    tx.pack_levels = r.levels;
    tx.pack_shift = r.shift;
}

// The lightmap smoother's compute shaders. The first makes the larger picture from PrepareLightmap's field
// (lightmap.cpp), a thread per texel of it: the lightmap and its structure tensor sampled bilinearly with clamped
// texels, the direction followed along the edge both ways; the lightmap's B, G, R, A go out as the image's R, G, B, A.
// The second makes a level from the one above, a 2x2 box filter. Their bindings are explicit, from 0, with the push constants
constexpr const char* kLightmapSmoothGlsl = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform Params { uint w, h, scale, steps; float along, stp, pad0, pad1; } p;
layout(std430, set = 0, binding = 0) readonly buffer Img { vec4 img[]; };
layout(std430, set = 0, binding = 1) readonly buffer Ten { vec4 ten[]; };
layout(set = 0, binding = 2, rgba8) uniform writeonly image2D outp;
vec4 AtImg(int x, int y) { return img[uint(clamp(y, 0, int(p.h) - 1)) * p.w + uint(clamp(x, 0, int(p.w) - 1))]; }
vec4 AtTen(int x, int y) { return ten[uint(clamp(y, 0, int(p.h) - 1)) * p.w + uint(clamp(x, 0, int(p.w) - 1))]; }
vec4 SampleImg(float x, float y) {
    float fx = floor(x), fy = floor(y), ax = x - fx, ay = y - fy;
    int ix = int(fx), iy = int(fy);
    return (AtImg(ix, iy) * (1.0 - ax) + AtImg(ix + 1, iy) * ax) * (1.0 - ay) +
           (AtImg(ix, iy + 1) * (1.0 - ax) + AtImg(ix + 1, iy + 1) * ax) * ay;
}
vec4 SampleTen(float x, float y) {
    float fx = floor(x), fy = floor(y), ax = x - fx, ay = y - fy;
    int ix = int(fx), iy = int(fy);
    return (AtTen(ix, iy) * (1.0 - ax) + AtTen(ix + 1, iy) * ax) * (1.0 - ay) +
           (AtTen(ix, iy + 1) * (1.0 - ax) + AtTen(ix + 1, iy + 1) * ax) * ay;
}
void Tangent(float x, float y, out float tx, out float ty, out float coh) {
    vec4 j = SampleTen(x, y);
    float a = j.x, b = j.y, c = j.z;
    float d = sqrt((a - c) * (a - c) + 4.0 * b * b);
    float l1 = (a + c + d) * 0.5, l2 = (a + c - d) * 0.5;
    float gx = b, gy = l1 - a;
    if (abs(gx) + abs(gy) < 1e-12) { gx = a >= c ? 1.0 : 0.0; gy = a >= c ? 0.0 : 1.0; }
    float len = sqrt(gx * gx + gy * gy);
    tx = -gy / len;
    ty = gx / len;
    float s = l1 + l2;
    coh = s > 0.0 ? ((l1 - l2) / s) * (s / (s + 4e-5)) : 0.0;
}
void main() {
    uvec3 id = gl_GlobalInvocationID;
    uint ow = p.w * p.scale, oh = p.h * p.scale;
    if (id.x >= ow || id.y >= oh) return;
    float x = (float(id.x) + 0.5) / float(p.scale) - 0.5, y = (float(id.y) + 0.5) / float(p.scale) - 0.5;
    vec4 base = SampleImg(x, y);
    float tx, ty, coh;
    Tangent(x, y, tx, ty, coh);
    vec4 acc = base;
    float wsum = 1.0;
    for (int side = -1; side <= 1; side += 2) {
        float px = x, py = y, dx = tx * float(side), dy = ty * float(side);
        for (int k = 1; k <= int(p.steps); k++) {
            px += dx * p.stp;
            py += dy * p.stp;
            if (px < -0.5 || py < -0.5 || px > float(p.w) - 0.5 || py > float(p.h) - 0.5) break;
            float dd = float(k) * p.stp;
            float wk = exp(-0.5 * dd * dd / (p.along * p.along));
            acc += SampleImg(px, py) * wk;
            wsum += wk;
            float nx, ny, nc;
            Tangent(px, py, nx, ny, nc);
            if (nx * dx + ny * dy < 0.0) { nx = -nx; ny = -ny; }
            dx = nx;
            dy = ny;
        }
    }
    vec4 v = saturate(base + (acc / wsum - base) * coh);
    imageStore(outp, ivec2(id.xy), v.zyxw);
}
)";

constexpr const char* kLightmapDownGlsl = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform Params { uint sw, sh, dw, dh; } p;
layout(set = 0, binding = 0, rgba8) uniform readonly image2D src;
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;
void main() {
    uvec3 id = gl_GlobalInvocationID;
    if (id.x >= p.dw || id.y >= p.dh) return;
    uint x0 = min(id.x * 2u, p.sw - 1u), x1 = min(id.x * 2u + 1u, p.sw - 1u);
    uint y0 = min(id.y * 2u, p.sh - 1u), y1 = min(id.y * 2u + 1u, p.sh - 1u);
    imageStore(dst, ivec2(id.xy), (imageLoad(src, ivec2(x0, y0)) + imageLoad(src, ivec2(x1, y0)) +
                                   imageLoad(src, ivec2(x0, y1)) + imageLoad(src, ivec2(x1, y1))) * 0.25);
}
)";

// The lightmap's BC7 encoder, a thread per 4x4 block of a level: mode 6 (one subset, RGBA endpoints of 7 bits and a
// p-bit each, 16 weights). The endpoints are the block's principal axis through its mean, cut at the texels'
// furthest projections, then fitted again by least squares to the weights picked, each weight the nearest of the 16
// to its texel. Texels past a level's edge repeat its last row and column
constexpr const char* kLightmapBc7Glsl = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform Params { uint w, h, bw, base; } p;
layout(set = 0, binding = 0, rgba8) uniform readonly image2D src;
layout(std430, set = 0, binding = 1) writeonly buffer Out { uvec4 outp[]; };
const float kW[16] = float[16](0.0, 4.0, 9.0, 13.0, 17.0, 21.0, 26.0, 30.0, 34.0, 38.0, 43.0, 47.0, 51.0, 55.0, 60.0, 64.0);
float Err(vec4 d) { return dot(d, d); }
// an endpoint to 7 bits and the p-bit that suits it best: the decoded value out
vec4 Quant(vec4 e, out uvec4 q, out uint pb) {
    float best = 1e30;
    vec4 r = vec4(0.0);
    q = uvec4(0u);
    pb = 0u;
    for (uint b = 0u; b < 2u; b++) {
        uvec4 t = uvec4(clamp(roundEven((e - float(b)) * 0.5), vec4(0.0), vec4(127.0)));
        vec4 v = vec4(t * 2u + b);
        float er = Err(v - e);
        if (er < best) { best = er; r = v; q = t; pb = b; }
    }
    return r;
}
vec4 Lerp(vec4 a, vec4 b, uint i) { return floor((a * (64.0 - kW[i]) + b * kW[i] + 32.0) / 64.0); }
// each texel's nearest weight between two decoded endpoints, and the block's error
float Pick(vec4 c[16], vec4 a, vec4 b, out uint idx[16]) {
    float total = 0.0;
    for (uint t = 0u; t < 16u; t++) {
        float best = 1e30;
        uint bi = 0u;
        for (uint i = 0u; i < 16u; i++) {
            float er = Err(c[t] - Lerp(a, b, i));
            if (er < best) { best = er; bi = i; }
        }
        idx[t] = bi;
        total += best;
    }
    return total;
}
void Put(inout uvec4 o, inout uint pos, uint v, uint n) {
    uint w = pos >> 5, s = pos & 31u;
    o[w] |= v << s;
    if (s + n > 32u) o[w + 1u] |= v >> (32u - s);
    pos += n;
}
void main() {
    uvec3 id = gl_GlobalInvocationID;
    uint bh = (p.h + 3u) / 4u;
    if (id.x >= p.bw || id.y >= bh) return;
    vec4 c[16];
    vec4 mean = vec4(0.0), lo = vec4(255.0), hi = vec4(0.0);
    for (uint t = 0u; t < 16u; t++) {
        uvec2 xy = min(id.xy * 4u + uvec2(t & 3u, t >> 2), uvec2(p.w - 1u, p.h - 1u));
        c[t] = roundEven(saturate(imageLoad(src, ivec2(xy))) * 255.0);
        mean += c[t];
        lo = min(lo, c[t]);
        hi = max(hi, c[t]);
    }
    mean /= 16.0;
    // the principal axis: power iteration on the covariance, from the bounding box's diagonal
    mat4 cov = mat4(0.0);
    for (uint t = 0u; t < 16u; t++) {
        vec4 d = c[t] - mean;
        cov += mat4(d * d.x, d * d.y, d * d.z, d * d.w);
    }
    vec4 axis = hi - lo;
    for (uint k = 0u; k < 8u; k++) {
        vec4 n = cov * axis;
        float len = length(n);
        if (len < 1e-6) break;
        axis = n / len;
    }
    vec4 e0 = mean, e1 = mean;
    float al = dot(axis, axis);
    if (al > 1e-6) {
        axis /= sqrt(al);
        float tmin = 1e30, tmax = -1e30;
        for (uint t = 0u; t < 16u; t++) {
            float pr = dot(c[t] - mean, axis);
            tmin = min(tmin, pr);
            tmax = max(tmax, pr);
        }
        e0 = clamp(mean + axis * tmin, vec4(0.0), vec4(255.0));
        e1 = clamp(mean + axis * tmax, vec4(0.0), vec4(255.0));
    }
    uvec4 q0, q1;
    uint p0, p1;
    vec4 a = Quant(e0, q0, p0), b = Quant(e1, q1, p1);
    uint idx[16];
    float err = Pick(c, a, b, idx);
    // least squares endpoints for the weights picked, kept where they do better
    for (uint it = 0u; it < 2u && err > 0.0; it++) {
        float A = 0.0, B = 0.0, C = 0.0;
        vec4 X = vec4(0.0), Y = vec4(0.0);
        for (uint t = 0u; t < 16u; t++) {
            float w = kW[idx[t]] / 64.0, v = 1.0 - w;
            A += v * v;
            B += v * w;
            C += w * w;
            X += c[t] * v;
            Y += c[t] * w;
        }
        float det = A * C - B * B;
        if (abs(det) < 1e-6) break;
        vec4 n0 = clamp((X * C - Y * B) / det, vec4(0.0), vec4(255.0)), n1 = clamp((Y * A - X * B) / det, vec4(0.0), vec4(255.0));
        uvec4 r0, r1;
        uint s0, s1;
        vec4 na = Quant(n0, r0, s0), nb = Quant(n1, r1, s1);
        uint nidx[16];
        float nerr = Pick(c, na, nb, nidx);
        if (nerr >= err) break;
        err = nerr;
        q0 = r0; q1 = r1; p0 = s0; p1 = s1;
        for (uint t = 0u; t < 16u; t++) idx[t] = nidx[t];
    }
    // the first texel's weight has its top bit implied 0: swap the ends where it is set
    if (idx[0] >= 8u) {
        uvec4 tq = q0; q0 = q1; q1 = tq;
        uint tp = p0; p0 = p1; p1 = tp;
        for (uint t = 0u; t < 16u; t++) idx[t] = 15u - idx[t];
    }
    uvec4 o = uvec4(0u);
    uint pos = 0u;
    Put(o, pos, 0x40u, 7u);
    for (uint ch = 0u; ch < 4u; ch++) {
        Put(o, pos, q0[ch], 7u);
        Put(o, pos, q1[ch], 7u);
    }
    Put(o, pos, p0, 1u);
    Put(o, pos, p1, 1u);
    Put(o, pos, idx[0], 3u);
    for (uint t = 1u; t < 16u; t++) Put(o, pos, idx[t], 4u);
    outp[p.base + id.y * p.bw + id.x] = o;
}
)";

bool VulkanBackend::InitLightmapSmoother() {
    if (!push_desc_) {
        LOGI("vulkan: no push descriptors for the lightmap smoother, baked shadows aren't smoothed");
        return false;
    }
    if (!lms_.queue) {
        LOGI("vulkan: no queue for the lightmap smoother, baked shadows aren't smoothed");
        return false;
    }
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = uint32_t(lms_.family);
    if (vkCreateCommandPool(dev_, &pci, nullptr, &lms_.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = lms_.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkAllocateCommandBuffers(dev_, &cai, &lms_.cmd) != VK_SUCCESS ||
        vkCreateFence(dev_, &fci, nullptr, &lms_.fence) != VK_SUCCESS)
        return false;
    // a pipeline of a shader, its bindings' types and its push constants' bytes
    auto make = [&](const char* glsl, std::initializer_list<VkDescriptorType> types, uint32_t push,
                    VkDescriptorSetLayout& set, VkPipelineLayout& layout, VkPipeline& pipe) {
        Spirv spv;
        std::string err;
        if (!CompileSpirv(glsl, "cs", "cs_6_0", spv, err)) {
            LOGE("vulkan: lightmap smoother: %s", err.c_str());
            return false;
        }
        std::vector<VkDescriptorSetLayoutBinding> b;
        for (VkDescriptorType t : types)
            b.push_back({uint32_t(b.size()), t, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        dci.bindingCount = uint32_t(b.size());
        dci.pBindings = b.data();
        if (vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &set) != VK_SUCCESS) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
        VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        lci.setLayoutCount = 1;
        lci.pSetLayouts = &set;
        lci.pushConstantRangeCount = 1;
        lci.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(dev_, &lci, nullptr, &layout) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mci.codeSize = spv.size() * 4;
        mci.pCode = spv.data();
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev_, &mci, nullptr, &mod) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpi.stage.module = mod;
        cpi.stage.pName = "main";
        cpi.layout = layout;
        const VkResult r = vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe);
        vkDestroyShaderModule(dev_, mod, nullptr);
        return r == VK_SUCCESS;
    };
    constexpr VkDescriptorType kBuf = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kImg = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (!make(kLightmapSmoothGlsl, {kBuf, kBuf, kImg}, 32, lms_.smooth_set, lms_.smooth_layout, lms_.smooth) ||
        !make(kLightmapDownGlsl, {kImg, kImg}, 16, lms_.down_set, lms_.down_layout, lms_.down))
        return false;
    // BC7 unless XBE_LIGHTMAP_BC7=0 (uncompressed, for an A/B)
    const char* bc7_env = diag::Env("XBE_LIGHTMAP_BC7");
    lms_.bc7 = !(bc7_env && bc7_env[0] == '0');
    if (lms_.bc7) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(phys_, VK_FORMAT_BC7_UNORM_BLOCK, &fp);
        constexpr VkFormatFeatureFlags kNeed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                               VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((fp.optimalTilingFeatures & kNeed) != kNeed ||
            !make(kLightmapBc7Glsl, {kImg, kBuf}, 16, lms_.bc7_set, lms_.bc7_layout, lms_.bc7_pipe)) {
            LOGI("vulkan: no BC7 for smoothed lightmaps, they stay uncompressed");
            lms_.bc7 = false;
        }
    }
    lms_.ready = true;
    LOGI("vulkan: lightmaps smoothed on the GPU (queue family %d)%s", lms_.family, lms_.bc7 ? ", BC7" : "");
    return true;
}

void VulkanBackend::DestroyLightmapSmoother() {
    std::lock_guard<std::mutex> g(lms_.lock);
    lms_.ready = false;
    if (!dev_) return;
    if (lms_.queue) vkQueueWaitIdle(lms_.queue);
    lms_.img.reset();
    lms_.tensor.reset();
    lms_.blocks.reset();
    for (VkImageView v : lms_.scratch_views)
        if (v) vkDestroyImageView(dev_, v, nullptr);
    lms_.scratch_views.clear();
    lms_.scratch.reset();
    for (VkPipeline p : {lms_.smooth, lms_.down, lms_.bc7_pipe})
        if (p) vkDestroyPipeline(dev_, p, nullptr);
    for (VkPipelineLayout l : {lms_.smooth_layout, lms_.down_layout, lms_.bc7_layout})
        if (l) vkDestroyPipelineLayout(dev_, l, nullptr);
    for (VkDescriptorSetLayout l : {lms_.smooth_set, lms_.down_set, lms_.bc7_set})
        if (l) vkDestroyDescriptorSetLayout(dev_, l, nullptr);
    lms_.bc7_pipe = VK_NULL_HANDLE;
    lms_.bc7_layout = VK_NULL_HANDLE;
    lms_.bc7_set = VK_NULL_HANDLE;
    if (lms_.fence) vkDestroyFence(dev_, lms_.fence, nullptr);
    if (lms_.pool) vkDestroyCommandPool(dev_, lms_.pool, nullptr);
    lms_.smooth = lms_.down = VK_NULL_HANDLE;
    lms_.smooth_layout = lms_.down_layout = VK_NULL_HANDLE;
    lms_.smooth_set = lms_.down_set = VK_NULL_HANDLE;
    lms_.fence = VK_NULL_HANDLE;
    lms_.pool = VK_NULL_HANDLE;
    lms_.cmd = VK_NULL_HANDLE;
}

ImageRef VulkanBackend::SmoothLightmapGpu(const LightmapField& f, uint32_t w, uint32_t h, uint32_t scale,
                                          uint32_t& levels) {
    std::lock_guard<std::mutex> g(lms_.lock);
    if (!lms_.ready) return nullptr;
    const uint32_t ow = w * scale, oh = h * scale;
    levels = 1;
    while ((std::max(ow, oh) >> levels) > 0) levels++;
    const VkDeviceSize in_bytes = VkDeviceSize(w) * h * 16;
    auto fit = [&](BufferRef& b, VkDeviceSize size) {
        if (b && b->size >= size) return true;
        b = NewBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        return b != nullptr;
    };
    if (!fit(lms_.img, in_bytes) || !fit(lms_.tensor, in_bytes) || f.img.size() * 4 < in_bytes ||
        f.tensor.size() * 4 < in_bytes)
        return nullptr;
    std::memcpy(lms_.img->map, f.img.data(), size_t(in_bytes));
    std::memcpy(lms_.tensor->map, f.tensor.data(), size_t(in_bytes));

    const bool bc7 = lms_.bc7;
    const uint32_t families[2] = {qfam_, uint32_t(lms_.family)};
    // an image of the lightmap's size and levels, read by the drawing queue and written by this one
    auto make_image = [&](VkFormat fmt, VkImageUsageFlags usage, uint32_t iw, uint32_t ih, uint32_t mips,
                          bool shared) -> ImageRef {
        auto im = std::make_shared<Image>();
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {iw, ih, 1};
        ci.mipLevels = mips;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        if (shared && qfam_ != uint32_t(lms_.family)) {
            ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ci.queueFamilyIndexCount = 2;
            ci.pQueueFamilyIndices = families;
        }
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(vma_, &ci, &ai, &im->image, &im->alloc, nullptr) != VK_SUCCESS) return nullptr;
        im->format = fmt;
        im->w = iw;
        im->h = ih;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im->image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 1};
        if (vkCreateImageView(dev_, &vi, nullptr, &im->view) != VK_SUCCESS) return nullptr;
        return im;
    };
    // one view a level, for the compute shaders
    auto level_view = [&](const Image& im, uint32_t l, VkImageView& v) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = im.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, l, 1, 0, 1};
        return vkCreateImageView(dev_, &vi, nullptr, &v) == VK_SUCCESS;
    };

    // where the picture and its levels are made: the lightmap's own image, or with BC7 the scratch image (square,
    // a power of two, made again larger when a lightmap outgrows it), the picture in its top left corner
    ImageRef im;
    Image* work = nullptr;
    std::vector<VkImageView> own_views;
    struct Views {  // destroyed past the fence
        VkDevice dev;
        std::vector<VkImageView>& v;
        ~Views() {
            for (VkImageView x : v)
                if (x) vkDestroyImageView(dev, x, nullptr);
        }
    } views_guard{dev_, own_views};
    const std::vector<VkImageView>* views = nullptr;
    VkDeviceSize block_bytes = 0;
    if (bc7) {
        const uint32_t side = std::bit_ceil(std::max(ow, oh));
        if (!lms_.scratch || lms_.scratch->w < side) {
            for (VkImageView v : lms_.scratch_views)
                if (v) vkDestroyImageView(dev_, v, nullptr);
            lms_.scratch_views.clear();
            lms_.scratch.reset();
            uint32_t sc_levels = 1;
            while ((side >> sc_levels) > 0) sc_levels++;
            ImageRef sc = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, side, side, sc_levels, false);
            if (!sc) return nullptr;
            std::vector<VkImageView> sv(sc_levels, VK_NULL_HANDLE);
            for (uint32_t l = 0; l < sc_levels; l++)
                if (!level_view(*sc, l, sv[l])) {
                    for (VkImageView v : sv)
                        if (v) vkDestroyImageView(dev_, v, nullptr);
                    return nullptr;
                }
            lms_.scratch = std::move(sc);
            lms_.scratch_views = std::move(sv);
        }
        work = lms_.scratch.get();
        views = &lms_.scratch_views;
        for (uint32_t l = 0; l < levels; l++)
            block_bytes += VkDeviceSize((std::max(ow >> l, 1u) + 3) / 4) * ((std::max(oh >> l, 1u) + 3) / 4) * 16;
        if (!lms_.blocks || lms_.blocks->size < block_bytes) {
            lms_.blocks = NewBuffer(block_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                    false);
            if (!lms_.blocks) return nullptr;
        }
        im = make_image(VK_FORMAT_BC7_UNORM_BLOCK, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, ow, oh,
                        levels, true);
        if (!im) return nullptr;
    } else {
        im = make_image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, ow, oh, levels,
                        true);
        if (!im) return nullptr;
        own_views.assign(levels, VK_NULL_HANDLE);
        for (uint32_t l = 0; l < levels; l++)
            if (!level_view(*im, l, own_views[l])) return nullptr;
        work = im.get();
        views = &own_views;
    }
    const std::vector<VkImageView>& level_views = *views;

    VkCommandBuffer cmd = lms_.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    auto barrier = [&](VkImage image, uint32_t level, uint32_t count, VkImageLayout from, VkImageLayout to,
                       VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags src_stage,
                       VkPipelineStageFlags dst_stage) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, count, 0, 1};
        vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    constexpr VkPipelineStageFlags kCs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    barrier(work->image, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, kCs);
    // level 0: the larger picture
    {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lms_.smooth);
        VkDescriptorBufferInfo bufs[2] = {{lms_.img->buf, 0, in_bytes}, {lms_.tensor->buf, 0, in_bytes}};
        VkDescriptorImageInfo out{VK_NULL_HANDLE, level_views[0], VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr[3]{};
        for (uint32_t i = 0; i < 3; i++) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstBinding = i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            if (i < 2) wr[i].pBufferInfo = &bufs[i];
            else wr[i].pImageInfo = &out;
        }
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lms_.smooth_layout, 0, 3, wr);
        struct {
            uint32_t w, h, scale, steps;
            float along, step, pad0, pad1;
        } pc{w, h, scale, uint32_t(std::max(f.steps, 0)), f.along, f.step, 0, 0};
        vkCmdPushConstants(cmd, lms_.smooth_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        vkCmdDispatch(cmd, (ow + 7) / 8, (oh + 7) / 8, 1);
    }
    // each level from the one above
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lms_.down);
    for (uint32_t l = 1; l < levels; l++) {
        barrier(work->image, l - 1, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, kCs, kCs);
        VkDescriptorImageInfo io[2] = {{VK_NULL_HANDLE, level_views[l - 1], VK_IMAGE_LAYOUT_GENERAL},
                                       {VK_NULL_HANDLE, level_views[l], VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet wr[2]{};
        for (uint32_t i = 0; i < 2; i++) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstBinding = i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[i].pImageInfo = &io[i];
        }
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lms_.down_layout, 0, 2, wr);
        const uint32_t pc[4] = {std::max(ow >> (l - 1), 1u), std::max(oh >> (l - 1), 1u), std::max(ow >> l, 1u),
                                std::max(oh >> l, 1u)};
        vkCmdPushConstants(cmd, lms_.down_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cmd, (pc[2] + 7) / 8, (pc[3] + 7) / 8, 1);
    }
    if (bc7) {
        // every level read by the encoder, its blocks into the buffer level after level, then copied into the image
        barrier(work->image, 0, levels, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, kCs, kCs);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lms_.bc7_pipe);
        std::vector<VkBufferImageCopy> copies(levels);
        uint32_t base = 0;  // in blocks
        for (uint32_t l = 0; l < levels; l++) {
            const uint32_t lw = std::max(ow >> l, 1u), lh = std::max(oh >> l, 1u);
            const uint32_t bw = (lw + 3) / 4, bh = (lh + 3) / 4;
            VkDescriptorImageInfo in{VK_NULL_HANDLE, level_views[l], VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo out{lms_.blocks->buf, 0, block_bytes};
            VkWriteDescriptorSet wr[2]{};
            for (uint32_t i = 0; i < 2; i++) {
                wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wr[i].dstBinding = i;
                wr[i].descriptorCount = 1;
            }
            wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[0].pImageInfo = &in;
            wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wr[1].pBufferInfo = &out;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lms_.bc7_layout, 0, 2, wr);
            const uint32_t pc[4] = {lw, lh, bw, base};
            vkCmdPushConstants(cmd, lms_.bc7_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
            vkCmdDispatch(cmd, (bw + 7) / 8, (bh + 7) / 8, 1);
            VkBufferImageCopy& c = copies[l];
            c.bufferOffset = VkDeviceSize(base) * 16;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            c.imageExtent = {lw, lh, 1};
            base += bw * bh;
        }
        VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        bb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = lms_.blocks->buf;
        bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd, kCs, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &bb, 0, nullptr);
        barrier(im->image, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyBufferToImage(cmd, lms_.blocks->buf, im->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels,
                               copies.data());
        barrier(im->image, 0, levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kRead, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    } else {
        // every level ready to sample
        barrier(im->image, 0, levels, VK_IMAGE_LAYOUT_GENERAL, kRead,
                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, 0, kCs, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkResetFences(dev_, 1, &lms_.fence);
    if (vkQueueSubmit(lms_.queue, 1, &si, lms_.fence) != VK_SUCCESS) return nullptr;
    if (vkWaitForFences(dev_, 1, &lms_.fence, VK_TRUE, 30'000'000'000ull) != VK_SUCCESS) {
        LOGE("vulkan: the lightmap smoother didn't finish, baked shadows aren't smoothed from now on");
        lms_.ready = false;
        g_lightmap_smoothing = false;
        return nullptr;
    }
    im->layout = kRead;
    return im;
}

Image* VulkanBackend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    info = {};
    stages.view[stage] = VK_NULL_HANDLE;
    stages.levels[stage] = 1;
    stages.rt[stage] = false;
    stages.k[stage] = 1;
    stages.wide[stage] = 0;
    stages.box[stage] = 0;
    stages.exact[stage] = false;
    stages.smooth[stage] = false;
    stages.lod[stage] = 0;
    if (!(((stages.sampled | stages.kept) >> stage) & 1)) return nullptr;
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return nullptr;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKind(d);
    info.rect = d.linear;

    // rendered by the GPU: sample the target itself; DXT data loaded over a target's memory is not it
    auto tit = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height));
    // nor is a texture the title loaded over an old target's memory without a lock: Conker moves its environment map
    // targets about the heap, and a fur shell's A8L8 texture later laid where one had been drew that picture, black
    // dots in the fur. A target not drawn lately gives way to a texture it can't be, of another size or a format no
    // surface takes; its memory changing proves nothing, the environment maps go unredrawn for frames and still are
    auto surface_format = [](uint32_t f) {
        switch (f) {
            case 0x02: case 0x03: case 0x05: case 0x06: case 0x07:
            case 0x10: case 0x11: case 0x12: case 0x1C: case 0x1E: return true;
            default: return false;
        }
    };
    if (tit != targets_.end() && !tit->second.depth && TargetStale(d.data) &&
        (tit->second.gw != d.width || tit->second.gh != d.height || !surface_format(d.format))) {
        ReleaseTarget(tit);
        tit = targets_.end();
    }
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed) {
        return BindTargetTexture(s, stage, d, tit->second, stages);
    }
    // a depth buffer read through a 32 bit color format: the GPU holds it, guest memory does not
    if (tit == targets_.end() && !fi.depth && !fi.compressed && fi.bits == 32 && !d.cube && d.depth == 1) {
        auto zit = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
        if (zit != targets_.end() && zit->second.res) {
            if (EyeNoting()) EyeRead(zit->second);
            // depth is data, not a picture: half a texel back reads the neighbour's depth, and Conker's depth of
            // field left a sharp line of background along the right edges of what it keeps in focus
            stages.rt[stage] = true;
            stages.exact[stage] = true;
            info.kind = kTex2D;
            info.flags |= uint8_t(kTexDepthBytes | DepthByteLayout(d.format) << kTexDepthLayoutShift);
            if (!((stages.sampled >> stage) & 1)) return nullptr;
            // fur marked the frame this frame (ProgramShading::unsharpened): it lends its depth to its edge
            Target* furred = fur_marked_ == frame_ ? FindTarget(s.rt, false) : nullptr;
            if (Image* r = DepthBytes(zit->second, d.format, furred)) {
                stages.view[stage] = r->view;
                return r;
            }
            stages.rt[stage] = false;
            info = {};
            info.kind = TextureKind(d);
        }
    }
    return BindGuestTexture(s, stage, d, fi, stages);
}

VkSampler VulkanBackend::MakeSampler(const SamplerDesc& sd) {
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = VkFilter(sd.mag);
    ci.minFilter = VkFilter(sd.min);
    ci.mipmapMode = VkSamplerMipmapMode(sd.mip);
    ci.addressModeU = VkSamplerAddressMode(sd.u);
    ci.addressModeV = VkSamplerAddressMode(sd.v);
    ci.addressModeW = VkSamplerAddressMode(sd.w);
    float max_bias = props_.limits.maxSamplerLodBias;
    ci.mipLodBias = std::clamp(sd.bias, -max_bias, max_bias);
    ci.anisotropyEnable = sd.aniso > 1 && aniso_;
    ci.maxAnisotropy = std::min(float(sd.aniso), props_.limits.maxSamplerAnisotropy);
    ci.compareEnable = sd.compare != 0;
    ci.compareOp = sd.compare ? VkCompareOp(sd.compare - 1) : VK_COMPARE_OP_NEVER;
    ci.minLod = sd.min_lod;
    ci.maxLod = std::max(sd.max_lod, sd.min_lod);
    // the border color: Vulkan's three fixed ones when it is one of them, else a custom one where the GPU has them
    const float* b = sd.border;
    bool border = sd.u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || sd.v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                  sd.w == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    bool black = b[0] == 0 && b[1] == 0 && b[2] == 0;
    bool white = b[0] == 1 && b[1] == 1 && b[2] == 1 && b[3] == 1;
    ci.borderColor = black && b[3] == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                     : white            ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                     : black            ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                     : b[0] + b[1] + b[2] > 1.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                 : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VkSamplerCustomBorderColorCreateInfoEXT custom{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    bool fixed = (black && (b[3] == 0 || b[3] == 1)) || white;
    if (border && !fixed && custom_border_ && custom_borders_ < custom_border_max_) {
        std::memcpy(custom.customBorderColor.float32, b, sizeof(float) * 4);
        custom.format = VK_FORMAT_UNDEFINED;
        ci.pNext = &custom;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        custom_borders_++;
    }
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(dev_, &ci, nullptr, &s);
    return s;
}

VkSampler VulkanBackend::EnsureSampler(const SamplerDesc& sd) {
    for (const LastSampler& l : last_smp_)
        if (l.smp && SameBytes(l.sd, sd)) return l.smp;
    VkSampler smp = FindSampler(sd);
    last_smp_[last_smp_next_++ % last_smp_.size()] = {sd, smp};
    return smp;
}

VkSampler VulkanBackend::FindSampler(const SamplerDesc& sd) {
    uint64_t key = Hash(&sd, sizeof(sd));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    if (samplers_.size() >= kSamplersKept) {
        // the cache starts over, the old ones go once the frames that bound them are done
        std::vector<VkSampler> old;
        for (auto& [k, s] : samplers_) old.push_back(s);
        auto release = std::make_shared<Deferred>();
        release->release = [dev = dev_, old] {
            for (VkSampler s : old) vkDestroySampler(dev, s, nullptr);
        };
        Retire(std::move(release));
        samplers_.clear();
        last_smp_ = {};
        custom_borders_ = 0;
        samplers_made_++;
    }
    VkSampler s = MakeSampler(sd);
    samplers_[key] = s;
    return s;
}

bool VulkanBackend::BindStageTexturesAndTargets(const State& s, DrawTextures& stages, bool screen) {
    auto perf_t = PerfClock::now();
    draw_rt_ = bound_rt_;
    draw_ds_ = bound_ds_;
    stages.sampled = SampledStages(s);
    eye_reads_n_ = 0;
    for (int i = 0; i < 4; i++) stages.res[i] = BindTexture(s, i, stages);
    // the frame under a ProgramShading::screen draw, the copy a stage reading the target would share
    if (screen && draw_rt_ && !draw_rt_->depth) {
        Target& t = *draw_rt_;
        bool fresh = t.fb && t.fb_draw == draw_serial_;
        if (!fresh) {
            g_perf.fb_screen++;
            t.fb_draw = draw_serial_;
            fresh = Feedback(t) != nullptr;
        }
        if (fresh) stages.screen = t.fb->view;
    }
    g_perf.bind += PerfMs(perf_t);
    // textures may have recorded copies that unbound the targets
    if (!BindTargets(s)) return false;
    EyeNote(bound_rt_, bound_ds_);
    eye_reads_n_ = 0;
    return true;
}

// sets sh.vh, sh.vid and sh.vs_code, compiling the shader on a cache miss
void VulkanBackend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh) {
    if (last_vs_.src && last_vs_.key == sh.vkey) {
        sh.vs_code = last_vs_.code;
        sh.vh = last_vs_.src->hash;
        sh.vid = last_vs_.src->id;
        sh.reads |= last_vs_.src->reads;
        return;
    }
    auto vit = shader_src_.find(sh.vkey);
    if (vit != shader_src_.end()) {
        sh.vs_code = blobs_[vit->second.hash].get();
        sh.vh = vit->second.hash;
        sh.vid = vit->second.id;
        sh.reads |= vit->second.reads;
        last_vs_ = {sh.vkey, &vit->second, sh.vs_code};
        return;
    }
    shader_record::VertexEntry v = MakeVertexEntry(s, a, sh);
    std::string src = VertexGlsl(v, DrawProgram(s, sh));
    sh.vs_code = Compile(src, "main", "vs_5_0", sh.vh);
    sh.vid = shader_record::Id(shader_record::kVertex, &v, sizeof(v));
    ConstReads reads = ReadsOf(src);
    sh.reads |= reads;
    shader_src_[sh.vkey] = {sh.vh, sh.vid, reads};
    if (!sh.vs_code) return;
    record_.Add(shader_record::kVertex, &v, sizeof(v));
    if (sh.prog) {
        record_.AddProgram(s.vs->hash, s.vs->program);
        warm_programs_.emplace(s.vs->hash, s.vs->program);
    }
}

// sets sh.ph, sh.pid and sh.ps_code, compiling the shader on a cache miss
void VulkanBackend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh) {
    // pixel shaders share the map with vertex shaders, the salt keeps their keys apart
    if (last_ps_.src && last_ps_.key == sh.pkey) {
        sh.ps_code = last_ps_.code;
        sh.ph = last_ps_.src->hash;
        sh.pid = last_ps_.src->id;
        sh.reads |= last_ps_.src->reads;
        return;
    }
    auto pit = shader_src_.find(sh.pkey ^ kPixelKeySalt);
    if (pit != shader_src_.end()) {
        sh.ps_code = blobs_[pit->second.hash].get();
        sh.ph = pit->second.hash;
        sh.pid = pit->second.id;
        sh.reads |= pit->second.reads;
        last_ps_ = {sh.pkey, &pit->second, sh.ps_code};
        return;
    }
    std::string src = PixelGlsl(pk);
    sh.ps_code = Compile(src, "main", "ps_5_0", sh.ph);
    sh.pid = shader_record::Id(shader_record::kPixel, &pk, sizeof(pk));
    ConstReads reads = ReadsOf(src);
    sh.reads |= reads;
    shader_src_[sh.pkey ^ kPixelKeySalt] = {sh.ph, sh.pid, reads};
    if (sh.ps_code) record_.Add(shader_record::kPixel, &pk, sizeof(pk));
}

void VulkanBackend::BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k) {
    std::memset(&k, 0, sizeof(k));
    k.vs = vh;
    k.ps = ph;
    k.regs = a.regs;
    for (int r = 0; r < 16; r++) {
        if ((a.regs >> r) & 1) {
            const VertexElement& e = a.elements[size_t(r)];
            k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
        }
    }
    k.topo = uint32_t(a.topology);
    k.has_rt = bound_rt_ != nullptr;
    k.has_ds = bound_ds_ != nullptr;
    k.rtfmt = bound_rt_ ? DxgiOf(bound_rt_->fmt) : 0;
    k.samples = bound_ms_ ? msaa_ : 1;
    KeyBlend(s, k);
    if (k.has_ds) {
        KeyDepthStencil(s, a, k);
        // ALWAYS writing depth: see AlwaysWritesDepth
        if (k.zen && k.zwrite && CmpIndex(k.zfunc) == 7 && AlwaysSlice(s)) k.zfunc = 0x203;
    }
    KeyRasterizer(s, a, k);
}

// vc false: the vertex constants left to the caller (a motion draw's go with the picture before's, MotionConstants)
void VulkanBackend::UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k,
                                    const DrawTextures& stages, GuestExtent size, DrawConstants& c, Bindings& b,
                                    bool vc) {
    // the last draw's constants again when this one reads the same: a level drawn in thousands of small draws
    // changing a register they don't read would otherwise fill the ring and wait for the GPU every frame
    bool same_vc = !vc || (last_vc_ok_ && sh.reads.Same(s.vsc.data(), last_vsc_.data()));
    if (!same_vc) {
        last_vc_ = Upload(sizeof(s.vsc.v));
        simd::Copy(last_vc_.cpu, s.vsc.data(), sizeof(s.vsc.v));
        last_vsc_ = s.vsc.v;
        last_vc_ok_ = true;
    }
    FillSurfaceConstants(s, size, c);
    // points: host pixels per console pixel; surf.w set also keeps them off the far edge pull out of screen passes
    if (k.topo == uint32_t(Topology::Points)) {
        const app::Scale ps = PointScale();
        c.surf[3] = 1;
        c.ptpx[0] = ps.x;
        c.ptpx[1] = ps.y;
        FillPointConstants(s, sh.prog, &s == &sprite_, c);
    }
    // the fog setting Disabled: no fog constants, so every draw evaluates to unfogged, as with the title's fog off;
    // Tint only keeps them for the factor the tint goes by (PixelKey::fog_tint)
    const bool fog_factor = app::Get().fog != app::Fog::Disabled;
    if (fog_factor) FillFogConstants(s, sh.prog, c);
    if (c.fog[3] >= 4 && s.chip_fog) {
        std::memcpy(world_fog_, c.fog, sizeof(world_fog_));
        world_fog_seen_ = true;
    } else if (sh.shading && g_program_shading[sh.shading - 1].world_fog && c.fog[3] == 0 && fog_factor) {
        std::memcpy(c.fog, world_fog_, sizeof(world_fog_));
    }
    FillCombinerConstants(s, c);
    FillTextureConstants(s, stages.rt, stages.exact, stages.k, stages.wide, stages.box, c);
    // a shrink of the frame drawn otherwise (no stage read through the glow's box): back at the render scale, it may
    // hold what is finer
    if (!shrinks_.empty() && bound_rt_ && shrinks_.count(bound_rt_->data)) {
        bool shrink = false;
        for (int i = 0; i < 4; i++) shrink |= stages.wide[i] > 0 && stages.box[i] <= 0;
        if (!shrink) {
            shrinks_.erase(bound_rt_->data);
            not_shrinks_.insert(bound_rt_->data);
            LOG_FIRST(16, "vulkan: %08X drawn otherwise than as a shrink of the frame: at the render scale again",
                      bound_rt_->data);
        }
    }
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    }
    if (sh.shading) FillShadingConstants(s, sh.shading, c);
    if (sh.shading && g_program_shading[sh.shading - 1].field) {
        b.view[4] = FieldView(sh.shading);
        if (b.view[4] && g_program_shading[sh.shading - 1].field().wrap_x) b.smp[4] = field_wrap_;
    }
    if (sh.shading && g_program_shading[sh.shading - 1].screen) b.view[5] = stages.screen;
    if (!last_dc_ok_ || std::memcmp(&c, &last_c_, sizeof(c)) != 0) {
        last_dc_ = Upload(sizeof(DrawConstants));
        simd::Copy(last_dc_.cpu, &c, sizeof(c));
        last_c_ = c;
        last_dc_ok_ = true;
    }
    if (vc) b.cb[0] = {last_vc_.buf, last_vc_.off, sizeof(s.vsc.v)};
    b.cb[1] = {last_dc_.buf, last_dc_.off, sizeof(DrawConstants)};
}

void VulkanBackend::CaptureTextures(const State& s, const DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        Image* res = stages.res[i];
        TextureDesc d;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
        bool tg = targets_.count(SizedTargetKey(d.data, Format(d.format).depth, d.width, d.height));
        fprintf(cap_, " | t%d %08X fmt %X %ux%u%s%s", i, d.data, d.format, d.width, d.height, tg ? " target" : "",
                res ? "" : " unbound");
        if (res && !tg && stages.info[i].kind == kTex2D && cap_seen_.insert(d.data).second) {
            cap_tex_.push_back({res->shared_from_this(), stages.view[i], d.data, d.width, d.height});
            // each level of a mipmapped one as the guest's bytes decode, before any sign offset: tex_<addr>_m<level>
            const FormatInfo& fi = Format(d.format);
            if (d.levels > 1 && !d.cube && d.depth == 1 && !fi.compressed && !fi.depth && fi.host != Host::R32F &&
                d.format != 0x0B) {
                const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
                std::vector<uint8_t> px;
                for (uint32_t l = 0; l < d.levels; l++) {
                    uint32_t pitch;
                    DecodeLevel(d, l, 0, p, nullptr, px, pitch);
                    char name[48];
                    snprintf(name, sizeof(name), "tex_%08X_m%u.bmp", d.data, l);
                    WriteBmp(cap_dir_ / name, px, pitch / 4, uint32_t(px.size() / pitch));
                }
            }
        }
    }
}

// the draw's line: its state, then its textures
void VulkanBackend::CaptureDraw(const State& s, uint32_t prim, uint32_t count, const PsoKey& k,
                                const DrawConstants& c, const DrawTextures& stages) {
    CaptureDrawLine(cap_, cap_i_++, bound_ds_ ? s.zs.data : 0, s, prim, count, k, c);
    // where the title drew it from: an HLE'd draw's return address, the static push buffer walked, the walk's caller
    const interp::Tag& tag = interp::g_run_tag;
    fprintf(cap_, " from %08X src %08X walked %08X", tag.caller, tag.source, tag.walked);
    if (tag.hud_depth) {
        fprintf(cap_, " scopes %u:", tag.hud_depth);
        for (uint32_t id : tag.hud)
            if (id) fprintf(cap_, " %08X", id);
    }
    if (tag.stack[0]) {
        fprintf(cap_, " stack");
        for (uint32_t ra : tag.stack)
            if (ra) fprintf(cap_, " %06X", ra);
    }
    CaptureTextures(s, stages);
}

// small draws: their inputs and constants; then ends the draw's line
void VulkanBackend::EndDrawCapture(const State& s, const Assembled& a, uint32_t count, const DrawConstants& c) {
    if (count <= kQuadVertices) CaptureInputs(cap_, s, a, c);
    fputc('\n', cap_);
}

// each shader once, as translated
void VulkanBackend::CaptureShader(const char* kind, uint64_t key, const std::string& src) {
    if (!cap_sh_.insert(key).second) return;
    char name[48];
    snprintf(name, sizeof(name), "%s_%016llX.glsl", kind, (unsigned long long)key);
    if (FILE* f = OpenFile(cap_dir_ / name, "w")) {
        fwrite(src.data(), 1, src.size(), f);
        fclose(f);
    }
    fprintf(cap_, "     %s\n", name);
}

void VulkanBackend::CaptureShaders(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    CaptureShader("vs", sh.vkey, VertexGlsl(MakeVertexEntry(s, a, sh), DrawProgram(s, sh)));
    CaptureShader("ps", sh.pkey, PixelGlsl(pk));
}

// a stage without a texture reads a dummy of its kind; the samplers read the views' levels. same_state: what they were
// for a draw in this one's state and stages, the same again but for clamp, the anisotropy or a sampler cache since
void VulkanBackend::SetTextureViewsAndSamplers(const State& s, const Assembled& a, const DrawTextures& stages,
                                               Bindings& b, const ViewsAndSamplers* same_state) {
    bool clamp = UnitTexcoords(s, a);
    uint32_t aniso = app::Get().aniso;
    const ViewsAndSamplers* f = same_state;
    if (!f || !f->ok || f->clamp != clamp || f->aniso != aniso || f->samplers_made != samplers_made_ ||
        f->bias != lod_bias_) {
        FillViewsAndSamplers(s, stages, clamp, aniso);
        f = &filled_;
    }
    for (int i = 0; i < 4; i++) {
        b.view[i] = f->view[i];
        b.smp[i] = f->smp[i];
    }
    if (drawn_.bound && SameBytes(b, drawn_.b)) return;
    FlushRun();
    PushRaw(b);
    drawn_.b = b;
    drawn_.bound = true;
}

// filled_ for the stages: each one's view (a dummy of its kind without one) and its sampler
void VulkanBackend::FillViewsAndSamplers(const State& s, const DrawTextures& stages, bool clamp, uint32_t aniso) {
    filled_ = {true, clamp, aniso, samplers_made_, lod_bias_};
    for (int i = 0; i < 4; i++) {
        const TexInfo& info = stages.info[i];
        VkImageView v = stages.res[i] ? stages.view[i] : VK_NULL_HANDLE;
        if (!v) {
            v = info.shadow             ? dummy_depth_->Sampled()
                : info.kind == kTexCube ? dummy_cube_->view
                : info.kind == kTex3D   ? dummy_3d_->view
                                        : dummy_2d_->view;
        }
        filled_.view[i] = v;
        // textures, not targets, sampled as for the output's size when upscaled
        SamplerDesc sd = StageSampler(s, i, stages, clamp, aniso);
        if (!stages.rt[i]) sd.bias += lod_bias_;
        filled_.smp[i] = EnsureSampler(sd);
        // a sampler cache that started over for this one leaves the stages before it from the old one
        if (filled_.samplers_made != samplers_made_) filled_.ok = false;
    }
}

// A draw that writes depth and tests ALWAYS (the health chocolate, drawn over the finished picture) takes the pieces'
// own order: the console let each later triangle land on the earlier ones, hidden faces over visible ones, a few
// stray pixels at 480p and hairlines at the host's resolution. Here it tests less-or-equal against its own depth in
// a slice of the range just past the near plane, which every pixel of the picture lies behind (nothing is drawn
// that near), so it is still over the whole picture and the pieces hide each other as they should
constexpr float kAlwaysDepthSlice = 1e-3f;
bool AlwaysWritesDepth(const State& s) {
    return s.rs[kRsZEnable] != 0 && SimpleState(s, kMZWriteEnable) != 0 && SimpleState(s, kMZFunc) == 0x207;
}

// Only a draw of 3D pieces: a screen space one (the pause screen's grey quads, drawn in turn onto each other, the
// later one over the earlier) keeps ALWAYS over the whole range, or the first stayed on top of the second
bool VulkanBackend::AlwaysSlice(const State& s) {
    static const Assembled none;
    return AlwaysWritesDepth(s) && !ScreenSpace(s, none, PosW(s));
}

// viewport covers the target, the guest viewport is in the shader; scissor clips to it
void VulkanBackend::ViewportScissorFor(const State& s, GuestExtent size, VkViewport& vp, VkRect2D& r) {
    float W = float(bound_rt_ ? bound_rt_->w : bound_ds_->w);
    float H = float(bound_rt_ ? bound_rt_->h : bound_ds_->h);
    float sc = W / size.w, scy = H / size.h;  // across and down: a target's scale differs by axis (app::RenderScale)
    int32_t x0 = int32_t(s.viewport.x * sc);
    int32_t y0 = int32_t(s.viewport.y * scy);
    int32_t x1 = int32_t((s.viewport.x + s.viewport.w) * sc);
    int32_t y1 = int32_t((s.viewport.y + s.viewport.h) * scy);
    if (s.scissor_count) {
        x0 = std::max(x0, int32_t(s.scissors[0] * sc));
        y0 = std::max(y0, int32_t(s.scissors[1] * scy));
        x1 = std::min(x1, int32_t(s.scissors[2] * sc));
        y1 = std::min(y1, int32_t(s.scissors[3] * scy));
    }
    // g_hud_split's remap of a 2D draw: the target narrowed to its place, the scissor with it
    const float vx = hud_.shift * sc, vw = W * hud_.scale;
    if (hud_.scale != 1 || hud_.shift != 0) {
        x0 = int32_t(std::floor(float(x0) * hud_.scale + vx));
        x1 = int32_t(std::ceil(float(x1) * hud_.scale + vx));
    }
    // and down the frame, for a slot's place (kHudSlot)
    const float vy = hud_.shift_y * scy, vh = H * hud_.scale_y;
    if (hud_.scale_y != 1 || hud_.shift_y != 0) {
        y0 = int32_t(std::floor(float(y0) * hud_.scale_y + vy));
        y1 = int32_t(std::ceil(float(y1) * hud_.scale_y + vy));
    }
    x0 = std::clamp<int32_t>(x0, 0, int32_t(W));
    y0 = std::clamp<int32_t>(y0, 0, int32_t(H));
    x1 = std::clamp<int32_t>(x1, 0, int32_t(W));
    y1 = std::clamp<int32_t>(y1, 0, int32_t(H));
    // as SetViewport and SetScissor make them, moved by the draw's jitter (the viewport is flipped: its y is the place's bottom)
    vp = {vx + jitter_[0], vy + vh + jitter_[1], vw, -vh, 0, AlwaysSlice(s) ? kAlwaysDepthSlice : 1.0f};
    r = {{x0, y0}, {uint32_t(std::max(x1 - x0, 0)), uint32_t(std::max(y1 - y0, 0))}};
}

void VulkanBackend::SetViewportScissor(const State& s, GuestExtent size) {
    VkViewport vp;
    VkRect2D r;
    ViewportScissorFor(s, size, vp, r);
    if (drawn_.view && std::memcmp(&vp, &drawn_.vp, sizeof(vp)) == 0 && std::memcmp(&r, &drawn_.sc, sizeof(r)) == 0)
        return;
    FlushRun();
    vkCmdSetViewport(cmd_, 0, 1, &vp);
    vkCmdSetScissor(cmd_, 0, 1, &r);
    drawn_.vp = vp;
    drawn_.sc = r;
    drawn_.view = true;
}

void VulkanBackend::SetDynamic(const PsoKey& k) {
    const bool points = k.topo == uint32_t(Topology::Points);  // drawn whole by the geometry shader, never culled
    DrawCmd::Dynamic d;
    d.cull = k.cull && !points ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    d.front = k.ccw && !points ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    d.zen = k.zen;
    d.zwrite = k.zwrite;
    d.zfunc = Cmp(k.zfunc);
    d.sten = k.sten;
    d.fail = StencilOp(k.sfail);
    d.pass = StencilOp(k.spass);
    d.zfail = StencilOp(k.szfail);
    d.sfunc = Cmp(k.sfunc);
    d.smask = k.smask;
    d.swmask = k.swmask;
    if (drawn_.dyn_set && std::memcmp(&d, &drawn_.dyn, sizeof(d)) == 0) return;
    FlushRun();  // the run so far was batched under what is set now
    if (eds_) {  // else the pipeline's (CreateDrawPipeline)
        vkCmdSetCullMode(cmd_, VkCullModeFlags(d.cull));
        vkCmdSetFrontFace(cmd_, VkFrontFace(d.front));
        vkCmdSetDepthTestEnable(cmd_, d.zen);
        vkCmdSetDepthWriteEnable(cmd_, d.zwrite);
        vkCmdSetDepthCompareOp(cmd_, VkCompareOp(d.zfunc));
        vkCmdSetStencilTestEnable(cmd_, d.sten);
        vkCmdSetStencilOp(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, VkStencilOp(d.fail), VkStencilOp(d.pass),
                          VkStencilOp(d.zfail), VkCompareOp(d.sfunc));
    }
    vkCmdSetStencilCompareMask(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, d.smask);
    vkCmdSetStencilWriteMask(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, d.swmask);
    drawn_.dyn = d;
    drawn_.dyn_set = true;
}

void VulkanBackend::SetBlendFactorStencilRef(const State& s) {
    float bf[4];
    Color(SimpleState(s, kMBlendColor), bf);
    uint32_t ref = SimpleState(s, kMStencilRef) & 0xFF;
    if (drawn_.fixed && std::memcmp(bf, drawn_.bf, sizeof(bf)) == 0 && ref == drawn_.sref) return;
    FlushRun();
    vkCmdSetBlendConstants(cmd_, bf);
    vkCmdSetStencilReference(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, ref);
    std::memcpy(drawn_.bf, bf, sizeof(bf));
    drawn_.sref = ref;
    drawn_.fixed = true;
}

// none without vertex inputs: that pipeline takes no strides (CreateDrawPipeline)
// a few spread samples of the bytes a shell shares (the title writes a buffer between draws only rarely, and then not
// in the three places)
static uint64_t UploadSample(const void* p, uint32_t n) {
    if (n < 96) return Hash(p, n);
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint8_t probe[96];
    for (int i = 0; i < 3; i++) std::memcpy(probe + i * 32, b + (uint64_t(n - 32) * i) / 2, 32);
    return Hash(probe, sizeof(probe), n);
}

void VulkanBackend::UploadVertexBuffers(const Assembled& a) {
    geom_.buffers = 0;
    if (!a.buffer_count || !a.regs) return;
    static const bool shell_share = [] {
        const char* e = diag::Env("XBE_SHELL_UPLOAD");
        return !(e && *e == '0');
    }();
    SameUpload& su = same_up_;
    if (shell_upload_ && shell_share && a.buffer_count <= 16) {
        bool same = su.ring == ring_gen_ && su.buffers == a.buffer_count;
        uint64_t samples[16];
        for (uint32_t i = 0; i < a.buffer_count; i++) {
            const VertexBuffer& b = a.buffers[i];
            samples[i] = UploadSample(b.src, b.bytes);
            same = same && su.src[i] == b.src && su.bytes[i] == b.bytes && su.stride[i] == b.stride &&
                   su.sample[i] == samples[i];
        }
        if (same) {
            VkDeviceSize strides[16];
            for (uint32_t i = 0; i < a.buffer_count; i++) strides[i] = su.stride[i];
            CmdBindVertexBuffers(cmd_, 0, a.buffer_count, su.bufs, su.offs, su.sizes, strides);
            geom_.buffers = a.buffer_count;
            std::copy(su.bufs, su.bufs + a.buffer_count, geom_.bufs);
            std::copy(su.offs, su.offs + a.buffer_count, geom_.offs);
            std::copy(su.sizes, su.sizes + a.buffer_count, geom_.sizes);
            for (uint32_t i = 0; i < a.buffer_count; i++) geom_.strides[i] = su.stride[i];
            g_perf.shell_shared++;
            shell_remember_ = false;
            return;
        }
        su.ring = ring_gen_;
        su.buffers = a.buffer_count;
        for (uint32_t i = 0; i < a.buffer_count; i++) {
            su.src[i] = a.buffers[i].src;
            su.bytes[i] = a.buffers[i].bytes;
            su.stride[i] = a.buffers[i].stride;
            su.sample[i] = samples[i];
        }
        su.icount = 0;  // the indices are shared only after their own copy is made in BindGeometry
        shell_remember_ = true;
    } else {
        shell_remember_ = false;
    }
    VkBuffer bufs[16];
    VkDeviceSize offs[16];
    VkDeviceSize sizes[16];
    VkDeviceSize strides[16];
    // past the vertices, zeros: a three component element is read as four (SHORT3, NORMSHORT3, PBYTE3), and the last
    // vertex's reads past its end
    constexpr uint64_t kSlack = 8;
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        uint64_t bytes = std::max<uint64_t>(b.bytes, 16) + kSlack;  // a binding is never empty
        Alloc vb = Upload(bytes, 16);
        if (b.bytes) simd::Copy(vb.cpu, b.src, b.bytes);
        std::memset(vb.cpu + b.bytes, 0, bytes - b.bytes);
        bufs[i] = vb.buf;
        offs[i] = vb.off;
        sizes[i] = bytes;
        strides[i] = b.stride;
    }
    CmdBindVertexBuffers(cmd_, 0, a.buffer_count, bufs, offs, sizes, strides);
    geom_.buffers = a.buffer_count;
    std::copy(bufs, bufs + a.buffer_count, geom_.bufs);
    std::copy(offs, offs + a.buffer_count, geom_.offs);
    std::copy(sizes, sizes + a.buffer_count, geom_.sizes);
    std::copy(strides, strides + a.buffer_count, geom_.strides);
    if (shell_remember_) {
        std::copy(bufs, bufs + a.buffer_count, same_up_.bufs);
        std::copy(offs, offs + a.buffer_count, same_up_.offs);
        std::copy(sizes, sizes + a.buffer_count, same_up_.sizes);
    }
}

void VulkanBackend::DrawGeometry(const Assembled& a) {
    BindGeometry(a);
    IssueGeometry(a);
}

// a list (not a strip, not patches) whose every binding holds the same number of whole vertices, the draw's own
// A strip joins as the list of its primitives (JoinRun): a shadow's soft blob is blurred into its 32x32 target a column
// of 66 vertices at a time, 32 draws in one state, 12 characters in view 384 of them a frame (capture 214349).
// XBE_STRIP_RUNS=0: strips drawn alone, as before, to compare against
bool VulkanBackend::Mergeable(const Assembled& a) const {
    static const bool strips = [] {
        const char* e = diag::Env("XBE_STRIP_RUNS");
        return !(e && *e == '0');
    }();
    // (a strip is its pipeline's topology without extended dynamic state: not joined as a list)
    if (!a.buffer_count || !a.regs || a.topology == Topology::Patches || (a.strip && (!strips || !eds_))) return false;
    uint32_t v = 0;
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        if (!b.stride || b.bytes % b.stride) return false;
        if (i && b.bytes / b.stride != v) return false;
        v = b.bytes / b.stride;
    }
    return v != 0;
}

// a direct run's vertices (Run::direct) grown by b's, in place: false when the ring took something else since
constexpr uint64_t kRunSlack = 8;  // as UploadVertexBuffers: a vertex's reads past its end
bool VulkanBackend::GrowRun(const VertexBuffer& b) {
    Frame& f = CurrentFrame();
    uint64_t had = std::max<uint64_t>(run_.bytes, 16) + kRunSlack;
    uint64_t now = std::max<uint64_t>(run_.bytes + b.bytes, 16) + kRunSlack;
    if (!run_.draws) {
        run_.vb = Upload(now, 16);
    } else {
        if (run_.vb.buf != f.upload->buf || f.used != run_.vb.off + had || run_.vb.off + now > kUploadSize) return false;
        f.used = run_.vb.off + now;
        g_perf.upload += now - had;
    }
    if (b.bytes) simd::Copy(run_.vb.cpu + run_.bytes, b.src, b.bytes);
    run_.bytes += b.bytes;
    std::memset(run_.vb.cpu + run_.bytes, 0, now - run_.bytes);
    return true;
}

// consts: a constants run's pipeline, the draw's registers (s's) going with it
void VulkanBackend::JoinRun(const Assembled& a, const RunPso* consts, const State* s) {
    constexpr uint32_t kRunVertices = 1u << 18;
    uint32_t v = a.buffers[0].bytes / a.buffers[0].stride;
    // a strip as its list (Mergeable): the pipeline's topology class is the same
    int topo = !a.strip                          ? int(PrimitiveTopology(a))
               : a.topology == Topology::Lines ? int(VK_PRIMITIVE_TOPOLOGY_LINE_LIST)
                                               : int(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    bool direct = a.buffer_count == 1;
    bool fits = run_.draws && run_.buffers == a.buffer_count && run_.topo == topo && run_.vertices + v <= kRunVertices &&
                run_.consts == consts;
    for (uint32_t i = 0; fits && i < a.buffer_count; i++) fits = run_.strides[i] == a.buffers[i].stride;
    // a direct run the ring moved on from starts again: the same draws, in one more
    if (fits && direct && !GrowRun(a.buffers[0])) fits = false;
    if (!fits) {
        FlushRun();
        run_.first = pass_serial_;
        run_.buffers = a.buffer_count;
        run_.topo = topo;
        for (uint32_t i = 0; i < a.buffer_count; i++) run_.strides[i] = a.buffers[i].stride;
        run_.direct = direct;
        run_.bytes = 0;
        run_.consts = consts;
        if (direct) GrowRun(a.buffers[0]);
    }
    uint32_t base = run_.vertices;
    if (consts) {
        for (uint16_t r : consts->regs) run_.regs.push_back(s->vsc.v[r]);
        run_.draw_of.insert(run_.draw_of.end(), v, run_.draws);
    }
    for (uint32_t i = 0; !direct && i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        AppendBytes(run_.data[i], b.src, b.bytes);
    }
    // written in place, the list grown once: a push_back an index was most of a merged draw's joining
    const uint32_t n = a.index_count ? a.index_count : a.draw_count;
    const size_t at = run_.indices.size();
    const uint32_t add = uint32_t(a.base_vertex) + base;  // wraps as int64_t(idx) + base_vertex + base did
    if (a.strip) {
        // the strip's primitives in Vulkan's order for a strip (primitive i of a triangle strip is i, i+1+i%2,
        // i+2-i%2): the same facing and provoking vertex as drawn as a strip
        auto index = [&](uint32_t k) -> uint32_t {
            if (!a.index_count) return base + k;
            const uint8_t* src = static_cast<const uint8_t*>(a.index_src);
            if (a.index16) {
                uint16_t x;
                std::memcpy(&x, src + k * 2, 2);
                return x + add;
            }
            uint32_t x;
            std::memcpy(&x, src + k * 4, 4);
            return x + add;
        };
        const bool lines = a.topology == Topology::Lines;
        const uint32_t prims = n < (lines ? 2u : 3u) ? 0 : n - (lines ? 1 : 2);
        run_.indices.resize(at + size_t(prims) * (lines ? 2 : 3));
        uint32_t* out = run_.indices.data() + at;
        for (uint32_t i = 0; i < prims; i++) {
            if (lines) {
                *out++ = index(i);
                *out++ = index(i + 1);
            } else {
                *out++ = index(i);
                *out++ = index(i + 1 + (i & 1));
                *out++ = index(i + 2 - (i & 1));
            }
        }
        run_.vertices += v;
        run_.draws++;
        run_.last = pass_serial_;
        return;
    }
    run_.indices.resize(at + n);
    uint32_t* out = run_.indices.data() + at;
    if (!a.index_count) {
        for (uint32_t k = 0; k < n; k++) out[k] = base + k;
    } else if (a.index16) {
        const uint8_t* src = static_cast<const uint8_t*>(a.index_src);
        for (uint32_t k = 0; k < n; k++) {
            uint16_t x;
            std::memcpy(&x, src + k * 2, 2);
            out[k] = x + add;
        }
    } else {
        const uint8_t* src = static_cast<const uint8_t*>(a.index_src);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t x;
            std::memcpy(&x, src + k * 4, 4);
            out[k] = x + add;
        }
    }
    run_.vertices += v;
    run_.draws++;
    run_.last = pass_serial_;
}

// the run's geometry in one draw, with the bindings its draws left
void VulkanBackend::FlushRun() {
    if (!run_.draws) return;
    run_.draws = 0;  // first: what this records must not come back here
    g_perf.runs++;
    VkBuffer bufs[16];
    VkDeviceSize offs[16], sizes[16], strides[16];
    for (uint32_t i = 0; run_.direct && i < 1; i++) {
        bufs[i] = run_.vb.buf;
        offs[i] = run_.vb.off;
        sizes[i] = std::max<uint64_t>(run_.bytes, 16) + kRunSlack;
        strides[i] = run_.strides[i];
    }
    for (uint32_t i = 0; !run_.direct && i < run_.buffers; i++) {
        const std::vector<uint8_t>& d = run_.data[i];
        uint64_t bytes = std::max<uint64_t>(d.size(), 16) + kRunSlack;
        Alloc vb = Upload(bytes, 16);
        simd::Copy(vb.cpu, d.data(), d.size());
        std::memset(vb.cpu + d.size(), 0, bytes - d.size());
        bufs[i] = vb.buf;
        offs[i] = vb.off;
        sizes[i] = bytes;
        strides[i] = run_.strides[i];
        run_.data[i].clear();
    }
    CmdBindVertexBuffers(cmd_, 0, run_.buffers, bufs, offs, sizes, strides);
    if (run_.topo != drawn_.topo) {
        CmdSetTopology(cmd_, VkPrimitiveTopology(run_.topo));
        drawn_.topo = run_.topo;
    }
    uint32_t ibytes = uint32_t(run_.indices.size() * 4);
    Alloc ib = Upload(ibytes, 4);
    simd::Copy(ib.cpu, run_.indices.data(), ibytes);
    vkCmdBindIndexBuffer(cmd_, ib.buf, ib.off, VK_INDEX_TYPE_UINT32);
    const RunPso* consts = std::exchange(run_.consts, nullptr);
    if (consts) {
        // the draws' registers and each vertex's draw for the run's vertex shader, then its pipeline: the draws after
        // bind theirs again (drawn_.pso)
        const uint64_t rbytes = run_.regs.size() * sizeof(run_.regs[0]), dbytes = run_.draw_of.size() * 4;
        Alloc ra = Upload(std::max<uint64_t>(rbytes, 16), kCbAlign);
        std::memcpy(ra.cpu, run_.regs.data(), rbytes);
        // rv[0] the last draw, then each vertex's draw (RunConstantsGlsl)
        const uint64_t hbytes = dbytes + 4;
        Alloc da = Upload(std::max<uint64_t>(hbytes, 16), kCbAlign);
        const uint32_t last = uint32_t(run_.regs.size() / consts->regs.size()) - 1;
        std::memcpy(da.cpu, &last, 4);
        std::memcpy(da.cpu + 4, run_.draw_of.data(), dbytes);
        VkDescriptorBufferInfo bi[2] = {{ra.buf, ra.off, std::max<uint64_t>(rbytes, 16)},
                                        {da.buf, da.off, std::max<uint64_t>(hbytes, 16)}};
        VkWriteDescriptorSet w[2] = {};
        for (uint32_t i = 0; i < 2; i++) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstBinding = i ? kBindRunDraws : kBindRunRegs;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[i].pBufferInfo = &bi[i];
        }
        PushGraphics(CurrentFrame().sets, cmd_, 2, w);
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, consts->pso);
        drawn_.pso = consts->pso;
        run_.regs.clear();
        run_.draw_of.clear();
    }
    vkCmdDrawIndexed(cmd_, uint32_t(run_.indices.size()), 1, 0, 0, 0);
    // a constants run is not drawn again whole (ReuseRun): its draws are no longer alike
    if (!replay_ && !consts) {
        KeptRun& k = kept_runs_.emplace_back();
        k.first = run_.first;
        k.last = run_.last;
        k.buffers = run_.buffers;
        k.count = uint32_t(run_.indices.size());
        k.topo = run_.topo;
        std::copy(bufs, bufs + run_.buffers, k.bufs);
        std::copy(offs, offs + run_.buffers, k.offs);
        std::copy(sizes, sizes + run_.buffers, k.sizes);
        std::copy(strides, strides + run_.buffers, k.strides);
        k.ib = ib.buf;
        k.ioff = ib.off;
        std::copy(drawn_.b.view, drawn_.b.view + kBindViews, k.view);
        std::copy(drawn_.b.smp, drawn_.b.smp + kBindViews, k.smp);
    }
    run_.indices.clear();
    run_.vertices = 0;
}

// The draws of a run all followed one draw (gpu/interp.h: same state, same constants), so drawn again they are all
// blended alike and stay one run: its geometry, already in the ring, is drawn with the blended constants and the
// rest of its draws are skipped (skip_to_). The checks are FastDraw's but those on the geometry, which is the frame's
bool VulkanBackend::ReuseRun(const State& s) {
    while (kept_run_next_ < kept_runs_.size() && kept_runs_[kept_run_next_].first < pass_serial_) kept_run_next_++;
    if (kept_run_next_ >= kept_runs_.size() || kept_runs_[kept_run_next_].first != pass_serial_) return false;
    const KeptRun& r = kept_runs_[kept_run_next_];
    // a run of placed HUD draws: placed a draw at a time (FastDraw), not reused unplaced
    if (kept_.hud) return false;
    if (bound_rt_ != kept_.rt || bound_ds_ != kept_.ds || bound_ms_ != kept_.ms || (!bound_rt_ && !bound_ds_) ||
        !VelMatches(kept_.k))
        return false;
    if (!KeptConstants(s, nullptr)) return false;
    FlushRun();
    EnsureRendering();
    if (kept_.pso != drawn_.pso) {
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, kept_.pso);
        drawn_.pso = kept_.pso;
    }
    SetDynamic(kept_.k);
    Bindings b = kept_.b;
    std::copy(r.view, r.view + kBindViews, b.view);
    std::copy(r.smp, r.smp + kBindViews, b.smp);
    if (!drawn_.bound || !SameBytes(b, drawn_.b)) {
        PushRaw(b);
        drawn_.b = b;
        drawn_.bound = true;
    }
    jitter_ = kept_.jitter;
    SetViewportScissor(s, kept_.size);
    SetBlendFactorStencilRef(s);
    CmdBindVertexBuffers(cmd_, 0, r.buffers, r.bufs, r.offs, r.sizes, r.strides);
    if (r.topo != drawn_.topo) {
        CmdSetTopology(cmd_, VkPrimitiveTopology(r.topo));
        drawn_.topo = r.topo;
    }
    vkCmdBindIndexBuffer(cmd_, r.ib, r.ioff, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd_, r.count, 1, 0, 0, 0);
    skip_to_ = r.last;
    kept_run_next_++;
    g_perf.reused++;
    return true;
}

void VulkanBackend::BindGeometry(const Assembled& a) {
    UploadVertexBuffers(a);
    int topo = int(PrimitiveTopology(a));
    if (topo != drawn_.topo) {
        CmdSetTopology(cmd_, VkPrimitiveTopology(topo));
        drawn_.topo = topo;
    }
    geom_.topo = topo;
    geom_.ib = VK_NULL_HANDLE;
    geom_.index_count = a.index_count;
    geom_.draw_count = a.draw_count;
    geom_.base_vertex = a.base_vertex;
    if (a.index_count) {
        uint32_t ibytes = a.index_count * (a.index16 ? 2 : 4);
        geom_.itype = a.index16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        SameUpload& su = same_up_;
        // a shell's: the indices the shell before it copied, when the vertices were shared too
        const bool share = shell_upload_ && shell_remember_ == false && su.ring == ring_gen_ && su.icount == a.index_count &&
                           su.ibytes == ibytes && su.isrc == a.index_src && su.ib != VK_NULL_HANDLE &&
                           su.isample == UploadSample(a.index_src, ibytes) && geom_.buffers == su.buffers;
        if (share) {
            vkCmdBindIndexBuffer(cmd_, su.ib, su.ioff, geom_.itype);
            geom_.ib = su.ib;
            geom_.ioff = su.ioff;
            g_perf.shell_shared++;
        } else {
            Alloc ib = Upload(ibytes, 4);
            simd::Copy(ib.cpu, a.index_src, ibytes);
            vkCmdBindIndexBuffer(cmd_, ib.buf, ib.off, geom_.itype);
            geom_.ib = ib.buf;
            geom_.ioff = ib.off;
            if (shell_upload_ && su.ring == ring_gen_) {
                su.icount = a.index_count;
                su.ibytes = ibytes;
                su.isrc = a.index_src;
                su.isample = UploadSample(a.index_src, ibytes);
                su.ib = ib.buf;
                su.ioff = ib.off;
            }
        }
    }
}

// A frame drawn again: a draw that went the whole way in the frame, in the same state but for its constants (AsDrawn),
// draws with the frame's pipeline, shaders and geometry, its constants made again from the blended ones and its
// stage textures bound again (barriers, a target drawn since). The bloodbath redrew 700 such draws a picture at 5 us
// each, most of it assembling and uploading vertices it had already. False, nothing drawn, when it can't
bool VulkanBackend::ReuseDraw(const State& s) {
    auto lap = PerfClock::now();
    auto step = [&](int i) {
        if (diag::Perf()) g_perf.reuse_ms[i] += PerfLap(lap);
    };
    while (kept_draw_next_ < kept_draws_.size() && kept_draws_[kept_draw_next_].serial < pass_serial_)
        kept_draw_next_++;
    if (kept_draw_next_ >= kept_draws_.size() || kept_draws_[kept_draw_next_].serial != pass_serial_) {
        g_perf.redraw_unkept++;
        return false;
    }
    const KeptOne& r = kept_draws_[kept_draw_next_];
    // the slow path's Submit there starts the ring over, the geometry gone; a sampler cache since, its samplers gone
    if (CurrentFrame().used > kUploadSize - kUploadReserve || r.kept.filled.samplers_made != samplers_made_) {
        g_perf.redraw_refused++;
        return false;
    }
    TrackPost(s, r.flat);
    FurOcclusion(s, r.sh.shading);
    // the draw that took the first copy is the HUD's first, as in Draw: unrecorded, the picture's HUD drawn again
    // ran the glow passes again at the output's size (HudKeepSafe: first record isn't the copy's draw), its dome brighter
    if (&s != &sprite_ && !hud_replay_ && hud_copies_ && HudNativeWanted()) HudRecordDraw(s);
    if (!BindTargets(s) || bound_rt_ != r.kept.rt || bound_ds_ != r.kept.ds || bound_ms_ != r.kept.ms ||
        (!bound_rt_ && !bound_ds_) || !VelMatches(r.k)) {
        g_perf.redraw_refused++;
        return false;
    }
    step(0);
    DrawTextures stages{};  // zeroed, compared whole
    stages.kept = ShadingStages(r.sh.shading);
    const bool screen = r.sh.shading && g_program_shading[r.sh.shading - 1].screen;
    if (!BindStageTexturesAndTargets(s, stages, screen)) {
        g_perf.redraw_refused++;
        return false;
    }
    // as Draw leaves them: kTexFurGlow only the glow gather's
    for (int i = 0; i < 4; i++)
        if (i != 0 || !(stages.info[1].flags & kTexDepthBytes)) stages.info[i].flags &= uint8_t(~kTexFurGlow);
    // the stages as the shaders and pipeline were made for: their kinds; their images may be others (a target read is
    // a copy made again), their views and samplers then made again too, clamped or not as the frame's draw
    const DrawTextures& was = r.kept.stages;
    bool shape = stages.sampled == was.sampled && (stages.screen != VK_NULL_HANDLE) == (was.screen != VK_NULL_HANDLE);
    for (int i = 0; shape && i < 4; i++)
        shape = SameBytes(stages.info[i], was.info[i]) && stages.rt[i] == was.rt[i] && stages.exact[i] == was.exact[i];
    if (!shape) {
        g_perf.redraw_textures++;
        return false;
    }
    const ViewsAndSamplers* views = &r.kept.filled;
    if (!SameBytes(stages, was)) {
        FillViewsAndSamplers(s, stages, r.kept.filled.clamp, r.kept.filled.aniso);
        views = &filled_;
    }
    step(1);
    DrawConstants c{};
    Bindings b;
    UploadConstants(s, r.sh, r.k, stages, r.kept.size, c, b);
    step(2);
    EnsureRendering();
    if (r.kept.pso != drawn_.pso) {
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, r.kept.pso);
        drawn_.pso = r.kept.pso;
    }
    SetDynamic(r.k);
    for (int i = 0; i < 4; i++) {
        b.view[i] = views->view[i];
        b.smp[i] = views->smp[i];
    }
    if (!drawn_.bound || !SameBytes(b, drawn_.b)) {
        PushRaw(b);
        drawn_.b = b;
        drawn_.bound = true;
    }
    jitter_ = DrawJitter(r.flat);  // the picture's own, not the frame's
    SetViewportScissor(s, r.kept.size);
    SetBlendFactorStencilRef(s);
    if (r.whole) {
        // the shells between first (they bind the geometry), the draw, the shells beyond, its depth pass
        const uint32_t shading = r.sh.shading;
        const bool bound = shading && DrawBetweenShells(s, nullptr, shading, b, &r.g);
        if (!bound) BindKeptGeometry(r.g);
        uint32_t query = BeginCountedDraw(s);
        IssueKeptGeometry(r.g);
        EndCountedDraw(query);
        if (shading) DrawBeyondShells(s, nullptr, shading, b, &r.g);
        if (r.zpso) {
            vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, r.zpso);
            drawn_.pso = r.zpso;
            SetDynamic(r.zk);
            IssueKeptGeometry(r.g);
        }
        kept_.ok = false;
        kept_draw_next_++;
        g_perf.redrawn++;
        step(3);
        g_perf.reuse_n++;
        return true;
    }
    const Geometry& g = r.g;
    if (g.buffers) CmdBindVertexBuffers(cmd_, 0, g.buffers, g.bufs, g.offs, g.sizes, g.strides);
    if (g.topo != drawn_.topo) {
        CmdSetTopology(cmd_, VkPrimitiveTopology(g.topo));
        drawn_.topo = g.topo;
    }
    uint32_t query = BeginCountedDraw(s);
    if (g.index_count) {
        vkCmdBindIndexBuffer(cmd_, g.ib, g.ioff, g.itype);
        vkCmdDrawIndexed(cmd_, g.index_count, 1, 0, g.base_vertex, 0);
    } else {
        vkCmdDraw(cmd_, g.draw_count, 1, 0, 0);
    }
    EndCountedDraw(query);
    step(3);
    // kept as the frame kept it, with this draw's constants: the draws after it in its state take it up (FastDraw)
    const ViewsAndSamplers filled = *views;  // views may be filled_ itself
    kept_ = r.kept;
    kept_.jitter = jitter_;  // this picture's, not the frame's: FastDraw and ReuseRun draw with it
    kept_.b = b;
    kept_.stages = stages;
    kept_.filled = filled;
    kept_.ok = true;
    filled_ = filled;
    kept_draw_next_++;
    g_perf.redrawn++;
    step(4);
    g_perf.reuse_n++;
    return true;
}

// the bound geometry drawn again
void VulkanBackend::IssueGeometry(const Assembled& a) {
    if (a.index_count)
        vkCmdDrawIndexed(cmd_, a.index_count, 1, 0, a.base_vertex, 0);
    else
        vkCmdDraw(cmd_, a.draw_count, 1, 0, 0);
}

// ProgramShading::between: the shells between the draw before in the run and this one, its geometry bound and drawn
// with vertex constants of their own, then the draw's own bindings pushed back; false, nothing done, without any.
// They take no depth pass (zpso): the draws either side write theirs, a shell apart at most from where these would,
// and the shells go up from the skin, each in front of the one before, so no depth of theirs holds a later one back.
// In a close-up each pass covers much of the screen, the depth passes as much as the colors
bool VulkanBackend::DrawBetweenShells(const State& s, const Assembled* a, uint32_t shading, const Bindings& b,
                                      const Geometry* g) {
    const ProgramShading& ps = g_program_shading[shading - 1];
    int between = ps.between_live ? int(*ps.between_live) : ps.between;
    if (ps.between_of) {
        const bool reg = ps.fill_register >= 0 && ps.fill_register < int(s.vsc.size());
        const bool top = ps.top >= 0 && ps.top < int(s.vsc.size());
        const int n = ps.between_of(reg ? s.vsc[size_t(ps.fill_register)].data() : nullptr,
                                    top ? s.vsc[size_t(ps.top)].data() : nullptr);
        if (n >= 0) between = n;
    }
    if (between <= 0) return false;
    float from = ShadingBefore(shading), to = s.vsc[size_t(ps.top)][0];
    if (from < 0 || to <= from) return false;
    if (a)
        BindGeometry(*a);
    else
        BindKeptGeometry(*g);
    if (light_ && !replay_) return true;  // drawn light, none (still bound: drawn again, the draw isn't kept)
    Bindings eb = b;
    for (int j = 1; j <= between; j++) {
        Alloc vc = Upload(sizeof(s.vsc.v));
        std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc.v));
        float x = from + (to - from) * float(j) / float(between + 1);
        std::memcpy(vc.cpu + size_t(ps.top) * sizeof(s.vsc[0]), &x, sizeof(x));
        if (ps.between_mark >= 0 && ps.between_mark < int(s.vsc.size())) {
            const float mark = -1;
            std::memcpy(vc.cpu + size_t(ps.between_mark) * sizeof(s.vsc[0]) + sizeof(float), &mark, sizeof(mark));
        }
        eb.cb[0] = {vc.buf, vc.off, sizeof(s.vsc.v)};
        PushRaw(eb);
        if (a)
            IssueGeometry(*a);
        else
            IssueKeptGeometry(*g);
    }
    PushRaw(b);  // drawn_.b still holds it
    return true;
}

// ProgramShading::beyond_of: the shells past the draw, its piece's outermost, drawn after it with its geometry still
// bound and vertex constants of their own, then the draw's own bindings pushed back
void VulkanBackend::DrawBeyondShells(const State& s, const Assembled* a, uint32_t shading, const Bindings& b,
                                     const Geometry* g) {
    const ProgramShading& ps = g_program_shading[shading - 1];
    if (light_ && !replay_) return;  // drawn light
    if (!ps.beyond_of || !ps.top_layers || ps.top < 0 || ps.top >= int(s.vsc.size())) return;
    const float* top = s.vsc[size_t(ps.top)].data();
    if (top[0] <= 0 || int(top[3]) != ps.top_layers - 1) return;
    const bool reg = ps.fill_register >= 0 && ps.fill_register < int(s.vsc.size());
    float reach = 0;
    const int n = ps.beyond_of(reg ? s.vsc[size_t(ps.fill_register)].data() : nullptr, top, &reach);
    if (n <= 0 || reach <= 0) return;
    Bindings eb = b;
    for (int j = 1; j <= n; j++) {
        Alloc vc = Upload(sizeof(s.vsc.v));
        std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc.v));
        const float x = top[0] * (1 + reach * float(j) / float(n));
        std::memcpy(vc.cpu + size_t(ps.top) * sizeof(s.vsc[0]), &x, sizeof(x));
        if (ps.between_mark >= 0 && ps.between_mark < int(s.vsc.size())) {
            const float mark = -1;
            std::memcpy(vc.cpu + size_t(ps.between_mark) * sizeof(s.vsc[0]) + sizeof(float), &mark, sizeof(mark));
        }
        eb.cb[0] = {vc.buf, vc.off, sizeof(s.vsc.v)};
        PushRaw(eb);
        if (a)
            IssueGeometry(*a);
        else
            IssueKeptGeometry(*g);
    }
    PushRaw(b);
}

// Assemble, timed and counted
bool VulkanBackend::AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count,
                                 const uint8_t* indices, Assembled& a, bool patches) {
    auto perf_t = PerfClock::now();
    bool assembled = Assemble(s, prim, start, count, indices, a, patches);
    g_perf.assemble += PerfMs(perf_t);
    g_perf.verts += a.vertex_count;
    g_perf.raw += a.vertices.empty();
    return assembled;
}

bool VulkanBackend::EnsureQueries() {
    if (query_pool_) return true;
    if (queries_failed_) return false;
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = kQueries;
    if (vkCreateQueryPool(dev_, &qi, nullptr, &query_pool_) != VK_SUCCESS) {
        query_pool_ = VK_NULL_HANDLE;
        queries_failed_ = true;
        LOG_FIRST(1, "vulkan: no occlusion queries, visibility tests stay pending");
        return false;
    }
    if (host_query_reset_) vkResetQueryPool(dev_, query_pool_, 0, kQueries);
    else query_ring_.Init(kQueries);  // reset by the frame's next command buffer, RecordQueryResets
    query_use_.assign(kQueries, 0);
    return true;
}

// a draw while the title counts visible pixels gets an occlusion query of its own, kNoQuery otherwise; the query is
// begun inside the draw's render pass and ended there
uint32_t VulkanBackend::BeginCountedDraw(const State& s) {
    if (replay_ || !s.simple[kMCountEnable >> 2] || !EnsureQueries()) return kNoQuery;
    // the next query the GPU is done with: a host reset of one a submission still uses (the ring come round within
    // the frames in flight, many counted draws a frame) is invalid, and MoltenVK's validation caught it
    const uint64_t recording = fence_value_ + 1;
    uint32_t query = kNoQuery;
    if (host_query_reset_) {
        for (uint32_t tries = 0; tries < kQueries; tries++) {
            const uint32_t q = query_next_++ % kQueries;
            if (query_use_[q] > query_done_ && query_use_[q] < recording) query_done_ = Completed();
            if (query_use_[q] <= query_done_) {
                query = q;
                break;
            }
        }
    } else if (!query_ring_.Take(recording, &query)) {  // the next one reset by a recorded command
        query = kNoQuery;
    }
    if (query == kNoQuery) {
        LOG_FIRST(1, "vulkan: every occlusion query is in flight, a counted draw goes uncounted");
        return kNoQuery;
    }
    query_use_[query] = recording;
    frame_counted_++;
    if (host_query_reset_) vkResetQueryPool(dev_, query_pool_, query, 1);
    vkCmdBeginQuery(cmd_, query_pool_, query, precise_ ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    return query;
}

void VulkanBackend::EndCountedDraw(uint32_t query) {
    if (query == kNoQuery) return;
    vkCmdEndQuery(cmd_, query_pool_, query);
    counted_.push_back({query, SamplesPerPixel()});
}

// the console counts its own pixels: the bound target's scale and multisampling come out
float VulkanBackend::SamplesPerPixel() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw || !t->gh) return 1;
    float area = float(t->w) * float(t->h) / (float(t->gw) * float(t->gh));
    return area * float(bound_ms_ ? msaa_ : 1);
}

// reports whose draws the GPU has finished, written as the console's GPU writes them: time, count, then 0 for done
void VulkanBackend::DeliverReports() {
    constexpr uint32_t kTime = 0;
    constexpr uint32_t kTimeHigh = 4;
    constexpr uint32_t kCount = 8;
    constexpr uint32_t kStatus = 12;
    uint64_t done = Completed();
    while (!reports_.empty() && reports_.front().fence <= done) {
        const Report& r = reports_.front();
        double pixels = 0;
        for (const Query& q : r.queries) {
            uint64_t n = 0;
            vkGetQueryPoolResults(dev_, query_pool_, q.index, 1, sizeof(n), &n, sizeof(n), VK_QUERY_RESULT_64_BIT);
            pixels += double(n) / q.samples_per_pixel;
        }
        // XBE_REPORTS_VISIBLE: every test passes, an A/B switch for culling problems
        static const bool all_visible = diag::Env("XBE_REPORTS_VISIBLE") != nullptr;
        if (all_visible) pixels = 640.0 * 480.0;
        kernel::W32(r.va + kTime, uint32_t(presents_));
        kernel::W32(r.va + kTimeHigh, 0);
        kernel::W32(r.va + kCount, uint32_t(std::lround(pixels)));
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(r.va + kStatus, 0);
        query_ring_.Read(r.taken);
        reports_.pop_front();
    }
}

// without host query reset: the resets of the queries read, recorded at the start of a command buffer of the frame
// (outside a render pass); the pool is made here, before the first draw asks for a query
void VulkanBackend::RecordQueryResets() {
    if (host_query_reset_ || !EnsureQueries()) return;
    query_ring_.Record(cmd_, query_pool_, Completed());
}

bool VulkanBackend::PostWanted() const {
    const app::Settings& set = app::Get();
    return set.smaa || set.film_grain || set.chromatic_aberration ||
           (set.ambient_occlusion && g_view_constants.viewport >= 0) ||
           (set.motion_blur && g_view_constants.camera >= 0) || Keep3d() ||
           (StereoOn() && (set.stereo_auto_convergence || set.stereo_dynamic_convergence)) ||  // ReadNearest
           g_outlines.load(std::memory_order_relaxed) || MotionOn() || pause_keep_ ||
           (g_world_effect.on && *g_world_effect.on && g_view_constants.camera >= 0);
}

// the draw's program's PositionWSource, kPosWUnknown without one
int VulkanBackend::PosW(const State& s) {
    if (!(s.vs_handle & 1) || !s.vs || s.vs->program.empty()) return kPosWUnknown;
    EnsureProgramHash(s);
    auto [it, fresh] = pos_w_.try_emplace(s.vs->hash, kPosWUnknown);
    if (fresh) it->second = PositionWSource(s.vs->program);
    return it->second;
}

bool VulkanBackend::ScreenSpaceDraw(const State& s, const Assembled& a) { return ScreenSpace(s, a, PosW(s)); }

// a glyph of the title's text: stage 0 samples a glyph atlas. The frontend's menus draw it with a transform that isn't
// screen space, so it read as 3D, and the 2D cutoff (the effects, the HUD kept apart) fell after it: frame generation
// took the text for part of the picture and it ghosted. The game's own atlas counts as well as the player's fonts'
// (FontAtlasFor): by its size (IsGlyphSize, the frontend's titles never pass the string drawing that names the
// texture), or as GlyphQuad saw it (IsGlyphTexture). With the player's fonts off the Chapters menu's "Game 1" (capture
// 124334_0, draws 412-453) read as 3D, the copy fell at the frame's end, and the title was interpolated
bool VulkanBackend::TextDraw(const State& s) {
    TextureDesc d;
    return s.textures[0] && Describe(s.textures[0], d) && !d.cube && d.depth == 1 &&
           (IsGlyphSize(d.width, d.height) || IsGlyphTexture(d.data) || FontAtlasFor(d.data) != nullptr);
}

// stage 0 samples a target, or any stage a depth buffer through a color format: the title's own passes over the frame
// (bloom, depth of field), which stay under the effects. The depth of field's haze over a cutscene (a full-screen
// triangle blending by the depth's bytes, 0417 in capture 194232) read as 2D: the effects and HDR's copy went under it
// and the HUD kept apart from the upscaler (HudApart) took the whole haze for HUD
bool VulkanBackend::ReadsTarget(const State& s) {
    TextureDesc d;
    if (s.textures[0] && Describe(s.textures[0], d) &&
        targets_.count(SizedTargetKey(d.data, Format(d.format).depth, d.width, d.height)))
        return true;
    for (uint32_t tex : s.textures)
        if (tex && Describe(tex, d) && !Format(d.format).depth &&
            targets_.count(SizedTargetKey(d.data, true, d.width, d.height)))
            return true;
    return false;
}

// a 3D draw onto the frame-sized target marks it; the first screen space one after that draws the effects under it.
// The occlusion goes before: at the first screen space draw onto the frame or reading it, under the title's own passes
void VulkanBackend::TrackPost(const State& s, bool flat, bool can_copy) {
    if (hud_replay_) {
        if (interp::g_run_tag.outlines) OutlinesAgain();
        return;
    }
    struct Tracking {
        bool& on;
        explicit Tracking(bool& o) : on(o) { on = true; }
        ~Tracking() { on = false; }
    } tracking{tracking_draw_};
    if (interp::g_run_tag.outlines && post_done_) OutlinesAgain();
    // XBE_POST_TRACE: the outline marks' draws (stencil writing the top two bits a mark, d3d::OutlineMark)
    if (g_outlines.load(std::memory_order_relaxed)) {
        const bool marked = s.rs[kRsStencilEnable] && (SimpleState(s, kMStencilWriteMask) & 0xC0) == 0xC0 &&
                            (SimpleState(s, kMStencilRef) & 0xC0);
        if (marked) post_trace_.marked++;
        if (post_done_ && marked) post_trace_.marked_after++;
        if (post_done_ && !flat) post_trace_.solid_after++;
    }
    if (post_done_ && hdr_3d_rt_) HdrTrack(s, flat);
    if (post_done_ && !flat && s.zs.header && AlwaysSlice(s)) {
        Target* ct = FindTarget(s.rt, false);  // post_rt_ is a target's own data, not the draw's raw surface
        if (ct && ct->data == post_rt_) {
            choc_drawn_ = true;
            choc_zs_ = s.zs;
        }
    }
    // the motion pass's depth, kept this picture already: 3D onto the frame after it takes it again at the next 2D
    // draw onto the frame (KeepMotionDepth)
    if (motion_z_ && MotionOn() && motion_[pic_slot_ % kMaxGen].taken == presents_ + 1 && s.rt.data == motion_rs_.data) {
        if (!flat && s.rs[kRsZEnable]) motion_late_ = true;
        else if (flat && motion_late_) KeepMotionDepth(true);
    }
    if (post_done_ || !PostWanted()) return;
    PostTrace& pt = post_trace_;
    Target* rt = FindTarget(s.rt, false);
    if (flat && !occlusion_done_ && post_rt_ && ((rt && rt->data == post_rt_) || (ReadsFrame(s) && !IntoGrab(s.rt.data))))
        ApplyOcclusion();
    if (flat && !world_done_ && post_rt_ && ((rt && rt->data == post_rt_) || (ReadsFrame(s) && !IntoGrab(s.rt.data))))
        ApplyWorldEffect();
    if (!rt) {
        pt.no_target++;
        return;
    }
    if (rt->gw != guest_w_ || rt->gh != guest_h_) {
        if (!flat) {
            pt.other++;
            pt.other_rt = rt->data;
            pt.ow = rt->gw;
            pt.oh = rt->gh;
        }
        return;
    }
    if (!flat) {
        pt.solid++;
        post_rt_ = rt->data;
        TrackView(s);
        if (fsr3_on_ && !StereoOn()) Fsr3Opaque(s, *rt, can_copy);
        if (s.rs[kRsZEnable]) {
            motion_rs_ = s.rt;
            motion_zs_ = s.zs;
            motion_z_ = true;
        }
        return;
    }
    if (post_rt_ != rt->data) {
        pt.flat_elsewhere++;
        return;
    }
    if (ReadsTarget(s) && !(fg_on_ && interp::g_run_tag.screen_2d)) {
        pt.flat_reads++;
        return;
    }
    pt.applied = "at a 2D draw";
    ApplyPost(*rt);
    KeepPause(*rt);
}

// a 3D draw on the frame that tests depth: its surfaces, and its program's view when g_view_constants' registers hold
// one (another program may keep other things there)
void VulkanBackend::TrackView(const State& s) {
    const ViewConstants& vc = g_view_constants;
    if (vc.viewport < 0 || !(s.vs_handle & 1) || !s.rs[kRsZEnable]) return;
    std::array<float, 4> vp[2] = {s.vsc[size_t(vc.viewport)], s.vsc[size_t(vc.viewport + 1)]};
    std::array<float, 4> pr[4];
    for (int i = 0; i < 4; i++) pr[i] = s.vsc[size_t(vc.projection + i)];
    // the off-diagonal zeros too: a program keeping other things in the first row (Frankie's 16-vertex line draw in
    // BarnInside, B01DA311, its c3 -92.7 -20.7 -37.3 928) leaves the other three rows a projection's
    bool perspective = pr[0][0] != 0 && pr[0][1] == 0 && pr[1][0] == 0 && pr[1][1] != 0 && pr[2][0] == 0 &&
                       pr[2][1] == 0 && pr[2][3] != 0 && pr[3][0] == 0 && pr[3][1] == 0 && pr[3][2] == -1 &&
                       pr[3][3] == 0 && vp[0][0] != 0 && vp[0][1] != 0 && vp[0][2] != 0;
    if (!perspective) return;
    if (view_ok_ && (vp[0] != view_vp_[0] || vp[1] != view_vp_[1])) many_views_ = true;
    // the camera: a new frame's turns the one before's into the frame before's
    if (vc.camera >= 0) {
        const auto& tag = s.vsc[size_t(vc.camera + 3)];
        if (tag[3] == 1.0f && tag[1] == 0.0f && tag[2] == 0.0f) {
            const uint32_t frame = uint32_t(tag[0]);
            if (!cam_seen_ || frame != cam_frame_) {
                std::copy(cam_, cam_ + 3, cam_before_);
                cam_before_frame_ = cam_frame_;
                cam_before_seen_ = cam_seen_;
            }
            for (int i = 0; i < 3; i++) cam_[i] = s.vsc[size_t(vc.camera + i)];
            cam_frame_ = frame;
            cam_seen_ = true;
        }
    }
    std::copy(vp, vp + 2, view_vp_);
    std::copy(pr, pr + 4, view_pr_);
    // for FSR 3.1: depth = A + B / distance (as the occlusion takes it), across: ndc = x row . p / distance, so view
    // x / distance = ndc / x[0] (the rows' offsets left out)
    if (s.zscale != 0) {
        ViewCamera& cam = view_cam_[pic_slot_ % kMaxGen];
        cam.depth_to_view[0] = (vp[1][2] - vp[0][2] * pr[2][2]) / s.zscale;
        cam.depth_to_view[1] = vp[0][2] * pr[2][3] / s.zscale;
        cam.depth_to_view[2] = 1.0f / std::fabs(pr[0][0]);
        cam.depth_to_view[3] = 1.0f / std::fabs(pr[1][1]);
        cam.frame = presents_ + 1;
        view_cam_last_ = cam;
    }
    post_surf_ = s.rt;
    post_zs_ = s.zs;
    post_zscale_ = s.zscale;
    view_ok_ = true;
}

bool VulkanBackend::IntoGrab(uint32_t data) {
    const uint32_t tex = g_grab_texture.load(std::memory_order_relaxed);
    if (!tex) return false;
    if (tex != grab_any_tex_) {
        TextureDesc d;
        grab_any_tex_ = tex;
        grab_any_data_ = Describe(tex, d) ? d.data : 0;
    }
    return grab_any_data_ && mem::VirtualFromPhysical(data) == grab_any_data_;
}

// the occlusion after all the 3D (f4718cb) came after the fur too, and read the depth its shells leave: in only where
// a strand is opaque enough (depth_alpha's pass), near and far speckled, dark dots over the coat. Until IntoGrab took
// the surface's virtual address the occlusion ran at the shrink into the screen grab, before the fur, by chance
bool VulkanBackend::FurOcclusion(const State& s, uint32_t shading) {
    if (!shading || occlusion_done_ || post_done_ || hud_replay_ || !post_rt_ || !app::Get().ambient_occlusion)
        return false;
    const ProgramShading& ps = g_program_shading[shading - 1];
    if (ps.depth_alpha <= 0 || (ps.top >= 0 && !(s.vsc[size_t(ps.top)][0] > 0))) return false;
    Target* rt = FindTarget(s.rt, false);
    if (!rt || rt->data != post_rt_) return false;
    ApplyOcclusion();
    return true;
}

bool VulkanBackend::ReadsFrame(const State& s) {
    for (uint32_t tex : s.textures) {
        TextureDesc d;
        if (tex && Describe(tex, d) && d.data == post_rt_) return true;
    }
    return false;
}

// a 3D draw onto the picture under FSR 3.1: one that blends without writing depth, first in the picture or after one
// that wrote depth, has the picture copied first (the copy before the last such run is the one the mask goes by: the
// game draws what blends after what doesn't, mostly). More than 16 copies, or one due where it can't be made, and the
// picture goes without. XBE_FSR_REACTIVE=0 leaves the mask out, for finding what it brings out
void VulkanBackend::Fsr3Opaque(const State& s, Target& rt, bool can_copy) {
    static const bool off = [] {
        const char* v = diag::Env("XBE_FSR_REACTIVE");
        return v && *v == '0';
    }();
    if (off || fsr_gave_up_ || !s.rs[kRsZEnable]) return;
    PsoKey k;
    std::memset(&k, 0, sizeof(k));
    KeyBlend(s, k);
    const bool zwrite = SimpleState(s, kMZWriteEnable) != 0;
    if (zwrite || !k.blend) {
        fsr_solid_since_ = fsr_solid_since_ || zwrite;
        return;
    }
    if (fsr_copies_ && !fsr_solid_since_) return;  // the run's copy taken
    if (!can_copy || ++fsr_copies_ > 16 || !rt.res || rt.res->samples != VK_SAMPLE_COUNT_1_BIT) {
        fsr_gave_up_ = true;
        return;
    }
    fsr_solid_since_ = false;
    ImageRef& im = fsr_opaque_[pic_slot_ % kMaxGen];
    if (!im || im->w != rt.w || im->h != rt.h || im->format != rt.fmt) {
        if (im) Retire(im);
        im = NewImage({.fmt = rt.fmt, .w = rt.w, .h = rt.h,
                       .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!im) {
            fsr_gave_up_ = true;
            return;
        }
    }
    Transition(*rt.res, kSrc);
    Transition(*im, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {rt.w, rt.h, 1};
    vkCmdCopyImage(cmd_, rt.res->image, kSrc, im->image, kDst, 1, &r);
    g_perf.fsr_copies++;
}

// the picture's reactive mask, when it has a copy from before what blends over it and wrote no depth since
void VulkanBackend::Fsr3Reactive() {
    const uint32_t slot = pic_slot_ % kMaxGen;
    const bool usable = fsr_copies_ && !fsr_gave_up_ && !fsr_solid_since_;
    fsr_copies_ = 0;
    fsr_solid_since_ = fsr_gave_up_ = false;
    ImageRef& opaque = fsr_opaque_[slot];
    Target* t = FindTarget(post_surf_, false);
    if (!usable || !opaque || !t || t->data != post_rt_ || !t->res || t->w != opaque->w || t->h != opaque->h) return;
    ImageRef& out = fsr_reactive_[slot];
    if (!out || out->w != t->w || out->h != t->h) {
        if (out) Retire(out);
        out = NewImage({.fmt = VK_FORMAT_R32_SFLOAT, .w = t->w, .h = t->h,
                        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!out) return;
    }
    Transition(*t->res, kRead);
    Transition(*opaque, kRead);
    Transition(*out, VK_IMAGE_LAYOUT_GENERAL);
    Barrier();
    const XbeDlssImage o{opaque->image, opaque->view, opaque->format, VK_IMAGE_ASPECT_COLOR_BIT, opaque->w, opaque->h};
    const XbeDlssImage c{t->res->image, t->res->view, t->res->format, VK_IMAGE_ASPECT_COLOR_BIT, t->w, t->h};
    const XbeDlssImage m{out->image, out->view, out->format, VK_IMAGE_ASPECT_COLOR_BIT, out->w, out->h};
    const bool ok = fsr3_->Reactive(cmd_, o, c, m, FsrTimer());
    ForgetDrawCmd();
    if (ok) fsr_reactive_frame_[slot] = presents_ + 1;
}

// XBE_AO_OLD_NOISE=1: the occlusion's spiral turned per pixel by the gradient noise it had before the 4x4 tile, for
// comparing the two
namespace {
bool OldAoNoise() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_AO_OLD_NOISE");
        return e && *e && *e != '0';
    }();
    return on;
}
// XBE_AO_OLD_FOLD=1: each occlusion tap counted by its cosine past 0.1, as before shallow folds and layers laid over a
// surface were left alone
bool OldAoFold() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_AO_OLD_FOLD");
        return e && *e && *e != '0';
    }();
    return on;
}
}  // namespace

namespace {
// the nearest of 8 x 8 points of each cell of the picture, as the distance along the view (A + B / distance = depth, as
// in kOcclusionGlsl); the sky far off
constexpr uint32_t kNearW = 32, kNearH = 18;
constexpr const char* kNearestGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 k; };
layout(TEXB(0)) uniform texture2D a;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
vec4 nearest() {
    float d = 1.0;
    for (int n = 0; n < 64; n++)
        d = min(d, SAMPLE_LOD(a, ps, (floor(gl_FragCoord.xy) + (vec2(float(n % 8), float(n / 8)) + 0.5) / 8.0) * k.zw, 0.0).r);
    return vec4(k.y / min(d - k.x, -1e-7));
}
#if defined(XBE_ENTRY_nearest)
void main() { frag = nearest(); }
#endif
)" GPU_FS_END R"(
)";
}  // namespace

void VulkanBackend::ReadNearest() {
    const bool dynamic = app::Get().stereo_dynamic_convergence;
    if (!dynamic) convergence_.Reset();
    if (!StereoOn() || (!app::Get().stereo_auto_convergence && !dynamic)) {
        nearest_ = 0;
        convergence_.Reset();
        near_view_seen_ = false;
        for (NearRead& r : near_reads_) r.ready = false;
        return;
    }
    if (eye_ || replay_ || !view_ok_ || post_zscale_ == 0) return;
    NearRead& rd = near_reads_[frame_ % kFrames];
    // this frame slot's last one: the GPU was waited for when the slot came round
    if (rd.ready) {
        rd.ready = false;
        vmaInvalidateAllocation(vma_, rd.buf->alloc, 0, VK_WHOLE_SIZE);
        std::array<float, kNearW * kNearH> w;
        std::memcpy(w.data(), rd.buf->map, sizeof(w));
        for (float& v : w)
            if (!(v > 0)) v = 1e9f;
        const auto now = std::chrono::steady_clock::now();
        const float passed = std::chrono::duration<float>(now - near_at_).count();
        near_at_ = now;
        if (dynamic) convergence_.Read(w.data(), kNearW, kNearH, passed, rd.cut);
        // a few cells may come nearer than what counts: a blade of grass, a wall's edge sliding past
        auto at = w.begin() + w.size() / 32;
        std::nth_element(w.begin(), at, w.end());
        const float seen = std::clamp(*at, 1.0f, 1e6f);
        const float dt = std::clamp(passed, 0.0f, 0.1f);
        // in log distance, faster in than out
        if (nearest_ <= 0) nearest_ = seen;
        else nearest_ *= std::pow(seen / nearest_, 1.0f - std::exp(-dt * (seen < nearest_ ? 8.0f : 3.0f)));
    }
    Target* z = FindTarget(post_zs_, true);
    if (!z || !z->res || !z->res->depth_view) return;
    if (!near_img_)
        near_img_ = NewImage({.fmt = VK_FORMAT_R32_SFLOAT, .w = kNearW, .h = kNearH,
                              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT});
    if (!rd.buf) rd.buf = NewBuffer(sizeof(float) * kNearW * kNearH, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    if (!near_img_ || !rd.buf) return;
    ResolveSamples(*z);
    Transition(*z->res, kRead);
    const auto &s = view_vp_[0], &o = view_vp_[1], &zr = view_pr_[2];
    const float p[8] = {(o[2] - s[2] * zr[2]) / post_zscale_, s[2] * zr[3] / post_zscale_, 1.0f / kNearW, 1.0f / kNearH};
    const VkImageView views[3] = {z->res->Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE};
    Pass(kNearestGlsl, "nearest", VK_FORMAT_R32_SFLOAT, *near_img_, kNearW, kNearH, views, p, -1);
    Transition(*near_img_, kSrc);
    Barrier();
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {kNearW, kNearH, 1};
    vkCmdCopyImageToBuffer(cmd_, near_img_->image, kSrc, rd.buf->buf, 1, &r);
    HostBarrier();
    rd.ready = true;
    // a split screen's cameras take turns
    const stereo::View view = {cam_[0], cam_[1], cam_[2]};
    const bool one = cam_seen_ && !many_views_;
    rd.cut = one && near_view_seen_ && stereo::Cut(near_view_, view, convergence_.At());
    near_view_ = view;
    near_view_seen_ = one;
}

// the occlusion's passes over the frame, by the depth buffer its last 3D draw with a view tested
void VulkanBackend::ApplyOcclusion() {
    occlusion_done_ = true;
    KeepMotionDepth();
    ReadNearest();
    if (fsr3_on_ && !StereoOn()) Fsr3Reactive();
    const app::Settings& set = app::Get();
    if (!set.ambient_occlusion || !view_ok_ || (light_ && !replay_)) return;
    Target* t = FindTarget(post_surf_, false);
    Target* z = FindTarget(post_zs_, true);
    if (!t || t->data != post_rt_ || !z || !z->res || !z->res->depth_view || z->w != t->w || z->h != t->h) return;
    uint32_t hw = (t->w + 1) / 2, hh = (t->h + 1) / 2;
    for (size_t i = 0; i < 3; i++) {
        ImageRef& im = occlusion_tmp_[i];
        uint32_t w = i ? hw : t->w, h = i ? hh : t->h;
        VkFormat fmt = i ? kBgra : t->fmt;
        if (im && im->w == w && im->h == h && im->format == fmt) continue;
        if (im) Retire(im);
        im = NewImage({.fmt = fmt, .w = w, .h = h,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!im) return;
    }
    if (cap_) fprintf(cap_, "     note ambient occlusion over %08X by %08X\n", t->data, z->data);
    ResolveSamples(*t);
    ResolveSamples(*z);
    Transition(*t->res, kSrc);
    Transition(*occlusion_tmp_[0], kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t->w, t->h, 1};
    vkCmdCopyImage(cmd_, t->res->image, kSrc, occlusion_tmp_[0]->image, kDst, 1, &r);
    WriteRes(*t, true);
    t->drawn = true;
    // depth = (screen z * scale + offset) / zscale, screen z = (z row . p) / w at z = -w: A + B / w
    const auto &s = view_vp_[0], &o = view_vp_[1], &x = view_pr_[0], &y = view_pr_[1], &zr = view_pr_[2];
    float p[20] = {1.0f / t->w, 1.0f / t->h, float(set.ambient_occlusion_radius), set.ambient_occlusion / 100.0f,
                   float(t->gw), float(t->gh), (o[2] - s[2] * zr[2]) / post_zscale_, s[2] * zr[3] / post_zscale_,
                   s[0], s[1], o[0], o[1],
                   x[0], x[2], x[3], OldAoNoise() ? 1.0f : 0.0f,
                   y[1], y[2], y[3], OldAoFold() ? 1.0f : 0.0f};
    Image& frame = *occlusion_tmp_[0];
    Image& occ = *occlusion_tmp_[1];
    Image& blur = *occlusion_tmp_[2];
    auto run = [&](const char* entry, VkFormat fmt, Image& dst, uint32_t w, uint32_t h, Image* in0, Image* in1) {
        for (Image* im : {in0, in1}) Transition(*im, kRead);
        const VkImageView views[3] = {in0->Sampled(), in1->Sampled(), VK_NULL_HANDLE};
        Pass(kOcclusionGlsl, entry, fmt, dst, w, h, views, p, -1, 20);
    };
    run("occlusion", kBgra, occ, hw, hh, z->res.get(), z->res.get());
    run("blurx", kBgra, blur, hw, hh, &occ, z->res.get());
    run("blury", kBgra, occ, hw, hh, &blur, z->res.get());
    run("apply", t->fmt, *t->res, t->w, t->h, &frame, &occ);
}

void VulkanBackend::ApplyWorldEffect() {
    world_done_ = true;
    const WorldEffect& e = g_world_effect;
    if (!e.on || !*e.on || !e.fill) return;
    // XBE_WORLD_TRACE=1: why the pass is left out, each time that changes
    static const bool trace = [] {
        const char* v = diag::Env("XBE_WORLD_TRACE");
        return v && *v && *v != '0';
    }();
    static const char* told = nullptr;
    auto skip = [&](const char* why) {
        if (trace && why != told) LOGR("world effect: %s", why);
        told = why;
    };
    if (!view_ok_) return skip("no view this picture");
    if (many_views_) return skip("more than one view this picture");
    if (!cam_seen_) return skip("no camera (ViewConstants::camera) seen");
    if (post_zscale_ == 0) return skip("no depth scale");
    Target* t = FindTarget(post_surf_, false);
    Target* z = FindTarget(post_zs_, true);
    if (!t || t->data != post_rt_ || !t->res) return skip("the frame's target not found");
    if (!z || !z->res || !z->res->depth_view || z->w != t->w || z->h != t->h)
        return skip("no depth buffer of the frame's size");
    // a frame drawn light isn't shown: its pictures drawn again draw their own
    if (light_ && !replay_) return skip("the frame drawn light");
    constexpr uint32_t kHead = 36;
    float p[kHead + kWorldEffectFloats] = {};
    static_assert((kHead + kWorldEffectFloats) * 4 <= 16384);  // Vulkan's least maxUniformBufferRange
    // the view as the occlusion takes it (kOcclusionGlsl's px, frame, vp, pr, pr2), the camera, the clock
    const auto &s = view_vp_[0], &o = view_vp_[1], &x = view_pr_[0], &y = view_pr_[1], &zr = view_pr_[2];
    // the volume at half the frame's size; an in-between picture's at a quarter (XBE_WORLD_LIGHT=0: half too), drawn
    // into the corner of the same image. Its softness hides the coarser steps, and it is shown for half as long
    static const bool light_between = [] {
        const char* v = diag::Env("XBE_WORLD_LIGHT");
        return !(v && *v == '0');
    }();
    const uint32_t vw = (t->w + 1) / 2, vh = (t->h + 1) / 2;
    const bool quarter = replay_ && light_between && !StereoOn();  // in 3D both eyes' alike
    const uint32_t hw = quarter ? (t->w + 3) / 4 : vw, hh = quarter ? (t->h + 3) / 4 : vh;
    const float head[20] = {1.0f / t->w, 1.0f / t->h, float(hw), float(hh), float(t->gw), float(t->gh),
                            (o[2] - s[2] * zr[2]) / post_zscale_, s[2] * zr[3] / post_zscale_,
                            s[0], s[1], o[0], o[1], x[0], x[2], x[3], 0, y[1], y[2], y[3], 0};
    std::copy(std::begin(head), std::end(head), p);
    for (int i = 0; i < 3; i++) std::copy(cam_[i].begin(), cam_[i].end(), p + 20 + i * 4);
    p[32] = ShadingClock();
    float rect[4] = {0, 0, float(t->w), float(t->h)};
    const uint32_t n = std::min(e.fill(p + kHead, reinterpret_cast<const float (*)[4]>(cam_[0].data()), p, rect),
                                kWorldEffectFloats);
    // the passes' pipelines made on the first picture they could be drawn over, not on the first blast's: a compile
    // there stalls the frame it goes off on and skips the start of its short animation
    constexpr VkFormat kVolume = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (world_warm_fmt_ != t->fmt) {
        world_warm_fmt_ = t->fmt;
        EnsurePassPipeline(e.glsl, "volume", kVolume, -1);
        EnsurePassPipeline(e.glsl, "effect", t->fmt, -1);
    }
    if (!n) return skip("nothing to draw");
    // the box the passes are drawn in, whole pixels and two more round it; the volume's the texels under it, two more
    // round them (the effect's Upsample reads each pixel's four nearest)
    const auto clampi = [](float v, uint32_t hi) { return int32_t(std::clamp(v, 0.0f, float(hi))); };
    const int32_t bx0 = clampi(std::floor(rect[0]) - 2, t->w), by0 = clampi(std::floor(rect[1]) - 2, t->h);
    const int32_t bx1 = clampi(std::ceil(rect[2]) + 2, t->w), by1 = clampi(std::ceil(rect[3]) + 2, t->h);
    if (bx1 <= bx0 || by1 <= by0) return skip("off the screen");
    skip("drawn");
    const VkRect2D box{{bx0, by0}, {uint32_t(bx1 - bx0), uint32_t(by1 - by0)}};
    const float sx = float(hw) / float(t->w), sy = float(hh) / float(t->h);
    const int32_t vx0 = clampi(std::floor(bx0 * sx) - 2, hw), vy0 = clampi(std::floor(by0 * sy) - 2, hh);
    const int32_t vx1 = clampi(std::ceil(bx1 * sx) + 2, hw), vy1 = clampi(std::ceil(by1 * sy) + 2, hh);
    const VkRect2D vbox{{vx0, vy0}, {uint32_t(vx1 - vx0), uint32_t(vy1 - vy0)}};
    if (!world_tmp_ || world_tmp_->w != t->w || world_tmp_->h != t->h || world_tmp_->format != t->fmt) {
        if (world_tmp_) Retire(world_tmp_);
        world_tmp_ = NewImage({.fmt = t->fmt, .w = t->w, .h = t->h,
                               .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!world_tmp_) return;
    }
    if (cap_) fprintf(cap_, "     note world effect over %08X by %08X, %u floats\n", t->data, z->data, n);
    ResolveSamples(*t);
    ResolveSamples(*z);
    Transition(*t->res, kSrc);
    Transition(*world_tmp_, kDst);
    Barrier();
    // the frame as it was, within the box and an eighth of the frame round it: what the shockwaves and the heat bend
    // in from beside it
    const int32_t mx = int32_t(t->w / 8), my = int32_t(t->h / 8);
    const int32_t cx0 = std::max(bx0 - mx, 0), cy0 = std::max(by0 - my, 0);
    const int32_t cx1 = std::min(bx1 + mx, int32_t(t->w)), cy1 = std::min(by1 + my, int32_t(t->h));
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.srcOffset = r.dstOffset = {cx0, cy0, 0};
    r.extent = {uint32_t(cx1 - cx0), uint32_t(cy1 - cy0), 1};
    vkCmdCopyImage(cmd_, t->res->image, kSrc, world_tmp_->image, kDst, 1, &r);
    WriteRes(*t, true);
    t->drawn = true;
    // the volume at half the size (float, for the light past 1), then the frame drawn with it
    if (!world_vol_ || world_vol_->w != vw || world_vol_->h != vh) {
        if (world_vol_) Retire(world_vol_);
        world_vol_ = NewImage({.fmt = kVolume, .w = vw, .h = vh,
                               .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!world_vol_) return;
    }
    // the effect's noise as a 3D texture, once
    if (!world_noise_ && e.noise && e.noise_size) {
        const uint32_t ns = e.noise_size, bytes = ns * ns * ns;
        world_noise_ = NewImage({.fmt = VK_FORMAT_R8_UNORM, .w = ns, .h = ns, .d = ns, .type = VK_IMAGE_VIEW_TYPE_3D});
        if (!world_noise_) return;
        Alloc up = Upload(bytes, 16);
        std::memcpy(up.cpu, e.noise, bytes);
        Transition(*world_noise_, kDst);
        VkBufferImageCopy r3{};
        r3.bufferOffset = up.off;
        r3.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r3.imageExtent = {ns, ns, ns};
        vkCmdCopyBufferToImage(cmd_, up.buf, world_noise_->image, kDst, 1, &r3);
        Transition(*world_noise_, kRead);
    }
    const VkImageView noise = world_noise_ ? world_noise_->view : dummy_3d_->view;
    Transition(*world_tmp_, kRead);
    Transition(*z->res, kRead);
    const VkImageView depth_only[3] = {world_tmp_->Sampled(), z->res->Sampled(), VK_NULL_HANDLE};
    // the constants all sent, whatever n: the passes' cbuffer is declared at its full size
    Pass(e.glsl, "volume", kVolume, *world_vol_, hw, hh, depth_only, p, -1, kHead + kWorldEffectFloats, noise, wrap_3d_,
         &vbox);
    Transition(*world_vol_, kRead);
    Transition(*z->res, kRead);
    const VkImageView views[3] = {world_tmp_->Sampled(), z->res->Sampled(), world_vol_->Sampled()};
    Pass(e.glsl, "effect", t->fmt, *t->res, t->w, t->h, views, p, -1, kHead + kWorldEffectFloats, noise, wrap_3d_,
         &box);
}

bool VulkanBackend::SmoothDepthOfField(const State& s) {
    Target* t = bound_rt_;
    TextureDesc d;
    if (!t || !t->res || t->depth || !t->gh || !s.textures[0] || !Describe(s.textures[0], d)) return false;
    auto zit = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (zit == targets_.end() || !zit->second.res || !zit->second.res->depth_view) return false;
    Target& z = zit->second;
    if (z.w != t->w || z.h != t->h) return false;
    const ShadingField table = FocusField();
    if (!table.data || table.w < 2) return false;
    // a frame drawn light isn't shown: neither blur drawn
    if (light_ && !replay_) return true;
    const uint32_t hw = (t->w + 1) / 2, hh = (t->h + 1) / 2;
    constexpr VkFormat kHalf = VK_FORMAT_R16G16B16A16_SFLOAT;
    for (size_t i = 0; i < std::size(dof_tmp_); i++) {
        ImageRef& im = dof_tmp_[i];
        const uint32_t w = i ? hw : t->w, h = i ? hh : t->h;
        const VkFormat fmt = i ? kHalf : t->fmt;
        if (im && im->w == w && im->h == h && im->format == fmt) continue;
        if (im) Retire(im);
        im = NewImage({.fmt = fmt, .w = w, .h = h,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!im) return false;
    }
    const VkImageView table_view = FieldImageView(dof_table_, table);
    if (!table_view) return false;
    const float focus = DofFocus(table);
    NoteSmoothDepthOfField();  // super fur's haze by the lens blur's (HazeField)
    if (cap_) fprintf(cap_, "     note smooth depth of field over %08X by %08X, focus %.4f\n", t->data, z.data, focus);
    ResolveSamples(*t);
    ResolveSamples(z);
    Image& frame = *dof_tmp_[0];
    Transition(*t->res, kSrc);
    Transition(frame, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t->w, t->h, 1};
    vkCmdCopyImage(cmd_, t->res->image, kSrc, frame.image, kDst, 1, &r);
    WriteRes(*t, true);
    t->drawn = true;
    // fur marked the frame's alpha this frame (ProgramShading::unsharpened): it lends its depth to its edge, as
    // DepthBytes has it for the title's composite
    const bool furred = fur_marked_ == frame_;
    const float k = float(t->h) / float(t->gh);  // host pixels per console pixel
    const float most = std::min(DofRadius() * k * 0.5f, 16.0f);  // half size pixels
    const float p[12] = {1.0f / t->w, 1.0f / t->h, float(t->w), float(t->h),
                         1.0f / hw,   1.0f / hh,   float(hw),   float(hh),
                         most,        focus,       furred ? 1.0f : 0.0f, std::max(k, 1.0f)};
    Image& half = *dof_tmp_[1];
    Image& near_h = *dof_tmp_[2];
    Image& near_v = *dof_tmp_[3];
    Image& soft = *dof_tmp_[4];
    auto run = [&](const char* entry, VkFormat fmt, Image& dst, uint32_t w, uint32_t h,
                   std::array<VkImageView, 4> views) {
        writes_++;
        VkPipeline pso = EnsurePassPipeline(kSmoothDofGlsl, entry, fmt, -1);
        if (!pso) return;
        Alloc cb = Upload(kPassCbBytes);
        std::memcpy(cb.cpu, p, sizeof(p));
        SetTargets(&dst, nullptr);
        SetFullViewport(w, h);
        DrawFullScreen(pso, cb, views);
        bound_rt_ = bound_ds_ = nullptr;
    };
    auto in = [&](Image& im) {
        Transition(im, kRead);
        return im.Sampled();
    };
    run("down", kHalf, half, hw, hh, {in(*z.res), in(frame), table_view, VK_NULL_HANDLE});
    run("nearh", kHalf, near_h, hw, hh, {in(half), VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE});
    run("nearv", kHalf, near_v, hw, hh, {in(near_h), VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE});
    run("gather", kHalf, soft, hw, hh, {in(half), in(near_v), VK_NULL_HANDLE, VK_NULL_HANDLE});
    run("apply", t->fmt, *t->res, t->w, t->h, {in(frame), in(soft), in(*z.res), table_view});
    return true;
}

// for an upscaler; XBE_JITTER=1 with XBE_MOTION_VIEW too, to see it without one
// XBE_JITTER=0 turns it off under DLSS too, for finding what the jitter brings out
bool VulkanBackend::Jittering() const {
    static const char* e = diag::Env("XBE_JITTER");
    static const bool on = e != nullptr && *e != '0', off = e != nullptr && *e == '0';
    return !off && (upscale_ || (on && MotionWanted()));
}

// each picture shown takes the next point of Halton's (2, 3) in a cycle of jitter_phases_, within half a pixel each
// way
std::array<float, 2> VulkanBackend::Jitter(uint32_t slot) const {
    if (!Jittering()) return {};
    uint32_t i = uint32_t((shown_base_ + slot) % jitter_phases_) + 1;
    return {Halton(i, 2) - 0.5f, Halton(i, 3) - 0.5f};
}

// at the first 2D after the frame's 3D (ApplyOcclusion's time), which may clear the depth or draw over it, or as the
// frame left it: once a picture
void VulkanBackend::KeepMotionDepth(bool again) {
    if (!MotionOn() || !motion_z_) return;
    MotionSlot& m = motion_[pic_slot_ % kMaxGen];
    if (m.taken == presents_ + 1 && !(again && motion_late_ && !motion_blocked_)) return;
    motion_late_ = false;
    Target* rt = FindTarget(motion_rs_, false);
    Target* z = FindTarget(motion_zs_, true);
    if (!rt || !z || !z->res || z->w != rt->w || z->h != rt->h) return;
    ResolveSamples(*z);
    if (!m.depth || m.depth->w != z->w || m.depth->h != z->h) {
        if (m.depth) Retire(m.depth);
        m.depth = NewImage({.fmt = depth_fmt_, .w = z->w, .h = z->h,
                            .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!m.depth) return;
    }
    if (cap_)
        fprintf(cap_, "     note motion depth of %08X kept for picture slot %u%s\n", z->data, pic_slot_,
                m.taken == presents_ + 1 ? " again, after 3D drawn since" : "");
    Transition(*z->res, kSrc);
    Transition(*m.depth, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {z->res->aspect, 0, 0, 1};
    r.dstSubresource = {m.depth->aspect, 0, 0, 1};
    r.extent = {z->w, z->h, 1};
    vkCmdCopyImage(cmd_, z->res->image, kSrc, m.depth->image, kDst, 1, &r);
    m.rt = rt->data;
    m.taken = presents_ + 1;
}


// MotionInDraw: each 3D draw writes its motion beside its colour, the frame's own and those of its pictures drawn again
// (each against the frame before's, scaled when it is read: MotionScale). Multisampled targets take a velocity of their
// samples, whose first one ResolveVelocity reads
bool VulkanBackend::MotionInDraw() {
    if (!MotionOn() || hud_replay_) return false;
    if (msaa_ <= 1) return true;
    // multisampled: the velocity has the targets' samples, the first of them is the pixel's (as the depth's resolve)
    if (vel_ms_checked_ != msaa_) {
        vel_ms_checked_ = msaa_;
        vel_ms_ok_ = SamplesSupported(VK_FORMAT_R16G16_SFLOAT,
                                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      msaa_);
    }
    return vel_ms_ok_;
}

// stereoscopic 3D with an upscaler, or VR with frame generation: the eyes' velocity and depth are kept apart, each
// against its own picture (the upscaler of an eye reads them, as the eye's generator does)
bool VulkanBackend::MotionEyes() { return StereoOn() && (upscale_ || (xr::Active() && fg_on_)) && MotionInDraw(); }

// the eye's picture just drawn has its velocity filled in and is its own: the slot's images change places with the
// eye's (the next eye's draws write into the images the swap left, not into those the generator reads)
void VulkanBackend::StashMotion(int eye, uint32_t slot) {
    if (eye < 0 || eye > 1) return;
    FlushRun();
    ResolveVelocity(slot);
    std::swap(motion_[slot % kMaxGen], xr_motion_[eye]);
    bound_rt_ = bound_ds_ = nullptr;  // the passes begin again, into the images now the slot's
    bound_vel_ = nullptr;
    vel_fresh_ = false;
}

// The picture's velocity for a draw into rt: the frame's own target, a presented one at the frame's size (what
// DrawJitter jitters). Made at the picture's first draw and cleared to kNoVelocity, which no pixel's motion is, the
// same when the frame clears the target again (Clear)
Image* VulkanBackend::VelocityFor(const State& s, Target& rt, bool ms) {
    if (hud_replay_ || rt.gw != guest_w_ || rt.gh != guest_h_ || !rt.res) return nullptr;
    if (!interp::IsPresented(s.rt.data) || (vel_target_ && vel_target_ != rt.data)) return nullptr;
    MotionSlot& m = motion_[pic_slot_ % kMaxGen];
    if (!m.velocity || m.velocity->w != rt.res->w || m.velocity->h != rt.res->h) {
        if (m.velocity) Retire(m.velocity);
        m.velocity = NewImage({.fmt = VK_FORMAT_R16G16_SFLOAT, .w = rt.res->w, .h = rt.res->h,
                               .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});  // (NGX may copy it)
        if (!m.velocity) return nullptr;
        vel_fresh_ = false;
    }
    if (ms && (!m.velocity_ms || m.velocity_ms->w != rt.res->w || m.velocity_ms->h != rt.res->h ||
               m.velocity_ms->samples != VkSampleCountFlagBits(msaa_))) {
        if (m.velocity_ms) Retire(m.velocity_ms);
        m.velocity_ms = NewImage({.fmt = VK_FORMAT_R16G16_SFLOAT, .w = rt.res->w, .h = rt.res->h,
                                  .samples = VkSampleCountFlagBits(msaa_),
                                  .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!m.velocity_ms) return nullptr;
        vel_fresh_ = false;
    }
    const bool whole = !vel_fresh_ || m.from_draw != presents_ + 1;
    const bool ms_first = ms && (whole || m.ms_drawn != presents_ + 1);
    if (whole || ms_first) {
        FlushRun();
        EndRendering();
        ForgetDrawCmd();
        VkClearColorValue clear{};
        clear.float32[0] = clear.float32[1] = kNoVelocity;
        const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (whole) {
            Transition(*m.velocity, kDst);
            Barrier();
            vkCmdClearColorImage(cmd_, m.velocity->image, kDst, &clear, 1, &r);
            vel_fresh_ = true;
            vel_cam_ = {};
            vel_clean_ = vel_jumped_ = 0;
        }
        if (ms_first) {  // the samples start as no draw's too, whenever the picture first draws into them
            Transition(*m.velocity_ms, kDst);
            Barrier();
            vkCmdClearColorImage(cmd_, m.velocity_ms->image, kDst, &clear, 1, &r);
        }
        bound_rt_ = bound_ds_ = nullptr;  // the passes begin again
        bound_vel_ = nullptr;
    }
    m.from_draw = m.drawn = presents_ + 1;
    vel_target_ = rt.data;
    if (ms) m.ms_drawn = presents_ + 1;
    return ms ? m.velocity_ms.get() : m.velocity.get();
}

// the camera's rows now and as the picture before had them, from the first draw into the frame whose camera rows
// moved (a draw the title found in the picture before whose registers differ there): what ResolveVelocity moves the
// pixels no draw wrote by. The same rows a motion pass takes (DecideMotionCamera): the title's camera block, tagged
// by the row after it
void VulkanBackend::NoteCamera(const State& s, const Before& was) {
    (void)s, (void)was;
    // the camera's rows now and in the frame before, as TrackView keeps them for the motion blur: no program reads them
    // (display::kCameraRegister's), so a draw's constants of the picture before never hold them
    if (g_view_constants.camera < 0 || vel_cam_.have || !cam_seen_ || !cam_before_seen_ ||
        ((cam_frame_ - cam_before_frame_) & 0xFFFFFF) != 1)
        return;
    VelCamera c;
    for (int i = 0; i < 3; i++) c.now[i] = cam_[i], c.was[i] = cam_before_[i];
    c.have = true;
    vel_cam_ = c;
}

// The velocity filled in where it is first read (a consumer's, or the frame's end): what no draw wrote (it still holds
// kNoVelocity) is the camera's motion at the pixel's depth, as the camera pass of the motion pass has it
void VulkanBackend::ResolveVelocity(uint32_t slot) {
    slot %= kMaxGen;
    MotionSlot& m = motion_[slot];
    if (m.from_draw != presents_ + 1 || m.resolved == presents_ + 1) return;
    if (slot == pic_slot_ % kMaxGen) KeepMotionDepth(true);
    if (m.taken != presents_ + 1 || !m.depth || !m.velocity || m.velocity->w != m.depth->w ||
        m.velocity->h != m.depth->h) {
        m.drawn = 0;  // its depth never kept: the consumers take the picture as standing still
        return;
    }
    m.resolved = presents_ + 1;
    const uint32_t w = m.velocity->w, h = m.velocity->h;
    if (!vel_copy_ || vel_copy_->w != w || vel_copy_->h != h) {
        if (vel_copy_) Retire(vel_copy_);
        vel_copy_ = NewImage({.fmt = VK_FORMAT_R16G16_SFLOAT, .w = w, .h = h,
                              .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!vel_copy_) {
            m.drawn = 0;
            return;
        }
    }
    FlushRun();
    EndRendering();
    ForgetDrawCmd();
    Transition(*m.velocity, kSrc);
    Transition(*vel_copy_, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {w, h, 1};
    vkCmdCopyImage(cmd_, m.velocity->image, kSrc, vel_copy_->image, kDst, 1, &r);
    Transition(*vel_copy_, kRead);
    Transition(*m.depth, kRead);
    const VkImageView views[3] = {vel_copy_->Sampled(), m.depth->Sampled(), VK_NULL_HANDLE};
    float bp[32] = {};
    bp[0] = vel_scale_[slot];
    vel_scale_[slot] = 1.0f;
    const char* entry = "fill";
    const ViewCamera& vc = view_cam_[slot];
    float d[12];
    {
        // XBE_VEL_TRACE=1: why the pixels no draw wrote take no camera's motion (fill, a stand-still), every 300 pictures
        static const bool trace = [] {
            const char* e = diag::Env("XBE_VEL_TRACE");
            return e && *e && *e != '0';
        }();
        static uint32_t n = 0, reason[6] = {};
        if (trace) {
            const bool cm = vel_cam_.have && view_ok_ && !many_views_ && vc.frame == presents_ + 1 &&
                            CameraMotion(vel_cam_.now, vel_cam_.was, d);
            reason[cm ? 5 : !vel_cam_.have ? 0 : !view_ok_ ? 1 : many_views_ ? 2 : vc.frame != presents_ + 1 ? 3 : 4]++;
            if (++n >= 300) {
                LOGR("vel: camera for the pixels no draw wrote, of %u pictures: known %u, no moved draw's camera rows %u, "
                     "view unknown %u, several views %u, view of another frame %u, camera rows singular %u",
                     n, reason[5], reason[0], reason[1], reason[2], reason[3], reason[4]);
                n = 0;
                std::fill(std::begin(reason), std::end(reason), 0u);
            }
        }
    }
    {
        // XBE_VEL_TRACE=1: why the pixels no draw wrote take no camera's motion (fill, a stand-still), every 300 pictures
        static const bool trace = [] {
            const char* e = diag::Env("XBE_VEL_TRACE");
            return e && *e && *e != '0';
        }();
        static uint32_t n = 0, reason[6] = {};
        if (trace) {
            const bool cm = vel_cam_.have && view_ok_ && !many_views_ && vc.frame == presents_ + 1 &&
                            CameraMotion(vel_cam_.now, vel_cam_.was, d);
            reason[cm ? 5 : !vel_cam_.have ? 0 : !view_ok_ ? 1 : many_views_ ? 2 : vc.frame != presents_ + 1 ? 3 : 4]++;
            if (++n >= 300) {
                LOGR("vel: camera for the pixels no draw wrote, of %u pictures: known %u, no moved draw's camera rows %u, "
                     "view unknown %u, several views %u, view of another frame %u, camera rows singular %u",
                     n, reason[5], reason[0], reason[1], reason[2], reason[3], reason[4]);
                n = 0;
                std::fill(std::begin(reason), std::end(reason), 0u);
            }
        }
    }
    if (vel_cam_.have && view_ok_ && !many_views_ && vc.frame == presents_ + 1 &&
        CameraMotion(vel_cam_.now, vel_cam_.was, d)) {
        const auto &sc = view_vp_[0], &o = view_vp_[1], &x = view_pr_[0], &y = view_pr_[1];
        bp[4] = float(guest_w_), bp[5] = float(guest_h_), bp[6] = vc.depth_to_view[0], bp[7] = vc.depth_to_view[1];
        bp[8] = sc[0], bp[9] = sc[1], bp[10] = o[0], bp[11] = o[1];
        bp[12] = x[0], bp[13] = x[2], bp[14] = x[3];
        bp[16] = y[1], bp[17] = y[2], bp[18] = y[3];
        std::copy(d, d + 12, bp + 20);
        entry = "resolve";
    }
    // multisampled draws wrote their samples: the first of them where a draw wrote one (the depth's resolve takes it too)
    VkImageView samples = VK_NULL_HANDLE;
    if (m.velocity_ms && m.ms_drawn == presents_ + 1) {
        Transition(*m.velocity_ms, kRead);
        samples = m.velocity_ms->Sampled();
        entry = entry[0] == 'r' ? "resolve_ms" : "fill_ms";
    }
    Pass(kMotionCameraGlsl, entry, VK_FORMAT_R16G16_SFLOAT, *m.velocity, w, h, views, bp, -1, 32, samples);
    ForgetDrawCmd();
    bound_rt_ = bound_ds_ = nullptr;
    bound_vel_ = nullptr;
}

void VulkanBackend::BindKeptGeometry(const Geometry& g) {
    if (g.buffers) CmdBindVertexBuffers(cmd_, 0, g.buffers, g.bufs, g.offs, g.sizes, g.strides);
    if (g.topo != drawn_.topo) {
        CmdSetTopology(cmd_, VkPrimitiveTopology(g.topo));
        drawn_.topo = g.topo;
    }
    if (g.index_count) vkCmdBindIndexBuffer(cmd_, g.ib, g.ioff, g.itype);
    geom_ = g;
}

void VulkanBackend::IssueKeptGeometry(const Geometry& g) {
    if (g.index_count)
        vkCmdDrawIndexed(cmd_, g.index_count, 1, 0, g.base_vertex, 0);
    else
        vkCmdDraw(cmd_, g.draw_count, 1, 0, 0);
}

// XBE_FUR_REUSE=0: a shading's draw (fur) and a draw with a depth pass of its own go the whole way again in each
// picture frame generation draws, as before
bool VulkanBackend::FurReuse() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_FUR_REUSE");
        return !(e && *e == '0');
    }();
    return on;
}

// the motion draw's cbuffer: the draw's registers (c), the picture before's (cp: before's over them) and the fixed
// function's transform as the picture before had it (mwvp, else the draw's own wvp). The last upload again when the
// registers the shaders read and the transform are the same: the draws of one model share most of theirs
void VulkanBackend::MotionConstants(const State& s, const Before& before, const DrawShaders& sh,
                                    const ConstReads& reads, const float* wvp, GuestExtent size, Bindings& b) {
    constexpr size_t kVc = sizeof(s.vsc.v);
    constexpr size_t kWvp = sizeof(DrawConstants::wvp);
    auto& was = mc_tmp_;
    reads.Copy(was.data(), s.vsc.data());  // only the registers the shaders read are made (and kept) here
    for (const auto& [r, v] : before.vsc)
        if (r < kConstRegs) was[r] = v;
    float pw[16];
    std::memcpy(pw, wvp, kWvp);
    if (sh.fixed_transform && !before.xf.empty()) {
        // the render thread's own state, its matrices the picture before's for the time it takes to work it out
        State& w = const_cast<State&>(s);
        static std::vector<std::pair<uint32_t, std::array<float, 16>>> put;
        put.clear();
        for (const auto& [i, mtx] : before.xf) {
            put.emplace_back(i, w.transforms[i]);
            w.transforms[i] = mtx;
        }
        DrawConstants pc{};
        FillTransformConstants(w, size, pc);
        for (const auto& [i, mtx] : put) w.transforms[i] = mtx;
        std::memcpy(pw, pc.wvp, kWvp);
    }
    const bool same = mc_ok_ && mc_ring_ == ring_gen_ && mc_reads_ == reads &&
                      reads.Same(s.vsc.data(), mc_now_.data()) && reads.Same(was.data(), mc_was_.data()) &&
                      std::memcmp(pw, mc_wvp_, kWvp) == 0;
    if (!same) {
        mc_last_ = Upload(kVc * 2 + kWvp);
        reads.Copy(mc_last_.cpu, s.vsc.data());
        reads.Copy(mc_last_.cpu + kVc, was.data());
        std::memcpy(mc_last_.cpu + kVc * 2, pw, kWvp);
        reads.Copy(mc_now_.data(), s.vsc.data());
        reads.Copy(mc_was_.data(), was.data());
        mc_reads_ = reads;
        std::memcpy(mc_wvp_, pw, kWvp);
        mc_ok_ = true;
        mc_ring_ = ring_gen_;
    }
    b.cb[0] = {mc_last_.buf, mc_last_.off, kVc * 2 + kWvp};
}

// each picture with a motion pass drawn this frame through the view, in its place; then the last picture kept
void VulkanBackend::ShowMotion(std::vector<Image*>& shows, const std::vector<Image*>& sources,
                               const std::vector<uint32_t>& slots) {
    for (size_t i = 0; i < sources.size(); i++) {
        Image& now = *sources[i];
        ResolveVelocity(slots[i]);
        const MotionSlot& m = motion_[slots[i] % kMaxGen];
        if (m.drawn != presents_ + 1 || !m.velocity || m.velocity->w != now.w || m.velocity->h != now.h) continue;
        Image* before = i ? sources[i - 1] : motion_before_.get();
        std::array<float, 2> jb = i ? Jitter(slots[i - 1]) : motion_before_jitter_;
        if (!before || before->w != now.w || before->h != now.h) before = &now;
        std::array<float, 2> jn = Jitter(slots[i]);
        ImageRef& out = motion_view_[i % kMaxGen];
        if (!out || out->w != now.w || out->h != now.h) {
            if (out) Retire(out);
            out = NewImage({.w = now.w, .h = now.h,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
            if (!out) continue;
        }
        for (Image* im : {&now, m.velocity.get(), before}) Transition(*im, kRead);
        const VkImageView views[3] = {now.view, m.velocity->view, before->view};
        float p[8] = {float(now.w), float(now.h), 0, 0,
                      float(MotionView()), (jb[0] - jn[0]) / float(now.w), (jb[1] - jn[1]) / float(now.h), 0};
        Pass(kMotionViewGlsl, "view", kBgra, *out, now.w, now.h, views, p, -1);
        Transition(*out, kRead);
        shows[i] = out.get();
    }
    Image& last = *sources.back();
    if (!motion_before_ || motion_before_->w != last.w || motion_before_->h != last.h) {
        if (motion_before_) Retire(motion_before_);
        motion_before_ = NewImage({.w = last.w, .h = last.h,
                                   .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!motion_before_) return;
    }
    Transition(last, kRead);
    SetBlitTarget(*motion_before_, last.w, last.h);
    float uv[4] = {0, 0, 1, 1};
    Blit(last.view, uv, {.alpha = true});
    Transition(*motion_before_, kRead);
    motion_before_jitter_ = Jitter(slots.back());
}

// the module, if it is beside the game, and the instance extensions NGX needs when the loader has them all: before
// the instance, so DLSS can be turned on later without a restart
void VulkanBackend::AddDlssInstanceExtensions(std::vector<const char*>& exts) {
    dlss_ = LoadDlss();
    dlss_missing_ = !dlss_;
    if (!dlss_) return;
    static const std::wstring library = app::ExeDir().wstring(), data = app::StateDir().wstring();
    dlss_->setup(DlssLog, library.c_str(), data.c_str());
    uint32_t n = 0;
    const char* const* names = nullptr;
    if (!dlss_->instance_extensions(&n, &names)) {
        dlss_ = nullptr;
        return;
    }
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> there(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, there.data());
    if (!HasAll(there, n, names)) {
        dlss_ = nullptr;
        return;
    }
    AddNames(exts, n, names);
}

// the device extensions NGX needs, when the GPU has them all: DLSS is there (g_dlss_state)
void VulkanBackend::AddDlssDeviceExtensions(std::vector<const char*>& exts) {
    // the module's absence only matters on an NVIDIA GPU: elsewhere DLSS isn't there either way
    g_dlss_state = dlss_missing_ && props_.vendorID == 0x10DE ? 3 : 0;
    g_dlssg_state = g_dlss_state.load();
    g_dlss_transformer_fits = props_.vendorID == 0x10DE && props_.deviceID >= 0x2680;
    if (!dlss_) return;
    uint32_t n = 0;
    const char* const* names = nullptr;
    if (!dlss_->device_extensions(inst_, phys_, &n, &names)) return;
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(phys_, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> there(count);
    vkEnumerateDeviceExtensionProperties(phys_, nullptr, &count, there.data());
    if (!HasAll(there, n, names)) return;
    AddNames(exts, n, names);
    dlss_device_ = true;
    g_dlss_state = 1;
    g_dlssg_state = 1;
}

// NGX started on the device, the first time anything of it is wanted (the upscaler, or frame generation); whether it runs
bool VulkanBackend::EnsureNgx() {
    if (!dlss_init_ && dlss_ && dlss_device_) {
        dlss_init_ = dlss_->init(inst_, phys_, dev_, vkGetInstanceProcAddr, vkGetDeviceProcAddr) ? 1 : -1;
        if (dlss_init_ < 0) g_dlss_state = 2;
        else LOGI("dlss: NGX started");
    }
    return dlss_init_ > 0;
}

// whether the frame to come is upscaled, and by which: DLSS asked for and there, NGX started the first time, or FSR
// 3.1 asked for and its shaders compiled the first time; the LOD bias and the jitter's cycle for the sizes it takes
void VulkanBackend::UpdateUpscaler() {
    // in stereoscopic 3D one upscaler an eye (each keeps a history, and the eyes' would be mixed in one), each eye's
    // picture with its own depth and vectors (MotionEyes), which only the frame's own picture has: none with pictures
    // drawn again between (frame generation by FSR 3 makes them from the one)
    static const std::string kNone = "off";
    const std::string& asked = StereoOn() && Pictures() > 1 ? kNone : app::Get().upscaler;
    bool want = asked == "dlss" && dlss_ && dlss_device_ && dlss_init_ >= 0 && !minimised_;
    if (want) want = EnsureNgx();
    bool fsr3 = false;
    if (!want && asked == "fsr3" && fsr3_ && !minimised_) {
        fsr3 = fsr3_->Prepare();
        if (!fsr3) g_fsr3_state = 2;
        want = fsr3;
    }
    if (want != upscale_ || fsr3 != fsr3_on_) {
        upscale_ = want;
        fsr3_on_ = fsr3;
        dlss_reset_ = true;
        LOGI("upscaler: %s", !want ? "off" : fsr3 ? "FSR 3.1" : "DLSS");
    }
}

// the render scale DLSS asks for the picture's size at its quality, {0, 0} when not upscaling: the frame drawn at the
// render size DLSS gives for the picture (its shape, as app::RenderScale's), upscaled to the picture
app::Scale VulkanBackend::UpscaleScale() {
    lod_bias_ = 0;
    jitter_phases_ = 16;
    if (!upscale_ || !guest_w_ || !guest_h_) return {0, 0};
    VkExtent2D out = UpscaleExtent();
    uint32_t w = 0, h = 0;
    if (out.width < 32 || out.height < 32) return {0, 0};
    // Custom (quality 5): the render size the setting's share of the output's each way, past the modes' too (DLSS's
    // own end at 33%: it takes less)
    const app::Settings& set = app::Get();
    if (set.upscaler_quality == kUpscaleCustom) {
        const uint32_t percent = std::clamp<uint32_t>(set.upscaler_percent, 10, 100);
        w = std::max(out.width * percent / 100, 1u);
        h = std::max(out.height * percent / 100, 1u);
    } else if (fsr3_on_) {
        fsr3::RenderSize(out.width, out.height, app::Get().upscaler_quality, w, h);
    } else {
        // NGX is asked once a size and quality, not every frame
        static std::array<uint32_t, 5> asked{};
        static std::array<uint32_t, 2> given{};
        const std::array<uint32_t, 5> key{out.width, out.height, app::Get().upscaler_quality, 1u, 0u};
        if (key != asked) {
            uint32_t rw = 0, rh = 0;
            given = dlss_->render_size(out.width, out.height, int(app::Get().upscaler_quality), &rw, &rh)
                        ? std::array<uint32_t, 2>{rw, rh}
                        : std::array<uint32_t, 2>{0, 0};
            asked = key;
        }
        w = given[0];
        h = given[1];
        if (!w || !h) return {0, 0};
    }
    if (!w || !h) return {0, 0};
    const app::Scale scale{float(w) / float(guest_w_), float(h) / float(guest_h_)};
    const float ratio = float(out.height) / float(h);
    // NVIDIA's advice: textures as sharp as at the output's size, and 8 jitter phases per output pixel a render pixel
    // covers
    // XBE_LOD_BIAS=0 leaves the textures as the render size takes them, for finding what the bias brings out
    static const bool no_bias = [] {
        const char* e = diag::Env("XBE_LOD_BIAS");
        return e && *e == '0';
    }();
    // AMD's for FSR: a step sharper again (log2(render / display) - 1, -1.58 at Quality)
    lod_bias_ = no_bias ? 0.0f : -std::log2(std::max(ratio, 1.0f)) - (fsr3_on_ ? 1.0f : 0.0f);
    jitter_phases_ = std::clamp(uint32_t(std::lround(8 * ratio * ratio)), 8u, 72u);
    return scale;
}

// the upscaler made for these sizes, made again (the device idle) when they change; false when it can't be. An eye's
// (stereoscopic 3D's right eye is 1) is its own, with its own history
bool VulkanBackend::EnsureDlss(uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h, int eye) {
    const uint32_t quality = DlssQuality(), model = fsr3_on_ || !DlssCnn(app::Get().dlss_network) ? 0u : uint32_t(XBE_DLSS_MODEL_CNN);
    std::array<uint32_t, 7> want{w, h, out_w, out_h, quality + 1, model, fsr3_on_ ? 2u : 1u};
    std::array<uint32_t, 7>& made_for = eye ? dlss_made_right_ : dlss_made_;
    if (want == made_for) return true;
    // FSR 3.1's right eye is a second upscaler, its shaders compiled the first time
    fsr3::Upscaler* fsr = eye ? fsr3_right_.get() : fsr3_.get();
    if (fsr3_on_ && eye && !fsr) {
        fsr3_right_ = fsr3::Upscaler::Make(phys_, dev_, vma_);
        fsr = fsr3_right_.get();
        if (!fsr || !fsr->Prepare()) {
            fsr3_right_.reset();
            LOG_FIRST(1, "upscaler: FSR 3.1 for the right eye could not be made");
            return false;
        }
    }
    if (dlss_ && dlss_init_ > 0) dlss_->select(eye);
    if (made_for[4]) {
        Flush();
        vkDeviceWaitIdle(dev_);
        if (made_for[6] == 2) {
            if (fsr) fsr->Release();
        } else {
            dlss_->release();
        }
    }
    made_for = {};
    EndRendering();
    const bool made = fsr3_on_ ? fsr->Create(cmd_, w, h, out_w, out_h)
                               : dlss_->create(cmd_, w, h, out_w, out_h, int(quality), int(model));
    if (!made) {
        // a size past what the upscaler takes (XBE_UPSCALE_PERCENT) is refused here, told once a size
        static std::array<uint32_t, 7> told{};
        if (told != want) LOGR("upscaler: %s refused %ux%u to %ux%u", fsr3_on_ ? "FSR 3.1" : "DLSS", w, h, out_w, out_h);
        told = want;
        return false;
    }
    ForgetDrawCmd();
    made_for = want;
    dlss_reset_ = true;
    return true;
}

// FSR 3.1's camera, which turns depth into the view for weighing disocclusions: the picture's own, as its 3D draws'
// programs had it (TrackView), else the latest any picture had, else a stand-in (planes 1 and 10000, 60 degrees
// high). The game's units are centimetres (g_view_constants' games: 600 units are 6 m). XBE_FSR_CAMERA=0 keeps the
// stand-in, for finding what the game's brings out
void VulkanBackend::Fsr3Camera(fsr3::Evaluate& e, uint32_t slot) const {
    static const bool stand_in = [] {
        const char* v = diag::Env("XBE_FSR_CAMERA");
        return v && *v == '0';
    }();
    const ViewCamera* cam = nullptr;
    const ViewCamera& own = view_cam_[slot % kMaxGen];
    if (own.frame == presents_ + 1) cam = &own;
    else if (view_cam_last_.frame) cam = &view_cam_last_;
    // XBE_FSR_TRACE=1: the camera every 2 s, with where depths 0.5 and 0.99 lie (m) and the view's width at 1 m
    static const bool trace = [] {
        const char* v = diag::Env("XBE_FSR_TRACE");
        return v && *v == '1';
    }();
    static auto last = std::chrono::steady_clock::now();
    if (trace && std::chrono::steady_clock::now() - last > std::chrono::seconds(2)) {
        last = std::chrono::steady_clock::now();
        const float* d = cam ? cam->depth_to_view : nullptr;
        if (d)
            LOGR("fsr3 camera: %s, A %.6f B %.6f, x %.4f y %.4f; depth 0.5 at %.2f m, 0.99 at %.2f m, 1 m is %.2f m wide",
                 cam == &own ? "the picture's" : "an earlier picture's", d[0], d[1], d[2], d[3],
                 0.01f * d[1] / (0.5f - d[0]), 0.01f * d[1] / (0.99f - d[0]), 2 * d[2]);
        else
            LOGR("fsr3 camera: none seen, the stand-in");
    }
    if (cam && !stand_in) {
        std::copy_n(cam->depth_to_view, 4, e.depth_to_view);
        e.meters_per_unit = 0.01f;
        return;
    }
    fsr3::DepthToView(1.0f, 10000.0f, 60.0f * 3.14159265f / 180.0f, float(e.color.width) / float(e.color.height),
                      e.depth_to_view);
    e.meters_per_unit = 0.01f;
}

// each picture through DLSS or FSR 3.1 at the picture's size, in the order they are shown: its own depth and motion
// when its motion pass drew them, else (no 3D) none, and no history either. With the HUD kept apart (HudApart) a picture
// with its 3D copy and mask hands them the copy, and its 2D goes over their result after
void VulkanBackend::Upscale(std::vector<Image*>& shows, std::vector<Image*>& rights, ImageRef& last_right,
                            const std::vector<Image*>& sources, const std::vector<Image*>& copies, const std::vector<Image*>& masks,
                            const std::vector<Image*>& right_copies, const std::vector<Image*>& right_masks,
                            const std::vector<uint32_t>& slots, ImageRef& last) {
    VkExtent2D out = UpscaleExtent();
    Image& first = *sources[0];
    if (!EnsureDlss(first.w, first.h, out.width, out.height)) return;
    // stereoscopic 3D: the right eye's pictures through an upscaler of their own (its history, its depth and vectors)
    const bool stereo = StereoOn();
    // VR: each eye's 3D goes through the upscaler alone and its 2D over the result, for the frame generator's sake
    const bool vr = stereo && xr::Active() && fg_on_;
    bool eyes = stereo && rights.size() == sources.size();
    for (size_t i = 0; eyes && i < rights.size(); i++) eyes = rights[i] != nullptr;
    if (eyes && !EnsureDlss(first.w, first.h, out.width, out.height, 1)) eyes = false;
    // each eye's history starts over when its upscaler was made again
    bool reset[2] = {dlss_reset_, dlss_reset_};
    // FSR's frame time: since the pictures before, shared among these
    const auto now = std::chrono::steady_clock::now();
    float picture_ms = std::chrono::duration<float, std::milli>(now - fsr3_last_).count() / float(sources.size());
    if (!(picture_ms > 0 && picture_ms < 1000)) picture_ms = 16.7f;
    fsr3_last_ = now;
    // depth 1 and no motion, for pictures without 3D
    if (!dlss_still_depth_ || dlss_still_depth_->w != first.w || dlss_still_depth_->h != first.h) {
        for (ImageRef* r : {&dlss_still_depth_, &dlss_still_motion_})
            if (*r) Retire(*r);
        dlss_still_depth_ = NewImage({.fmt = depth_fmt_, .w = first.w, .h = first.h,
                                      .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                               VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        dlss_still_motion_ = NewImage({.fmt = VK_FORMAT_R16G16_SFLOAT, .w = first.w, .h = first.h,
                                       .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!dlss_still_depth_ || !dlss_still_motion_) return;
        ClearWhole(*dlss_still_depth_);
        ClearWhole(*dlss_still_motion_);
    }
    for (size_t n = 0; n < sources.size() * (eyes ? 2 : 1); n++) {
        const size_t i = eyes ? n / 2 : n;
        const int eye = eyes ? int(n % 2) : 0;
        Image& color = *(eye ? rights[i] : sources[i]);
        if (color.w != first.w || color.h != first.h) continue;
        // an eye's own velocity and depth in stereoscopic 3D (StashMotion, which filled the velocity in)
        if (!stereo) ResolveVelocity(slots[i]);
        const MotionSlot& m = stereo ? xr_motion_[eye] : motion_[slots[i] % kMaxGen];
        bool moved = m.drawn == presents_ + 1 && m.velocity && m.depth && m.velocity->w == color.w &&
                     m.velocity->h == color.h;
        // XBE_DLSS_DEPTH=0 hands it the far plane everywhere, for finding what the depth brings out
        static const bool no_depth = [] {
            const char* e = diag::Env("XBE_DLSS_DEPTH");
            return e && *e == '0';
        }();
        Image& depth = moved && !no_depth ? *m.depth : *dlss_still_depth_;
        Image& motion = moved ? *m.velocity : *dlss_still_motion_;
        // the HUD kept apart is the left eye's alone: in stereoscopic 3D the 2D goes through with the picture
        const std::vector<Image*>& copy_of = eye ? right_copies : copies;
        const std::vector<Image*>& mask_of = eye ? right_masks : masks;
        Image* copy = (!stereo || vr) && i < copy_of.size() ? copy_of[i] : nullptr;
        Image* mask = (!stereo || vr) && i < mask_of.size() ? mask_of[i] : nullptr;
        const bool copied = HudApart() && copy && mask && copy->w == color.w && copy->h == color.h &&
                            mask->w == color.w && mask->h == color.h;
        // HudNative: what came after the picture's first copy (all of a picture without 3D) drawn again over the
        // upscaled 3D, into an image of the frame target's format (the draws' pipelines are made for it)
        const HudAt& hud = hud_at_[HudIdx(slots[i], eye)];
        bool native = (!stereo || vr) && HudNative() && hud.ok && (hud.whole || copied);
        VkFormat dst_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        if (native) {
            auto it = targets_.find(SizedTargetKey(hud.rt, false, 0, 0));
            native = it != targets_.end() && it->second.res && !it->second.depth;
            if (native) dst_fmt = it->second.fmt;
        }
        // a first copy (what came after it left out) is the upscaler's only with that drawn again; else the picture
        const bool split = copied && !hud.whole && (native || !hud.first);
        const bool via_raw = split || native;  // the upscaler's into raw, then into dst
        Image& input = split ? *copy : color;
        HudTrace(HudIdx(slots[i], eye), split, native, hud);
        ImageRef& dst = (eye ? dlss_out_right_ : dlss_out_)[i % kMaxGen];
        ImageRef& raw = (eye ? dlss_raw_right_ : dlss_raw_)[i % kMaxGen];
        for (ImageRef* r : {&dst, &raw}) {
            if (r == &raw && !via_raw) continue;
            ImageRef& im = *r;
            // the upscaler writes RGBA8 as storage; HudNative's dst, of the frame's format, is only drawn into
            const VkFormat fmt = r == &dst ? dst_fmt : VK_FORMAT_R8G8B8A8_UNORM;
            const bool storage = fmt == VK_FORMAT_R8G8B8A8_UNORM;
            if (im && im->w == out.width && im->h == out.height && im->format == fmt) continue;
            if (im) Retire(im);
            im = NewImage({.fmt = fmt, .w = out.width, .h = out.height,
                           .usage = (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u) | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
            if (!im) return;
        }
        Image& made = via_raw ? *raw : *dst;  // what the upscaler writes
        for (Image* im : {&input, &depth, &motion}) Transition(*im, kRead);
        Transition(made, VK_IMAGE_LAYOUT_GENERAL);
        Barrier();
        // XBE_DLSS_JITTER=-1 hands DLSS the jitter the other way round, for finding which way it takes it
        static const float sign = diag::Env("XBE_DLSS_JITTER") && std::atoi(diag::Env("XBE_DLSS_JITTER")) < 0 ? -1 : 1;
        std::array<float, 2> jitter = moved ? Jitter(slots[i]) : std::array<float, 2>{};
        jitter[0] *= sign;
        jitter[1] *= sign;
        XbeDlssEvaluate e{};
        e.color = {input.image, input.view, input.format, VK_IMAGE_ASPECT_COLOR_BIT, input.w, input.h};
        e.depth = {depth.image, depth.Sampled(), depth.format, VK_IMAGE_ASPECT_DEPTH_BIT, depth.w, depth.h};
        e.motion = {motion.image, motion.view, motion.format, VK_IMAGE_ASPECT_COLOR_BIT, motion.w, motion.h};
        e.output = {made.image, made.view, made.format, VK_IMAGE_ASPECT_COLOR_BIT, made.w, made.h};
        e.jitter[0] = jitter[0];
        e.jitter[1] = jitter[1];
        e.motion_scale[0] = float(color.w);
        e.motion_scale[1] = float(color.h);
        e.reset = reset[eye] || !moved;
        bool ok;
        if (fsr3_on_) {
            fsr3::Evaluate f;
            f.color = e.color;
            f.depth = e.depth;
            f.motion = e.motion;
            f.output = e.output;
            std::copy_n(e.jitter, 2, f.jitter);
            std::copy_n(e.motion_scale, 2, f.motion_scale);
            f.reset = e.reset;
            f.frame_ms = picture_ms;
            const uint32_t rs = slots[i] % kMaxGen;
            if (moved && fsr_reactive_frame_[rs] == presents_ + 1 && fsr_reactive_[rs] &&
                fsr_reactive_[rs]->w == color.w && fsr_reactive_[rs]->h == color.h) {
                Image& r = *fsr_reactive_[rs];
                Transition(r, VK_IMAGE_LAYOUT_GENERAL);
                f.reactive = {r.image, r.view, r.format, VK_IMAGE_ASPECT_COLOR_BIT, r.w, r.h};
            }
            Fsr3Camera(f, slots[i]);
            EndRendering();
            f.timer = FsrTimer();
            ok = (eye ? fsr3_right_ : fsr3_)->Run(cmd_, f);
        } else {
            dlss_->select(eye);
            // XBE_PERF: timed as FSR 3's passes are (perf: gpu passes, 'fsr dlss left')
            const fsr3::Timer timer = FsrTimer();
            if (timer.fn) EndRendering();
            timer(eye ? "dlss right" : "dlss left");
            ok = dlss_->evaluate(cmd_, &e);
            timer(nullptr);
        }
        ForgetDrawCmd();  // NGX or FSR bound its own pipeline and descriptors
        if (!ok) continue;
        reset[eye] = false;
        if (via_raw) {
            // XBE_HUD_SPLIT_VIEW=1 tints what came from the picture itself, the 2D and what it covers
            static const float view = diag::Env("XBE_HUD_SPLIT_VIEW") ? 1.0f : 0.0f;
            for (Image* im : {&made, &color}) Transition(*im, kRead);
            if (split) Transition(*mask, kRead);
            const VkImageView views[3] = {made.view, color.Sampled(), split ? mask->view : made.view};
            float p[8] = {1.0f / float(out.width), 1.0f / float(out.height), float(color.w), float(color.h),
                          view, native ? 1.0f : 0.0f};
            Pass(kHudApartGlsl, "hudmix", dst->format, *dst, dst->w, dst->h, views, p, -1);
            // what came after the copy drawn again at the output's size; when that drew nothing (the frame's draws
            // counted otherwise), laid over as HudApart's, or the picture itself scaled up where the upscaler had
            // only its first copy (what came after it isn't in it) or no copy
            if (native) {
                bool drawn = false;
                if (BeginHud(hud, HudIdx(slots[i], eye), dst)) {
                    drawn = hud_draw_(hud_self_, HudDrawSlot(slots[i], eye), hud.from, hud.total, hud.whole);
                    EndHud();
                }
                if (!drawn) {
                    p[5] = 0;
                    p[6] = split && !hud.first ? 0.0f : 1.0f;
                    Transition(made, kRead);
                    Pass(kHudApartGlsl, "hudmix", dst->format, *dst, dst->w, dst->h, views, p, -1);
                }
            }
        }
        Transition(*dst, kRead);
        (eye ? rights : shows)[i] = dst.get();
        if (split && via_raw && i == 0) (eye ? fg_raw_right_ : fg_raw_) = raw.get();
        (eye ? dlss_src_right_ : dlss_src_)[i % kMaxGen] = &color;
        if (i + 1 == sources.size()) (eye ? last_right : last) = dst;
    }
    // what an eye that didn't go through is still owed: its reset stays
    dlss_reset_ = reset[0] || (eyes && reset[1]);
}

// whether the frames to come have a generator make the picture between: FSR 3 or DLSS asked for, with the setting at two
// pictures a frame (it makes the one between: 120 FPS from the game's 60); FSR 3's shaders compiled the first time, NGX
// started and asked whether it has frame generation here
void VulkanBackend::UpdateFrameGen() {
    const app::Settings& set = app::Get();
    // VR theater mode makes the pictures between from the two eyes side by side (one history, the halves apart); the
    // monitor's stereo path can't, its one history would mix the eyes
    const bool xr_stereo = xr::Active() && StereoOn();
    const bool usable = set.frame_generation >= 2 && set.frame_generation <= 1 + fsr3::kMaxBetween && HaveChain() &&
                        !minimised_ && !cap_ && (!StereoOn() || xr_stereo);
    bool want = usable && set.frame_generator == "fsr3" && fg_ && !fg_failed_;
    if (want && !fg_ready_) {
        fg_ready_ = fg_->Prepare();
        if (!fg_ready_) {
            fg_failed_ = true;
            g_fsr3_fg_state = 2;
            want = false;
        }
    }
    // ask NGX once at the start, so the setting greys DLSS before it is chosen, not after
    static bool asked = false;
    if (dlss_ && dlss_device_ && swap_ && !asked) {
        asked = true;
        if (!EnsureNgx() || !dlss_->fg_available()) {
            dg_failed_ = true;
            g_dlssg_state = 2;
        } else {
            g_dlssg_between = dlss_->fg_max_between();
        }
    }
    bool ngx = false;
    if (usable && !xr_stereo && set.frame_generator == "dlss" && dlss_ && dlss_device_ && !dg_failed_) {
        ngx = EnsureNgx() && dlss_->fg_available();
        if (ngx) g_dlssg_between = dlss_->fg_max_between();
        if (!ngx) {
            dg_failed_ = true;
            g_dlssg_state = 2;
            LOGR("frame generation: DLSS isn't available here (the dlss lines above say why)");
        }
    }
    // (NGX makes as many between as its GPU allows: more asked for and the game's own drawing takes over)
    if (ngx && set.frame_generation - 1 > uint32_t(dlss_->fg_max_between())) ngx = false;
    want = want || ngx;
    const uint32_t between = want ? set.frame_generation - 1 : 1;
    if (between != fg_between_) {
        fg_between_ = between;
        fg_reset_ = true;
        xr_fg_reset_ = true;
    }
    if (want != fg_on_ || (want && ngx != fg_ngx_)) {
        fg_on_ = want;
        fg_ngx_ = want && ngx;
        fg_reset_ = true;  // no picture before the first
        LOGI("frame generation: %s", !want ? "the game's" : ngx ? "DLSS" : "FSR 3");
    }
}

// the generator made for these sizes, made again (the device idle) when they change; false when it can't be
bool VulkanBackend::EnsureFrameGen(uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh, VkFormat format) {
    const std::array<uint32_t, 4> want{rw, rh, dw, dh};
    if (want == fg_made_ && fg_made_ngx_ == fg_ngx_ && (!fg_ngx_ || fg_made_fmt_ == format)) return true;
    if (fg_made_[0]) {
        Flush();
        vkDeviceWaitIdle(dev_);
        if (fg_made_ngx_) dlss_->fg_release();
        else fg_->Release();
    }
    fg_made_ = {};
    EndRendering();
    const bool made = fg_ngx_ ? dlss_->fg_create(cmd_, rw, rh, dw, dh, format) != 0 : fg_->Create(cmd_, rw, rh, dw, dh);
    if (!made) {
        static std::array<uint32_t, 4> told{};
        if (told != want) LOGR("frame generation: %s refused %ux%u to %ux%u", fg_ngx_ ? "DLSS" : "FSR 3", rw, rh, dw, dh);
        told = want;
        return false;
    }
    ForgetDrawCmd();
    fg_made_ = want;
    fg_made_ngx_ = fg_ngx_;
    fg_made_fmt_ = format;
    fg_reset_ = true;
    return true;
}

// FSR 3's picture between the frame before and this one: made from what the frame before showed (fg_prev_) and what
// this frame shows (shows[0]), with this frame's depth and motion, and put first in shows (shown now, the frame's own
// half a frame later). A frame with no 3D, or the first after one, shows its own picture twice instead. Afterwards
// the frame's picture is kept as fg_prev_
bool VulkanBackend::FrameGenerate(std::vector<Image*>& shows, std::vector<Image*>& masks,
                                  const std::vector<Image*>& copies, const std::vector<Image*>& sources,
                                  const std::vector<uint32_t>& slots) {
    if (shows.size() != 1 || slots.empty() || !shows[0]) return false;
    Image& cur = *shows[0];
    ResolveVelocity(slots[0]);
    const MotionSlot& m = motion_[slots[0] % kMaxGen];
    const bool moved = m.drawn == presents_ + 1 && m.velocity && m.depth && m.velocity->w == m.depth->w &&
                       m.velocity->h == m.depth->h && m.depth->w <= cur.w && m.depth->h <= cur.h;
    // the HUD kept apart: the picture made from the 3D alone (the upscaler's, else the 3D copy) and the frame's own 2D
    // laid over what it makes (hudmix, as Upscale's), else the whole picture, whose HUD ghosts
    Image* mask = masks.empty() ? nullptr : masks[0];
    Image* copy = copies.empty() ? nullptr : copies[0];
    Image* color = sources.empty() ? nullptr : sources[0];
    Image* base = &cur;
    if (mask && color && fg_raw_ && fg_raw_->w == cur.w && fg_raw_->h == cur.h) {
        base = fg_raw_;
    } else if (mask && color && !upscale_ && HudApart() && copy && copy->w == cur.w && copy->h == cur.h &&
               mask->w == cur.w && mask->h == cur.h) {
        base = copy;
    }
    const bool mix = base != &cur;
    // what the frame before showed, the same size
    const bool had = fg_prev_ && fg_prev_->w == cur.w && fg_prev_->h == cur.h;
    if (!had) {
        if (fg_prev_) Retire(fg_prev_);
        fg_prev_ = NewImage({.w = cur.w, .h = cur.h, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!fg_prev_) return false;
        fg_reset_ = true;
    }
    // (NGX's picture between is in the picture's own format)
    const VkFormat out_fmt = fg_ngx_ ? base->format : VK_FORMAT_R8G8B8A8_UNORM;
    const uint32_t between = std::clamp<uint32_t>(fg_between_, 1, fsr3::kMaxBetween);
    for (uint32_t k = 0; k < between; k++) {
        ImageRef& out = fg_outs_[k];
        if (out && out->w == cur.w && out->h == cur.h && out->format == out_fmt) continue;
        if (out) Retire(out);
        out = NewImage({.fmt = out_fmt, .w = cur.w, .h = cur.h,
                        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!out) return false;
    }
    bool made = false;
    if (moved && EnsureFrameGen(m.depth->w, m.depth->h, cur.w, cur.h, base->format)) {
        const auto now = std::chrono::steady_clock::now();
        float picture_ms = std::chrono::duration<float, std::milli>(now - fg_last_).count();
        if (!(picture_ms > 0 && picture_ms < 1000)) picture_ms = 16.7f;
        fg_last_ = now;
        Image& depth = *m.depth;
        Image& motion = *m.velocity;
        for (Image* im : {base, fg_prev_.get(), &depth, &motion}) Transition(*im, kRead);
        for (uint32_t k = 0; k < between; k++) Transition(*fg_outs_[k], VK_IMAGE_LAYOUT_GENERAL);
        Barrier();
        auto image = [](Image& im, VkImageAspectFlags aspect, VkImageView view) {
            return XbeDlssImage{im.image, view, im.format, aspect, im.w, im.h};
        };
        fsr3::Generate g;
        g.previous = image(*fg_prev_, VK_IMAGE_ASPECT_COLOR_BIT, fg_prev_->view);
        g.current = image(*base, VK_IMAGE_ASPECT_COLOR_BIT, base->view);
        g.depth = image(depth, VK_IMAGE_ASPECT_DEPTH_BIT, depth.Sampled());
        g.motion = image(motion, VK_IMAGE_ASPECT_COLOR_BIT, motion.view);
        g.count = between;
        for (uint32_t k = 0; k < between; k++) g.output[k] = image(*fg_outs_[k], VK_IMAGE_ASPECT_COLOR_BIT, fg_outs_[k]->view);
        const std::array<float, 2> jitter = Jitter(slots[0]);
        g.jitter[0] = jitter[0];
        g.jitter[1] = jitter[1];
        g.motion_scale[0] = float(depth.w);
        g.motion_scale[1] = float(depth.h);
        g.frame_ms = picture_ms;
        g.reset = fg_reset_;
        fsr3::Evaluate cam;  // Fsr3Camera's: the picture's own camera
        cam.color = g.depth;
        Fsr3Camera(cam, slots[0]);
        std::copy_n(cam.depth_to_view, 4, g.depth_to_view);
        g.meters_per_unit = cam.meters_per_unit;
        EndRendering();
        if (fg_ngx_) {
            // the game's projection (Fsr3Camera's): depth = A + B / w, a view's half width and height at w = 1 are x and y
            XbeDlssGenerate x{};
            x.color = g.current;
            x.depth = g.depth;
            x.motion = g.motion;
            x.count = between;
            const float A = cam.depth_to_view[0], B = cam.depth_to_view[1], vx = cam.depth_to_view[2], vy = cam.depth_to_view[3];
            float n = 1.0f, f = 10000.0f;
            if (std::fabs(A) > 1e-9f && A < 1.0f && B != 0) {
                n = std::fabs(-B / A);          // depth 0
                f = std::fabs(B / (1.0f - A));  // depth 1
                if (!(f > n * 1.01f)) f = n * 1000.0f;
            }
            const float a = 1.0f / std::max(vx, 1e-6f), b = 1.0f / std::max(vy, 1e-6f);
            const float cz = f / (f - n), d = -n * f / (f - n);
            const float proj[16] = {a, 0, 0, 0, 0, b, 0, 0, 0, 0, cz, 1, 0, 0, d, 0};
            const float inv[16] = {1 / a, 0, 0, 0, 0, 1 / b, 0, 0, 0, 0, 0, 1 / d, 0, 0, 1, -cz / d};
            std::copy_n(proj, 16, x.view_to_clip);
            std::copy_n(inv, 16, x.clip_to_view);
            x.near_plane = n;
            x.far_plane = f;
            x.fov_y = 2.0f * std::atan(vy);
            x.aspect = vx / std::max(vy, 1e-6f);
            x.reset = g.reset;
            made = true;
            for (uint32_t k = 0; k < between && made; k++) {
                x.output = g.output[k];
                x.index = k + 1;
                made = dlss_->fg_evaluate(cmd_, &x) != 0;
            }
        } else {
            g.timer = FsrTimer();
            made = fg_->Run(cmd_, g);
        }
        ForgetDrawCmd();  // the generator bound its own pipeline and descriptors
    }
    // the frame's picture kept for the next, whether or not this one made a picture (a blit, as KeepPicture's)
    Transition(*base, kRead);
    SetBlitTarget(*fg_prev_, cur.w, cur.h);
    const float uv[4] = {0, 0, 1, 1};
    Blit(base->view, uv, {.alpha = true});
    Transition(*fg_prev_, kRead);
    fg_reset_ = !made;  // after a frame with nothing made, the next has no picture before
    // the HUD drawn again over the picture made (HudNative, as Upscale's): all of a picture with no 3D (the frontend's
    // menus), what came after the first copy otherwise; its text would ghost made from
    const HudAt& hud = hud_at_[slots[0] % kMaxGen];
    VkFormat mix_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    bool native = made && color && HudNative() && hud.ok;
    if (native) {
        auto it = targets_.find(SizedTargetKey(hud.rt, false, 0, 0));
        native = it != targets_.end() && it->second.res && !it->second.depth;
        if (native) mix_fmt = it->second.fmt;
    }
    {
        static const bool on = diag::Env("XBE_HUD_NATIVE_TRACE") != nullptr;
        static std::string last;
        char b[256];
        snprintf(b, sizeof(b), "made %d, mix %d (mask %d, copy %d, raw %d, upscaler %d), native %d (hud %d, ok %d, whole %d, first %d, from %u of %u): %s",
                 made, mix, mask != nullptr, copy != nullptr, fg_raw_ != nullptr, upscale_, native, HudNative(), hud.ok, hud.whole,
                 hud.first, hud.from, hud.total, hud.lost ? hud.lost : "");
        if (on && last != b) {
            last = b;
            LOGR("frame generation: %s", b);
        }
    }
    std::vector<Image*> between_shows;
    if (made && color && (mix || native)) {
        const bool split = mix && !hud.whole;
        for (uint32_t k = 0; k < between && made; k++) {
            ImageRef& fg_mix = fg_mixs_[k];
            Image& fg_out = *fg_outs_[k];
            if (!fg_mix || fg_mix->w != cur.w || fg_mix->h != cur.h || fg_mix->format != mix_fmt) {
                if (fg_mix) Retire(fg_mix);
                fg_mix = NewImage({.fmt = mix_fmt, .w = cur.w, .h = cur.h,
                                   .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
            }
            if (!fg_mix) {
                made = false;
                break;
            }
            for (Image* im : {&fg_out, color}) Transition(*im, kRead);
            if (split) Transition(*mask, kRead);
            const VkImageView views[3] = {fg_out.view, color->Sampled(), split ? mask->view : fg_out.view};
            float p[8] = {1.0f / float(cur.w), 1.0f / float(cur.h), float(color->w), float(color->h), 0,
                          native ? 1.0f : 0.0f};
            Pass(kHudApartGlsl, "hudmix", fg_mix->format, *fg_mix, fg_mix->w, fg_mix->h, views, p, -1);
            if (native) {
                bool drawn = false;
                if (BeginHud(hud, slots[0], fg_mix)) {
                    drawn = hud_draw_(hud_self_, slots[0], hud.from, hud.total, hud.whole);
                    EndHud();
                }
                if (!drawn) {
                    p[5] = 0;
                    p[6] = split && !hud.first ? 0.0f : 1.0f;
                    Transition(fg_out, kRead);
                    Pass(kHudApartGlsl, "hudmix", fg_mix->format, *fg_mix, fg_mix->w, fg_mix->h, views, p, -1);
                }
            }
            Transition(*fg_mix, kRead);
            between_shows.push_back(fg_mix.get());
        }
    } else if (made) {
        for (uint32_t k = 0; k < between; k++) {
            Transition(*fg_outs_[k], kRead);
            between_shows.push_back(fg_outs_[k].get());
        }
    }
    if (made) {
        shows.insert(shows.begin(), between_shows.begin(), between_shows.end());
    }
    if (!made) {
        shows.insert(shows.begin(), &cur);  // its own again
    }
    masks.insert(masks.begin(), made ? between : 1, masks.empty() ? nullptr : masks[0]);
    return true;
}

// HudNative: a target standing in at the output's size, image in its place, while the picture's draws are drawn again;
// sv keeps what it had, HudPutBack puts it back
void VulkanBackend::HudStandIn(HudSavedTarget& sv, Target& t, ImageRef image) {
    sv.t = &t;
    sv.w = std::exchange(t.w, image->w);
    sv.h = std::exchange(t.h, image->h);
    sv.res = std::exchange(t.res, std::move(image));
    sv.ms = std::exchange(t.ms, nullptr);
    sv.fb = std::exchange(t.fb, nullptr);
    sv.zb = std::exchange(t.zb, nullptr);
    sv.ms_ahead = std::exchange(t.ms_ahead, false);
    sv.res_ahead = std::exchange(t.res_ahead, false);
}

// what the draws made at the output's size (a copy read while drawing to it, a depth's bytes) retired, the GPU may
// still read them
void VulkanBackend::HudPutBack(HudSavedTarget& sv) {
    if (!sv.t) return;
    Target& t = *sv.t;
    for (ImageRef* made : {&t.fb, &t.zb})
        if (*made) Retire(std::exchange(*made, nullptr));
    t.res = std::move(sv.res);
    t.ms = std::move(sv.ms);
    t.fb = std::move(sv.fb);
    t.zb = std::move(sv.zb);
    t.w = sv.w;
    t.h = sv.h;
    t.ms_ahead = sv.ms_ahead;
    t.res_ahead = sv.res_ahead;
    sv = {};
}

// HudNative: the frame's target (at.rt) standing in at the output's size, out its image, and the 3D's depth (at.zs)
// with it, scaled up from the depth as the first copy was taken (hud_z_[slot]); false, nothing changed, when the
// frame's target is gone or of another format than out. Without a depth kept, draws testing it go without
bool VulkanBackend::BeginHud(const HudAt& at, uint32_t slot, ImageRef& out) {
    auto it = targets_.find(SizedTargetKey(at.rt, false, 0, 0));
    if (it == targets_.end() || !it->second.res || it->second.depth || it->second.fmt != out->format) return false;
    Target& t = it->second;
    FlushRun();
    EndRendering();
    HudSaved& sv = hud_saved_;
    // the depth at the output's size: cleared, then the kept one drawn in, scaled up
    const ImageRef& kept = hud_z_[slot % kMaxGen];
    auto zit = at.zs ? targets_.find(SizedTargetKey(at.zs, true, guest_w_, guest_h_)) : targets_.end();
    if (zit != targets_.end() && zit->second.res && kept && kept->format == zit->second.res->format) {
        Image& zsrc = *zit->second.res;
        if (!hud_zout_ || hud_zout_->w != out->w || hud_zout_->h != out->h || hud_zout_->format != zsrc.format) {
            if (hud_zout_) Retire(std::exchange(hud_zout_, nullptr));
            hud_zout_ = NewImage({.fmt = zsrc.format, .w = out->w, .h = out->h,
                                  .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        }
        // the stencil too: the title's glow gather reads it in the depth's bytes (its glow levels), and the 2D's
        // stencil tests read it; cleared, a player's marker drawn before the glow passes took the sky's glow away
        VkPipeline pso = EnsureDepthCopyPipeline();
        if (hud_zout_ && kept->stencil_view) {
            Transition(*kept, kRead);
            CopyDepthStencil(*kept, false, *hud_zout_, 1);
            EndRendering();
            HudStandIn(sv.zs, zit->second, hud_zout_);
        } else if (hud_zout_ && pso) {
            Transition(*kept, kRead);
            SetTargets(nullptr, hud_zout_.get());
            SetFullViewport(out->w, out->h);
            EnsureRendering();
            VkClearAttachment ca{hud_zout_->aspect};
            ca.clearValue.depthStencil = {1, 0};
            VkClearRect cr{{{0, 0}, {out->w, out->h}}, 0, 1};
            vkCmdClearAttachments(cmd_, 1, &ca, 1, &cr);
            DrawFullScreen(pso, Upload(kPassCbBytes), {kept->Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE});
            EndRendering();
            HudStandIn(sv.zs, zit->second, hud_zout_);
        }
    }
    HudStandIn(sv.rt, t, out);
    // the draws into targets other than the frame's left out, those kept reading the picture's copies (HudKeepSafe)
    hud_skip_ = hud_keep_[slot % kMaxGen].ok ? &hud_keep_[slot % kMaxGen] : nullptr;
    hud_draw_at_ = at.from;
    if (g_frame_grab.load(std::memory_order_relaxed))
        GrabTrace(7, "HUD drawn again at %ux%u from draw %u of %u, %s", out->w, out->h, at.from, at.total,
                  hud_skip_ ? "other targets left out" : "every draw");
    if (cap_) fprintf(cap_, "     note the HUD drawn again at %ux%u over the upscaled picture\n", out->w, out->h);
    // the capture is the frame's own drawing; XBE_CAPTURE_HUD=1: the HUD drawn again too, after its note (the depth
    // stand-in, the draws left out, the stand-ins' pictures)
    static const bool cap_hud = diag::Env("XBE_CAPTURE_HUD") != nullptr;
    sv.cap = cap_;
    if (cap_ && cap_hud)
        fprintf(cap_, "     note HUD again from draw %u of %u, depth %s, stencil %s, other targets %s\n", at.from,
                at.total, hud_zout_ && sv.zs.t ? "stood in" : "none", kept && kept->stencil_view ? "copied" : "cleared",
                hud_skip_ ? "left out" : "drawn");
    else cap_ = nullptr;
    bound_rt_ = bound_ds_ = nullptr;
    kept_.ok = false;
    same_state_ = false;
    post_done_ = true;  // the effects drawn: 2D takes the fast way as after them
    hud_replay_ = true;
    return true;
}

void VulkanBackend::EndHud() {
    FlushRun();
    EndRendering();
    HudSaved& sv = hud_saved_;
    HudPutBack(sv.rt);
    HudPutBack(sv.zs);
    for (HudSavedTarget& g : sv.grabs) {
        ImageRef made = g.t->res;  // the stand-in, back to the pool once the target has its own again
        HudPutBack(g);
        if (made) hud_grab_pool_.push_back(std::move(made));
    }
    sv.grabs.clear();
    while (hud_grab_pool_.size() > 4) {
        Retire(std::move(hud_grab_pool_.front()));
        hud_grab_pool_.erase(hud_grab_pool_.begin());
    }
    hud_skip_ = nullptr;
    cap_ = sv.cap;
    sv.cap = nullptr;
    bound_rt_ = bound_ds_ = nullptr;
    kept_.ok = false;
    same_state_ = false;
    post_done_ = false;
    hud_replay_ = false;
}

// the targets a draw writes: its color target, and its depth when depth or stencil is written and of the color's size
// (as BindTargets binds it); null for none
uint32_t VulkanBackend::HudWrites(const State& s, Target** w) {
    uint32_t n = 0;
    Target* rt = s.rt.header ? FindTarget(s.rt, false) : nullptr;
    if (rt) w[n++] = rt;
    const bool zwrite = (s.rs[kRsZEnable] && SimpleState(s, kMZWriteEnable)) || s.rs[kRsStencilEnable];
    Target* ds = zwrite && s.zs.header ? FindTarget(s.zs, true) : nullptr;
    if (ds && (!rt || (rt->w == ds->w && rt->h == ds->h))) w[n++] = ds;
    return n;
}

// a draw from the HUD's first on: what it writes; when the HUD drawn again keeps it (it writes the frame or a depth),
// a copy of each other target it reads as it is now, unless one since that target's last write is kept already
void VulkanBackend::HudRecordDraw(const State& s) {
    const uint32_t idx = 2 * (pass_serial_ ? pass_serial_ - 1 : 0) + 1;
    if (hud_rec_last_ == idx) return;
    hud_rec_last_ = idx;
    if (!hud_rec_n_++) hud_rec_first_ = idx;
    Target* w[2];
    const uint32_t nw = HudWrites(s, w);
    bool kept = nw == 0;
    for (uint32_t i = 0; i < nw; i++) kept |= w[i]->depth || w[i]->data == hud_pic_.rt;
    if (kept && !hud_snap_failed_) {
        for (uint32_t tex : s.textures) {
            TextureDesc d;
            if (!tex || !Describe(tex, d) || Format(d.format).depth) continue;
            auto it = targets_.find(SizedTargetKey(d.data, false, d.width, d.height));
            if (it == targets_.end() || !it->second.res) continue;
            Target& t = it->second;
            if (t.depth || t.data == hud_pic_.rt) continue;
            auto wit = hud_writes_.find(&t);
            const uint32_t ver = wit != hud_writes_.end() ? wit->second : ~0u;
            bool have = false;
            for (auto sit = hud_snaps_.rbegin(); sit != hud_snaps_.rend() && !have; ++sit)
                have = sit->t == &t && sit->ver == ver;
            if (have) continue;
            ImageRef image;
            for (auto pit = hud_pool_.begin(); pit != hud_pool_.end(); ++pit)
                if ((*pit)->w == t.w && (*pit)->h == t.h && (*pit)->format == t.res->format) {
                    image = std::move(*pit);
                    hud_pool_.erase(pit);
                    break;
                }
            if (!image) image = NewImage({.fmt = t.res->format, .w = t.w, .h = t.h});
            if (!image) {
                hud_snap_failed_ = true;
                break;
            }
            ResolveSamples(t);
            Transition(*t.res, kSrc);
            Transition(*image, kDst);
            Barrier();
            VkImageCopy c{};
            c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.extent = {t.w, t.h, 1};
            vkCmdCopyImage(cmd_, t.res->image, kSrc, image->image, kDst, 1, &c);
            Transition(*image, kRead);
            hud_snaps_.push_back({&t, idx, ver, std::move(image)});
        }
    }
    for (uint32_t i = 0; i < nw; i++) hud_writes_[w[i]] = idx;
}

void VulkanBackend::HudRecordClear(const State& s, uint32_t flags) {
    const uint32_t idx = 2 * pass_serial_;
    if ((flags & kClearTarget) && s.rt.header)
        if (Target* t = FindTarget(s.rt, false)) hud_writes_[t] = idx;
    if ((flags & (kClearZ | kClearStencil)) && s.zs.header)
        if (Target* t = FindTarget(s.zs, true)) hud_writes_[t] = idx;
}

// drawn again at the output's size: a draw writing only color targets other than the frame's is left out, unless it
// writes one standing in (HudGrab) or reads the frame (HudGrab stands its target in)
bool VulkanBackend::HudSkips(const State& s) {
    Target* w[2];
    const uint32_t n = HudWrites(s, w);
    if (!n) return false;
    for (uint32_t i = 0; i < n; i++)
        if (w[i]->depth || w[i]->data == hud_skip_->rt || HudGrabbed(*w[i])) return false;
    return !(n == 1 && HudGrab(s, *w[0]));
}

bool VulkanBackend::HudSkipsClear(const State& s, uint32_t flags) {
    if (flags & (kClearZ | kClearStencil)) return false;  // a depth is never left out
    Target* t = (flags & kClearTarget) && s.rt.header ? FindTarget(s.rt, false) : nullptr;
    return t && !t->depth && t->data != hud_skip_->rt && !HudGrabbed(*t);
}

bool VulkanBackend::HudGrabbed(const Target& t) const {
    for (const HudSavedTarget& g : hud_saved_.grabs)
        if (g.t == &t) return true;
    return false;
}

// drawn again at the output's size: a draw shrinking the frame into another target (the MP Sneeker drone's screen,
// the frame into the 256x256 grab 0x3EB67B draws, then laid over the whole frame wobbling by 0x1D732C) drawn again
// from the upscaled frame, into an image standing in for that target, what it held as the draw read it first. Left
// out, the draw laying the grab over read the picture's copy of it, shrunk from the frame before the upscaler: the
// whole screen at the render size, stretched. False when the draw doesn't read the frame or no image came
bool VulkanBackend::HudGrab(const State& s, Target& t) {
    if (t.depth || !t.res) return false;
    // only the frame grab (the drone's, g_frame_grab): another target (the heat haze's 512x384, the glow's) keeps the
    // picture's copy, shrunk from the render size frame. Shrunk again from the output's, its 3 console texel box reads
    // 2560x1440 for each pixel: 0.25 ms a draw, and the passes after it into that target drawn again too (2.3 ms of
    // the GPU's frame at 3 pictures, log 16:24). XBE_HUD_GRAB_ALL=1 shrinks them all again, as before
    static const bool all = diag::Env("XBE_HUD_GRAB_ALL") != nullptr;
    if (!all && !FrameGrab(t.data)) return false;
    // only for a target a draw kept reads after this one (its copy taken then): the glow's first pass shrinks the
    // frame too, into a target only its own left-out passes read
    const uint32_t idx = 2 * hud_draw_at_ + 1;
    bool later = false;
    for (const HudSnap& sn : hud_skip_->snaps) later |= sn.t == &t && sn.idx > idx;
    const bool grab = FrameGrab(t.data);
    if (!later) {
        if (grab) GrabTrace(2, "draw %u into the grab left out: no draw kept reads it after (%zu copies)", hud_draw_at_,
                            hud_skip_->snaps.size());
        return false;
    }
    bool reads = false;
    uint32_t fw = 0, fh = 0;  // the frame's size as it stands in, the output's
    for (uint32_t tex : s.textures) {
        TextureDesc d;
        if (!tex || !Describe(tex, d) || Format(d.format).depth) continue;
        auto it = targets_.find(SizedTargetKey(d.data, false, d.width, d.height));
        if (it == targets_.end() || it->second.data != hud_skip_->rt) continue;
        reads = true;
        fw = it->second.w;
        fh = it->second.h;
    }
    if (!reads) {
        if (grab) GrabTrace(2, "draw %u into the grab left out: it doesn't read the frame %08X", hud_draw_at_,
                            hud_skip_->rt);
        return false;
    }
    // the grab at the frame's size, the output's: at its own (the render size) the frame read from the output's was
    // shrunk through the glow's 3 console texel box (into_grab wants the two the same), three copies of the view
    // side by side a console texel apart. Other targets keep theirs
    const uint32_t iw = grab && fw ? fw : t.w, ih = grab && fh ? fh : t.h;
    ImageRef image;
    for (auto pit = hud_grab_pool_.begin(); pit != hud_grab_pool_.end(); ++pit)
        if ((*pit)->w == iw && (*pit)->h == ih && (*pit)->format == t.res->format) {
            image = std::move(*pit);
            hud_grab_pool_.erase(pit);
            break;
        }
    if (!image)
        image = NewImage({.fmt = t.res->format, .w = iw, .h = ih,
                          .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
    if (!image) return false;
    FlushRun();
    EndRendering();
    Image* from = HudSnapFor(t);
    if (!from) {
        ResolveSamples(t);
        from = t.res.get();
    }
    Transition(*from, kSrc);
    Transition(*image, kDst);
    Barrier();
    if (from->w == iw && from->h == ih) {
        VkImageCopy c{};
        c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.extent = {iw, ih, 1};
        vkCmdCopyImage(cmd_, from->image, kSrc, image->image, kDst, 1, &c);
    } else {  // what it held, stretched: the draw covers it all anyway
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {int32_t(from->w), int32_t(from->h), 1};
        b.dstOffsets[1] = {int32_t(iw), int32_t(ih), 1};
        vkCmdBlitImage(cmd_, from->image, kSrc, image->image, kDst, 1, &b, VK_FILTER_LINEAR);
    }
    Transition(*from, kRead);
    hud_saved_.grabs.emplace_back();
    HudStandIn(hud_saved_.grabs.back(), t, std::move(image));
    GrabTrace(grab ? 3 : 4, "draw %u: the frame shrunk again into %08X%s, %ux%u", hud_draw_at_, t.data,
              grab ? " (the grab)" : "", t.w, t.h);
    bound_rt_ = bound_ds_ = nullptr;
    kept_.ok = false;
    same_state_ = false;
    return true;
}

// drawn again at the output's size: the copy of t its picture's draw of this number read, null for none (or t
// standing in, HudGrab: the draws read what was drawn into it again)
Image* VulkanBackend::HudSnapFor(const Target& t) {
    if (HudGrabbed(t)) {
        if (FrameGrab(t.data)) GrabTrace(5, "draw %u reads the grab drawn again, %ux%u", hud_draw_at_, t.w, t.h);
        return nullptr;
    }
    if (FrameGrab(t.data)) GrabTrace(6, "draw %u reads the picture's copy of the grab, %ux%u", hud_draw_at_, t.w, t.h);
    const uint32_t idx = 2 * hud_draw_at_ + 1;
    const HudSnap* best = nullptr;
    for (const HudSnap& sn : hud_skip_->snaps)
        if (sn.t == &t && sn.idx <= idx && (!best || sn.idx > best->idx)) best = &sn;
    return best ? best->image.get() : nullptr;
}

// the picture done: its copies to its slot, the slot's last ones free again. The HUD leaves its draws out when the
// draws from its first on were all seen (the first, the one the copy came in, among them) and every copy was made.
// XBE_HUD_REUSE=0: all drawn again, as before
void VulkanBackend::HudKeepSafe(const HudAt& at, size_t slot) {
    static const bool on = [] {
        const char* e = diag::Env("XBE_HUD_REUSE");
        return !(e && *e == '0');
    }();
    HudKeep& keep = hud_keep_[slot % kMaxGen];
    for (HudSnap& sn : keep.snaps) hud_pool_.push_back(std::move(sn.image));
    keep.snaps = std::move(hud_snaps_);
    hud_snaps_.clear();
    keep.rt = at.rt;
    const char* why = !on                                ? "off"
                      : !at.ok                           ? "HUD not drawn again"
                      : at.whole                         ? "whole picture"
                      : !hud_rec_n_                      ? "no records"
                      : hud_rec_first_ != 2 * at.from + 1 ? "first record isn't the copy's draw"
                      : hud_snap_failed_                 ? "a copy failed"
                                                         : nullptr;
    keep.ok = !why;
    if (!keep.ok) {
        for (HudSnap& sn : keep.snaps) hud_pool_.push_back(std::move(sn.image));
        keep.snaps.clear();
    }
    while (hud_pool_.size() > 32) {
        Retire(std::move(hud_pool_.front()));
        hud_pool_.erase(hud_pool_.begin());
    }
    // XBE_HUD_REUSE_TRACE=1: per picture slot, at most twice a second, the copies or why none
    static const bool trace = diag::Env("XBE_HUD_REUSE_TRACE") != nullptr;
    static std::chrono::steady_clock::time_point last_t[kMaxGen];
    static uint32_t lines = 0;
    const auto now = std::chrono::steady_clock::now();
    if (!trace || lines >= 2000 || now - last_t[slot % kMaxGen] < std::chrono::milliseconds(500)) return;
    last_t[slot % kMaxGen] = now;
    lines++;
    std::string l;
    for (const HudSnap& sn : keep.snaps) {
        char b[96];
        snprintf(b, sizeof(b), " [%ux%u at draw %u]", sn.image->w, sn.image->h, sn.idx / 2);
        l += b;
    }
    LOGR("hud reuse slot %zu: from %u of %u, %u draws seen: %s%s", slot % kMaxGen, at.from, at.total, hud_rec_n_,
         why ? why : "others left out, copies", l.c_str());
}

// the picture being drawn's 2D can't be drawn again at the output's size, why
void VulkanBackend::HudLost(const char* why) {
    if (!hud_pic_.ok) return;
    hud_pic_.ok = false;
    hud_pic_.lost = why;
}

// XBE_HUD_NATIVE_TRACE=1: each picture slot's way with the HUD (drawn again at the output's size, HudApart's, or
// neither) and why, logged when it changes
void VulkanBackend::HudTrace(uint32_t slot, bool split, bool native, const HudAt& at) {
    static const bool on = diag::Env("XBE_HUD_NATIVE_TRACE") != nullptr;
    if (!on) return;
    static std::string last[kMaxGen];
    char b[256];
    snprintf(b, sizeof(b), "%s%s%s, copy before draw %u of %u", native ? "drawn again at the output's size" : split ? "laid over (HudApart)" : "upscaled whole",
             !native && at.lost ? ": " : "", !native && at.lost ? at.lost : "", at.from, at.total);
    std::string& l = last[slot % kMaxGen];
    if (l == b) return;
    l = b;
    LOGR("hud native: picture %llu slot %u %s", (unsigned long long)presents_, slot, b);
}

// SMAA's lookups as BGRA textures, made the first time SMAA runs
bool VulkanBackend::EnsureSmaaTextures() {
    if (!smaa_area_) {
        std::vector<uint8_t> px(size_t(kSmaaAreaW) * kSmaaAreaH * 4, 0xFF);
        for (size_t i = 0; i < size_t(kSmaaAreaW) * kSmaaAreaH; i++) {
            px[i * 4 + 0] = 0;
            px[i * 4 + 1] = kSmaaArea[i * 2 + 1];
            px[i * 4 + 2] = kSmaaArea[i * 2];
        }
        smaa_area_ = CreatePixelTexture(px, kSmaaAreaW * 4, kSmaaAreaW, kSmaaAreaH);
    }
    if (!smaa_search_) {
        std::vector<uint8_t> px(size_t(kSmaaSearchW) * kSmaaSearchH * 4, 0xFF);
        for (size_t i = 0; i < size_t(kSmaaSearchW) * kSmaaSearchH; i++) {
            px[i * 4 + 0] = px[i * 4 + 1] = 0;
            px[i * 4 + 2] = kSmaaSearch[i];
        }
        smaa_search_ = CreatePixelTexture(px, kSmaaSearchW * 4, kSmaaSearchW, kSmaaSearchH);
    }
    return smaa_area_ && smaa_search_;
}

// the motion blur's way for this picture: d, the rows taking view space now to the frame before's, false for none (the
// camera still, cut to another place, no camera from the frame before, a split screen)
bool VulkanBackend::MotionBlurWay(float d[12]) const {
    if (!app::Get().motion_blur || g_view_constants.camera < 0 || !view_ok_ || many_views_ || !cam_seen_ ||
        !cam_before_seen_ || ((cam_frame_ - cam_before_frame_) & 0xFFFFFF) != 1)
        return false;
    return CameraMotion(cam_, cam_before_, d);
}

// the target's picture through the motion blur, SMAA and grade, each pass reading what the one before wrote and the
// last writing the target
void VulkanBackend::ApplyPost(Target& t) {
    if (!occlusion_done_) ApplyOcclusion();
    if (!world_done_) ApplyWorldEffect();
    post_done_ = true;
    const app::Settings& set = app::Get();
    bool grade = set.film_grain || set.chromatic_aberration;
    bool smaa = set.smaa && !upscale_;  // an upscaler anti-aliases, from the jitter SMAA would smear
    float way[12];
    Target* z = nullptr;
    bool blur = MotionBlurWay(way);
    if (blur) {
        z = FindTarget(post_zs_, true);
        blur = z && z->res && z->res->depth_view && z->w == t.w && z->h == t.h;
    }
    // the outlines round the players' marks in the stencil (g_outlines): the depth buffer's stencil, at the picture's size
    Target* marks = nullptr;
    bool outline = g_outlines.load(std::memory_order_relaxed);
    if (outline) {
        marks = FindTarget(post_zs_, true);
        post_trace_.outline = !marks                        ? "outlines: no depth target"
                              : !marks->res                 ? "outlines: depth target unmade"
                              : !marks->res->stencil_view   ? "outlines: depth target has no stencil view"
                              : marks->w != t.w || marks->h != t.h ? "outlines: depth target of another size"
                                                                   : "outlines drawn";
        outline = marks && marks->res && marks->res->stencil_view && marks->w == t.w && marks->h == t.h;
    }
    post_trace_.outcome = "drawn";
    if (!grade && !smaa && !blur && !outline) return KeepHdr3d(t);
    post_trace_.outcome = "stopped: no SMAA textures";
    if (smaa && !EnsureSmaaTextures()) return;
    post_trace_.outcome = "stopped: no copy of the picture";
    // the picture's copy, SMAA's result when grade follows, then its edges and blending weights, the blur's result
    // when more follows
    for (size_t i = 0; i < 6; i++) {
        const bool wanted = i == 0 || (i < 4 && smaa) || (i == 4 && blur && (smaa || grade || outline)) ||
                            (i == 5 && outline && (smaa || grade));
        if (!wanted) continue;
        ImageRef& im = post_tmp_[i];
        if (im && im->w == t.w && im->h == t.h && im->format == t.fmt) continue;
        if (im) Retire(im);
        im = NewImage({.fmt = t.fmt, .w = t.w, .h = t.h,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!im) return;
    }
    if (cap_) fprintf(cap_, "     note effects over the 3D picture of %08X\n", t.data);
    ResolveSamples(t);
    Transition(*t.res, kSrc);
    Transition(*post_tmp_[0], kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t.w, t.h, 1};
    vkCmdCopyImage(cmd_, t.res->image, kSrc, post_tmp_[0]->image, kDst, 1, &r);
    WriteRes(t, true);
    t.drawn = true;
    float p[8] = {1.0f / t.w, 1.0f / t.h, float(t.w), float(t.h),
                  set.chromatic_aberration / 100.0f, set.film_grain / 100.0f, float(presents_ % 1024), 0};
    auto run = [&](const char* glsl, const char* entry, Image& dst, std::initializer_list<Image*> in) {
        VkImageView views[3] = {};
        size_t i = 0;
        for (Image* im : in) {
            Transition(*im, kRead);
            views[i++] = im->view;
        }
        Pass(glsl, entry, t.fmt, dst, t.w, t.h, views, p, -1);
    };
    Image* src = post_tmp_[0].get();
    if (blur) {
        if (cap_) fprintf(cap_, "     note motion blur over %08X by %08X\n", t.data, z->data);
        ResolveSamples(*z);
        const auto &s = view_vp_[0], &o = view_vp_[1], &x = view_pr_[0], &y = view_pr_[1], &zr = view_pr_[2];
        const float scale = float(set.motion_blur) / 100.0f / float(std::max<uint32_t>(Pictures(), 1));
        float bp[32] = {1.0f / t.w, 1.0f / t.h, scale, 0.06f,
                        float(t.gw), float(t.gh), (o[2] - s[2] * zr[2]) / post_zscale_, s[2] * zr[3] / post_zscale_,
                        s[0], s[1], o[0], o[1],
                        x[0], x[2], x[3], 0,
                        y[1], y[2], y[3], 0};
        std::copy(way, way + 12, bp + 20);
        Image& dst = (smaa || grade || outline) ? *post_tmp_[4] : *t.res;
        Transition(*src, kRead);
        Transition(*z->res, kRead);
        const VkImageView views[3] = {src->view, z->res->Sampled(), VK_NULL_HANDLE};
        Pass(kMotionBlurGlsl, "blur", t.fmt, dst, t.w, t.h, views, bp, -1, 32);
        src = &dst;
    }
    if (outline) {
        if (cap_) fprintf(cap_, "     note outlines over %08X by the stencil of %08X\n", t.data, marks->data);
        ResolveSamples(*marks);
        Image& dst = (smaa || grade) ? *post_tmp_[5] : *t.res;
        Transition(*src, kRead);
        Transition(*marks->res, kRead);
        // the line's width: one of the console's pixels, at least one of the picture's; thinner past 600 units (6 m)
        // where the frame's view is known, its depth taken to distance as the motion blur's
        const float width = std::max(1.0f, float(t.w) / float(std::max<uint32_t>(t.gw, 1)));
        const auto &vs = view_vp_[0], &vo = view_vp_[1], &vz = view_pr_[2];
        const bool known = view_ok_ && post_zscale_ != 0 && marks->res->depth_view;
        const float op[8] = {1.0f / t.w, 1.0f / t.h, width, 600.0f,
                             known ? (vo[2] - vs[2] * vz[2]) / post_zscale_ : 0.0f,
                             known ? vs[2] * vz[3] / post_zscale_ : 0.0f, known ? 1.0f : 0.0f,
                             g_silhouette.load(std::memory_order_relaxed) ? 2.0f : float(g_team_colors.load(std::memory_order_relaxed))};
        const VkImageView views[3] = {src->view, marks->res->stencil_view,
                                      marks->res->depth_view ? marks->res->depth_view : src->view};
        Pass(kOutlineGlsl, "outline", t.fmt, dst, t.w, t.h, views, op, -1);
        src = &dst;
    }
    if (smaa) {
        Image& dst = grade ? *post_tmp_[1] : *t.res;
        Image& edges = *post_tmp_[2];
        Image& weights = *post_tmp_[3];
        ClearWhole(edges);  // the edge pass discards where it finds none
        run(SmaaGlsl(0), "edges", edges, {src});
        run(SmaaGlsl(1), "weights", weights, {&edges, smaa_area_.get(), smaa_search_.get()});
        run(SmaaGlsl(2), "blend", dst, {src, &weights});
        src = &dst;
    }
    if (grade) run(kPostGlsl, "grade", *t.res, {src});
    post_trace_.outcome = "drawn";
    KeepHdr3d(t);
}

// HDR's highlights: the 3D picture, effects and all, as the 2D comes to draw over it
void VulkanBackend::KeepHdr3d(Target& t) {
    if (!Keep3d()) return;
    // HudNative: the first copy kept for the upscaler, the ones after into another image
    if (hud_copies_ == 1 && hud_pic_.ok && HudNativeWanted()) std::swap(hdr_3d_, hud_first_);
    if (!hdr_3d_ || hdr_3d_->w != t.w || hdr_3d_->h != t.h || hdr_3d_->format != t.fmt) {
        if (hdr_3d_) Retire(std::exchange(hdr_3d_, nullptr));
        hdr_3d_ = NewImage({.fmt = t.fmt, .w = t.w, .h = t.h,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!hdr_3d_) return;
    }
    g_perf.hdr_copies++;
    ResolveSamples(t);
    Transition(*t.res, kSrc);
    Transition(*hdr_3d_, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t.w, t.h, 1};
    vkCmdCopyImage(cmd_, t.res->image, kSrc, hdr_3d_->image, kDst, 1, &r);
    hdr_3d_rt_ = t.data;
    if (hud_copies_++ == 0) {
        hud_pic_ = {.from = tracking_draw_ && pass_serial_ ? pass_serial_ - 1 : kHudAtEnd, .rt = t.data, .ok = true};
        if (HudNativeWanted()) KeepHudDepth(t);
    }
    if (cap_) fprintf(cap_, "     note HDR highlights' copy of the 3D picture of %08X\n", t.data);
    KeepGlow(t);
}

// the game's glow levels in the depth's stencil as the 3D picture was copied, as a weight per pixel (kGlowGlsl)
void VulkanBackend::KeepGlow(Target& t) {
    hdr_glow_ok_ = false;
    Target* z = FindTarget(post_zs_, true);
    if (!z || !z->res || !z->res->stencil_view || z->w != t.w || z->h != t.h) return;
    if (!hdr_glow_ || hdr_glow_->w != t.w || hdr_glow_->h != t.h) {
        if (hdr_glow_) Retire(std::exchange(hdr_glow_, nullptr));
        hdr_glow_ = NewImage({.fmt = VK_FORMAT_R8_UNORM, .w = t.w, .h = t.h,
                              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!hdr_glow_) return;
    }
    ResolveSamples(*z);
    Transition(*z->res, kRead);
    const VkImageView src[3] = {VK_NULL_HANDLE, z->res->stencil_view, VK_NULL_HANDLE};
    const float p[8] = {g_outlines.load(std::memory_order_relaxed) ? 1.0f : 0.0f};
    Pass(kGlowGlsl, "glow", VK_FORMAT_R8_UNORM, *hdr_glow_, t.w, t.h, src, p, -1);
    Transition(*hdr_glow_, kRead);
    hdr_glow_ok_ = true;
}

// d3d::OutlinesAgain (a draw's tag): the outlines drawn over the frame again by the marks its depth's stencil holds,
// as ApplyPost draws them: the MP Sneeker drone's overlay lays its grey grab over the whole view after the effects,
// the outlines under it. In the HUD drawn again at the output's size the frame and its depth stand in at that size,
// the stencil scaled up with the depth (BeginHud), and the outlines are drawn at it
void VulkanBackend::OutlinesAgain() {
    if (!g_outlines.load(std::memory_order_relaxed) || !post_rt_) return;
    Target* t = FindTarget(post_surf_, false);
    Target* marks = FindTarget(post_zs_, true);
    if (!t || !t->res || t->data != post_rt_ || !marks || !marks->res || !marks->res->stencil_view ||
        marks->w != t->w || marks->h != t->h)
        return;
    if (!outline_tmp_ || outline_tmp_->w != t->w || outline_tmp_->h != t->h || outline_tmp_->format != t->fmt) {
        if (outline_tmp_) Retire(std::exchange(outline_tmp_, nullptr));
        outline_tmp_ = NewImage({.fmt = t->fmt, .w = t->w, .h = t->h,
                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!outline_tmp_) return;
    }
    FlushRun();
    EndRendering();
    if (cap_) fprintf(cap_, "     note outlines over %08X again by the stencil of %08X\n", t->data, marks->data);
    ResolveSamples(*t);
    ResolveSamples(*marks);
    Transition(*t->res, kSrc);
    Transition(*outline_tmp_, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t->w, t->h, 1};
    vkCmdCopyImage(cmd_, t->res->image, kSrc, outline_tmp_->image, kDst, 1, &r);
    WriteRes(*t, true);
    t->drawn = true;
    Transition(*outline_tmp_, kRead);
    Transition(*marks->res, kRead);
    const float width = std::max(1.0f, float(t->w) / float(std::max<uint32_t>(t->gw, 1)));
    const auto &vs = view_vp_[0], &vo = view_vp_[1], &vz = view_pr_[2];
    const bool known = view_ok_ && post_zscale_ != 0 && marks->res->depth_view;
    const float op[8] = {1.0f / t->w, 1.0f / t->h, width, 600.0f,
                         known ? (vo[2] - vs[2] * vz[2]) / post_zscale_ : 0.0f,
                         known ? vs[2] * vz[3] / post_zscale_ : 0.0f, known ? 1.0f : 0.0f,
                         g_silhouette.load(std::memory_order_relaxed) ? 2.0f : float(g_team_colors.load(std::memory_order_relaxed))};
    const VkImageView views[3] = {outline_tmp_->view, marks->res->stencil_view,
                                  marks->res->depth_view ? marks->res->depth_view : outline_tmp_->view};
    Pass(kOutlineGlsl, "outline", t->fmt, *t->res, t->w, t->h, views, op, -1);
    bound_rt_ = bound_ds_ = nullptr;
    kept_.ok = false;
    same_state_ = false;
}

// the health chocolate is drawn over the finished picture, after the SMAA: its edges again, only round the pixels it
// wrote to depth (its slice, AlwaysWritesDepth), so the 2D's text keeps its own edges
void VulkanBackend::SmaaAgain(Target& t) {
    const app::Settings& set = app::Get();
    Target* z = FindTarget(choc_zs_, true);
    if (!set.smaa || upscale_ || !z || !z->res || !z->res->depth_view || z->w != t.w || z->h != t.h || !t.res ||
        !EnsureSmaaTextures())
        return;
    for (size_t i : {size_t(0), size_t(2), size_t(3)}) {
        ImageRef& im = post_tmp_[i];
        if (im && im->w == t.w && im->h == t.h && im->format == t.fmt) continue;
        if (im) Retire(im);
        im = NewImage({.fmt = t.fmt, .w = t.w, .h = t.h,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!im) return;
    }
    FlushRun();
    EndRendering();
    if (cap_) fprintf(cap_, "     note SMAA again over %08X round the chocolate's depth of %08X\n", t.data, z->data);
    ResolveSamples(t);
    ResolveSamples(*z);
    Transition(*t.res, kSrc);
    Transition(*post_tmp_[0], kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t.w, t.h, 1};
    vkCmdCopyImage(cmd_, t.res->image, kSrc, post_tmp_[0]->image, kDst, 1, &r);
    WriteRes(t, true);
    t.drawn = true;
    const float p[8] = {1.0f / t.w, 1.0f / t.h, float(t.w), float(t.h), 0, 0, 0, 0};
    Image& src = *post_tmp_[0];
    Image& edges = *post_tmp_[2];
    Image& weights = *post_tmp_[3];
    Transition(src, kRead);
    Transition(*z->res, kRead);
    ClearWhole(edges);  // the edge pass discards where it finds none
    VkImageView v0[3] = {src.view, z->res->depth_view, VK_NULL_HANDLE};
    Pass(SmaaGlsl(3), "edges", t.fmt, edges, t.w, t.h, v0, p, -1);
    Transition(edges, kRead);
    VkImageView v1[3] = {edges.view, smaa_area_->view, smaa_search_->view};
    Pass(SmaaGlsl(1), "weights", t.fmt, weights, t.w, t.h, v1, p, -1);
    Transition(*smaa_area_, kRead);
    Transition(*smaa_search_, kRead);
    Transition(weights, kRead);
    VkImageView v2[3] = {src.view, weights.view, VK_NULL_HANDLE};
    Pass(SmaaGlsl(2), "blend", t.fmt, *t.res, t.w, t.h, v2, p, -1);
    bound_rt_ = bound_ds_ = nullptr;
    kept_.ok = false;
    same_state_ = false;
}

// PausePicture(true): the frame target's picture as the 2D comes to draw over it, once, into pause_pics_
void VulkanBackend::KeepPause(Target& t) {
    if (!pause_keep_ || !t.res) return;
    ImageRef& pic = pause_pics_[size_t(eye_)];
    pause_keep_ = false;
    if (!pic || pic->w != t.w || pic->h != t.h || pic->format != t.fmt) {
        if (pic) Retire(std::exchange(pic, nullptr));
        pic = NewImage({.fmt = t.fmt, .w = t.w, .h = t.h,
                               .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!pic) return;
    }
    ResolveSamples(t);
    Transition(*t.res, kSrc);
    Transition(*pic, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t.w, t.h, 1};
    vkCmdCopyImage(cmd_, t.res->image, kSrc, pic->image, kDst, 1, &r);
    if (cap_) fprintf(cap_, "     note pause picture kept from %08X (%ux%u)\n", t.data, t.w, t.h);
}

// keep: KeepPause at this frame's 2D (PostWanted holds till then); else the kept picture written over target, the
// back buffer now, whole, as a surface copy would (the HUD drawn again at the output's size steps aside for the
// frame). shown: it is the frame's 3D as it shows, the effects in it. The title's buffers take turns as the back buffer: the one the picture came from is the front every
// other frame, and writing there showed the pause screen one frame in two
void VulkanBackend::PausePicture(bool keep, const Surface& target, bool shown) {
    ImageRef& pic = pause_pics_[size_t(eye_)];
    if (keep) {
        pause_keep_ = true;
        if (pic) Retire(std::exchange(pic, nullptr));  // never the picture of an earlier pause
        return;
    }
    FlushRun();
    Target* t = pic ? FindTarget(target, false) : nullptr;
    if (!pic || !t || !t->res || t->w != pic->w || t->h != pic->h || t->fmt != pic->format) {
        LOG_FIRST(4, "vulkan: pause picture not written back (%s)", !pic ? "none kept" : "its target changed");
        return;
    }
    if (hud_copies_) HudLost("the pause picture after the copy");
    hud_unsafe_ = true;
    writes_++;
    WriteRes(*t, true);
    Transition(*pic, kSrc);
    Transition(*t->res, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {t->w, t->h, 1};
    vkCmdCopyImage(cmd_, pic->image, kSrc, t->res->image, kDst, 1, &r);
    t->drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
    if (cap_) fprintf(cap_, "%04u pause picture written back to %08X\n", cap_i_++, t->data);
    if (shown) {  // the picture is the frame's finished 3D: copied for HDR and the upscaler, no effects over it again
        occlusion_done_ = world_done_ = post_done_ = true;
        const bool first = !hud_copies_;
        KeepHdr3d(*t);
        if (first && hud_copies_) hud_pic_.from = pass_serial_;  // taken between draws: the next on is the HUD's
    }
}

// HudNative: the 3D's depth as the first copy is taken (hud_z_pic_), for what comes after to be hidden by it when
// drawn again at the output's size; none (zs 0) without a depth of the frame's size
void VulkanBackend::KeepHudDepth(Target& t) {
    Target* z = FindTarget(post_zs_, true);
    if (!z || !z->res || z->w != t.w || z->h != t.h) return;
    Image& src = *z->res;
    if (!hud_z_pic_ || hud_z_pic_->w != src.w || hud_z_pic_->h != src.h || hud_z_pic_->format != src.format) {
        if (hud_z_pic_) Retire(std::exchange(hud_z_pic_, nullptr));
        hud_z_pic_ = NewImage({.fmt = src.format, .w = src.w, .h = src.h,
                               .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!hud_z_pic_) return;
    }
    ResolveSamples(*z);
    Transition(src, kSrc);
    Transition(*hud_z_pic_, kDst);
    Barrier();
    VkImageCopy r{};
    r.srcSubresource = {src.aspect, 0, 0, 1};
    r.dstSubresource = {src.aspect, 0, 0, 1};
    r.extent = {src.w, src.h, 1};
    vkCmdCopyImage(cmd_, src.image, kSrc, hud_z_pic_->image, kDst, 1, &r);
    hud_pic_.zs = z->data;
}

// where the finished picture is still its 3D one, the highlights' mask; null when it has no 3D
// copy, when set, takes the copy itself for HudApart (the picture's own till Present), null with the mask
void VulkanBackend::MakeHdrMask(Target& t, ImageRef& mask, ImageRef* copy) {
    const bool have = Keep3d() && hdr_3d_rt_ == t.data && hdr_3d_ && hdr_3d_->w == t.w && hdr_3d_->h == t.h;
    if (!have) {
        if (mask) Retire(std::exchange(mask, nullptr));
        if (copy && *copy) Retire(std::exchange(*copy, nullptr));
        return;
    }
    if (hdr_stale_) KeepHdr3d(t);  // the title's passes or 3D since the last 2D: all of it in the copy
    hdr_stale_ = false;
    const bool made = HdrCompare(t, mask);
    if (!copy) return;
    // the next picture's copy into the one this frame's had; HudNative's first when there were more
    if (made && HudApart()) std::swap(*copy, hud_copies_ >= 2 && hud_first_ && hud_pic_.ok ? hud_first_ : hdr_3d_);
    else if (*copy) Retire(std::exchange(*copy, nullptr));
}

// where the picture is still the copy, and was in the mask so far, into dst
bool VulkanBackend::HdrCompare(Target& t, ImageRef& dst) {
    if (!dst || dst->w != t.w || dst->h != t.h) {
        if (dst) Retire(std::exchange(dst, nullptr));
        dst = NewImage({.fmt = VK_FORMAT_R8G8B8A8_UNORM, .w = t.w, .h = t.h,
                        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!dst) return false;
    }
    Image* part = hdr_part_n_ >= 0 ? hdr_part_[hdr_part_n_].get() : nullptr;
    if (part && (part->w != t.w || part->h != t.h)) part = nullptr;
    ResolveSamples(t);
    Transition(*t.res, kRead);
    Transition(*hdr_3d_, kRead);
    if (part) Transition(*part, kRead);
    const VkImageView views[3] = {t.res->Sampled(), hdr_3d_->view, part ? part->view : VK_NULL_HANDLE};
    const bool glow = hdr_glow_ok_ && hdr_glow_ && hdr_glow_->w == t.w && hdr_glow_->h == t.h;
    if (glow) Transition(*hdr_glow_, kRead);
    const float p[8] = {part ? 1.0f : 0.0f, glow ? 0.0f : 1.0f};
    Pass(kHdrGlsl, "mask", VK_FORMAT_R8G8B8A8_UNORM, *dst, t.w, t.h, views, p, -1, 8, glow ? hdr_glow_->view : VK_NULL_HANDLE);
    Transition(*dst, kRead);
    return true;
}

// after the copy: a draw onto the frame that isn't the 2D (the title's own pass over the frame, reading a target, or
// 3D) folds the mask so far before it draws; the next 2D draw, the copy taken again under it
void VulkanBackend::HdrTrack(const State& s, bool flat) {
    if (!Keep3d()) return;
    Target* rt = FindTarget(s.rt, false);
    if (!rt || rt->data != hdr_3d_rt_ || !hdr_3d_ || hdr_3d_->w != rt->w || hdr_3d_->h != rt->h) return;
    const bool late = !flat || ReadsTarget(s) || ReadsFrame(s);
    if (late && !hdr_stale_) {
        const int next = hdr_part_n_ == 0 ? 1 : 0;
        if (!HdrCompare(*rt, hdr_part_[next])) return;
        hdr_part_n_ = next;
        hdr_stale_ = true;
        if (cap_) fprintf(cap_, "     note HDR highlights' mask so far kept: %s onto %08X\n", flat ? "a pass" : "3D",
                          rt->data);
    } else if (!late && hdr_stale_) {
        KeepHdr3d(*rt);
        hdr_stale_ = false;
    }
}

// the swap chain's mastering display and light levels: the peak the highlights reach, for the compositor's mapping
void VulkanBackend::SendHdrMetadata() {
    const app::Settings& set = app::Get();
    const uint32_t paper = app::HdrPaperWhite();
    const float peak = float(set.hdr_highlights ? std::max(app::HdrPeak(), paper) : paper);
    if (!hdr_metadata_ || !swap_hdr_ || swap_scrgb_ || peak == hdr_meta_sent_) return;
    hdr_meta_sent_ = peak;
    VkHdrMetadataEXT md{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
    md.displayPrimaryRed = {0.708f, 0.292f};
    md.displayPrimaryGreen = {0.170f, 0.797f};
    md.displayPrimaryBlue = {0.131f, 0.046f};
    md.whitePoint = {0.3127f, 0.3290f};
    md.maxLuminance = peak;
    md.minLuminance = 0.0f;
    md.maxContentLightLevel = peak;
    md.maxFrameAverageLightLevel = float(paper);
    vkSetHdrMetadataEXT(dev_, 1, &swap_, &md);
}

void VulkanBackend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    // where the draw was in the picture before, as DrawWas said (a draw it didn't say for is new to the picture)
    static const Before kNoBefore;
    const Before* was_in = std::exchange(was_in_, nullptr);
    bool paired = std::exchange(was_paired_, false) && was_in;
    // a draw whose rows went past the interpolation's limit moves that far, unless the picture is a cut (they all jump):
    // taken once most of what it has drawn before was found without a jump
    if (paired && was_in->jumped) {
        vel_jumped_++;
        if (vel_clean_ < 8 || vel_clean_ < 8 * vel_jumped_) paired = false;
    } else if (paired) {
        vel_clean_++;
    }
    const Before& was = was_in ? *was_in : kNoBefore;
    const bool uncounted = std::exchange(uncounted_, false);
    if (&s != &sprite_ && !uncounted) pass_serial_++;
    const bool as_drawn = std::exchange(as_drawn_, false) && !uncounted;
    if (&s != &sprite_ && !uncounted && !hud_replay_ && hud_copies_ && HudNativeWanted()) HudRecordDraw(s);
    if (hud_replay_ && hud_skip_ && &s != &sprite_ && HudSkips(s)) {
        if (cap_) fprintf(cap_, "     note HUD again: draw %u onto %08X left out\n", pass_serial_, s.rt.data);
        FlushRun();
        kept_.ok = false;  // the next draw takes the whole way, not this one's state
        return;
    }
    if (replay_ && !uncounted && pass_serial_ <= skip_to_) return;  // drawn with the run it was in
    // the right eye's pass: onto targets the left eye's left as this pass would (EyeShare)
    if (eye_ && replay_ && &s != &sprite_ && !hud_replay_ && EyeShared(s)) {
        g_perf.eye_shared++;
        FlushRun();
        kept_.ok = false;  // the next draw takes the whole way, not this one's state
        return;
    }
    if (uncounted) same_state_ = false;  // the whole way: no run, no draw of the frame's kept
    hud_.Reset();
    if (&s != &sprite_ && FixedSprite(s, prim)) {
        sprite_ = s;
        SpriteStage(sprite_);
        return Draw(sprite_, prim, start, count, indices);
    }
    if (!replay_ && !hud_replay_) WatchDraw(s, start, count, indices);
    PerfScope perf_draw{g_perf.draw};
    // XBE_PERF: the draw's time and path under its program (g_perf_programs), the frame's own draws only
    struct ProgramScope {
        ProgramPerf* pp = nullptr;
        ProgramPerf::Why why = ProgramPerf::kFast;
        PerfClock::time_point t;
        // the slowest draw (g_slow_draw): the counters at the start, what the draw was
        double was[kSlowSteps] = {};
        uint64_t prog = 0;
        uint32_t count = 0, shading = 0;
        bool flat = false, whole = false, skipped = true, counted = false;
        double rec[6] = {};
        PerfClock::time_point lap;
        void Rec(int i) {
            if (pp) rec[i] += PerfLap(lap);
        }
        ~ProgramScope() {
            if (!pp) return;
            const double ms = PerfMs(t);
            pp->ms += ms;
            pp->why[why]++;
            if (ms <= g_slow_draw.ms) return;
            SlowDraw& d = g_slow_draw;
            d.ms = ms;
            SlowSteps(g_perf, d.steps);
            for (size_t i = 0; i < kSlowSteps; i++) d.steps[i] -= was[i];
            d.prog = prog, d.count = count, d.shading = shading, d.flat = flat;
            d.way = !whole ? "fast" : skipped ? "whole, skipped" : "whole";
            for (int i = 0; i < 6; i++) d.rec[i] = rec[i];
            d.counted = counted;
        }
    } prog_scope;
    if (diag::Perf() && !replay_ && !hud_replay_) {
        bool prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
        prog_scope.prog = prog ? s.vs->hash : s.vs_handle;
        prog_scope.pp = &g_perf_programs[prog_scope.prog];
        prog_scope.pp->draws++;
        prog_scope.pp->verts += count;
        prog_scope.count = count;
        SlowSteps(g_perf, prog_scope.was);
        prog_scope.t = PerfClock::now();
    }
    g_perf.draws++;
    frame_draws_++;
    draw_serial_++;
    // XBE_PERF's 'gpu passes': the pass's first draw names it
    struct InDraw {
        bool& on;
        ~InDraw() { on = false; }
    } in_draw{in_draw_};
    if (diag::Perf()) {
        in_draw_ = true;
        draw_prog_ = (s.vs_handle & 1) && s.vs && !s.vs->program.empty() ? s.vs->hash : s.vs_handle;
        if (pass_open_ && !pass_prog_set_) {
            pass_prog_set_ = true;
            pass_keys_[pass_slot_].back().prog = draw_prog_;
        }
    }
    if (!s.simple[kMBlendEnable >> 2]) frame_opaque_++;
    if (cap_) {
        CapStep(s.rt);
        CapAround(s);
    }
    bool same = std::exchange(same_state_, false) && &s != &sprite_;
    bool patches = tess_ && TessellatedDraw(s, prim);
    // the effects watch for the first screen space draw, which a draw like a 3D one isn't
    fast_why_ = ProgramPerf::kFast;
    // a draw that moves of itself takes the whole way, as does the draw after one: its motion is its own constants'
    const bool moves_now = bound_vel_ && DrawMoves(paired, &was);
    if (same && kept_.ok && !cap_ && !(moves_now || kept_.moving) && (!PostWanted() || post_done_ || kept_.solid) &&
        !(hdr_stale_ && !kept_.solid) &&
        !(kept_.surface && SurfaceDepth(s, start, count, indices)) &&
        ((replay_ && ReuseRun(s)) || FastDraw(s, prim, start, count, indices, patches))) {
        g_perf.fast++;
        // in the state of the draw before: when that one read its target's copy, this one read it too and keeps
        // Feedback's run going, so the next ripple taking the whole way shares the copy (the ripples' runs of fast
        // draws broke it, a copy of the whole frame for each ripple taking the whole way after them)
        if (bound_rt_ && bound_rt_->fb_reader + 1 == draw_serial_) bound_rt_->fb_reader = draw_serial_;
        prog_scope.why = fast_why_ == ProgramPerf::kConsts ? ProgramPerf::kConsts : ProgramPerf::kFast;
        return;
    }
    prog_scope.why = !same                 ? ProgramPerf::kChanged
                     : !kept_.ok           ? ProgramPerf::kUnkept
                     : fast_why_ != ProgramPerf::kFast ? fast_why_
                                                       : ProgramPerf::kGated;
    kept_.ok = false;
    prog_scope.whole = true;
    FlushRun();
    if (replay_ && &s != &sprite_ && !cap_) {
        if (!as_drawn) g_perf.redraw_changed++;
        else if (ReuseDraw(s)) return;
    }
    auto lap = PerfClock::now();
    if (DepthCopy(s)) return CountedSkip(s, "depth copy");
    Assembled& a = asm_;
    g_perf.d_setup += PerfLap(lap);
    if (!AssembleDraw(s, prim, start, count, indices, a, patches)) return CountedSkip(s, "assemble");
    lap = PerfClock::now();
    bool flat = (cap_ || PostWanted()) && (ScreenSpaceDraw(s, a) || TextDraw(s));
    prog_scope.flat = flat;
    TrackPost(s, flat);
    {
        static const bool trace = diag::Env("XBE_VR_FG_DUMP") != nullptr;
        if (trace && eye_ == 0 && !hud_replay_ && draw_trace_.size() < 600) {
            TextureDesc d0{};
            const bool has0 = s.textures[0] && Describe(s.textures[0], d0);
            const Target* rt = FindTarget(s.rt, false);
            char line[320];
            snprintf(line, sizeof(line),
                     "draw %u: %s%s%s tag(span %d flat %d scr2d %d) z %d%s%s%s copies %u post %d tex0 %ux%u rt %08X %ux%u",
                     pass_serial_, flat ? "FLAT" : "3D", ScreenSpaceDraw(s, a) ? " screen" : "", TextDraw(s) ? " glyph" : "",
                     interp::g_run_tag.hud_span, interp::g_run_tag.flat,
                     interp::g_run_tag.screen_2d, s.rs[kRsZEnable] ? 1 : 0, ReadsTarget(s) ? " reads-target" : "",
                     ReadsFrame(s) ? " reads-frame" : "", rt && rt->data == post_rt_ ? "" : " other-rt", hud_copies_,
                     post_done_ ? 1 : 0, has0 ? d0.width : 0, has0 ? d0.height : 0, rt ? rt->data : 0, rt ? rt->w : 0,
                     rt ? rt->h : 0);
            draw_trace_.emplace_back(line);
        }
    }
    // the draw that took the first copy is the HUD's first: recorded too (its copy came during it)
    if (&s != &sprite_ && !hud_replay_ && hud_copies_ && HudNativeWanted()) HudRecordDraw(s);
    // past the ring every upload is a buffer of its own: seconds lost on a frame that draws a whole level once
    if (CurrentFrame().used > kUploadSize - kUploadReserve) Submit(true);
    if (!BindTargets(s)) return CountedSkip(s, "targets");
    // a 2D draw g_hud_split places isn't kept: a draw in the same state may lie in another group
    hud_.host_x = OutputScale().x, hud_.host_y = OutputScale().y;
    const bool hud = bound_rt_ && hud_.Place(s, a, start, count, indices, PosW(s), bound_rt_->gw, bound_rt_->gh,
                                             guest_w_, guest_h_, replay_ || hud_replay_);
    if (hud && hud_.hide) {  // a HUD draw left out (kHudSlot's hidden box)
        hud_.Reset();
        return CountedSkip(s, "hud hidden");
    }
    jitter_ = DrawJitter(flat);
    g_perf.d_setup += PerfLap(lap);

    // vertex shader
    DrawShaders sh;
    ClassifyShaders(s, a, count, sh);
    if (sh.prog) EnsureProgramHash(s);
    sh.shading = DrawShading(s, sh);
    prog_scope.shading = sh.shading;
    if (sh.shading && bound_vel_) {
        const ProgramShading& vs = g_program_shading[sh.shading - 1];
        interp::VelNote(vs.between || vs.between_live || vs.between_of || vs.beyond_of || vs.depth_alpha > 0 ? 1 : 2);
    }
    // XBE_SILHOUETTE: a fur character's shells but the first of each run left out (a tail has no skin under its shells,
    // so its first shell is its shape): a shell is the draw whose x in top is above the one before it in its run, which
    // begins at a draw with x 0 or one that does not rise
    if (sh.shading && g_silhouette.load(std::memory_order_relaxed)) {
        const ProgramShading& ps = g_program_shading[sh.shading - 1];
        if (ps.depth_alpha > 0 && ps.top >= 0) {
            static float before = 1e9f;
            const float x = s.vsc[size_t(ps.top)][0];
            const bool skip = x > 0 && x > before;
            before = x > 0 ? x : 1e9f;
            if (skip) return CountedSkip(s, "silhouette");
        }
    }
    if (FurOcclusion(s, sh.shading) && !BindTargets(s)) return CountedSkip(s, "targets");  // its passes unbound them

    // What pass writes the draw's depth: its own, or with ProgramShading::depth_alpha (or a g_surface_depth surface)
    // the depth pass after it, which then writes the velocity too; the keys the passes are made by are the draw's
    const ProgramShading* zps = sh.shading ? &g_program_shading[sh.shading - 1] : nullptr;
    float zalpha = 0, wire_alpha = 0;
    int surface = -1;  // g_surface_depth's answer for the draw, -1 not asked
    bool vel_color = false, vel_depth = false, vel_moving = false;
    {
        PsoKey probe;
        BuildPipelineKey(s, a, 0, 0, probe);
        KeyShadingBlend(sh.shading, probe);
        if (zps && zps->depth_alpha > 0 && probe.blend && probe.zen && probe.zwrite &&
            (zps->top < 0 || s.vsc[size_t(zps->top)][0] > 0))
            zalpha = zps->depth_alpha;
        else if (zps && zps->surface_alpha > 0 && probe.blend && probe.zen && !probe.zwrite) {
            // no_velocity (barbed wire): no pass of its own; the color pass writes the depth where the wire is, so
            // the nearer strand wins whatever order the triangles come in (a pass after left the far ones above)
            if (zps->no_velocity) wire_alpha = zps->surface_alpha;
            else zalpha = zps->surface_alpha;
        }
        else if (probe.blend && probe.zen && !probe.zwrite && (surface = SurfaceDepth(s, start, count, indices)))
            zalpha = g_surface_depth.alpha;
        // MotionInDraw: a 3D draw that writes depth writes its motion with it, a moving one its own, the rest the
        // value that leaves it to the camera. Not points, screen space draws, quads
        if (bound_vel_ && probe.zen && !sh.quad && a.topology != Topology::Points && !ScreenSpaceDraw(s, a)) {
            vel_color = (probe.zwrite || wire_alpha > 0) && zalpha <= 0;
            vel_depth = zalpha > 0;
            // the vertex shader's second run needs its stage to hand it on: not tessellated, not screen space; and the
            // shells a shading draws between and beyond its draw (drawn with bindings of the vertex constants alone)
            // are the color pass's, which only a plain shading with none may make a moving draw
            const bool shells = zps && (zps->between > 0 || zps->between_live || zps->between_of || zps->beyond_of);
            vel_moving = DrawMoves(paired, &was) && a.topology != Topology::Patches &&
                         !(!sh.prog && a.pretransformed) && (vel_depth || !shells);
            if (!vel_color && !vel_depth) vel_moving = false;
            if (wire_alpha > 0) vel_moving = false;
        }
    }
    if (bound_vel_) NoteCamera(s, was);
    sh.motion = vel_color && vel_moving;
    sh.vkey = VertexKey(s, a, sh);
    EnsureVertexShader(s, a, sh);
    g_perf.d_vs += PerfLap(lap);

    // stage textures, then the pixel shader made for them
    DrawTextures stages{};  // zeroed: KeptDraw compares it whole
    stages.kept = ShadingStages(sh.shading);
    if (!BindStageTexturesAndTargets(s, stages, sh.shading && g_program_shading[sh.shading - 1].screen))
        return CountedSkip(s, "textures");
    // kTexFurGlow: only the glow gather's frame, stage 0 beside a depth buffer's bytes on stage 1
    for (int i = 0; i < 4; i++)
        if (i != 0 || !(stages.info[1].flags & kTexDepthBytes)) stages.info[i].flags &= uint8_t(~kTexFurGlow);
    lap = PerfClock::now();  // bind times itself
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    pk.shading = sh.shading;
    if (vel_color) pk.proj |= vel_moving ? kProjVelMoves : kProjVelStill;
    if (wire_alpha > 0) pk.depth_pass = std::bit_cast<uint32_t>(wire_alpha);
    // without a geometry shader a point sprite's pixel shader reads the point coordinate, which only points may
    if (g_point_size && a.topology == Topology::Points && s.rs[kRsPointSpriteEnable]) pk.proj |= kProjPointSprite;
    sh.pkey = Hash(&pk, sizeof(pk));
    EnsurePixelShader(pk, sh);
    if (!sh.vs_code || !sh.ps_code) return CountedSkip(s, "shaders");
    g_perf.d_ps += PerfLap(lap);

    // pipeline
    PsoKey k;
    BuildPipelineKey(s, a, sh.vh, sh.ph, k);
    const PipeExtra ex = ExtraFor(a, k);
    KeyShadingBlend(sh.shading, k);
    if (wire_alpha > 0) k.zwrite = 1;
    // the velocity beside the colour (MotionInDraw), written where this pass writes it
    if (bound_vel_) k.wmask |= kWmaskVel | (vel_color ? kWmaskVelWrite : 0);
    // ProgramShading::depth_alpha: the depth goes in a pass of its own after the color, where it isn't faint; and so
    // does a g_surface_depth surface's, which the title draws without
    VkPipeline zpso = VK_NULL_HANDLE;
    // ProgramShading::unsharpened: what the draw covers marked in the target's alpha for FSR to leave soft, and for
    // the depth of field to blur by fur's depth (DepthBytes)
    // (and RCAS over DLSS's picture, which reads it from the picture DLSS made it from)
    if (zps && zps->unsharpened && k.has_rt && (k.wmask & 7) &&
        (app::Get().fsr || (upscale_ && app::Get().dlss_sharpness) || DepthOfFieldLately())) {
        k.wmask |= 8 | kWmaskAlphaMax;
        fur_marked_ = frame_;
    }
    // ProgramShading::glow_capped: after the mark, which is most of what super fur leaves in the frame's alpha (the
    // strands write none themselves)
    if (zps && zps->glow_capped && k.has_rt && (k.wmask & 8)) {
        fur_glow_rt_ = draw_rt_;
        fur_glow_frame_ = frame_;
    }
    // ProgramShading::coarse: the shells (top's x above 0, not the skin under them) shaded once per 2x1 or 2x2 pixels
    // as Adaptive fur shading has it (app::Settings::dlss_fur_auto), with DLSS or without
    // (a frame drawn light: the coarsest)
    const uint32_t coarse = zps && zps->coarse && shading_rate_ ? (light_ && !replay_ ? 2 : FurRate()) : 0;
    // the rate bits its pictures drawn again take (ReuseDraw draws with the kept pipeline): a frame drawn light isn't
    // shown, its pictures are, at Adaptive fur shading's rate, not the light frame's coarsest
    constexpr uint32_t kCoarseBits = kWmaskCoarseWide | kWmaskCoarseTall;
    uint32_t shown_coarse = 0;
    if (coarse && (zps->top < 0 || s.vsc[size_t(zps->top)][0] > 0)) {
        k.wmask |= coarse >= 2 ? kCoarseBits : kWmaskCoarseWide;
        const uint32_t r = FurRate();
        shown_coarse = r >= 2 ? kCoarseBits : r ? kWmaskCoarseWide : 0;
    } else {
        shown_coarse = k.wmask & kCoarseBits;
    }
    const bool shown_other = (k.wmask & kCoarseBits) != shown_coarse;
    PsoKey zk_kept{};
    DrawShaders zsh_kept{};
    if (zalpha > 0) {
        PixelKey zpk = pk;
        zpk.depth_pass = std::bit_cast<uint32_t>(zalpha);
        zpk.proj &= ~(kProjVelMoves | kProjVelStill);
        if (vel_depth) zpk.proj |= vel_moving ? kProjVelMoves : kProjVelStill;
        DrawShaders zsh = sh;
        // the depth pass's vertex shader hands on the picture before's position when it writes the draw's motion
        if (vel_depth && vel_moving) {
            zsh.motion = true;
            zsh.vkey = VertexKey(s, a, zsh);
            EnsureVertexShader(s, a, zsh);
        }
        zsh.pkey = Hash(&zpk, sizeof(zpk));
        EnsurePixelShader(zpk, zsh);
        if (zsh.ps_code && zsh.vs_code) {
            PsoKey zk = k;
            zk.ps = zsh.ph;
            if (zsh.motion) zk.vs = zsh.vh;
            zk.blend = 0;
            // no color, the color pass's rate; the velocity where this pass writes it
            zk.wmask = (k.wmask & (kWmaskCoarseWide | kWmaskCoarseTall)) | (bound_vel_ ? kWmaskVel : 0) |
                       (vel_depth ? kWmaskVelWrite : 0);
            zk.sten = 0;
            zk.zwrite = 1;
            zpso = EnsurePipeline(zk, ex, zsh);
            zk_kept = zk;
            zsh_kept = zsh;
        }
        if (zpso) k.zwrite = 0;
    }
    VkPipeline pso = EnsurePipeline(k, ex, sh);
    if (!pso) return CountedSkip(s, "pipeline");
    g_perf.d_pso += PerfLap(lap);

    // constants
    GuestExtent size;
    SurfaceSize(bound_rt_ ? s.rt : s.zs, size.w, size.h);
    DrawConstants c{};
    Bindings b;
    // a draw that writes its own motion has the picture before's constants beside its own (MotionConstants), in the
    // color pass or, where the depth goes in a pass of its own, in that one's bindings (bm)
    const bool moving_color = vel_color && vel_moving;
    const bool moving_depth = vel_depth && vel_moving && zpso;
    UploadConstants(s, sh, k, stages, size, c, b, !moving_color);
    Bindings bm = b;
    if (moving_color || moving_depth) {
        if (moving_color) MotionConstants(s, was, sh, sh.reads, c.wvp, size, b);
        if (moving_depth) MotionConstants(s, was, zsh_kept, zsh_kept.reads, c.wvp, size, bm);
    }
    g_perf.d_consts += PerfLap(lap);
    const bool depth_read = !sh.shading && k.blend && (pk.tex[0].flags & kTexDepthBytes);
    const bool no_dof = depth_read && SkipDepthOfField(pk, k.dst);
    const bool dof = depth_read && !no_dof && NoteDepthOfField(pk, c.pc, k.dst);

    if (cap_) {
        // XBE_CAPTURE_VERTS=N: each draw's inputs for its first N vertices (2 unless set), to read a whole mesh
        static const uint32_t cap_verts = [] {
            const char* v = diag::Env("XBE_CAPTURE_VERTS");
            return v && *v ? uint32_t(std::max(1, std::atoi(v))) : 2u;
        }();
        CaptureDraw(s, prim, count, k, c, stages);
        fprintf(cap_, " pkey %016llX%s%s%s%s", (unsigned long long)sh.pkey, flat ? " screen" : "",
                surface < 0 ? "" : surface ? " surface taken" : " surface refused", zpso ? " depth pass" : "",
                DescribeInputs(s, start, indices, std::min(cap_verts, std::max(count, 1u))).c_str());
        if (sh.shading) fprintf(cap_, " | shading %u%s", sh.shading, stages.screen ? " screen copy" : "");
        if (hud) {  // placed: Stretched, Left, Middle, Right, in Place
            fprintf(cap_, " | hud %c mode %u", hud_.took, interp::g_run_tag.hud_mode);
            if (!hud_.box.Empty())
                fprintf(cap_, " box %.1f %.1f %.1f %.1f", hud_.box.x0, hud_.box.y0, hud_.box.x1, hud_.box.y1);
        }
        fprintf(cap_, "\n     fog chip %u en %u mode %X params %g %g rs en %u table %u | fogp %g %g %g %g color %08X | final %08X %08X",
                s.chip_fog, s.fog_enable, s.fog_mode, s.fog_param[0], s.fog_param[1], s.rs[kRsFogEnable],
                s.rs[kRsFogTableMode], c.fog[0], c.fog[1], c.fog[2], c.fog[3], s.rs[kRsFogColor],
                s.simple[0x288 >> 2], s.simple[0x28C >> 2]);
        // the stages as the pixel shader reads them: texture modes (5 bits per stage) or the fixed function's
        fprintf(cap_, "\n     stages modes %05X sampled %X", s.ps ? s.rs[kRsPsTextureModes] : 0, stages.sampled);
        // bump env map stages (modes 6, 7): the matrix 00 01 10 11, then luminance scale and offset
        for (int i = 1; i < 4; i++) {
            uint32_t mode = ((s.ps ? s.rs[kRsPsTextureModes] : 0) >> (i * 5)) & 0x1F;
            if (mode == 6 || mode == 7)
                fprintf(cap_, " | bump%d %g %g %g %g l %g %g", i, c.bump[i][0], c.bump[i][1], c.bump[i][2],
                        c.bump[i][3], c.bumpl[i][0], c.bumpl[i][1]);
        }
        // points: the render states the renderer draws by, then what the title pushed raw for the same registers
        // (NV097_SET_POINT_PARAMS_ENABLE 0x318, _POINT_SMOOTH_ENABLE 0x31C, _POINT_SIZE 0x43C)
        if (k.topo == uint32_t(Topology::Points))
            fprintf(cap_, "\n     points sprite %u size %g scale %u %g %g %g limits %g %g | raw 318 %X 31C %X 43C %X",
                    s.rs[kRsPointSpriteEnable], c.pts[0], s.rs[kRsPointScaleEnable], c.ptsk[0], c.ptsk[1], c.ptsk[2],
                    c.pts[2], c.pts[3], s.simple[0x318 >> 2], s.simple[0x31C >> 2], s.simple[0x43C >> 2]);
        // the border color as the title set it (ARGB), with the D3DTADDRESS codes it came with
        for (int i = 0; i < 4; i++) {
            if (!stages.res[i] && i >= 2) continue;
            SamplerDesc sd = StageSampler(s, i, stages, UnitTexcoords(s, a), app::Get().aniso);
            const auto& t = s.tss[size_t(i)];
            fprintf(cap_,
                    "\n     s%d filter %u %u %u addr %u %u lod %g..%g bias %g aniso %u mips %u | d3d addr %u %u border %08X",
                    i, sd.min, sd.mag, sd.mip, sd.u, sd.v, sd.min_lod, sd.max_lod, sd.bias, sd.aniso, stages.levels[i],
                    t[kTssAddressU], t[kTssAddressV], t[kTssBorderColor]);
        }
        CaptureConstantChanges(cap_, s, cap_vsc_);
        // the alpha test (its reference and compare index, 7 always) and the pixel constants when they change
        fprintf(cap_, "\n     atest ref %g func %g", c.misc[0], c.misc[1]);
        if (std::memcmp(&cap_pc_, &c.pc, sizeof(cap_pc_)) != 0) {
            std::memcpy(&cap_pc_, &c.pc, sizeof(cap_pc_));
            fprintf(cap_, "\n     pcset");
            for (size_t r = 0; r < std::size(c.pc); r++)
                fprintf(cap_, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
        }
        // a program's first draw also lists its constants
        if (count > kQuadVertices && !cap_sh_.count(sh.vkey)) CaptureInputs(cap_, s, a, c);
        EndDrawCapture(s, a, count, c);
        CaptureShaders(s, a, sh, pk);
        lap = PerfClock::now();
    }

    // the title's depth of field composite, left out with the setting off, else drawn as a lens blur in its place
    if (no_dof) return CountedSkip(s, "depth of field off");
    if (dof && app::Get().smooth_depth_of_field && !hud_replay_ && SmoothDepthOfField(s)) return;

    // the render pass, the pipeline, texture views and samplers, viewport and scissor, blend factor and stencil
    // reference; nothing after this ends the pass before the draw
    prog_scope.skipped = false;
    if (prog_scope.pp) prog_scope.lap = PerfClock::now();
    EnsureRendering();
    prog_scope.Rec(0);
    if (pso != drawn_.pso) {
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
        drawn_.pso = pso;
    }
    SetDynamic(k);
    SetTextureViewsAndSamplers(s, a, stages, b);
    SetViewportScissor(s, size);
    SetBlendFactorStencilRef(s);

    // geometry, counted while the title runs a visibility test; a shading's shells between go first, uncounted
    bool bound = sh.shading && DrawBetweenShells(s, &a, sh.shading, b);
    prog_scope.Rec(1);
    uint32_t query = BeginCountedDraw(s);
    prog_scope.counted = query != kNoQuery;
    prog_scope.Rec(2);
    if (bound) {
        IssueGeometry(a);
    } else {
        shell_upload_ = zps && zps->depth_alpha > 0;
        DrawGeometry(a);
        shell_upload_ = false;
    }
    prog_scope.Rec(3);
    EndCountedDraw(query);
    prog_scope.Rec(4);
    const Geometry own_geom = geom_;  // the draw's own (the shells beyond it don't bind theirs, as of now)
    if (sh.shading) DrawBeyondShells(s, &a, sh.shading, b);  // uncounted too, before the draw's depth pass
    if (hud_.bars && bound_rt_) {  // the sides a frame wide HUD draw no longer covers, black (kHudInPlaceBars)
        // over the draw's own edge by a console pixel: its outermost texels blend with what lies under, a hairline
        // where the frame's edge hid it
        const float W = float(bound_rt_->w), sc = W / float(size.w), inset = std::ceil(hud_.scale * sc);
        const int32_t l = int32_t(std::ceil(hud_.shift * sc + inset));
        const int32_t r = int32_t(std::floor(hud_.shift * sc + W * hud_.scale - inset));
        const uint32_t H = bound_rt_->h;
        VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        ca.clearValue.color.float32[3] = 1;
        VkClearRect cr[2];
        uint32_t n = 0;
        if (l > 0) cr[n++] = {{{0, 0}, {uint32_t(l), H}}, 0, 1};
        if (r < int32_t(W)) cr[n++] = {{{r, 0}, {uint32_t(int32_t(W) - r), H}}, 0, 1};
        if (n) vkCmdClearAttachments(cmd_, 1, &ca, n, cr);
    }
    if (zpso) {
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, zpso);
        drawn_.pso = zpso;
        SetDynamic(zk_kept);
        if (moving_depth) PushRaw(bm);
        IssueGeometry(a);
        if (moving_depth) PushRaw(b);  // drawn_.b held the color pass's
    }
    // what a kept draw is drawn again with: a light frame's fur at its pictures' rate (shown_other)
    const auto shown = [&](PsoKey& kk, VkPipeline& p, VkPipeline& zp) {
        kk = k;
        p = pso;
        zp = zpso;
        if (!shown_other) return;
        PsoKey o = k;
        o.wmask = (k.wmask & ~kCoarseBits) | shown_coarse;
        VkPipeline op = EnsurePipeline(o, ex, sh);
        if (!op) return;
        if (zpso) {
            PsoKey z = zk_kept;
            z.wmask = shown_coarse;
            VkPipeline ozp = EnsurePipeline(z, ex, zsh_kept);
            if (!ozp) return;
            zp = ozp;
        }
        kk = o;
        p = op;
    };
    // a HUD draw g_hud_split placed is kept too: the draws after it in its state are placed in FastDraw, an element
    // placed elsewhere ending the run with its viewport (SetViewportScissor). Text was a draw a letter the whole way,
    // the frame's and each picture's HUD drawn again: a kill feed and a scrolling message 214 a frame (capture 220604).
    // Not one with bars (cleared after it) nor for the frame's drawing again, whose kept draws aren't placed.
    // XBE_HUD_KEEP=0: placed draws go the whole way, to compare against
    static const bool keep_hud = [] {
        const char* e = diag::Env("XBE_HUD_KEEP");
        return !(e && *e == '0');
    }();
    if ((!sh.shading || g_program_shading[sh.shading - 1].plain) && !zpso && &s != &sprite_ &&
        (!hud || (keep_hud && !hud_.bars))) {
        KeepDraw(a, sh, stages, pso, b, size);
        kept_.moving = moving_color;
        kept_.k = k;
        kept_.extra = ex;
        kept_.surface = k.blend && k.zen && !k.zwrite;
        kept_.solid = !flat;
        kept_.hud = hud;
        kept_.jitter = jitter_;
        // for the frame's drawing again (ReuseDraw): a draw kept (a plain shading's too: per-pixel lighting, the
        // bloodbath's soldiers), its geometry bound as DrawGeometry left it
        if (!replay_ && !hud_replay_ && !bound && !cap_ && DrawnAgain() && !hud && !moving_color) {
            KeptOne& one = kept_draws_.emplace_back();
            one.serial = pass_serial_;
            one.flat = flat;
            one.kept = kept_;  // kept_ as the frame drew it, for its FastDraws
            VkPipeline unused;
            shown(one.k, one.kept.pso, unused);
            one.sh = sh;
            one.g = geom_;
        }
    } else if (&s != &sprite_ && !hud && !replay_ && !hud_replay_ && !cap_ && DrawnAgain() && FurReuse() &&
               !moving_color && !moving_depth) {
        // drawn again whole (ReuseDraw), its shells and depth pass with it
        KeptOne& one = kept_draws_.emplace_back();
        one.serial = pass_serial_;
        one.flat = flat;
        VkPipeline kept_pso;
        shown(one.k, kept_pso, one.zpso);
        FillKept(one.kept, a, sh, stages, kept_pso, b, size);
        one.kept.k = one.k;
        one.zk = zk_kept;
        one.kept.jitter = jitter_;
        one.sh = sh;
        one.g = own_geom;
        one.whole = true;
    }
    prog_scope.Rec(5);
    g_perf.d_record += PerfLap(lap);
}

void VulkanBackend::KeepDraw(const Assembled& a, const DrawShaders& sh, const DrawTextures& stages, VkPipeline pso,
                             const Bindings& b, GuestExtent size) {
    FillKept(kept_, a, sh, stages, pso, b, size);
    kept_.ok = true;
}

void VulkanBackend::FillKept(KeptDraw& k, const Assembled& a, const DrawShaders& sh, const DrawTextures& stages,
                             VkPipeline pso, const Bindings& b, GuestExtent size) {
    k.reads = sh.reads;
    k.quad = sh.quad;
    k.stages = stages;
    k.pso = pso;
    k.b = b;
    k.filled = filled_;  // this draw's, SetTextureViewsAndSamplers the last before
    k.size = size;
    k.rt = bound_rt_;
    k.ds = bound_ds_;
    k.ms = bound_ms_;
    k.regs = a.regs;
    k.decode = a.decode;
    k.topology = a.topology;
    k.strip = a.strip;
    k.pretransformed = a.pretransformed;
    k.elements = a.elements;
    k.plain = !sh.shading;
    k.choice = sh;
    k.ps_code = sh.ps_code;
}

// a draw whose state is the kept draw's but for its vertices and constants: false, nothing recorded, when anything it
// would draw with differs after all, and the whole way decides. Shading programs (fur) are never kept, their constants
// follow the frame. Its targets, textures and depth copy are the kept draw's: in one state nothing but another
// command (Changed) changes them, a guest texture is checked for writes once a frame anyway, and a kept draw was no
// depth copy
// XBE_KEPT_CONSTANTS=0: a draw in the kept draw's state whose registers changed goes the whole way, as before
static bool KeptConstantsOn() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_KEPT_CONSTANTS");
        return !(e && *e == '0');
    }();
    return on;
}

// XBE_RUN_CONSTANTS=0: draws differing in their registers alone each drawn on their own, as before
static bool RunConstantsOn() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_RUN_CONSTANTS");
        return !(e && *e == '0');
    }();
    return on;
}

// the bindings a SPIR-V module's resources take (OpDecorate Binding)
static std::vector<uint32_t> SpirvBindings(const Spirv& m) {
    std::vector<uint32_t> out;
    for (size_t i = 5; i < m.size();) {
        const uint32_t op = m[i] & 0xFFFF, n = m[i] >> 16;
        if (!n) break;
        if (op == 71 && n >= 4 && m[i + 2] == 33) out.push_back(m[i + 3]);  // OpDecorate id Binding n
        i += n;
    }
    return out;
}

// The kept draw's constants run pipeline, made the first time: the vertex shader made again of the kept draw's
// choice (s and a are in its state), its reads of c from the run's registers (RunConstantsGlsl), the pixel shader
// and the rest of the pipeline the kept draw's
const VulkanBackend::RunPso* VulkanBackend::EnsureRunPso(const State& s, const Assembled& a) {
    auto [it, made] = run_psos_.try_emplace(kept_.pso);
    RunPso& r = it->second;
    if (!made) return r.pso ? &r : nullptr;
    if (!kept_.ps_code || !kept_.choice.prog) return nullptr;
    auto pit = shader_src_.find(kept_.choice.pkey ^ kPixelKeySalt);
    if (pit == shader_src_.end()) return nullptr;
    const auto t = std::chrono::steady_clock::now();
    const std::string vs = VertexGlsl(MakeVertexEntry(s, a, kept_.choice), DrawProgram(s, kept_.choice));
    if (SourceHash(vs, "main", "vs_5_0") != kept_.choice.vh) return nullptr;  // not the kept draw's shader after all
    const ConstReads reads = ReadsOf(vs);
    for (size_t i = 0; i < kConstRegs; i++)
        if (reads[i]) r.regs.push_back(uint16_t(i));
    if (r.regs.empty() || r.regs.size() == kConstRegs) return nullptr;  // none to vary, or c indexed
    const std::string run = RunConstantsGlsl(vs, r.regs, kBindRunRegs - kBindTex, kBindRunDraws - kBindTex);  // CompileSpirv's shift
    if (run.empty()) return nullptr;
    uint64_t h;
    const Spirv* code = Compile(run, "main", "vs_5_0", h);
    if (!code) return nullptr;
    // the run's buffers where FlushRun pushes them, b0 and b1 where they are for every shader
    for (uint32_t b : SpirvBindings(*code)) {
        if (b != kBindCb && b != kBindCb + 1 && b != kBindRunRegs && b != kBindRunDraws) {
            LOG_FIRST(4, "vulkan: constants run shader with binding %u, not drawn as runs", b);
            return nullptr;
        }
    }
    r.ps_reads = pit->second.reads;
    r.pso = CreateDrawPipeline(KeyOfPipeline(kept_.k), kept_.extra, *code, *kept_.ps_code, nullptr);
    if (diag::Perf())
        LOGR("vulkan: constants run pipeline for vertex shader %016llX, %zu registers, %.1f ms%s",
             (unsigned long long)kept_.choice.vh, r.regs.size(), SinceMs(t), r.pso ? "" : ", failed");
    return r.pso ? &r : nullptr;
}

// a draw in the kept draw's state whose registers differ joins a constants run (FastDraw's JoinRun) instead of having
// them bound: a list or strip in a run, 3D or 2D without points or patches, of a vertex program reading c only by
// number, whose pixel shader reads the same registers as bound. The smoke a sonic grenade leaves (APD_FLOATSPRITE_
// DRAWN_LAST, 2F4A85DC: 4 vertices, a draw's place and size in three registers) was some 500 draws a frame, each its
// own run with its registers pushed: 13 ms of the render thread's draws and frame generation's 9 drawing them again
bool VulkanBackend::RunConstants(const State& s, const Assembled& a) {
    if (!RunConstantsOn() || a.topology == Topology::Points || a.topology == Topology::Patches || !Mergeable(a) ||
        (s.simple[kMCountEnable >> 2] && !replay_))
        return false;
    const RunPso* r = EnsureRunPso(s, a);
    if (!r || !r->ps_reads.Same(s.vsc.data(), last_vsc_.data())) return false;
    run_pick_ = r;
    return true;
}

// The constants for a draw in the kept draw's state (FastDraw, ReuseRun): the kept draw's, still in the ring, when the
// registers its program reads hold the same; else, its state being the kept draw's in all but those, its registers
// uploaded and bound in their place (kept_.b), so it keeps the kept draw's pipeline and textures. The zombies' death
// puffs (2F4A85DC) are 4 vertices a draw, each with its position in a register: some 740 a frame, each set up the whole
// way, took the render thread 3 ms and Zombie Fest below 60. The draw constants (cb[1]) come of the state alone, so
// stay. Not for a shading program, whose registers pick its passes. While the effects still look for the frame's first
// screen space draw and its view, which the registers decide (TrackPost), only a draw that is 3D as the kept one was
// (FastDraw's gate: kept_.solid), the view taken from it as the whole way would; a, the draw's assembly, null when
// unknown (ReuseRun), which then goes the whole way
bool VulkanBackend::KeptConstants(const State& s, const Assembled* a) {
    fast_why_ = ProgramPerf::kRing;
    if (!last_vc_ok_ || !last_dc_ok_ || kept_.b.cb[0].buffer != last_vc_.buf || kept_.b.cb[0].offset != last_vc_.off ||
        kept_.b.cb[1].buffer != last_dc_.buf || kept_.b.cb[1].offset != last_dc_.off)
        return false;
    if (CurrentFrame().used > kUploadSize - kUploadReserve) return false;
    if (kept_.reads.Same(s.vsc.data(), last_vsc_.data())) {
        fast_why_ = ProgramPerf::kFast;
        return true;
    }
    fast_why_ = ProgramPerf::kReads;
    if (!kept_.plain || !KeptConstantsOn()) return false;
    if (PostWanted() && !post_done_) {
        if (!a || !kept_.solid || ScreenSpaceDraw(s, *a)) return false;
        TrackPost(s, false, false);  // the draw before's state: no copy for FSR's reactive mask can fall due here
    }
    // its registers with it into a constants run; the bound ones stay as they are (last_vsc_)
    if (a && RunConstants(s, *a)) {
        g_perf.own_constants++;
        g_perf.run_constants++;
        fast_why_ = ProgramPerf::kConsts;
        return true;
    }
    last_vc_ = Upload(sizeof(s.vsc.v));
    simd::Copy(last_vc_.cpu, s.vsc.data(), sizeof(s.vsc.v));
    last_vsc_ = s.vsc.v;
    kept_.b.cb[0] = {last_vc_.buf, last_vc_.off, sizeof(s.vsc.v)};
    g_perf.own_constants++;
    fast_why_ = ProgramPerf::kConsts;
    return true;
}

bool VulkanBackend::FastDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                             bool patches) {
    Assembled& a = asm_;
    if (!AssembleDraw(s, prim, start, count, indices, a, patches)) {
        CountedSkip(s, "assemble");
        return true;
    }
    auto lap = PerfClock::now();
    // the inputs the shaders and pipeline were made for
    fast_why_ = ProgramPerf::kInputs;
    if (a.regs != kept_.regs || a.decode != kept_.decode || a.topology != kept_.topology || a.strip != kept_.strip ||
        a.pretransformed != kept_.pretransformed)
        return false;
    for (int r = 0; r < 16; r++) {
        if (!(a.regs >> r & 1)) continue;
        const VertexElement &x = a.elements[size_t(r)], &y = kept_.elements[size_t(r)];
        if (x.format != y.format || x.buffer != y.buffer || x.offset != y.offset) return false;
    }
    if (!StridesMatch(a, kept_.k, kept_.extra)) return false;
    bool quad = count <= kQuadVertices && !s.rs[kRsZEnable] && a.topology != Topology::Points;
    if (quad != kept_.quad) return false;
    fast_why_ = ProgramPerf::kTargets;
    if (bound_rt_ != kept_.rt || bound_ds_ != kept_.ds || bound_ms_ != kept_.ms || (!bound_rt_ && !bound_ds_))
        return false;
    // placed as the whole way would place it (its element's box grown with it), the place in its viewport: a HUD draw
    // like an unplaced kept one, or the other way round, or one with bars, goes the whole way (which places it again,
    // its box the same)
    fast_why_ = ProgramPerf::kGated;
    hud_.host_x = OutputScale().x, hud_.host_y = OutputScale().y;
    const bool hud = bound_rt_ && hud_.Place(s, a, start, count, indices, PosW(s), bound_rt_->gw, bound_rt_->gh,
                                             guest_w_, guest_h_, replay_ || hud_replay_);
    if (hud != kept_.hud || hud_.bars || hud_.hide) {
        hud_.Reset();
        return false;
    }
    run_pick_ = nullptr;
    if (!KeptConstants(s, &a)) return false;
    // a constants run open in this state takes a draw with the bound registers too, its own copy of them
    const RunPso* consts = std::exchange(run_pick_, nullptr);
    if (!consts && run_.draws && run_.consts && fast_why_ == ProgramPerf::kFast && RunConstantsOn()) {
        auto it = run_psos_.find(kept_.pso);
        if (it != run_psos_.end() && &it->second == run_.consts) consts = run_.consts;
    }
    const DrawTextures& stages = kept_.stages;
    g_perf.d_setup += PerfLap(lap);

    EnsureRendering();
    if (kept_.pso != drawn_.pso) {
        FlushRun();
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, kept_.pso);
        drawn_.pso = kept_.pso;
    }
    SetDynamic(kept_.k);
    Bindings b = kept_.b;
    SetTextureViewsAndSamplers(s, a, stages, b, &kept_.filled);
    jitter_ = kept_.jitter;
    SetViewportScissor(s, kept_.size);
    SetBlendFactorStencilRef(s);
    // in the state the draws before it set: its geometry joins theirs, drawn with them later (a ground drawn a quad at
    // a time is thousands of these)
    if (consts) {
        JoinRun(a, consts, &s);
    } else if (!(s.simple[kMCountEnable >> 2] && !replay_) && Mergeable(a)) {
        JoinRun(a);
    } else {
        FlushRun();
        uint32_t query = BeginCountedDraw(s);
        DrawGeometry(a);
        EndCountedDraw(query);
    }
    g_perf.d_record += PerfLap(lap);
    return true;
}

// a guest rect scaled to the target and clamped to it, empty ones left out
void PushScaledRect(const Target& t, int x0, int y0, int x1, int y1, std::vector<VkClearRect>& rs) {
    float sc = float(t.w) / t.gw, scy = float(t.h) / t.gh;
    int32_t l = std::clamp<int32_t>(int32_t(x0 * sc), 0, int32_t(t.w));
    int32_t tp = std::clamp<int32_t>(int32_t(y0 * scy), 0, int32_t(t.h));
    int32_t r = std::clamp<int32_t>(int32_t(x1 * sc), 0, int32_t(t.w));
    int32_t b = std::clamp<int32_t>(int32_t(y1 * scy), 0, int32_t(t.h));
    if (r > l && b > tp) rs.push_back({{{l, tp}, {uint32_t(r - l), uint32_t(b - tp)}}, 0, 1});
}

// rs: the rects buffer, reused across targets
void VulkanBackend::ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<VkClearRect>& rs) {
    if (EyeSharedTarget(t)) return;  // as the left eye's pass left it
    if (EyeNoting()) {
        eye_reads_n_ = 0;
        EyeNote(t.depth ? nullptr : &t, t.depth ? &t : nullptr);
    }
    writes_++;
    rs.clear();
    if (c.count && c.rects) {
        for (uint32_t i = 0; i < c.count; i++) {
            int32_t r[4];
            std::memcpy(r, c.rects + size_t(i) * sizeof(r), sizeof(r));
            PushScaledRect(t, r[0], r[1], r[2], r[3], rs);
        }
    } else {
        const auto& v = s.viewport;
        PushScaledRect(t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h), rs);
    }
    // pixels the CPU wrote before this clear go in first, a later upload would paint over the clear
    if (!t.depth && !hud_replay_ && LatchCpuWrite(t)) UploadTarget(t, s.rt);
    // a multisampled target clears its samples, as a draw would
    if (t.ms) {
        SpreadSamples(t);
        t.ms_ahead = true;
    }
    t.drawn = true;
    VkClearAttachment ca{};
    if (t.depth) {
        ca.aspectMask = ((c.flags & kClearZ) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                        ((c.flags & kClearStencil) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca.clearValue.depthStencil = {std::clamp(c.z, 0.0f, 1.0f), c.stencil & 0xFF};
    } else {
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        Color(c.color, ca.clearValue.color.float32);
    }
    if (rs.empty() || !ca.aspectMask) return;
    // a pass of its own on the image; the draw's targets begin theirs again after
    Image* im = t.ms ? t.ms.get() : t.res.get();
    Attach saved = desired_;
    SetTargets(t.depth ? nullptr : im, t.depth ? im : nullptr);
    EnsureRendering();
    vkCmdClearAttachments(cmd_, 1, &ca, uint32_t(rs.size()), rs.data());
    desired_ = saved;
}

void VulkanBackend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color,
                          float z, uint32_t stencil) {
    FlushRun();
    PerfScope perf_clear{g_perf.clear};
    if (cap_) {
        CapStep(s.rt);
        fprintf(cap_, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f stencil %02X\n", cap_i_++, s.rt.data,
                s.zs.data, flags, color, z, stencil & 0xFF);
    }
    // HudNative: a clear after the HUD's first draw recorded (HudRecordClear); one the HUD drawn again leaves out
    if (!hud_replay_ && hud_copies_ && HudNativeWanted()) HudRecordClear(s, flags);
    if (hud_replay_ && hud_skip_ && HudSkipsClear(s, flags)) return;
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    // the motion pass's depth kept this picture, then cleared: what is drawn after is not the world's (KeepMotionDepth)
    // Unless it clears the frame's color with it, the whole of it: the picture starts over, the depth kept before it
    // (and the occlusion worked out by it) were a pass's that's gone. The multiplayer menu draws a lone 3D quad, 2D
    // reading the frame into a small target (which kept the depth), then clears the frame and draws the menu's whole
    // scene: blocked, every motion draw tested equal against the quad's cleared depth and none passed
    if ((flags & kClearZ) && motion_z_ && s.zs.data == motion_zs_.data &&
        motion_[pic_slot_ % kMaxGen].taken == presents_ + 1) {
        const auto& v = s.viewport;
        const bool whole = rt && (flags & kClearTarget) && s.rt.data == motion_rs_.data && !(count && rects) &&
                           v.x == 0 && v.y == 0 && v.w >= rt->gw && v.h >= rt->gh;
        if (whole) {
            motion_[pic_slot_ % kMaxGen].taken = 0;
            motion_late_ = motion_blocked_ = false;
            occlusion_done_ = world_done_ = false;
            if (cap_) fprintf(cap_, "     note the frame cleared whole: motion depth taken again\n");
        } else {
            motion_blocked_ = true;
        }
    }
    // MotionInDraw: the frame's color cleared whole, the picture starts over: its velocity is cleared at its next draw
    if (rt && (flags & kClearTarget) && vel_target_ && rt->data == vel_target_ && !(count && rects)) {
        const auto& v = s.viewport;
        if (v.x == 0 && v.y == 0 && v.w >= rt->gw && v.h >= rt->gh) vel_fresh_ = false;
    }
    std::vector<VkClearRect> rs;
    ClearArgs c{.count = count, .rects = rects, .flags = flags, .color = color, .z = z, .stencil = stencil};
    for (Target* t : {rt, ds}) {
        if (t) ClearTarget(*t, s, c, rs);
    }
}

// one Blit per rect: for formats that differ
void VulkanBackend::CopyByDraw(const Target& src_t, Image& src, Target& dst_t, const CopyList& l) {
    writes_++;
    WriteRes(dst_t, false);
    Transition(src, kRead);
    SetTargets(dst_t.res.get(), nullptr);
    float src_scale = float(src_t.w) / src_t.gw, src_scale_y = float(src_t.h) / src_t.gh;
    float dst_scale = float(dst_t.w) / dst_t.gw, dst_scale_y = float(dst_t.h) / dst_t.gh;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        float whole_w = float(std::min(src_t.gw, dst_t.gw));
        float whole_h = float(std::min(src_t.gh, dst_t.gh));
        DrawnRect r{.x0 = 0, .y0 = 0, .x1 = whole_w, .y1 = whole_h};
        if (listed) r = ReadDrawnRect(l.src_rects, l.dst_points, i);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        float vx = r.dx * dst_scale;
        float vy = r.dy * dst_scale_y;
        float vw = (r.x1 - r.x0) * dst_scale;
        float vh = (r.y1 - r.y0) * dst_scale_y;
        int32_t right = std::min(int32_t(vx + vw), int32_t(dst_t.w));
        int32_t bottom = std::min(int32_t(vy + vh), int32_t(dst_t.h));
        if (right <= std::max(int32_t(vx), 0) || bottom <= std::max(int32_t(vy), 0)) continue;
        SetViewport(vx, vy, vw, vh);
        SetScissor(int32_t(vx), int32_t(vy), right, bottom);
        float uv[4] = {r.x0 / src_t.gw, r.y0 / src_t.gh, (r.x1 - r.x0) / src_t.gw, (r.y1 - r.y0) / src_t.gh};
        uint32_t taps =
            uint32_t(std::ceil(std::max({src_scale / dst_scale, src_scale_y / dst_scale_y, 1.0f}) - kTapsSlack));
        Blit(src.Sampled(), uv, {.alpha = true, .taps = taps, .rtv = dst_t.fmt});
    }
    dst_t.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

// one image copy per rect, clamped to both targets
void VulkanBackend::CopyByRegion(const Target& src_t, Image& src, Target& dst_t, const CopyList& l) {
    writes_++;
    WriteRes(dst_t, false);
    Transition(src, kSrc);
    Transition(*dst_t.res, kDst);
    Barrier();
    float dst_scale = float(dst_t.w) / dst_t.gw, dst_scale_y = float(dst_t.h) / dst_t.gh;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t left = 0;
        uint32_t top = 0;
        uint32_t right = std::min(src_t.w, dst_t.w);
        uint32_t bottom = std::min(src_t.h, dst_t.h);
        uint32_t dx = 0;
        uint32_t dy = 0;
        if (listed) {
            GuestRect r = ReadGuestRect(l.src_rects, i);
            left = ScaleUnsigned(r.left, dst_scale);
            top = ScaleUnsigned(r.top, dst_scale_y);
            right = std::min(ScaleUnsigned(r.right, dst_scale), src_t.w);
            bottom = std::min(ScaleUnsigned(r.bottom, dst_scale_y), src_t.h);
            dx = left;
            dy = top;
            if (l.dst_points) {
                GuestPoint p = ReadGuestPoint(l.dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale);
                dy = ScaleUnsigned(p.y, dst_scale_y);
            }
        }
        if (right <= left || bottom <= top || dx >= dst_t.w || dy >= dst_t.h) continue;
        right = std::min(right, left + dst_t.w - dx);
        bottom = std::min(bottom, top + dst_t.h - dy);
        VkImageCopy r{};
        r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.srcOffset = {int32_t(left), int32_t(top), 0};
        r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.dstOffset = {int32_t(dx), int32_t(dy), 0};
        r.extent = {right - left, bottom - top, 1};
        vkCmdCopyImage(cmd_, src.image, kSrc, dst_t.res->image, kDst, 1, &r);
    }
    dst_t.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

void VulkanBackend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects,
                         uint32_t dst_points) {
    FlushRun();
    PerfScope perf_copy{g_perf.copy};
    if (hud_copies_) HudLost("a surface copy after the copy");
    hud_unsafe_ = true;
    Target* src_t = FindTarget(src, false);
    if (cap_) {
        const char* from = "memory";
        if (src_t) from = src_t->drawn ? "target" : "idle target";
        fprintf(cap_, "%04u copy %08X %s to %08X\n", cap_i_++, src.data, from, dst.data);
    }
    // pixels the CPU made: the copy happens in memory, textures and targets pick it up from there
    if (!src_t || !src_t->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            LOG_FIRST(8, "vulkan: CopyRects %08X to %08X skipped", src.data, dst.data);
        } else if (Target* dst_t = FindTarget(dst, false)) {
            UploadTarget(*dst_t, dst);
        }
        return;
    }
    ResolveSamples(*src_t);
    Target* dst_t = EnsureTarget(dst, false);
    if (!dst_t || src_t == dst_t) return;
    EyeNote(dst_t, nullptr, true);
    CopyList l{.count = count, .src_rects = src_rects, .dst_points = dst_points};
    if (src_t->fmt != dst_t->fmt) {
        // formats differ: drawn across
        CopyByDraw(*src_t, *src_t->res, *dst_t, l);
        return;
    }
    CopyByRegion(*src_t, *src_t->res, *dst_t, l);
    if (cap_) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_copy_%08X", cap_i_, dst_t->data);
        CapSave(*dst_t, name);
    }
}

// the swap chain and the surface gone, Android's window having none while the app is in the background
void VulkanBackend::DropSurface() {
    Flush();
    vkDeviceWaitIdle(dev_);
    held_.clear();
    bb_.clear();
    for (VkSemaphore s : present_sem_) vkDestroySemaphore(dev_, s, nullptr);
    present_sem_.clear();
    WatchSwap(VK_NULL_HANDLE);
    if (swap_) vkDestroySwapchainKHR(dev_, swap_, nullptr);
    swap_ = VK_NULL_HANDLE;
    vkDestroySurfaceKHR(inst_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
    LOGI("vulkan: the window's surface went, the app is in the background");
}

// a picture's commands, drawn into swap chain image bi
void VulkanBackend::SubmitPicture(uint32_t bi, VkSemaphore acquired) {
#ifdef _WIN32
    if (sr_) {
        sr_turn_ = int(bi);
        Submit(false);
        return;
    }
#endif
    if (xr::Active()) {  // no acquire or present semaphore: the XR image is waited for on the host
        Submit(false, VK_NULL_HANDLE, VK_NULL_HANDLE);
        return;
    }
    Submit(false, acquired, present_sem_[bi]);
}

// a new swap chain when the window's size, vsync or the surface changed; none while minimised
void VulkanBackend::ResizeSwap() {
    if (xr::Active()) {  // the XR screen's size is the headset's, not the window's
#ifdef __ANDROID__
        // the app going to the background waits for the window's surface to be let go of: there is none
        if (app::SurfacePaused()) app::SurfaceReleased();
#endif
        return;
    }
#ifndef _WIN32
    // Android: none while the app is in the background, a new surface once the window has one again
    if (app::SurfacePaused()) {
        if (surface_) DropSurface();
        app::SurfaceReleased();
        minimised_ = true;
        return;
    }
    if (!surface_) {
        VkBool32 present = VK_FALSE;
        if (!app::VulkanSurface(inst_, &surface_) ||
            (vkGetPhysicalDeviceSurfaceSupportKHR(phys_, qfam_, surface_, &present), !present)) {
            if (surface_) vkDestroySurfaceKHR(inst_, surface_, nullptr);
            surface_ = VK_NULL_HANDLE;
            minimised_ = true;
            return;
        }
        LOGI("vulkan: a new surface for the window");
        swap_stale_ = true;
    }
#endif
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys_, surface_, &caps) != VK_SUCCESS) return;
    VkExtent2D ext = caps.currentExtent.width == UINT32_MAX ? WindowExtent() : caps.currentExtent;
    minimised_ = !ext.width || !ext.height;
    if (minimised_) return;
    bool vsync = app::Vsync(app::Get());
    uint32_t gen = std::clamp<uint32_t>(app::Get().frame_generation, 1, kMaxGen);
    const std::string& stereo_key = app::Get().stereo_output;
    if (HaveChain() && !swap_stale_ && ext.width == bb_w_ && ext.height == bb_h_ && vsync == swap_vsync_ && gen == swap_gen_ &&
        (!vsync || app::Get().vsync_mailbox == swap_mailbox_) &&
        app::Get().hdr == swap_hdr_want_ && stereo_key == swap_stereo_)
        return;
    if (!swap_stale_) {
        swap_why_ = !HaveChain()                                           ? "no swap chain"
                    : ext.width != bb_w_ || ext.height != bb_h_ ? "window size"
                    : app::Get().hdr != swap_hdr_want_          ? "HDR setting"
                    : stereo_key != swap_stereo_                ? "stereoscopic 3D setting"
                                                                : "vsync or frame generation";
    }
    if (HaveChain()) ShowHeld();  // the old swap chain's pictures still held
    Flush();
    vkDeviceWaitIdle(dev_);
    if (!CreateSwapChain()) LOG_FIRST(4, "vulkan: the swap chain could not be made again");
}

void VulkanBackend::FinishCapture(const Surface& front) {
    CapStep(Surface{});
    if (Target* f = FindTarget(front, false)) CapSave(*f, "final");
    for (auto& t : cap_tex_) {
        char name[32];
        snprintf(name, sizeof(name), "tex_%08X", t.data);
        CapSave({.res = t.res.get(), .view = t.view, .w = t.w, .h = t.h}, name);
    }
    fclose(cap_);
    cap_ = nullptr;
    cap_tex_.clear();
    LOGI("vulkan: frame captured to %s", cap_dir_.string().c_str());
}

void VulkanBackend::StartCapture() {
    std::time_t now = std::time(nullptr);
    std::tm tm = *std::localtime(&now);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02d%02d%02d_%u", tm.tm_hour, tm.tm_min, tm.tm_sec, cap_seq_);
    std::error_code ec;
    cap_dir_ = std::filesystem::weakly_canonical(app::StateDir() / diag::CaptureDir() / stamp, ec);
    // two presses in one second: the second gets its own folder
    for (int n = 2; std::filesystem::exists(cap_dir_, ec); n++)
        cap_dir_ = std::filesystem::weakly_canonical(
            app::StateDir() / diag::CaptureDir() / (std::string(stamp) + "-" + std::to_string(n)), ec);
    std::filesystem::create_directories(cap_dir_, ec);
    cap_ = OpenFile(cap_dir_ / "frame.txt", "w");
    cap_i_ = cap_rt_ = 0;
    cap_seen_.clear();
    cap_sh_.clear();
    cap_vsc_ = {};
    std::memset(cap_pc_, 0, sizeof(cap_pc_));
}

// ramp_ holds the red, green and blue ramps, 256 entries each
constexpr int kRampRed = 0;
constexpr int kRampGreen = 256;
constexpr int kRampBlue = 512;

// the entry's field, uploaded when its version moved on; null for the dummy when it has none yet
VkImageView VulkanBackend::FieldView(uint32_t shading) {
    ShadingField (*read)() = g_program_shading[shading - 1].field;
    return FieldImageView(fields_[read], read());
}

VkImageView VulkanBackend::FieldImageView(FieldImage& fi, const ShadingField& f) {
    if ((!f.data && !f.unorm) || !f.w || !f.h) return VK_NULL_HANDLE;
    const VkFormat fmt = f.unorm ? VK_FORMAT_R8_UNORM : VK_FORMAT_R32_SFLOAT;
    const uint32_t texel = f.unorm ? 1 : 4, levels = std::clamp(f.levels, 1u, 16u);
    if (!fi.im || fi.im->w != f.w || fi.im->h != f.h || fi.im->format != fmt || fi.levels != levels) {
        if (fi.im) Retire(fi.im);
        fi.im = NewImage({.fmt = fmt, .w = f.w, .h = f.h, .levels = levels});
        fi.version = f.version - 1;
        fi.levels = levels;
        if (!fi.im) return VK_NULL_HANDLE;
    }
    if (fi.version != f.version) {
        fi.version = f.version;
        // each level at a 16 byte offset of its own in one upload
        uint64_t bytes = 0;
        for (uint32_t l = 0; l < levels; l++)
            bytes += (uint64_t(std::max(f.w >> l, 1u)) * std::max(f.h >> l, 1u) * texel + 15) & ~uint64_t(15);
        Alloc a = Upload(bytes, 16);
        const uint8_t* src = f.unorm ? f.unorm : reinterpret_cast<const uint8_t*>(f.data);
        VkBufferImageCopy r[16] = {};
        uint64_t at = 0;
        for (uint32_t l = 0; l < levels; l++) {
            const uint32_t lw = std::max(f.w >> l, 1u), lh = std::max(f.h >> l, 1u);
            const size_t size = size_t(lw) * lh * texel;
            simd::Copy(a.cpu + at, src, size);
            src += size;
            r[l].bufferOffset = a.off + at;
            r[l].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            r[l].imageExtent = {lw, lh, 1};
            at += (size + 15) & ~size_t(15);
        }
        Transition(*fi.im, kDst);
        vkCmdCopyBufferToImage(cmd_, a.buf, fi.im->image, kDst, levels, r);
        Transition(*fi.im, kRead);
    }
    return fi.im->view;
}

void VulkanBackend::UploadGammaRamp() {
    constexpr uint32_t kRampBytes = 256 * 4;  // one BGRA texel per ramp entry
    ramp_dirty_ = false;
    Alloc a = Upload(kRampBytes, 16);
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        uint8_t* p = a.cpu + i * 4;
        p[0] = uint8_t(float(ramp_[kRampBlue + i]) * fade_ + 0.5f);
        p[1] = uint8_t(float(ramp_[kRampGreen + i]) * fade_ + 0.5f);
        p[2] = uint8_t(float(ramp_[kRampRed + i]) * fade_ + 0.5f);
        p[3] = 255;
        identity &= ramp_[kRampRed + i] == i && ramp_[kRampGreen + i] == i && ramp_[kRampBlue + i] == i;
    }
    identity &= fade_ >= 1.0f;
    gamma_ = !identity;
    Transition(*lut_, kDst);
    VkBufferImageCopy r{};
    r.bufferOffset = a.off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {256, 1, 1};
    vkCmdCopyBufferToImage(cmd_, a.buf, lut_->image, kDst, 1, &r);
    Transition(*lut_, kRead);
}

// false when there is no image to draw this frame into (minimised, or the swap chain is out of date)
bool VulkanBackend::AcquireImage(uint32_t& bi, VkSemaphore acquired) {
    if (!HaveChain() || minimised_) return false;
    if (xr::Active()) {  // the frame's screen image, waited for on the host (the acquire semaphore is unused)
        if (!xr::BeginFrame() || !xr::AcquireImage(bi)) return false;
        const uint32_t di = xr::DepthImageIndex();
        for (int eye = 0; eye < 2; eye++) {
            if (bi < xr_color_[eye].size()) xr_color_[eye][bi]->layout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (di < xr_depth_[eye].size()) xr_depth_[eye][di]->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
        return true;
    }
#ifdef _WIN32
    if (sr_) {  // in turn: there are enough that the next is past its Present, waited for when the display is behind
        bi = sr_next_++ % uint32_t(bb_.size());
        // one still held for its time (CarryHeld keeps pictures over from the frame before, several when frames come
        // close together) is shown first, with those before it: a swap chain wouldn't have given it out
        while (std::any_of(held_.begin(), held_.end(), [&](const Held& h) { return h.bi == bi; })) {
            TracePlan(held_.front(), true);
            QueuePresent(held_.front().bi);
            held_.pop_front();
            pics_drawn_++;
            CountShown(1);
        }
        sr_->WaitFree(bi);
        bb_[bi]->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        return true;
    }
#endif
    VkResult r = vkAcquireNextImageKHR(dev_, swap_, UINT64_MAX, acquired, VK_NULL_HANDLE, &bi);
    if (r == VK_SUBOPTIMAL_KHR) {
        if (!kSuboptimalRotated) {
            swap_stale_ = true;
            swap_why_ = "suboptimal at acquire";
        }
    } else if (r != VK_SUCCESS) {
        swap_stale_ = true;
        swap_why_ = r == VK_ERROR_OUT_OF_DATE_KHR ? "out of date at acquire" : "acquire failed";
        if (r != VK_ERROR_OUT_OF_DATE_KHR) LOG_FIRST(8, "vulkan: acquiring a swap chain image failed (%d)", int(r));
        return false;
    }
    bb_[bi]->layout = VK_IMAGE_LAYOUT_UNDEFINED;  // its last picture is not read
    return true;
}

// the picture's size in the window as DrawFrame places it: 16:9 when the console reports a widescreen display, else
// 4:3, or the shape a patched title draws, as large as fits
VkExtent2D VulkanBackend::PictureExtent() const {
    const float aspect = app::FrameAspect();
    const float vw = std::min(float(view_w_), float(view_h_) * aspect);
    return {std::max(1u, uint32_t(std::round(vw))), std::max(1u, uint32_t(std::round(vw / aspect)))};
}

VkExtent2D VulkanBackend::UpscaleExtent() const {
    const VkExtent2D pic = PictureExtent();
    // borderless at a resolution: that resolution's size (app::ResolutionShare, in pixels), the picture then
    // stretched to the window; else on a Retina screen its points
    const float density = app::PixelDensity();
    const float share = app::ResolutionShare();
    float k = share < 1.0f ? share : 1.0f / (density < 1.5f ? 1.0f : density);
    // VR theater mode: no more than the headset can show of the screen, seated (no margin to lean in): the upscaler,
    // frame generation and the composed pictures all scale with it, and the picture's pixels past what covers the
    // screen in the headset are lost
    if (xr::Active()) {
        const app::Settings& set = app::Get();
        const float shown = xr::ScreenPixelsAcross(float(set.vr_screen_width) / 100.0f, float(set.vr_distance) / 100.0f);
        constexpr float kMargin = 1.0f;
        // in steps of 64 pixels: the frustum moves a little with the eyes, and each size is an upscaler made again
        const float cap = std::floor(shown * kMargin / 64.0f) * 64.0f;
        if (shown > 0 && cap >= 256.0f && float(pic.width) > cap) k = std::min(k, cap / float(pic.width));
    }
    if (k == 1.0f) return pic;
    return {std::max(1u, uint32_t(std::lround(float(pic.width) * k))),
            std::max(1u, uint32_t(std::lround(float(pic.height) * k)))};
}

// the overlay, once a frame: each of the frame's pictures draws it (DrawUi)
void VulkanBackend::BuildUi() {
    std::lock_guard lock(app::UiLock());
    // VR: the menu goes on its panel while it is up (the presenter's path only: it is what copies the panel in)
    panel_on_ = xr::Active() && xr_presenter_.started && xr::PanelReady() && xr::PanelWanted() && PanelImagesReady();
    xr::SetPanelOn(panel_on_);
    if (panel_on_) {
        // a little nearer than the screen, about 85 degrees across
        const float screen = float(app::Get().vr_distance) / 100.0f;
        const float distance = std::clamp(screen * 0.75f, 0.8f, 2.2f);
        xr::SetPanelSize(distance, distance * 1.8f);
    } else {
        panel_latest_.store(-1);
    }
    app::UiNewFrame();
    // the window's size is known now. Glyphs a size needs for the first time go up from the first DrawUi, which waits
    // for the queue to go idle
    app::UiFontResize();
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (app::Welcoming()) app::DrawWelcome();
    else if (app::kGame.ui) app::kGame.ui(fps_);
    touch::Draw();
    ImGui::Render();
}

void VulkanBackend::DrawUi() {
    if (panel_on_ && !panel_pass_) return;  // the menu is on its panel, not on the screen's pictures
    std::lock_guard lock(app::UiLock());
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd_);
    ForgetDrawCmd();
}

bool VulkanBackend::PanelImagesReady() {
    if (panel_img_[0] && panel_img_[0]->format == ui_fmt_) return true;
    for (ImageRef& im : panel_img_) {
        if (im) Retire(std::exchange(im, nullptr));
        im = NewImage({.fmt = ui_fmt_, .w = xr::kPanelWidth, .h = xr::kPanelHeight,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT});
        if (!im) {
            LOG_FIRST(2, "openxr: the menu panel's images could not be made: the menu stays on the screen");
            for (ImageRef& other : panel_img_) other = nullptr;
            return false;
        }
    }
    panel_latest_.store(-1);
    return true;
}

// the overlay drawn into the next of the panel's images, in the command buffer being recorded
void VulkanBackend::RecordPanel() {
    panel_pending_ = -1;
    if (app::Get().vr_room) BuildRoom();
    if (!panel_on_) return;
    const int busy = panel_busy_.load(), latest = panel_latest_.load();
    int pick = -1;
    for (int k = 0; k < 3 && pick < 0; k++)
        if (k != busy && k != latest) pick = k;
    if (pick < 0) return;
    static constexpr VkClearColorValue kClear{{0, 0, 0, 0}};  // premultiplied: what the overlay leaves is see-through
    Image& im = *panel_img_[pick];
    BeginClearedRendering(im, kClear);
    panel_pass_ = true;
    DrawUi();
    panel_pass_ = false;
    Transition(im, kSrc);  // the presenter copies from it as it is
    panel_pending_ = pick;
}

// once the commands holding the panel are submitted: the presenter may take it, after the timeline value it waits for
void VulkanBackend::PublishPanel() {
    PublishRoom();
    if (panel_pending_ < 0) return;
    panel_ready_.store(fence_value_);
    panel_latest_.store(panel_pending_);
    panel_pending_ = -1;
}

// the presenter: the latest panel image, held (panel_busy_) until it is done with it; -1 when there is none
int VulkanBackend::TakePanel(uint64_t& ready) {
    int idx = panel_latest_.load();
    while (idx >= 0) {
        panel_busy_.store(idx);
        const int again = panel_latest_.load();  // the frame thread picks by what it reads here and above
        if (again == idx) break;
        idx = again;
    }
    if (idx < 0) {
        panel_busy_.store(-1);
        return -1;
    }
    ready = panel_ready_.load();
    return idx;
}

// the presenter's commands: the panel image into the quad layer's, in the layout the runtime takes it back in
void VulkanBackend::XrCopyPanel(VkCommandBuffer cmd, int image, uint32_t quad_image) {
    const VkImage dst = static_cast<VkImage>(xr::PanelImage(quad_image));
    if (!dst || image < 0 || !panel_img_[image]) return;
    const Image& src = *panel_img_[image];
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = kDst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    VkImageCopy r{};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {xr::kPanelWidth, xr::kPanelHeight, 1};
    vkCmdCopyImage(cmd, src.image, kSrc, dst, kDst, 1, &r);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = kDst;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;  // as the runtime hands it over and takes it back
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

// the controller's ray: its tiny image all one light grey, premultiplied (the same in every channel)
void VulkanBackend::XrClearRay(VkCommandBuffer cmd, uint32_t ray_image) {
    const VkImage dst = static_cast<VkImage>(xr::RayImage(ray_image));
    if (!dst) return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = kDst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    const VkClearColorValue grey{{0.85f, 0.85f, 0.85f, 0.85f}};
    vkCmdClearColorImage(cmd, dst, kDst, &grey, 1, &b.subresourceRange);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = kDst;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

// the handle's picture: the CPU's pixels put in the stream (two updates of a staging buffer), copied into its image
void VulkanBackend::XrFillHandle(VkCommandBuffer cmd) {
    const VkImage dst = static_cast<VkImage>(xr::HandleImage());
    uint32_t bytes = 0;
    const uint8_t* px = dst ? xr::HandleFill(bytes) : nullptr;
    if (!px || !bytes || bytes % 8 || bytes / 2 > 65536) return;
    if (!handle_buf_ || handle_buf_->size < bytes)
        handle_buf_ = NewBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    if (!handle_buf_) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0,
                         nullptr);
    vkCmdUpdateBuffer(cmd, handle_buf_->buf, 0, bytes / 2, px);
    vkCmdUpdateBuffer(cmd, handle_buf_->buf, bytes / 2, bytes / 2, px + bytes / 2);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = kDst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {xr::HandleWidth(), xr::HandleHeight(), 1};
    vkCmdCopyBufferToImage(cmd, handle_buf_->buf, dst, kDst, 1, &c);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = kDst;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

template <class Draw>
void VulkanBackend::RecordShot(uint32_t w, uint32_t h, const Draw& draw) {
    if (shot_buffer_ || !screenshot::Take()) return;
    shot_image_ = NewImage({.fmt = kBgra, .w = w, .h = h,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT});
    shot_buffer_ = NewBuffer(uint64_t(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    if (!shot_image_ || !shot_buffer_) {
        shot_buffer_ = nullptr;
        screenshot::Fail();
        return;
    }
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    BeginClearedRendering(*shot_image_, kBlack);
    SetViewport(0, 0, float(w), float(h));
    SetScissor(0, 0, int32_t(w), int32_t(h));
    draw();
    Transition(*shot_image_, kSrc);
    Barrier();
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd_, shot_image_->image, kSrc, shot_buffer_->buf, 1, &r);
    HostBarrier();
    shot_w_ = w;
    shot_h_ = h;
    shot_frame_ = frame_;
}

void VulkanBackend::ReadShot() {
    if (!shot_buffer_ || frame_ < shot_frame_ + kFrames) return;
    vkQueueWaitIdle(queue_);  // once a screenshot: nothing of its frame is left on the GPU
    vmaInvalidateAllocation(vma_, shot_buffer_->alloc, 0, VK_WHOLE_SIZE);
    const size_t bytes = size_t(shot_w_) * shot_h_ * 4;
    screenshot::Save({shot_buffer_->map, shot_buffer_->map + bytes}, shot_w_, shot_h_, size_t(shot_w_) * 4, true);
    shot_buffer_ = nullptr;
    shot_image_ = nullptr;
}

// a picture of the frame, readable (null: none), into screen (a swap chain image, or an eye's), the overlay over it; fsr false draws
// it without FSR's upscaling and sharpening whatever the settings (the menu's blurred picture)
void VulkanBackend::DrawFrame(Image* picture, Image& screen, VkImageLayout after, bool fsr, Image* mask, bool eye) {
    const app::Settings& set = app::Get();
    // DLSS's picture, already at the output's size: RCAS alone over it, at its own sharpness. Its alpha isn't the fur
    // mark (DLSS doesn't carry it through): the mark is read from the picture DLSS made it from, when that is still
    // this Present's, else fur is sharpened as the rest
    bool upscaled = false;
    Image* mark = nullptr;
    for (size_t i = 0; picture && i < dlss_out_.size(); i++) {
        if (dlss_out_[i].get() != picture) continue;
        upscaled = true;
        mark = dlss_src_[i];
    }
    for (size_t i = 0; picture && i < dlss_out_right_.size(); i++) {
        if (dlss_out_right_[i].get() != picture) continue;
        upscaled = true;
        mark = dlss_src_right_[i];
    }
    // a picture frame generation made between two of the upscaler's: sharpened as they are (at Retina sizes brought to
    // the screen as they are, UpscaleExtent), so the pictures shown in turn don't alternate soft and sharp
    for (size_t i = 0; picture && upscale_ && i < fg_outs_.size(); i++)
        if (fg_outs_[i].get() == picture || fg_mixs_[i].get() == picture) upscaled = true;
    fsr = fsr && (upscaled ? set.dlss_sharpness > 0 : set.fsr);
    // RCAS's strength: none over SGSR 1's upscale, which takes the setting itself as its edge sharpness (below)
    float sharpness = float(upscaled ? set.dlss_sharpness : set.fsr_sharpness) / 100.0f;
    const float fur_share = upscaled && !mark ? 1.0f : float(set.fur_sharpness) / 100.0f;
    // 16:9 when the console reports a widescreen display, else 4:3, or the shape a patched title draws
    float aspect = app::FrameAspect();
    // an eye's picture is the display's half: side by side the half is squeezed across, over and under down, and the
    // display's own stretch brings it back to the frame's shape (the *_full outputs already sit at that shape)
    if (eye) {
        aspect *= (stereo::EyeShareX(stereo_out_) / stereo::OverlayShareX(stereo_out_)) *
                  (stereo::OverlayShareY(stereo_out_) / stereo::EyeShareY(stereo_out_));
    }
    float w = float(view_w_);
    float h = float(view_h_);
    float vw = std::min(w, h * aspect);
    float vh = vw / aspect;
    uint32_t out_w = std::max(1u, uint32_t(std::round(vw)));
    uint32_t out_h = std::max(1u, uint32_t(std::round(vh)));

    // the display calibration's test pattern instead of the picture
    const uint32_t calib = g_calibrate.load(std::memory_order_relaxed);
    if (calib) picture = nullptr;
    VkImageView final_src = picture ? picture->Sampled() : VK_NULL_HANDLE;
    // an upscaler's picture smaller than the screen (UpscaleExtent's, at Retina sizes): sharpened at its own size, then
    // brought to the screen by the blit. EASU and RCAS over the screen's pixels cost each picture's present two passes
    // over 5.7 Mpx at 3024x1898, more on an M3 than drawing without an upscaler (present command buffers carry no GPU
    // timestamps: no perf line showed them)
    const bool sharpen_small = picture && fsr && upscaled && (picture->w < out_w || picture->h < out_h);

    if (picture && fsr && !sharpen_small) {
        if (picture->w < out_w || picture->h < out_h) {
            if (!fsr_easu_ || fsr_easu_->w != out_w || fsr_easu_->h != out_h) {
                if (fsr_easu_) Retire(std::move(fsr_easu_));
                fsr_easu_ = NewImage({.fmt = kBgra, .w = out_w, .h = out_h,
                                      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
            }
            if (fsr_easu_) {
                // Snapdragon's SGSR 1 in EASU's place (the upscaler setting "sgsr1"): the input's texel size and size
                const bool sgsr = set.upscaler == "sgsr1";
                float con[20] = {
                    float(picture->w) / float(out_w),
                    float(picture->h) / float(out_h),
                    0.5f * float(picture->w) / float(out_w) - 0.5f,
                    0.5f * float(picture->h) / float(out_h) - 0.5f,

                    1.0f / float(picture->w),
                    1.0f / float(picture->h),
                    1.0f / float(picture->w),
                    -1.0f / float(picture->h),

                    -1.0f / float(picture->w),
                    2.0f / float(picture->h),
                    1.0f / float(picture->w),
                    2.0f / float(picture->h),

                    0.0f,
                    4.0f / float(picture->h),
                    float(out_w),
                    float(out_h),

                    float(set.fur_sharpness) / 100.0f, 0.0f, 0.0f, 0.0f
                };
                const VkImageView src_views[3] = {picture->Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE};
                if (sgsr) {
                    con[0] = 1.0f / float(picture->w);
                    con[1] = 1.0f / float(picture->h);
                    con[2] = float(picture->w);
                    con[3] = float(picture->h);
                    // the sharpness setting, in the shader as its edge sharpness (80 % is Qualcomm's 2.0); RCAS leaves it
                    con[17] = 8.0f / 255.0f;
                    con[18] = float(set.fsr_sharpness) / 100.0f;
                    con[19] = 1.0f;
                }
                Pass(kFsrGlsl, sgsr ? "sgsr" : "easu", kBgra, *fsr_easu_, out_w, out_h, src_views, con, -1, 20);
                Transition(*fsr_easu_, kRead);
                final_src = fsr_easu_->view;
                if (sgsr) sharpness = 0.0f;
            }
        }
    }

    Image& bb = swap_hdr_ ? *hdr_frame_ : screen;
    const VkFormat out_fmt = swap_hdr_ ? kBgra : swap_fmt_;
    // the gamma setting: SDR shows the picture as a display of that gamma would, against 2.2; HDR decodes with it
    const float gamma = float(set.gamma) / 100.0f;
    const float power = swap_hdr_ ? 1.0f : gamma / 2.2f;
    const float level = float(set.brightness) / 100.0f;
    const uint32_t cvd = g_cvd_sim.load(std::memory_order_relaxed);
    // RCAS's constants: the texel of the image it reads, at the size it draws
    auto rcas_params = [&](float* p, uint32_t tw, uint32_t th) {
        const float q[12] = {1.0f / float(tw), 1.0f / float(th), sharpness, gamma_ ? 1.0f : 0.0f,
                             fur_share, power, level, swap_hdr_ ? 0.0f : float(cvd),
                             mark ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
        std::copy_n(q, 12, p);
    };
    bool sharpened = false;  // fsr_rcas_ holds the picture as RCAS leaves it for the screen (gamma, level and all)
    if (sharpen_small && final_src) {
        if (!fsr_rcas_ || fsr_rcas_->w != picture->w || fsr_rcas_->h != picture->h) {
            if (fsr_rcas_) Retire(std::move(fsr_rcas_));
            fsr_rcas_ = NewImage({.fmt = kBgra, .w = picture->w, .h = picture->h,
                                  .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        }
        if (fsr_rcas_) {
            float p[12];
            rcas_params(p, picture->w, picture->h);
            if (mark) Transition(*mark, kRead);
            const VkImageView src_views[3] = {final_src, lut_->view, mark ? mark->Sampled() : VK_NULL_HANDLE};
            Pass(kFsrGlsl, "rcas", kBgra, *fsr_rcas_, picture->w, picture->h, src_views, p, -1, 12);
            Transition(*fsr_rcas_, kRead);
            final_src = fsr_rcas_->view;
            sharpened = true;
        }
    }
    // the CRT filter over the finished picture, at the output's pixels (gpu/crt_glsl.h). The picture it reads is as the
    // screen would show it but for the gamma and brightness settings, which the blit after it still applies: RCAS, which
    // would sharpen the scanlines, stays out of that blit (fsr false) unless it already ran above
    if (final_src && !calib && set.crt) {
        const uint32_t gw = std::max(out_w / 4, 1u), gh = std::max(out_h / 4, 1u);
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        auto fit = [&](ImageRef& im, uint32_t iw, uint32_t ih) {
            if (im && im->w == iw && im->h == ih) return true;
            if (im) Retire(std::move(im));
            im = NewImage({.fmt = kBgra, .w = iw, .h = ih, .usage = usage});
            return bool(im);
        };
        if (fit(crt_glow_, gw, gh) && fit(crt_out_, out_w, out_h)) {
            const float size[8] = {float(out_w), float(out_h), 0, 0, 0, 0, 0, 0};
            const VkImageView src_views[3] = {final_src, VK_NULL_HANDLE, VK_NULL_HANDLE};
            const bool glow = set.crt_glow > 0;
            if (glow) {
                Pass(kCrtGlsl, "glow", kBgra, *crt_glow_, gw, gh, src_views, size, -1, 8);
                Transition(*crt_glow_, kRead);
            }
            // the console's 480 lines; the source's columns 640 across, at the output's size
            const float c[12] = {float(out_w), float(out_h), float(set.crt_scanlines) / 100.0f, float(set.crt_mask) / 100.0f,
                                 glow ? 0.6f * float(set.crt_glow) / 100.0f : 0.0f, 480.0f,
                                 float(set.crt_curvature) / 50.0f, float(out_w) / 640.0f, 0, 0, 0, 0};
            const VkImageView views[3] = {final_src, glow ? crt_glow_->view : VK_NULL_HANDLE, VK_NULL_HANDLE};
            Pass(kCrtGlsl, "crt", kBgra, *crt_out_, out_w, out_h, views, c, -1, 12);
            Transition(*crt_out_, kRead);
            final_src = crt_out_->view;
            fsr = false;
        }
    }
    if (final_src && !shot_wait_) {
        RecordShot(out_w, out_h, [&] {
            float uv[4] = {0, 0, 1, 1};
            const float shown = gamma / 2.2f;  // as SDR shows it, on an HDR display too
            if (sharpened) {
                Blit(final_src, uv, {.rtv = kBgra});
            } else if (fsr) {
                float p[12];
                rcas_params(p, out_w, out_h);
                p[5] = shown;
                p[7] = 0.0f;  // no simulated colour vision deficiency
                if (mark) Transition(*mark, kRead);
                Alloc cb = Upload(kPassCbBytes);
                std::memcpy(cb.cpu, p, sizeof(p));
                DrawFullScreen(EnsurePassPipeline(kFsrGlsl, "rcas", kBgra, -1), cb,
                               {final_src, lut_->view, mark ? mark->Sampled() : VK_NULL_HANDLE, VK_NULL_HANDLE});
            } else {
                Blit(final_src, uv, {.gamma = gamma_, .power = shown, .level = level, .rtv = kBgra});
            }
        });
    }
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}}, kNone{{0, 0, 0, 0}};
    BeginClearedRendering(bb, kBlack);

    if (calib) {
        const float p[8] = {w, h, float(calib), power, level};
        SetViewport(0, 0, w, h);
        SetScissor(0, 0, int32_t(view_w_), int32_t(view_h_));
        Alloc cb = Upload(kPassCbBytes);
        std::memcpy(cb.cpu, p, sizeof(p));
        DrawFullScreen(EnsurePassPipeline(kCalibGlsl, "ps", out_fmt, -1), cb, {});
    }

    // the welcome screen, before the title has drawn a picture: its backdrop over the whole window
    if (!final_src && !calib && app::Welcoming()) {
        static const auto since = std::chrono::steady_clock::now();
        const float p[8] = {std::chrono::duration<float>(std::chrono::steady_clock::now() - since).count(), w / std::max(h, 1.0f),
                            std::clamp(g_welcome_fade.load(std::memory_order_relaxed), 0.0f, 1.0f)};
        SetViewport(0, 0, w, h);
        SetScissor(0, 0, int32_t(view_w_), int32_t(view_h_));
        Alloc cb = Upload(kPassCbBytes);
        std::memcpy(cb.cpu, p, sizeof(p));
        DrawFullScreen(EnsurePassPipeline(kWelcomeGlsl, "ps", out_fmt, -1), cb, {});
    }

    // a colour vision deficiency simulated over the finished picture, the settings menu left out (g_cvd_sim): in the
    // HDR encode when the display takes HDR, else as the picture is put on screen (RCAS's or the blit's)
    if (final_src) {
        SetViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
        SetScissor(0, 0, int32_t(view_w_), int32_t(view_h_));
        if (sharpened) {
            float uv[4] = {0, 0, 1, 1};
            Blit(final_src, uv, {.rtv = out_fmt});
        } else if (fsr) {
            float p[12];
            rcas_params(p, out_w, out_h);
            if (mark) Transition(*mark, kRead);
            Alloc cb = Upload(kPassCbBytes);
            std::memcpy(cb.cpu, p, sizeof(p));
            DrawFullScreen(EnsurePassPipeline(kFsrGlsl, "rcas", out_fmt, -1), cb,
                           {final_src, lut_->view, mark ? mark->Sampled() : VK_NULL_HANDLE, VK_NULL_HANDLE});
        } else {
            float uv[4] = {0, 0, 1, 1};
            Blit(final_src, uv,
                 {.gamma = gamma_, .power = power, .level = level, .rtv = out_fmt, .cvd = swap_hdr_ ? 0u : cvd});
        }
    }

    if (!swap_hdr_) {
        DrawUi();
        Transition(bb, after);
        return;
    }
    // HDR: the overlay on its own, so that its white stays at paper white over the highlights
    bool ui = false;
    {
        std::lock_guard lock(app::UiLock());
        const ImDrawData* d = ImGui::GetDrawData();
        ui = d && d->TotalVtxCount > 0;
    }
    if (ui) {
        BeginClearedRendering(*hdr_ui_, kNone);
        DrawUi();
        Transition(*hdr_ui_, kRead);
    }
    // the picture into the HDR10 image: white at the paper white setting, highlights over the 3D as far as the peak
    SendHdrMetadata();
    const bool expand = mask && HdrExpand() && !calib;
    const float paper = float(app::HdrPaperWhite());
    Transition(bb, kRead);
    if (expand) Transition(*mask, kRead);
    Image& out = screen;
    BeginClearedRendering(out, kBlack);  // every pixel drawn: nothing to load
    SetFullViewport(view_w_, view_h_);
    Alloc cb = Upload(kPassCbBytes);
    // PQ: the signal's 1.0 is 10000 nits. scRGB: 1.0 is the system's SDR white, the paper white setting scaling it from
    // its 200 nits default (the sign says which)
    const float p[16] = {swap_scrgb_ ? -paper / 200.0f : paper / 10000.0f, gamma, std::max(float(app::HdrPeak()) / paper, 1.0f),
                         1.0f - 0.5f * float(set.hdr_highlights) / 100.0f,
                         (w - vw) / 2, (h - vh) / 2, 1.0f / vw, 1.0f / vh,
                         expand ? 1.0f : 0.0f, ui ? 1.0f : 0.0f, float(presents_ % 1024), float(calib ? 0 : cvd),
                         float(calib), float(app::HdrPeak()) / paper, w, h};
    std::memcpy(cb.cpu, p, sizeof(p));
    DrawFullScreen(EnsurePassPipeline(kHdrGlsl, "encode", swap_fmt_, -1), cb,
                   {bb.view, expand ? mask->view : VK_NULL_HANDLE, ui ? hdr_ui_->view : VK_NULL_HANDLE,
                    VK_NULL_HANDLE});
    Transition(out, after);
}

// a picture of the frame onto swap chain image bi: as it is, or in stereoscopic 3D both eyes' (right null: the left's
// for both, what has no 3D), each with the overlay over it, put together as the display takes them
bool VulkanBackend::RenderEyePictures(Image* left, Image* right, bool fsr, Image* mask, Image* right_mask) {
    // in VR the eye picture is the frame's own rendered size (render_percent and all), not the output's: the screen
    // only shows that picture, and composing it at 1920x1080 was a fixed cost lowering the render scale never touched
    const bool vr = xr::Active() && left;
    const uint32_t ew = vr ? left->w : view_w_;
    const uint32_t eh = vr ? left->h : view_h_;
    for (ImageRef& im : eye_pics_) {
        if (im && im->w == ew && im->h == eh && im->format == swap_fmt_) continue;
        if (im) Retire(std::exchange(im, nullptr));
        im = NewImage({.fmt = swap_fmt_, .w = ew, .h = eh,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!im) return false;
    }
    const uint32_t vw = view_w_, vh = view_h_;
    if (vr) {
        xr::SetEyeSize(ew, eh);
        view_w_ = ew;
        view_h_ = eh;
    }
    if (right) DumpPair(left, right, "src");
    DrawFrame(left, *eye_pics_[0], kRead, fsr, mask, true);
    if (right) DrawFrame(right, *eye_pics_[1], kRead, fsr, right_mask, true);
    if (right) DumpPair(eye_pics_[0].get(), eye_pics_[1].get(), "eye");
    view_w_ = vw;
    view_h_ = vh;
    return true;
}

void VulkanBackend::ShowPicture(Image* left, Image* right, uint32_t bi, bool fsr, Image* mask, Image* right_mask) {
    Image& bb = *bb_[bi];
    if (!StereoOn()) return DrawFrame(left, bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, fsr, mask);
    if (!RenderEyePictures(left, right, fsr, mask, right_mask))
        return DrawFrame(left, bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, fsr, mask);
    if (stereo_out_ == stereo::Output::kAnaglyph) {  // both eyes over the whole image, as red and cyan
        static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
        static constexpr float kAll[4] = {0, 0, 1, 1};
        BeginClearedRendering(bb, kBlack);
        SetViewport(0, 0, float(bb.w), float(bb.h));
        SetScissor(0, 0, int32_t(bb.w), int32_t(bb.h));
        const stereo::AnaglyphTuning tuning = stereo::Anaglyph();
        MixEyes(bb, eye_pics_[0]->view, eye_pics_[right ? 1 : 0]->view, kAll, kAll, 0, tuning.red, tuning.green, tuning.blue,
                 tuning.crosstalk, int(tuning.mode), stereo::g_anaglyph_test.load(std::memory_order_relaxed), tuning.brightness);
        Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        return;
    }
    if (stereo_out_ == stereo::Output::kWiggle) {  // one eye over the whole image, the other with the next picture
        static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
        static constexpr float kAll[4] = {0, 0, 1, 1};
        static uint32_t shown = 0;
        const bool second = (shown++ & 1) != 0;
        BeginClearedRendering(bb, kBlack);
        SetViewport(0, 0, float(bb.w), float(bb.h));
        SetScissor(0, 0, int32_t(bb.w), int32_t(bb.h));
        Blit(eye_pics_[second && right ? 1 : 0]->view, kAll, {.rtv = bb.format});
        Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        return;
    }
    // the eyes side by side into the swap chain image, or on Linux into the weaver's picture of both
    Image* out = &bb;
#if defined(__linux__) && !defined(__ANDROID__)
    if (srw_) {
        if (!srw_in_ || srw_in_->w != 2 * view_w_ || srw_in_->h != view_h_) {
            if (srw_in_) Retire(std::exchange(srw_in_, nullptr));
            srw_in_ = NewImage({.fmt = VK_FORMAT_R8G8B8A8_UNORM, .w = 2 * view_w_, .h = view_h_,
                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        }
        if (srw_in_) out = srw_in_.get();
    }
#endif
    const bool over = stereo_out_ == stereo::Output::kOverUnder || stereo_out_ == stereo::Output::kOverUnderFull;
    const float w = float(out->w) * (over ? 1.0f : 0.5f), h = float(out->h) * (over ? 0.5f : 1.0f);
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    BeginClearedRendering(*out, kBlack);
    for (int eye = 0; eye < 2; eye++) {
        const float x = over ? 0.0f : w * float(eye), y = over ? h * float(eye) : 0.0f;
        SetViewport(x, y, w, h);
        SetScissor(int32_t(x), int32_t(y), int32_t(x + w), int32_t(y + h));
        // a half of the picture's size: the linear filter's one tap is the mean of the two pixels it covers
        const float uv[4] = {0, 0, 1, 1};
        Blit(eye_pics_[eye && right ? 1 : 0]->view, uv, {.rtv = out->format});
    }
#if defined(__linux__) && !defined(__ANDROID__)
    if (out != &bb) return WeaveSr(*out, bb, bi);
#endif
#ifdef _WIN32
    if (sr_) {  // to the weaver's device, not a swap chain's
        Transition(bb, VK_IMAGE_LAYOUT_GENERAL);
        return;
    }
#endif
    Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

// VR theater mode: each eye's picture on the virtual screen, projected with the eye's pose and frustum, into its layer
// of the projection layer's color and depth images. The runtime reprojects/motion smooths the screen.
void VulkanBackend::ShowProjection(Image* left, Image* right, uint32_t bi, bool fsr, Image* mask, Image* right_mask) {
    if (!RenderEyePictures(left, right, fsr, mask, right_mask)) return;
    xr::EyeView views[2];
    if (!xr::EyeViews(views, 2)) return;
    const uint32_t di = xr::DepthImageIndex();
    for (int eye = 0; eye < 2; eye++) {
        if (bi >= xr_color_[eye].size()) continue;
        Image* depth = di < xr_depth_[eye].size() ? xr_depth_[eye][di].get() : nullptr;
        DrawScreen(*xr_color_[eye][bi], depth, eye_pics_[eye && right ? 1 : 0].get(), views[eye]);
        ReleaseLayout(*xr_color_[eye][bi]);
    }
}

// a side by side picture (FSR 3's, the current or the one between): the left eye reads the left half, the right the right
void VulkanBackend::ShowProjectionSbs(Image& sbs, uint32_t bi) {
    xr::EyeView views[2];
    if (!xr::EyeViews(views, 2)) return;
    const uint32_t di = xr::DepthImageIndex();
    for (int eye = 0; eye < 2; eye++) {
        if (bi >= xr_color_[eye].size()) continue;
        Image* depth = di < xr_depth_[eye].size() ? xr_depth_[eye][di].get() : nullptr;
        DrawScreen(*xr_color_[eye][bi], depth, &sbs, views[eye], eye ? 0.5f : 0.0f, eye ? 1.0f : 0.5f);
        ReleaseLayout(*xr_color_[eye][bi]);
    }
}

// where the eye is in the room: in the room the seat's setting (cm: right, up, towards the screen) moves the viewer
// about the armchair, the room and screen staying put
// where the head is in the armchair, metres towards the room's rear wall from the room's centre (the armchair stands at
// tools/graphics/room_layout.py's Armchair_18, 0.2 m behind where it first stood, with the head 0.05 behind its centre)
static constexpr float kArmchairHead = 0.2f;
static const float* XrSeatedEye(const xr::EyeView& view, float* store) {
    const app::Settings& set = app::Get();
    if (!set.vr_room) return view.position;
    store[0] = view.position[0] + float(set.vr_seat_x) * 0.01f;
    store[1] = view.position[1] + float(set.vr_seat_base_y + set.vr_seat_y) * 0.01f;
    store[2] = view.position[2] - float(set.vr_seat_z) * 0.01f + kArmchairHead;
    return store;
}

// the theater screen's constants (kXrScreenGlsl's b1) for an eye: the screen as set (distance, width, curve, corner
// radius), its height the picture's shape, the eye's pose and frustum folded into one matrix, depth as a perspective
// projection's (what the runtime reads the depth image as, with nearZ and farZ)
static void XrScreenConstants(float* cb, const xr::EyeView& view, float aspect, float u0, float u1, bool srgb) {
    const app::Settings& set = app::Get();
    float eye_store[3];
    float dist = float(set.vr_distance) / 100.0f, width = float(set.vr_screen_width) / 100.0f;
    // in the room the screen stays inside its walls, which the light was baked for at 3 m and 3.2 m across
    if (set.vr_room) dist = std::min(dist, 3.4f), width = std::min(width, 5.2f);
    const float curve = float(set.vr_curvature) / 100.0f;
    const float hw = width * 0.5f, hh = width / aspect * 0.5f;
    // a curve of 1 is a cylinder round the viewer (its radius the distance); less opens it out, 0 flat
    const float radius = curve > 0.0f ? dist / curve : 0.0f;
    const float corner = std::min(float(set.vr_corner_radius) / 100.0f * (hh * 2.0f), std::min(hw, hh));
    const float qx = view.orientation[0], qy = view.orientation[1], qz = view.orientation[2], qw = view.orientation[3];
    const float* eye = XrSeatedEye(view, eye_store);
    // the eye's pose: local to world is R, p; world to view is R^T (world - p), R^T's rows R's columns
    const float r[3][3] = {
        {1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw), 2 * (qx * qz + qy * qw)},
        {2 * (qx * qy + qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw)},
        {2 * (qx * qz - qy * qw), 2 * (qy * qz + qx * qw), 1 - 2 * (qx * qx + qy * qy)}};
    float v[3][4];  // view = v * (point, 1)
    for (int a = 0; a < 3; a++) {
        for (int b = 0; b < 3; b++) v[a][b] = r[b][a];
        v[a][3] = -(v[a][0] * eye[0] + v[a][1] * eye[1] + v[a][2] * eye[2]);
    }
    const float tl = std::tan(view.angleLeft), tr = std::tan(view.angleRight);
    const float tu = std::tan(view.angleUp), td = std::tan(view.angleDown);
    const float near_plane = xr::kNear, far_plane = xr::kFar;  // not near and far: windows.h has macros of those names
    const float ax = 2.0f / (tr - tl), cx = (tr + tl) / (tr - tl);
    const float ay = 2.0f / (tu - td), cy = (tu + td) / (tu - td);
    const float za = far_plane / (near_plane - far_plane), zb = far_plane * near_plane / (near_plane - far_plane);
    for (int c = 0; c < 4; c++) {
        cb[0 + c] = ax * v[0][c] + cx * v[2][c];  // x
        cb[4 + c] = ay * v[1][c] + cy * v[2][c];  // y
        cb[8 + c] = za * v[2][c] + (c == 3 ? zb : 0.0f);  // z
        cb[12 + c] = -v[2][c];                    // w: the distance along the view
    }
    cb[16] = hw, cb[17] = hh, cb[18] = radius, cb[19] = dist;
    cb[20] = u0, cb[21] = u1, cb[22] = corner, cb[23] = corner > 0.0f ? 1.0f : 0.0f;
    cb[24] = srgb ? 1.0f : 0.0f, cb[25] = cb[26] = cb[27] = 0.0f;
}
// the room's constants (kXrRoomGlsl's b1): the screen's matrix, the lamp the highlights come from, the eye
static void XrRoomConstants(float* cb, const xr::EyeView& view, float aspect, bool srgb, const room::Scene& scene) {
    XrScreenConstants(cb, view, aspect, 0.0f, 1.0f, srgb);
    const room::Light none{};
    const room::Light& lamp = scene.lights.empty() ? none : scene.lights[0];
    cb[16] = lamp.pos[0], cb[17] = lamp.pos[1], cb[18] = lamp.pos[2], cb[19] = lamp.color[3];
    cb[20] = lamp.color[0], cb[21] = lamp.color[1], cb[22] = lamp.color[2], cb[23] = 0.0f;
    float eye_store[3];
    const float* eye = XrSeatedEye(view, eye_store);
    cb[24] = eye[0], cb[25] = eye[1], cb[26] = eye[2];
    cb[27] = srgb ? 1.0f : 0.0f;
}
constexpr uint32_t kXrScreenVertices = 64 * 6;  // kSegments of the shader, two triangles each

// the screen ahead, as set: eye's view of it into its layer of the projection layer's color and depth
void VulkanBackend::DrawScreen(Image& color, Image* depth, Image* picture, const xr::EyeView& view, float u0,
                               float u1) {
    if (!picture || !picture->view) return;
    if (app::Get().vr_room) BuildRoom();
    const float aspect = view_h_ ? float(view_w_) / float(view_h_) : 16.0f / 9.0f;
    float cb[28];
    XrScreenConstants(cb, view, aspect, u0, u1, IsSrgb(color.format));
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    if (depth) {
        SetTargets(&color, depth);
        bound_rt_ = bound_ds_ = nullptr;
        EndRendering();
        if (app::Get().vr_room && room_rate_on_ && color.base_layer < 2) rate_next_ = room_rate_[color.base_layer].get();
        clear_next_ = &kBlack;
        clear_depth_next_ = true;
        EnsureRendering();
        clear_next_ = nullptr;
        rate_next_ = nullptr;
    } else BeginClearedRendering(color, kBlack);
    SetFullViewport(color.w, color.h);
    Alloc a = Upload(kPassCbBytes);
    std::memcpy(a.cpu, cb, sizeof(cb));
    const std::array<VkImageView, 4> screen_views = {picture->Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    if (depth && app::Get().vr_room && room_mesh_pso_ && !room_scene_.groups.empty()) {
        // the screen's shape first, at depth 0: the room is drawn over where the screen is not, and its pixels behind
        // the screen are never shaded (the screen is drawn over the room, whatever is in front of it, as before)
        DrawFullScreen(EnsureXrScreenPipeline(color.format, depth->format, true), a, screen_views, VK_NULL_HANDLE,
                       kPassCbBytes, kXrScreenVertices);
        float rc[28];
        XrRoomConstants(rc, view, aspect, IsSrgb(color.format), room_scene_);
        Alloc ra = Upload(kPassCbBytes);
        std::memcpy(ra.cpu, rc, sizeof(rc));
        EnsureRendering();
        ForgetDrawCmd();
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, room_mesh_pso_);
        const VkDeviceSize no_offset = 0;
        vkCmdBindVertexBuffers(cmd_, 0, 1, &room_vb_->buf, &no_offset);
        vkCmdBindIndexBuffer(cmd_, room_ib_->buf, 0, VK_INDEX_TYPE_UINT32);
        const bool door = app::Get().vr_room_door;
        for (const room::Group& g : room_scene_.groups) {
            if (g.door && (g.door == 1) != door) continue;
            Bindings b;
            b.cb[0] = b.cb[1] = {ra.buf, ra.off, kPassCbBytes};
            for (int i = 0; i < 4; i++) {
                b.view[i] = i == 0 ? room_tex_[g.texture]->view : i == 1 ? picture->Sampled() : dummy_2d_->view;
                b.smp[i] = i == 0 ? room_smp_ : blit_[0];
            }
            Push(b);
            vkCmdDrawIndexed(cmd_, g.count, 1, g.first, 0, 0);
        }
    }
    VkPipeline pso = EnsureXrScreenPipeline(color.format, depth ? depth->format : VK_FORMAT_UNDEFINED);
    DrawFullScreen(pso, a, screen_views, VK_NULL_HANDLE, kPassCbBytes, kXrScreenVertices);
}

// VR: the composed pictures shown by the presenter thread, in the order the game made them, each on its own display
// frame. The runtime's pacing is this thread's now; the game's drawing goes on in the frame's.
void VulkanBackend::XrPresentLoop() {
    for (;;) {
        XrJob job;
        {
            std::unique_lock lock(xr_presenter_.lock);
            xr_presenter_.wake.wait(lock, [this] { return xr_presenter_.stop || !xr_presenter_.jobs.empty(); });
            if (xr_presenter_.stop) return;
            job = xr_presenter_.jobs.front();
            xr_presenter_.jobs.pop_front();
        }
        if (xr::Active()) XrPresent(job);
        if (job.slot < kXrSlots) XrReleaseSlot(job.slot);  // the made pictures are their slot's, which the picture after
    }
}

void VulkanBackend::XrPresent(XrJob& job) {
    using Clock = std::chrono::steady_clock;
    auto now = [] { return Clock::now(); };
    auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    // the last 2 s' phases, logged with the rate: a release build writes Report lines only, so the first-N diagnostics
    // (LOG_FIRST is an Info line) never showed
    static double ph[5] = {};  // wait, acquire, record, end, fence
    static uint32_t shown = 0;
    static auto window = Clock::now();
    const auto t0 = now();
    uint32_t bi = 0;
    // the frame the runtime paces: xrWaitFrame, the image's acquire (waiting for the compositor's), the views.
    // SteamVR submits to the app's own VkQueue from inside these calls (a core dump has vrclient.so in vkQueueSubmit
    // under xrWaitFrame), so every frame call is serialized with the frame thread's submissions: one VkQueue, one
    // thread at a time. Without that the driver crashed under the two at once
    bool began = false;
    {
        auto lock = XrQueueGuard();
        began = xr::BeginFrame();
    }
    if (!began) return;
    const auto after_wait = now();
    bool acquired = false;
    {
        auto lock = XrQueueGuard();
        acquired = xr::AcquireImage(bi);
    }
    if (!acquired) return;  // the frame ended with no image (shouldRender false, or none made free)
    const auto after_acquire = now();
    xr::EyeView views[2];
    if (!xr::EyeViews(views, 2)) {
        auto lock = XrQueueGuard();
        xr::EndFrame(bi);
        return;
    }
    const uint32_t di = xr::DepthImageIndex();
    for (int eye = 0; eye < 2; eye++) {
        if (bi < xr_color_[eye].size()) xr_color_[eye][bi]->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (di < xr_depth_[eye].size()) xr_depth_[eye][di]->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    // the menu's panel, when it is up: its latest picture, to copy into the quad layer's image
    int panel = -1;
    uint64_t panel_ready = 0;
    uint32_t panel_quad = 0;
    bool panel_taken = false, ray_taken = false;
    uint32_t ray_quad = 0;
    if (xr::PanelWanted() && xr::PanelReady() && (panel = TakePanel(panel_ready)) >= 0) {
        auto lock = XrQueueGuard();
        panel_taken = xr::AcquirePanel(panel_quad);
        if (!panel_taken) panel_busy_.store(-1);
        else ray_taken = xr::AcquireRay(ray_quad);
    }
    VkCommandBuffer cmd = xr_presenter_.cmd;
    // the frame before this one is done with the pool (its fence was waited on), and a one-time command buffer may not
    // be begun again until it is reset
    vkResetCommandPool(dev_, xr_presenter_.pool, 0);
    if (!push_desc_) xr_presenter_.sets.Reset(dev_);
    xr_presenter_.fbs.Destroy(dev_);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
        LOGE("openxr: the VR picture's commands could not begin; the image as it came is shown");
        panel_busy_.store(-1);
        auto lock = XrQueueGuard();
        xr::EndFrame(bi);
        return;
    }
    for (int eye = 0; eye < 2; eye++) {
        if (bi >= xr_color_[eye].size()) continue;
        Image* depth = di < xr_depth_[eye].size() ? xr_depth_[eye][di].get() : nullptr;
        Image* picture = eye && job.right ? job.right : job.left;
        if (!picture) {
            // black, in the layout the runtime takes the image in
            Image& color = *xr_color_[eye][bi];
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = color.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, color.base_layer, color.layers};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
            const VkClearColorValue black{{0, 0, 0, 1}};
            vkCmdClearColorImage(cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &b.subresourceRange);
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
            color.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            continue;
        }
        XrDrawScreen(cmd, uint32_t(eye), *xr_color_[eye][bi], depth, picture, views[eye]);
    }
    if (panel_taken) XrCopyPanel(cmd, panel, panel_quad);
    if (ray_taken) {
        XrClearRay(cmd, ray_quad);
        XrFillHandle(cmd);
    }
    vkEndCommandBuffer(cmd);
    const auto after_record = now();
    // after the composition this picture was drawn from, which this thread made and submitted
    VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    // (the panel's picture was drawn with a frame that may be a later one than this picture's: its value too)
    uint64_t ready = panel_taken ? std::max(job.ready, panel_ready) : job.ready;
    if (room_ready_.load() && app::Get().vr_room) ready = std::max(ready, room_value_.load());  // the room's uploads
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    // without timeline semaphores the host waits for the composition (its fence) before the submit
    const bool gpu_wait = timeline_ok_ && ready;
    if (!timeline_ok_ && ready) WaitTimeline(ready);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, timeline_ok_ ? static_cast<const void*>(&ts) : nullptr};
    ts.waitSemaphoreValueCount = gpu_wait ? 1 : 0;
    ts.pWaitSemaphoreValues = &ready;
    si.waitSemaphoreCount = gpu_wait ? 1 : 0;
    si.pWaitSemaphores = &timeline_;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VkResult submit_result = VK_SUCCESS;
    {
        auto lock = XrQueueGuard();
        submit_result = vkQueueSubmit(xr_queue_ ? xr_queue_ : queue_, 1, &si, xr_presenter_.fence);
    }
    const bool submitted = submit_result == VK_SUCCESS;
    if (submitted && panel_taken) xr::PanelFilled();  // the layer is added when the frame ends
    if (submitted && ray_taken) xr::RayFilled();
    if (!submitted) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 8)
            LOGE("vulkan: the VR screen's submit failed (%d: %s); image %u, waits %llu, fence %llx",
                 int(submit_result),
                 submit_result == VK_ERROR_DEVICE_LOST            ? "device lost"
                 : submit_result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? "out of device memory"
                 : submit_result == VK_ERROR_OUT_OF_HOST_MEMORY   ? "out of host memory"
                                                                  : "other",
                 bi, (unsigned long long)job.ready, (unsigned long long)xr_presenter_.fence);
    }
    // handed over as soon as its commands are in, not once the GPU is done: the runtime's lead time is what the
    // compositor has to distort and encode it in, and at 120 Hz that is 8.3 ms (the image is sampled at its display
    // time, ms later, as the frame's own did before the presenter)
    {
        auto lock = XrQueueGuard();
        xr::EndFrame(bi);
    }
    const auto after_end = now();
    if (!submitted) {
        vkResetFences(dev_, 1, &xr_presenter_.fence);  // nothing will signal it: waiting would hang the thread
    } else {
        // the pool's reset and the constants' rewrite for the next picture, only once the GPU is past this one
        vkWaitForFences(dev_, 1, &xr_presenter_.fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev_, 1, &xr_presenter_.fence);
    }
    panel_busy_.store(-1);  // the copy is done: the frame thread may draw over that image again
    const auto after_fence = now();
    // once every 2 s, with XBE_PERF: the pictures a second actually handed over and where their time went.
    // A picture should take the display's 8.3 ms; the phase that is over that is the one holding the rest back
    ph[0] += ms(t0, after_wait);
    ph[1] += ms(after_wait, after_acquire);
    ph[2] += ms(after_acquire, after_record);
    ph[3] += ms(after_record, after_end);
    ph[4] += ms(after_end, after_fence);
    shown++;
    if (const double s = std::chrono::duration<double>(now() - window).count(); s >= 2.0) {
        size_t ahead = 0;
        {
            std::lock_guard lock(xr_presenter_.lock);
            ahead = xr_presenter_.jobs.size();
        }
        const double n = double(shown);
        // the two eyes' poses, in degrees: a parallax far past the eyes' 6.3 cm on a 3.2 m screen doubles the picture
        constexpr double kDeg = 57.2957795;
        if (diag::Perf())
        LOGR("openxr: VR pictures %.1f a second (the display's frame %.2f ms, %zu ahead): wait %.2f, acquire %.2f, "
             "record %.2f, end %.2f, fence %.2f ms | eye L p %.3f %.3f %.3f fov %.1f %.1f %.1f %.1f R p %.3f %.3f %.3f "
             "fov %.1f %.1f %.1f %.1f%s", n / s, xr::FramePeriodMs(), ahead, ph[0] / n, ph[1] / n, ph[2] / n,
             ph[3] / n, ph[4] / n, views[0].position[0], views[0].position[1], views[0].position[2],
             views[0].angleLeft * kDeg, views[0].angleRight * kDeg, views[0].angleUp * kDeg, views[0].angleDown * kDeg,
             views[1].position[0], views[1].position[1], views[1].position[2], views[1].angleLeft * kDeg,
             views[1].angleRight * kDeg, views[1].angleUp * kDeg, views[1].angleDown * kDeg,
             job.right ? "" : " | right eye the left's");
        for (double& v : ph) v = 0.0;
        shown = 0;
        window = now();
    }
}

// the pictures the presenter draws: the frame's rendered size, in the screen's format (render_percent and all)
bool VulkanBackend::XrSlotsReady(uint32_t w, uint32_t h) {
    if (!w || !h) return false;
    if (xr_slot_w_ == w && xr_slot_h_ == h && xr_slot_pic_[0][0]) return true;
    {
        // the ones being replaced are still the presenter's until it is done with them
        std::unique_lock lock(xr_presenter_.lock);
        xr_presenter_.wake.wait(lock, [this] { return xr_presenter_.free.size() == kXrSlots; });
    }
    for (uint32_t s = 0; s < kXrSlots; s++) {
        for (int eye = 0; eye < 2; eye++) {
            if (xr_slot_pic_[s][eye]) Retire(std::exchange(xr_slot_pic_[s][eye], nullptr));
            xr_slot_pic_[s][eye] = NewImage({.fmt = swap_fmt_, .w = w, .h = h,
                                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                     VK_IMAGE_USAGE_SAMPLED_BIT});
            if (!xr_slot_pic_[s][eye]) return false;
        }
    }
    xr_slot_w_ = w;
    xr_slot_h_ = h;
    return true;
}

// a slot for a composed picture, never a wait: when the runtime is behind and all of them are taken the picture is
// dropped rather than the game's tick held. The game's drawing is not the display's to stall
bool VulkanBackend::XrTakeSlot(uint32_t& slot) {
    std::lock_guard lock(xr_presenter_.lock);
    if (xr_presenter_.free.empty()) return false;
    slot = xr_presenter_.free.front();
    xr_presenter_.free.pop_front();
    return true;
}

void VulkanBackend::XrReleaseSlot(uint32_t slot) {
    {
        std::lock_guard lock(xr_presenter_.lock);
        xr_presenter_.free.push_back(slot);
    }
    xr_presenter_.wake.notify_all();
}

// the composition's timeline value: the presenter waits it out before it draws the picture. right: the picture has a
// right eye of its own (else the left's shows in both)
void VulkanBackend::XrQueue(uint32_t slot, uint64_t ready, bool right) {
    {
        std::lock_guard lock(xr_presenter_.lock);
        xr_presenter_.jobs.push_back(
            {xr_slot_pic_[slot][0].get(), right ? xr_slot_pic_[slot][1].get() : nullptr, ready, slot});
    }
    xr_presenter_.wake.notify_all();
}

void VulkanBackend::DumpPair(Image* left, Image* right, const char* tag) {
    static const int want = diag::Env("XBE_EYE_DUMP") ? std::atoi(diag::Env("XBE_EYE_DUMP")) : 0;
    static const int after = diag::Env("XBE_EYE_DUMP_AFTER") ? std::atoi(diag::Env("XBE_EYE_DUMP_AFTER")) : 0;
    static const int every = diag::Env("XBE_EYE_DUMP_EVERY") ? std::max(1, std::atoi(diag::Env("XBE_EYE_DUMP_EVERY"))) : 1;
    if (want <= 0) return;
    static std::map<std::string, int> seen, done;
    const int k = seen[tag]++;
    if (k < after || (k - after) % every) return;
    int& n = done[tag];
    if (n >= want) return;
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::current_path() / "xrdump";
    std::filesystem::create_directories(dir, ec);
    for (int eye = 0; eye < 2; eye++) {
        Image* im = eye ? right : left;
        if (!im) continue;
        std::vector<uint8_t> px;
        if (!ReadBack(*im, im->w, im->h, px)) continue;
        Transition(*im, kRead);  // back for the pass that samples it
        char name[80];
        std::snprintf(name, sizeof(name), "%s_%03d_%s.bmp", tag, n, eye ? "right" : "left");
        WriteBmp(dir / name, px, im->w, im->h);
    }
    if (++n == want) LOGR("vulkan: %s eye pictures written to %s", tag, dir.string().c_str());
}

// pictures the generator made, which belong to the slot the picture after them holds: none of their own to give back
void VulkanBackend::XrQueueImages(Image* left, Image* right, uint64_t ready) {
    {
        std::lock_guard lock(xr_presenter_.lock);
        xr_presenter_.jobs.push_back({left, right, ready, kXrSlots});
    }
    xr_presenter_.wake.notify_all();
}

// the frame's picture into the slot's two, the overlay over it: what the presenter projects onto the screen
void VulkanBackend::XrCompose(uint32_t slot, Image* left, Image* right, Image* mask, Image* right_mask, bool fsr) {
    if (!left || !xr_slot_pic_[slot][0]) return;
    const uint32_t ew = xr_slot_pic_[slot][0]->w, eh = xr_slot_pic_[slot][0]->h;
    const uint32_t ow = xr::EyeWidth(), oh = xr::EyeHeight();
    const uint32_t vw = view_w_, vh = view_h_;
    xr::SetEyeSize(ew, eh);
    view_w_ = ew;
    view_h_ = eh;
    if (right) DumpPair(left, right, "src");
    DrawFrame(left, *xr_slot_pic_[slot][0], kRead, fsr, mask, true);
    if (right) DrawFrame(right, *xr_slot_pic_[slot][1], kRead, fsr, right_mask, true);
    if (right) DumpPair(xr_slot_pic_[slot][0].get(), xr_slot_pic_[slot][1].get(), "eye");
    view_w_ = vw;
    view_h_ = vh;
    xr::SetEyeSize(ow, oh);
}

// the presenter's own pass, the eye's picture on the screen: the same as DrawScreen, on its command buffer and with its
// pipeline and constants (the frame's thread is recording its own). The screen's shape is the picture's.
void VulkanBackend::XrDrawScreen(VkCommandBuffer cmd, uint32_t eye, Image& color, Image* depth, Image* picture,
                                 const xr::EyeView& view, float u0, float u1) {
    if (!picture || !picture->view) return;
    auto to_layout = [cmd](Image& im, VkImageLayout want) {
        if (im.layout == want) return;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = im.layout;
        b.newLayout = want;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im.image;
        b.subresourceRange = {im.aspect, 0, VK_REMAINING_MIP_LEVELS, im.base_layer, im.layers};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
        im.layout = want;
    };
    to_layout(color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (depth) to_layout(*depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    const float aspect = picture->h ? float(picture->w) / float(picture->h) : 16.0f / 9.0f;
    float cb[28];
    XrScreenConstants(cb, view, aspect, u0, u1, IsSrgb(color.format));
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingAttachmentInfo za{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = color.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = kBlack;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {color.w, color.h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (depth) {
        za.imageView = depth->view;
        za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        za.clearValue.depthStencil = {1.0f, 0};
        ri.pDepthAttachment = &za;
        if (depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &za;
    }
    VkRenderingFragmentShadingRateAttachmentInfoKHR sr{VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR};
    if (depth && app::Get().vr_room && room_rate_on_ && room_ready_.load() && eye < 2 && room_rate_[eye]) {
        sr.imageView = room_rate_[eye]->view;
        sr.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        sr.shadingRateAttachmentTexelSize = {rate_texel_, rate_texel_};
        ri.pNext = &sr;
    }
    if (pass_mode_) {
        if (!BeginPass(cmd, xr_presenter_.fbs, &color, nullptr, depth, color.w, color.h, 1, &kBlack, depth != nullptr)) return;
    } else {
        vkCmdBeginRendering(cmd, &ri);
    }
    // the backend's own convention: y down, the projection's NDC y up (SetViewport's y + h, -h)
    VkViewport vp{0.0f, float(color.h), float(color.w), -float(color.h), 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    VkRect2D sc{{0, 0}, {color.w, color.h}};
    vkCmdSetScissor(cmd, 0, 1, &sc);
    const float zero[4] = {};
    vkCmdSetBlendConstants(cmd, zero);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    // each draw's constants in a slot of its own (the screen's by eye, the room's after them): both eyes are in one
    // command buffer
    auto bind = [&](const float* data, size_t bytes, uint64_t at, VkImageView tex = VK_NULL_HANDLE,
                    VkSampler smp = VK_NULL_HANDLE, bool room = false) {
        std::memcpy(xr_presenter_.cb->map + at, data, bytes);
        VkDescriptorBufferInfo cbi{xr_presenter_.cb->buf, at, kPassCbBytes};
        VkDescriptorImageInfo ii[kBindViews] = {};
        VkDescriptorImageInfo si[kBindViews] = {};
        VkWriteDescriptorSet w[kBindings] = {};
        uint32_t n = 0;
        auto write = [&](uint32_t binding, VkDescriptorType type) -> VkWriteDescriptorSet& {
            VkWriteDescriptorSet& x = w[n++];
            x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            x.dstBinding = binding;
            x.descriptorCount = 1;
            x.descriptorType = type;
            return x;
        };
        for (uint32_t i = 0; i < 2; i++) write(kBindCb + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).pBufferInfo = &cbi;
        for (uint32_t i = 0; i < kBindViews; i++) {
            // the screen's draw has the picture at 0; the room's has its texture at 0 and the picture at 1 (to tint
            // the screen's light by)
            VkImageView v = i == 0 ? (tex ? tex : picture->Sampled()) : (room && i == 1 ? picture->Sampled() : dummy_2d_->view);
            ii[i] = {VK_NULL_HANDLE, v, kRead};
            si[i] = {i == 0 && smp ? smp : blit_[0], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            write(kBindTex + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &ii[i];
            write(kBindSampler + i, VK_DESCRIPTOR_TYPE_SAMPLER).pImageInfo = &si[i];
        }
        PushGraphics(xr_presenter_.sets, cmd, n, w);
    };
    if (depth && app::Get().vr_room && room_ready_.load() && room_mesh_pso_ && !room_scene_.groups.empty() &&
        xr_presenter_.pso_cover) {
        // the screen's shape first, at depth 0 (see DrawScreen)
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, xr_presenter_.pso_cover);
        bind(cb, sizeof(cb), uint64_t(eye) * kPassCbBytes);
        vkCmdDraw(cmd, kXrScreenVertices, 1, 0, 0);
        float rc[28];
        XrRoomConstants(rc, view, aspect, IsSrgb(color.format), room_scene_);
        const uint64_t at = uint64_t(2 + eye) * kPassCbBytes;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, room_mesh_pso_);
        const VkDeviceSize no_offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &room_vb_->buf, &no_offset);
        vkCmdBindIndexBuffer(cmd, room_ib_->buf, 0, VK_INDEX_TYPE_UINT32);
        const bool door = app::Get().vr_room_door;
        for (const room::Group& g : room_scene_.groups) {
            if (g.door && (g.door == 1) != door) continue;
            bind(rc, sizeof(rc), at, room_tex_[g.texture]->view, room_smp_, true);
            vkCmdDrawIndexed(cmd, g.count, 1, g.first, 0, 0);
        }
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depth ? xr_presenter_.pso : xr_presenter_.pso_flat);
    bind(cb, sizeof(cb), uint64_t(eye) * kPassCbBytes);
    vkCmdDraw(cmd, kXrScreenVertices, 1, 0, 0);
    if (pass_mode_) vkCmdEndRenderPass(cmd);
    else vkCmdEndRendering(cmd);
    // the layout the runtime takes the image back in (OpenXR's Vulkan binding): not one a shader reads it in
    to_layout(color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// the presenter thread, its command pool, fence, constants and pipelines; nothing of the frame thread's is shared but
// the device and its queue
bool VulkanBackend::StartXrPresenter() {
    XrPresenter& p = xr_presenter_;
    if (p.started) return true;
    static const bool wanted = [] {
        const char* e = diag::Env("XBE_XR_PRESENTER");
        return !(e && *e == '0');
    }();
    if (!wanted || !xr::Active()) return false;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pi.queueFamilyIndex = qfam_;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    bool ok = vkCreateCommandPool(dev_, &pi, nullptr, &p.pool) == VK_SUCCESS;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = p.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    ok = ok && vkAllocateCommandBuffers(dev_, &ai, &p.cmd) == VK_SUCCESS;
    ok = ok && vkCreateFence(dev_, &fi, nullptr, &p.fence) == VK_SUCCESS;
    // an eye's constants each: both eyes are recorded into one command buffer, and a single slot's would be the
    // second eye's by the time the GPU ran the first's draw
    p.cb = ok ? NewBuffer(4 * kPassCbBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false) : nullptr;
    p.pso = ok ? EnsureXrScreenPipeline(xr_color_fmt_, xr_depth_fmt_) : VK_NULL_HANDLE;
    p.pso_flat = ok ? EnsureXrScreenPipeline(xr_color_fmt_, VK_FORMAT_UNDEFINED) : VK_NULL_HANDLE;
    p.pso_cover = ok && xr_depth_fmt_ != VK_FORMAT_UNDEFINED ? EnsureXrScreenPipeline(xr_color_fmt_, xr_depth_fmt_, true) : VK_NULL_HANDLE;
    if (!ok || !p.cb || !p.pso || !p.pso_flat) {
        StopXrPresenter();
        LOGE("vulkan: the VR presenter could not be made; the pictures are shown in the frame's thread");
        return false;
    }
    p.free.clear();
    for (uint32_t i = 0; i < kXrSlots; i++) p.free.push_back(i);
    p.stop = false;
    p.started = true;
    p.thread = std::thread([this] { XrPresentLoop(); });
    LOGI("vulkan: VR pictures shown on a thread of their own, %u of them at most ahead of the display", kXrSlots);
    return true;
}

void VulkanBackend::StopXrPresenter() {
    XrPresenter& p = xr_presenter_;
    {
        std::lock_guard lock(p.lock);
        p.stop = true;
        p.jobs.clear();
    }
    p.wake.notify_all();
    if (p.thread.joinable()) p.thread.join();
    if (dev_) vkDeviceWaitIdle(dev_);  // its last submission
    if (p.fence && dev_) vkDestroyFence(dev_, p.fence, nullptr);
    if (dev_) p.sets.Destroy(dev_);
    if (dev_) p.fbs.Destroy(dev_);
    if (p.pool && dev_) vkDestroyCommandPool(dev_, p.pool, nullptr);
    p.fence = VK_NULL_HANDLE;
    p.pool = VK_NULL_HANDLE;
    p.cmd = VK_NULL_HANDLE;
    p.cb.reset();
    p.pso = p.pso_flat = p.pso_cover = VK_NULL_HANDLE;
    p.free.clear();
    p.jobs.clear();
    p.stop = false;
    p.started = false;
}

// the two eye pictures side by side, what FSR 3's frame generation reads and what the screen shows
bool VulkanBackend::BuildSbs() {
    if (!eye_pics_[0]) return false;
    const uint32_t ew = eye_pics_[0]->w, eh = eye_pics_[0]->h;
    const uint32_t w = std::max(ew * 2, 1u), h = std::max(eh, 1u);
    if (!xr_sbs_color_ || xr_sbs_color_->w != w || xr_sbs_color_->h != h || xr_sbs_color_->format != swap_fmt_) {
        if (xr_sbs_color_) Retire(std::exchange(xr_sbs_color_, nullptr));
        xr_sbs_color_ = NewImage({.fmt = swap_fmt_, .w = w, .h = h,
                                  .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!xr_sbs_color_) return false;
    }
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    BeginClearedRendering(*xr_sbs_color_, kBlack);
    for (int eye = 0; eye < 2; eye++) {
        Image* src = (eye && eye_pics_[1]) ? eye_pics_[1].get() : eye_pics_[0].get();
        SetViewport(float(eye) * float(ew), 0, float(ew), float(eh));
        SetScissor(int32_t(eye) * int32_t(ew), 0, int32_t(eye + 1) * int32_t(ew), int32_t(eh));
        const float uv[4] = {0, 0, 1, 1};
        Blit(src->view, uv, {.rtv = xr_sbs_color_->format});
    }
    Transition(*xr_sbs_color_, kRead);
    return true;
}

// the game's motion pass depth and velocity, the left eye's, into both halves of side by side images at twice the render
// width: the generator reads depth as a float image and the motion at the eye's pixel scale
bool VulkanBackend::BuildSbsMotion(Image& depth, Image& velocity) {
    if (!depth.w || !velocity.w || depth.w != velocity.w || depth.h != velocity.h) return false;
    const uint32_t rw = depth.w, rh = depth.h;
    auto ensure = [&](ImageRef& im, VkFormat fmt) {
        if (im && im->w == rw * 2 && im->h == rh && im->format == fmt) return true;
        if (im) Retire(std::exchange(im, nullptr));
        im = NewImage({.fmt = fmt, .w = rw * 2, .h = rh,
                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        return im != nullptr;
    };
    if (!ensure(xr_sbs_depth_, VK_FORMAT_R32_SFLOAT)) return false;
    if (!ensure(xr_sbs_motion_, velocity.format)) return false;
    Transition(depth, kRead);
    Transition(velocity, kRead);
    static constexpr VkClearColorValue kBlack{{0, 0, 0, 1}};
    for (int which = 0; which < 2; which++) {
        Image& target = which ? *xr_sbs_motion_ : *xr_sbs_depth_;
        Image& source = which ? velocity : depth;
        BeginClearedRendering(target, kBlack);
        for (int eye = 0; eye < 2; eye++) {
            SetViewport(float(eye) * float(rw), 0, float(rw), float(rh));
            SetScissor(int32_t(eye) * int32_t(rw), 0, int32_t(eye + 1) * int32_t(rw), int32_t(rh));
            const float uv[4] = {0, 0, 1, 1};
            Blit(which ? source.view : source.Sampled(), uv, {.rtv = target.format});
        }
        Transition(target, kRead);
    }
    return true;
}

// the generator an eye's pictures between are made with, made for this size (the device idle, so it is done outside a
// recorded frame: before Present records the picture's)
bool VulkanBackend::XrPrepareFrameGen(uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh) {
    const std::array<uint32_t, 4> want{rw, rh, dw, dh};
    bool ok = true;
    for (int eye = 0; eye < 2; eye++) {
        if (!xr_fg_gen_[eye]) xr_fg_gen_[eye] = fsr3::FrameGenerator::Make(phys_, dev_, vma_);
        if (!xr_fg_gen_[eye]) return false;
        if (want == xr_fg_made_[eye]) continue;
        if (xr_fg_made_[eye][0]) {
            Flush();
            vkDeviceWaitIdle(dev_);
            xr_fg_gen_[eye]->Release();
        }
        xr_fg_made_[eye] = {};
        EndRendering();
        if (!xr_fg_gen_[eye]->Create(cmd_, rw, rh, dw, dh)) {
            ok = false;
            continue;
        }
        xr_fg_made_[eye] = want;
        xr_fg_reset_ = true;
    }
    return ok;
}

// the pictures between this eye's picture and the one before, into the slot's, which the picture after holds
bool VulkanBackend::XrGenerateEye(uint32_t eye, Image& current, Image* mask, Image* flat, Image* drawn,
                                  uint32_t out_slot, uint32_t pic_slot, float picture_ms) {
    // the 3D alone is what the generator moves, the 2D laid over what it makes (the monitor's hudmix): the whole
    // picture, its 2D moved with the 3D behind it, ghosts
    // (the formats may differ: the picture with the 2D drawn again over it is the frame target's, the upscaler's 3D is
    // RGBA8; the generator and the picture before it follow the base)
    Image& base = flat && mask && flat->w == current.w && flat->h == current.h ? *flat : current;
    {
        // what each eye's generator is given, told when it changes
    }
    if (eye > 1 || !xr_fg_gen_[eye] || !xr_fg_made_[eye][0]) return false;
    // this eye's own depth and vectors when its pass was drawn this picture (StashMotion), else the slot's
    MotionSlot& m = xr_motion_[eye].drawn == presents_ + 1 ? xr_motion_[eye] : motion_[pic_slot % kMaxGen];
    // the motion drawn for this picture, not an older one's: a picture without it (the 2D alone, a cut) has no
    // vectors to put its objects where they belong, and the pictures made from them ghost those objects' silhouettes
    if (m.drawn != presents_ + 1 || !m.depth || !m.velocity || m.depth->w != m.velocity->w ||
        m.depth->h != m.velocity->h || m.depth->w > current.w || m.depth->h > current.h) {
        xr_fg_reset_ = true;
        return false;
    }
    // the vectors and the depth at the game's render size, the pictures the composed ones: the generator is told both,
    // and reads the vectors through the render-to-display scale (a render scale below 100 % the two differ, and read at
    // the same scale they put other parts of the picture where this one's objects were)
    const uint32_t rw = m.depth->w, rh = m.depth->h;
    const uint32_t dw = current.w, dh = current.h;
    if (!xr_fg_gen_[eye] || xr_fg_made_[eye][0] != rw || xr_fg_made_[eye][1] != rh ||
        xr_fg_made_[eye][2] != dw || xr_fg_made_[eye][3] != dh)
        return false;  // made for another size: the next frame's preparation makes it again
    const uint32_t between = std::clamp<uint32_t>(fg_between_, 1, fsr3::kMaxBetween);
    for (uint32_t k = 0; k < between; k++) {
        ImageRef& out = xr_fg_out_[out_slot][eye][k];
        if (out && out->w == dw && out->h == dh) continue;
        if (out) Retire(std::exchange(out, nullptr));
        out = NewImage({.fmt = VK_FORMAT_R8G8B8A8_UNORM, .w = dw, .h = dh,
                        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!out) return false;
        ClearWhole(*out);  // never an image it has held before: the dispatch must be the only thing in it
    }
    if (!xr_fg_prev_[eye] || xr_fg_prev_[eye]->w != dw || xr_fg_prev_[eye]->h != dh ||
        xr_fg_prev_[eye]->format != base.format) {
        if (xr_fg_prev_[eye]) Retire(std::exchange(xr_fg_prev_[eye], nullptr));
        xr_fg_prev_[eye] = NewImage({.fmt = base.format, .w = dw, .h = dh,
                                     .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!xr_fg_prev_[eye]) return false;
        ClearWhole(*xr_fg_prev_[eye]);  // the generator may read it even on its reset frame
        xr_fg_reset_ = true;
    }
    Transition(base, kRead);
    Transition(*m.depth, kRead);
    Transition(*m.velocity, kRead);
    Transition(*xr_fg_prev_[eye], kRead);
    // the picture buffer cleared first: a dispatch that leaves a region alone can't show the last picture's there
    for (uint32_t k = 0; k < between; k++) {
        ClearWhole(*xr_fg_out_[out_slot][eye][k]);
        Transition(*xr_fg_out_[out_slot][eye][k], VK_IMAGE_LAYOUT_GENERAL);
    }
    Barrier();
    auto color = [](Image& im) {
        return XbeDlssImage{im.image, im.view, im.format, VK_IMAGE_ASPECT_COLOR_BIT, im.w, im.h};
    };
    fsr3::Generate g;
    g.previous = color(*xr_fg_prev_[eye]);
    g.current = color(base);
    g.depth = XbeDlssImage{m.depth->image, m.depth->Sampled(), m.depth->format, VK_IMAGE_ASPECT_DEPTH_BIT, m.depth->w,
                           m.depth->h};
    g.motion = color(*m.velocity);
    g.count = between;
    for (uint32_t k = 0; k < between; k++) g.output[k] = color(*xr_fg_out_[out_slot][eye][k]);
    const std::array<float, 2> jitter = Jitter(pic_slot);
    g.jitter[0] = jitter[0];
    g.jitter[1] = jitter[1];
    // the vectors are in this eye's render pixels
    g.motion_scale[0] = float(rw);
    g.motion_scale[1] = float(rh);
    g.frame_ms = picture_ms;
    g.reset = xr_fg_reset_;
    fsr3::Evaluate cam;
    cam.color = g.depth;
    Fsr3Camera(cam, pic_slot);
    std::copy_n(cam.depth_to_view, 4, g.depth_to_view);
    g.meters_per_unit = cam.meters_per_unit;
    EndRendering();
    g.timer = FsrTimer();
    const bool made = xr_fg_gen_[eye]->Run(cmd_, g);
    ForgetDrawCmd();
    for (uint32_t k = 0; k < between; k++) Transition(*xr_fg_out_[out_slot][eye][k], kRead);
    // the frame's own 2D over each picture made, where the mask says it drew (as the monitor's hudmix)
    // (the mask is at the game's picture size: with an upscaler the 2D comes from that picture, scaled up as the
    // monitor's hudmix does, else the finished picture it is the size of)
    Image& two_d = drawn && mask && drawn->w == mask->w && drawn->h == mask->h ? *drawn : current;
    const bool mix = made && mask && mask->w == two_d.w && mask->h == two_d.h;
    {
    }
    // what came after the picture's first copy (the 2D, a title's glow, the passes after it) drawn again over each
    // picture made, at the output's size, as the monitor's (FrameGenerate): the generator reads the 3D before any of
    // it, so it has none to move. Not drawn again (the draws aren't kept, the copy was lost): the frame's picture over
    // where the mask says it drew
    const uint32_t hud_idx = HudIdx(pic_slot, int(eye));
    const HudAt& hud = hud_at_[hud_idx];
    VkFormat mix_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    bool native = made && drawn && HudNative() && hud.ok;
    if (native) {
        auto it = targets_.find(SizedTargetKey(hud.rt, false, 0, 0));
        native = it != targets_.end() && it->second.res && !it->second.depth;
        if (native) mix_fmt = it->second.fmt;
    }
    const bool split = mix && !hud.whole;
    {
    }
    for (uint32_t k = 0; k < between; k++) {
        Image& out = *xr_fg_out_[out_slot][eye][k];
        xr_fg_show_[out_slot][eye][k] = &out;
        if (!mix && !native) continue;
        ImageRef& dst = xr_fg_mix_[out_slot][eye][k];
        if (!dst || dst->w != dw || dst->h != dh || dst->format != mix_fmt) {
            if (dst) Retire(std::exchange(dst, nullptr));
            dst = NewImage({.fmt = mix_fmt, .w = dw, .h = dh,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
            if (!dst) continue;
        }
        Transition(two_d, kRead);
        if (split) Transition(*mask, kRead);
        const VkImageView views[3] = {out.view, two_d.Sampled(), split ? mask->view : out.view};
        // XBE_HUD_SPLIT_VIEW=1 tints what is taken from the frame's own picture (the mask's 2D), as the monitor's
        static const float view = diag::Env("XBE_HUD_SPLIT_VIEW") ? 1.0f : 0.0f;
        float p[8] = {1.0f / float(dw), 1.0f / float(dh), float(two_d.w), float(two_d.h), view, native ? 1.0f : 0.0f};
        Pass(kHudApartGlsl, "hudmix", dst->format, *dst, dw, dh, views, p, -1);
        if (native) {
            bool hud_drawn = false;
            if (BeginHud(hud, hud_idx, dst)) {
                hud_drawn = hud_draw_(hud_self_, HudDrawSlot(pic_slot, int(eye)), hud.from, hud.total, hud.whole);
                EndHud();
            }
            if (!hud_drawn) {
                p[5] = 0;
                p[6] = split && !hud.first ? 0.0f : 1.0f;
                Transition(out, kRead);
                Pass(kHudApartGlsl, "hudmix", dst->format, *dst, dw, dh, views, p, -1);
            }
        }
        Transition(*dst, kRead);
        xr_fg_show_[out_slot][eye][k] = dst.get();
    }
    // this picture kept for the next
    SetBlitTarget(*xr_fg_prev_[eye], dw, dh);
    const float uv[4] = {0, 0, 1, 1};
    Blit(base.view, uv, {.alpha = true});
    Transition(*xr_fg_prev_[eye], kRead);
    // XBE_VR_FG_DUMP=<n>: at the nth picture made, the left eye's pictures into xrdump/ as BMPs, for finding what the
    // generator was given and what it made: the picture as drawn (own), what the generator read (base), what it made
    // (made), the picture with the 2D laid back (mixed), and the same tinted where the 2D comes from the picture (tint)
    static const long dump_at = diag::Env("XBE_VR_FG_DUMP") ? std::atol(diag::Env("XBE_VR_FG_DUMP")) : 0;
    static long dump_n = 0;
    if (dump_at > 0 && made && eye == 0 && ++dump_n == dump_at) {
        EndRendering();
        std::error_code ec;
        const std::filesystem::path dir = std::filesystem::current_path() / "xrdump";
        std::filesystem::create_directories(dir, ec);
        auto save = [&](Image* im, const char* name) {
            if (!im) return;
            std::vector<uint8_t> px;
            if (!ReadBack(*im, im->w, im->h, px)) return;
            Transition(*im, kRead);
            WriteBmp(dir / (std::string("vrfg_") + name + ".bmp"), px, im->w, im->h);
        };
        save(&two_d, "own");
        save(&base, "base");
        save(xr_fg_out_[out_slot][eye][0].get(), "made");
        if (mix && xr_fg_mix_[out_slot][eye][0]) {
            save(xr_fg_mix_[out_slot][eye][0].get(), "mixed");
            ImageRef tint = NewImage({.fmt = VK_FORMAT_R8G8B8A8_UNORM, .w = dw, .h = dh,
                                      .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                               VK_IMAGE_USAGE_TRANSFER_SRC_BIT});
            if (tint) {
                Image& out = *xr_fg_out_[out_slot][eye][0];
                Transition(out, kRead);
                Transition(two_d, kRead);
                Transition(*mask, kRead);
                const VkImageView views[3] = {out.view, two_d.Sampled(), mask->view};
                const float tp[8] = {1.0f / float(dw), 1.0f / float(dh), float(two_d.w), float(two_d.h), 1.0f, 0};
                Pass(kHudApartGlsl, "hudmix", tint->format, *tint, dw, dh, views, tp, -1);
                Transition(*tint, kRead);
                save(tint.get(), "tint");
                Retire(std::move(tint));
            }
        }
        LOGR("vulkan: VR frame generation pictures written to %s (picture %ld)", dir.string().c_str(), dump_n);
        for (const std::string& l : draw_trace_last_) LOGR("vrfg draws: %s", l.c_str());
    }
    static bool told = false;
    if (!told) {
        told = true;
        if (made) LOGI("frame generation: VR %ux%u an eye, %u between, FSR 3, an eye each", rw, rh, between);
        else LOGE("frame generation: FSR 3 refused the VR %ux%u eye pictures", rw, rh);
    }
    return made;
}

void VulkanBackend::ReleaseXrFrameGen() {
    for (int eye = 0; eye < 2; eye++) {
        if (xr_fg_gen_[eye] && xr_fg_made_[eye][0] && dev_) {
            vkDeviceWaitIdle(dev_);  // its pictures are the last frames', done
            xr_fg_gen_[eye]->Release();
        }
        xr_fg_gen_[eye].reset();
        xr_fg_made_[eye] = {};
        xr_fg_prev_[eye].reset();
        for (auto& by_slot : xr_fg_out_)
            for (auto& out : by_slot[eye]) out.reset();
        for (auto& by_slot : xr_fg_mix_)
            for (auto& out : by_slot[eye]) out.reset();
    }
    xr_fg_reset_ = true;
}

// FSR 3's pictures between the game's frame and the one before, made from the two eyes side by side: one history, and
// the eyes can't mix in it because they stay in their halves. The left eye's motion/depth (the only ones drawn) serve
// both halves; the projection differs by the eye separation, small for a screen.
bool VulkanBackend::XrFrameGenerate(uint32_t slot) {
    MotionSlot& m = motion_[slot % kMaxGen];
    if (!m.depth || !m.velocity || m.depth->w != m.velocity->w || m.depth->h != m.velocity->h) return false;
    if (!BuildSbs() || !BuildSbsMotion(*m.depth, *m.velocity)) return false;
    const uint32_t rw = m.depth->w, rh = m.depth->h;
    const uint32_t dw = xr_sbs_color_->w, dh = xr_sbs_color_->h;
    const uint32_t between = std::clamp<uint32_t>(fg_between_, 1, fsr3::kMaxBetween);
    for (uint32_t k = 0; k < between; k++) {
        ImageRef& out = xr_sbs_outs_[k];
        if (out && out->w == dw && out->h == dh) continue;
        if (out) Retire(std::exchange(out, nullptr));
        out = NewImage({.fmt = VK_FORMAT_R8G8B8A8_UNORM, .w = dw, .h = dh,
                        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT});
        if (!out) return false;
    }
    if (!xr_sbs_prev_ || xr_sbs_prev_->w != dw || xr_sbs_prev_->h != dh || xr_sbs_prev_->format != swap_fmt_) {
        if (xr_sbs_prev_) Retire(std::exchange(xr_sbs_prev_, nullptr));
        xr_sbs_prev_ = NewImage({.fmt = swap_fmt_, .w = dw, .h = dh,
                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!xr_sbs_prev_) return false;
        xr_fg_reset_ = true;
    }
    if (!EnsureFrameGen(rw * 2, rh, dw, dh, xr_sbs_color_->format)) return false;
    for (Image* im : {xr_sbs_color_.get(), xr_sbs_prev_.get(), xr_sbs_depth_.get(), xr_sbs_motion_.get()})
        Transition(*im, kRead);
    for (uint32_t k = 0; k < between; k++) Transition(*xr_sbs_outs_[k], VK_IMAGE_LAYOUT_GENERAL);
    Barrier();
    auto image = [](Image& im) {
        return XbeDlssImage{im.image, im.view, im.format, VK_IMAGE_ASPECT_COLOR_BIT, im.w, im.h};
    };
    fsr3::Generate g;
    g.previous = image(*xr_sbs_prev_);
    g.current = image(*xr_sbs_color_);
    g.depth = image(*xr_sbs_depth_);
    g.motion = image(*xr_sbs_motion_);
    g.count = between;
    for (uint32_t k = 0; k < between; k++) g.output[k] = image(*xr_sbs_outs_[k]);
    const auto now = std::chrono::steady_clock::now();
    float picture_ms = std::chrono::duration<float, std::milli>(now - xr_fg_last_).count();
    if (!(picture_ms > 0 && picture_ms < 1000)) picture_ms = 16.7f;
    xr_fg_last_ = now;
    const std::array<float, 2> jitter = Jitter(slot);
    g.jitter[0] = jitter[0];
    g.jitter[1] = jitter[1];
    // the vectors are in the eye's pixels; the SBS is twice as wide, so half the screen's share of them
    g.motion_scale[0] = float(rw);
    g.motion_scale[1] = float(rh);
    g.frame_ms = picture_ms;
    g.reset = xr_fg_reset_;
    fsr3::Evaluate cam;
    cam.color = g.depth;
    Fsr3Camera(cam, slot);
    std::copy_n(cam.depth_to_view, 4, g.depth_to_view);
    g.meters_per_unit = cam.meters_per_unit;
    EndRendering();
    const bool made = fg_->Run(cmd_, g);
    ForgetDrawCmd();
    static bool told = false;
    if (!told) {
        told = true;
        if (made)
            LOGI("frame generation: VR SBS %ux%u to %ux%u, %u between, FSR 3", rw * 2, rh, dw, dh, between);
        else
            LOGE("frame generation: FSR 3 refused the VR SBS %ux%u to %ux%u", rw * 2, rh, dw, dh);
    }
    // the current picture kept for the next
    Transition(*xr_sbs_color_, kRead);
    EndRendering();
    SetBlitTarget(*xr_sbs_prev_, dw, dh);
    const float uv[4] = {0, 0, 1, 1};
    Blit(xr_sbs_color_->view, uv, {.alpha = true});
    Transition(*xr_sbs_prev_, kRead);
    for (uint32_t k = 0; k < between; k++) Transition(*xr_sbs_outs_[k], kRead);
    xr_fg_reset_ = !made;
    return made;
}

// the front buffer's picture done: the effects under the 2D, when no 2D came to draw them, samples resolved, readable;
// the next picture's effects start afresh
void VulkanBackend::FinishFront(Target& t, ImageRef* mask, ImageRef* copy, int slot) {
    if (!post_done_ && post_rt_ == t.data && PostWanted()) {
        post_trace_.applied = "at the front buffer";
        ApplyPost(t);
        KeepPause(t);
    }
    if (choc_drawn_ && post_rt_ == t.data) SmaaAgain(t);
    if (pause_keep_) {  // no 3D on the frame target this picture: nothing kept, the pause writes nothing back
        pause_keep_ = false;
        if (cap_) fprintf(cap_, "     note pause picture not kept: no 3D on the frame\n");
    }
    PostTraceEnd(t);
    if (eye_ == 0 && !draw_trace_.empty()) draw_trace_last_ = std::exchange(draw_trace_, {});
    ResolveSamples(t);
    Transition(*t.res, kRead);
    const bool firsts = hud_copies_ >= 2 && hud_pic_.ok && hud_first_;  // MakeHdrMask hands over the first
    if (mask) MakeHdrMask(t, *mask, copy);
    if (slot >= 0) {
        const size_t i = size_t(slot) % kMaxGen;
        HudAt& at = hud_at_[i];
        at = hud_pic_;
        // a picture drawn again comes here after Replaying(false), its count started over
        at.total = replay_ || pass_serial_ ? pass_serial_ : replay_draws_;
        if (hud_copies_ == 0) {
            // no 3D: all its draws drawn again, unless it copied surfaces or the CPU wrote one
            at = {.rt = t.data, .total = at.total, .ok = HudNativeWanted() && !hud_unsafe_, .whole = true,
                  .lost = hud_unsafe_ ? "no 3D, a surface copy or CPU upload" : nullptr};
        } else {
            if (at.from == kHudAtEnd) at.from = at.total;
            at.first = firsts;
            if (!copy || !*copy) at.ok = false, at.lost = at.lost ? at.lost : "no 3D copy kept";
            if (at.zs) std::swap(hud_z_[i], hud_z_pic_);
        }
        HudKeepSafe(at, i);
    }
    EndPicture();
}

// what one picture's effects kept, forgotten for the next: the frame's pictures each have their own (a picture drawn
// again after its frame's own, not shown, kept the effects marked done, and showed without ambient occlusion)
void VulkanBackend::EndPicture() {
    // MotionInDraw: the picture's velocity filled in while its view and depth are its own (ResolveVelocity)
    ResolveVelocity(pic_slot_);
    fsr_copies_ = 0;
    fsr_solid_since_ = fsr_gave_up_ = false;
    post_rt_ = 0;
    post_done_ = false;
    choc_drawn_ = false;
    occlusion_done_ = world_done_ = view_ok_ = many_views_ = false;
    motion_z_ = false;
    motion_late_ = motion_blocked_ = false;
    vel_target_ = 0;
    vel_fresh_ = false;
    bound_vel_ = nullptr;
    hdr_3d_rt_ = 0;
    hdr_part_n_ = -1;
    hdr_stale_ = false;
    hud_pic_ = {};
    hud_copies_ = 0;
    hud_unsafe_ = false;
    for (HudSnap& sn : hud_snaps_) hud_pool_.push_back(std::move(sn.image));
    hud_snaps_.clear();
    hud_writes_.clear();
    hud_rec_n_ = hud_rec_first_ = 0;
    hud_rec_last_ = ~0u;
    hud_snap_failed_ = false;
}

// XBE_POST_TRACE: the picture's effects, where they were drawn or why not, logged when that changes from the picture
// before (the counts and addresses left out of the comparison)
void VulkanBackend::PostTraceEnd(const Target& front) {
    static const bool trace = diag::Env("XBE_POST_TRACE") != nullptr;
    PostTrace pt = std::exchange(post_trace_, {});
    if (!trace || post_trace_lines_ >= 400) return;
    char why[256];
    if (!PostWanted())
        snprintf(why, sizeof(why), "effects off");
    else if (pt.applied)
        snprintf(why, sizeof(why), "applied %s, %s", pt.applied, pt.outcome ? pt.outcome : "?");
    else if (!post_rt_)
        snprintf(why, sizeof(why), "not applied: no 3D on a %ux%u target", guest_w_, guest_h_);
    else
        snprintf(why, sizeof(why), "not applied: 3D there, no 2D after it there");
    if (g_outlines.load(std::memory_order_relaxed)) {
        const size_t n = strlen(why);
        snprintf(why + n, sizeof(why) - n, "; %s, marked draws %s, after the effects: 3D %s, marked %s",
                 pt.outline ? pt.outline : "outline pass not reached", pt.marked ? "some" : "none",
                 pt.solid_after ? "some" : "none", pt.marked_after ? "some" : "none");
    }
    // the addresses left out too: the game flips between two front buffers
    char key[320];
    snprintf(key, sizeof(key), "%s 3D on the front %d", why, post_rt_ == front.data);
    if (key == post_trace_key_) return;
    post_trace_key_ = key;
    post_trace_lines_++;
    LOGR("post: picture %llu, %s; front %08X %ux%u; 3D draws %u on %08X, %u on other sizes (last %08X %ux%u); 2D "
         "draws %u on other targets, %u reading a target, %u on none; marked draws %u (%u after), 3D after %u",
         (unsigned long long)presents_, why, front.data, front.gw, front.gh, pt.solid, post_rt_, pt.other,
         pt.other_rt, pt.ow, pt.oh, pt.flat_elsewhere, pt.flat_reads, pt.no_target, pt.marked, pt.marked_after,
         pt.solid_after);
}

// frame generation: the front buffer's picture copied into gen_pics_[slot], the frame's pictures one per slot
bool VulkanBackend::KeepPicture(const Surface& front, uint32_t slot) {
    const bool right = eye_ != 0;
    std::vector<ImageRef>& pics = right ? right_pics_ : gen_pics_;
    std::vector<ImageRef>& masks = right ? right_masks_ : gen_masks_;
    Target* t = EnsureTarget(front, false);
    if (!t || slot >= pics.size()) return false;
    ResizeRetiring(masks, pics.size());
    ResizeRetiring(gen_3d_, gen_pics_.size());
    // the 3D copy is the upscaler's, which stereoscopic 3D goes without
    if (right) {
        ResizeRetiring(right_3d_, pics.size());
        FinishFront(*t, &masks[slot], xr::Active() ? &right_3d_[slot] : nullptr, xr::Active() ? int(HudIdx(slot, 1)) : -1);
    }
    else FinishFront(*t, &masks[slot], &gen_3d_[slot], int(slot));
    uint32_t w = t->res->w, h = t->res->h;
    ImageRef& keep = pics[slot];
    if (!keep || keep->w != w || keep->h != h) {
        if (keep) Retire(keep);
        keep = NewImage({.w = w, .h = h, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
        if (!keep) return false;
    }
    SetBlitTarget(*keep, w, h);
    float uv[4] = {0, 0, 1, 1};
    Blit(t->res->view, uv, {.alpha = true});
    Transition(*keep, kRead);
    (right ? right_taken_ : gen_taken_) |= 1u << slot;
    return true;
}

// Frame generation in step with the refresh: with vsync, a frame rate past what the monitor shows (180 on 165 Hz) once
// drew that many pictures a frame and the swap chain held the game to the refresh over them (55 FPS), so the game's
// ticks (60ths of a second) came out 1.09 a frame and every 11th or so frame stepped two: Conker's jump and fall, which
// go by ticks, lurched. Instead the game stays at its rate and the pictures go a refresh apart (165 / 60 = 2.75 a
// frame: 3, 3, 3, 2), each drawn at its own time between the frame before and this one; the next one's time carries
// over to the next frame, and a frame's last picture is its own only when one falls on it. The pictures a frame in
// step with the refresh, 0 when the setting asks for no more than the monitor shows (or without vsync, which shows
// them all, torn), where a frame has Pictures() of them evenly
double VulkanBackend::InStep() {
    const uint32_t most = Pictures();
    const uint32_t rate = app::Get().fps_cap;
    if (!swap_vsync_ || most <= 1 || !rate) return 0;
    const double hz = app::MonitorHz();
    if (double(most * rate) <= hz + 0.5) return 0;
    return std::clamp(hz / double(rate), 1.0, double(most));
}


uint32_t VulkanBackend::PictureTimes(float* t, float& step) {
    const double r = InStep();
    if (r <= 0) {
        gen_next_ = 1.0;  // in step again later, it starts on a frame's own picture
        const uint32_t n = Backend::PictureTimes(t, step);
        gen_step_ = step;
        return n;
    }
    const double s = 1.0 / r;
    const uint32_t n = StepTimes(gen_next_, s, std::min(Pictures(), kMostPictures), t);
    step = float(s);
    gen_step_ = s;
    return n;
}

// In step with the refresh some frames show no picture of their own (no time within StepTimes' snap of it: 165 Hz at
// 60, 11 pictures every 4 frames), yet each frame was drawn whole before its pictures were drawn again: more scenes
// drawn than pictures shown, and the GPU held the game under its rate. The next frame's times are known at this
// one's Present, so a frame whose own won't be shown is drawn light (Light): super fur's shells between and beyond
// the game's left out, its shells at the coarsest shading, no ambient occlusion. Its depth and visibility tests stay whole: the title
// counts pixels against them in the frame. XBE_GEN_LIGHT=0 draws every frame whole
bool VulkanBackend::LightAhead() {
    static const bool off = [] {
        const char* e = diag::Env("XBE_GEN_LIGHT");
        return e && *e == '0';
    }();
    const double r = off ? 0 : InStep();
    if (r <= 0) return false;
    float t[kMostPictures];
    double next = gen_next_;
    const uint32_t n = StepTimes(next, 1.0 / r, std::min(Pictures(), kMostPictures), t);
    return n && t[n - 1] < 1.0f;
}

// the frame's own picture, before it is drawn again: the last of its pictures (own: shown, else only the start)
void VulkanBackend::Keep(const Surface& front, bool own) {
    FlushRun();
    gen_taken_ = 0;
    replays_ = 0;
    gen_frame_ = true;
    // fewer pictures than the frame before (adaptive frame interpolation): those left over go with this frame's
    // garbage, not at once, as the frames before still in flight read them (DLSS: the GPU hung on a destroyed image)
    ResizeRetiring(gen_pics_, Pictures());
    right_taken_ = 0;
    ResizeRetiring(right_pics_, StereoOn() ? Pictures() : 0);
    if (right_pics_.empty()) ResizeRetiring(right_masks_, 0);
    if (right_pics_.empty()) ResizeRetiring(right_3d_, 0);
    if (Target* t = EnsureTarget(front, false); t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    gen_own_ = own;
    if (own) {
        KeepPicture(front, uint32_t(gen_pics_.size() - 1));
    } else {
        post_trace_ = {};
        EndPicture();
    }
}

void VulkanBackend::Between(const Surface& front, uint32_t i) {
    FlushRun();
    KeepPicture(front, i - 1);
}

void VulkanBackend::BetweenRight(const Surface& front, uint32_t slot) {
    FlushRun();
    KeepPicture(front, slot);
}

// the frame to come's cameras
stereo::Cameras VulkanBackend::Stereo() {
    if (!StereoOn()) return {};
    return stereo::FromSettings(NearestSeen(), convergence_.At());
}

void VulkanBackend::RecordPictures(const std::vector<Image*>& sources, const std::vector<std::string>& notes,
                                   uint32_t w, uint32_t h) {
    recorded_.resize(interp::Recording());
    for (size_t i = 0; i < sources.size(); i++) {
        Recorded& r = recorded_[recorded_next_++ % recorded_.size()];
        if (r.im && (r.w != w || r.h != h)) {
            Retire(r.im);
            r.im.reset();
        }
        r.im = Shrink(*sources[i], sources[i]->view, w, h, {.into = r.im});
        r.w = w;
        r.h = h;
        char b[96];
        snprintf(b, sizeof(b), "frame %llu, picture %zu of %zu: ", (unsigned long long)presents_, i + 1, sources.size());
        r.note = b + notes[i];
    }
}

// F4: the kept pictures, oldest first, as bitmaps beside notes.txt in a folder of their own
void VulkanBackend::SaveRecorded() {
    if (recorded_.empty()) {
        LOGR("interp: no pictures kept to save (XBE_INTERP_RECORD)");
        return;
    }
    std::time_t now = std::time(nullptr);
    std::tm tm = *std::localtime(&now);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "interp_%02d%02d%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    std::error_code ec;
    std::filesystem::path dir = app::StateDir() / diag::CaptureDir() / stamp;
    for (int n = 2; std::filesystem::exists(dir, ec); n++)
        dir = app::StateDir() / diag::CaptureDir() / (std::string(stamp) + "-" + std::to_string(n));
    std::filesystem::create_directories(dir, ec);
    FILE* notes = OpenFile(dir / "notes.txt", "w");
    uint32_t saved = 0;
    for (size_t k = 0; k < recorded_.size(); k++) {
        Recorded& r = recorded_[(recorded_next_ + k) % recorded_.size()];
        if (!r.im) continue;
        std::vector<uint8_t> px;
        if (!ReadBack(*r.im, r.w, r.h, px)) continue;
        char name[16];
        snprintf(name, sizeof(name), "%04u", saved++);
        WriteBmp(dir / (std::string(name) + ".bmp"), px, r.w, r.h);
        if (notes) fprintf(notes, "%s: %s\n", name, r.note.c_str());
    }
    if (notes) fclose(notes);
    LOGR("interp: %u pictures saved to %s", saved, dir.string().c_str());
}

// the held pictures due by now, in order
void VulkanBackend::TimeHeld(bool submit) {
    // any of them: a picture carried over from the frame before (CarryHeld) is ahead of this frame's
    if (std::none_of(held_.begin(), held_.end(), [](const Held& h) { return h.after != 0; })) return;
    uint64_t done = Completed();
    for (const Held& h : held_)
        if (h.cmd) {
            if (submit && done >= h.after) {
                SubmitHeld();
                done = Completed();
            }
            break;
        }
    const auto now = std::chrono::steady_clock::now();
    for (Held& h : held_)
        if (!h.cmd && h.after && done >= h.after) {
            h.at = now + h.offset;
            h.after = 0;
            h.timed = now;
        }
}

void VulkanBackend::Show() {
    TimeHeld();
    auto now = std::chrono::steady_clock::now();
    uint32_t shown = 0;
    while (!held_.empty() && !held_.front().after && held_.front().at <= now) {
        TracePlan(held_.front(), false);
        QueuePresent(held_.front().bi);
        held_.pop_front();
        shown++;
    }
    pics_drawn_ += shown;
    CountShown(shown);
}

// every held picture, now: a new frame is here, or the swap chain is about to go. Pictures still held when the next
// frame comes are late, queued together. Without V-Sync each is passed over at once by the next but the last, which is
// up until the next frame's first is done: without present waits the FPS counter counts that one. With V-Sync (FIFO)
// none is passed over, each has a refresh of its own, and all count: MoltenVK's (no present waits, the pictures
// submitted once their frame is done) came up together and the counter showed 60 of the 120 on screen
void VulkanBackend::ShowHeld() {
    SubmitHeld();
    for (const Held& h : held_) {
        TracePlan(h, true);
        QueuePresent(h.bi);
    }
    pics_drawn_ += held_.size();
    if (!held_.empty()) CountShown(swap_vsync_ ? uint32_t(held_.size()) : 1u);
    held_.clear();
}

// XBE_PRESENT_TRACE: what was meant for a held picture as it is queued, beside the watch's line for its id: when it
// was due, whether the next frame pushed it out, and whether the GPU had drawn it
void VulkanBackend::TracePlan(const Held& h, bool flushed) {
    if (!pw_.trace) return;
    using ms = std::chrono::duration<double, std::milli>;
    const auto now = std::chrono::steady_clock::now();
    char timed[64] = "timed from submission";
    if (h.after)
        std::snprintf(timed, sizeof timed, "GPU not done with the first");
    else if (h.timed != std::chrono::steady_clock::time_point{})
        std::snprintf(timed, sizeof timed, "first done %.2f ms after submission", ms(h.timed - h.made).count());
    LOGR("present plan %llu: offset %.2f ms, queued %.2f ms after submission, %+.2f ms from its time%s, %s, drawing %s",
         (unsigned long long)(pw_.queued + 1), ms(h.offset).count(), ms(now - h.made).count(),
         h.after ? 0.0 : ms(now - h.at).count(), flushed ? " (pushed out by the next frame)" : "", timed,
         Completed() >= h.value ? "done" : "not done");
}

// a new frame is here. With presents on a queue of their own, the pictures due within a frame keep their times (the
// next frame comes early often enough that half a frame sent the last ones of four out together):
// timed from the GPU finishing the first, the last of a frame's falls a few milliseconds into the next, and queued at
// once it took the screen from the one before it where the display doesn't hold each for a refresh (V-Sync off, or a
// compositor tearing anyway: FSR 3 at 180 showed 120). Any not timed yet, or further off (the GPU behind), goes now
void VulkanBackend::CarryHeld() {
    TimeHeld();
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                           std::chrono::duration<double>(gen_period_));
    const bool carry = present_apart_ && !defer_presents_ && !swap_stale_ &&
                       std::all_of(held_.begin(), held_.end(), [&](const Held& h) { return !h.after && h.at <= until; });
    if (carry) Show();
    else ShowHeld();
}

void VulkanBackend::QueuePresent(uint32_t bi) {
#ifdef _WIN32
    if (sr_) {
        if (!sr_->Present(bi, swap_vsync_)) {  // made again at the next picture
            swap_stale_ = true;
            swap_why_ = "LeiaSR's present failed";
        }
        return;
    }
#endif
    if (xr::Active()) {  // the runtime's screen: the image released and the frame ended
        xr::EndFrame(bi);
        return;
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &present_sem_[bi];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swap_;
    pi.pImageIndices = &bi;
    VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
    uint64_t next = 0;
    if (pw_.swap) {  // set and cleared on this thread alone
        {
            std::lock_guard<std::mutex> g(pw_.lock);
            next = pw_.queued + 1;
        }
        id.swapchainCount = 1;
        id.pPresentIds = &next;
        pi.pNext = &id;
    }
    VkResult r = vkQueuePresentKHR(present_queue_, &pi);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR)
        LOG_FIRST(8, "vulkan: present failed (%d)", int(r));
    {
        // a few milestones, so a log tells a renderer that draws nothing from one whose pictures never reach the screen
        static uint64_t presented = 0;
        if (++presented == 1 || presented == 60 || presented == 600)
            LOGI("vulkan: %llu pictures presented (%s)", (unsigned long long)presented,
                 r == VK_SUCCESS ? "ok" : r == VK_SUBOPTIMAL_KHR ? "suboptimal" : "failed");
    }
    if (next) {
        {
            std::lock_guard<std::mutex> g(pw_.lock);
            pw_.queued = next;
            if (pw_.trace) pw_.queued_at[next % 64] = std::chrono::steady_clock::now();
        }
        pw_.wake.notify_one();
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !kSuboptimalRotated)) {
        swap_stale_ = true;
        swap_why_ = r == VK_SUBOPTIMAL_KHR ? "suboptimal at present" : "out of date at present";
    }
}

void VulkanBackend::ReleaseOldTextures() {
    constexpr uint64_t kSweepEvery = 60;    // presents between sweeps
    constexpr size_t kTexturesKept = 2048;  // no sweep below this many
    constexpr uint64_t kIdleFrames = 600;
    if (presents_ % kSweepEvery != 0) return;
    // smoothed lightmaps unused for ten seconds go whatever the count: up to 22 MB each, they piled up over a session
    // until the card's memory ran out (Windows then pages them over the bus, under 1 FPS). One drawn again is made
    // again on the worker, the title's lightmap drawn until it's ready
    for (auto& [k, t] : textures_)
        if ((t.lm || t.lm_job) && t.frame + kIdleFrames < presents_) {
            if (t.lm) Retire(t.lm);
            t.lm.reset();
            t.lm_job.reset();
        }
    // textures unused for ten seconds go, levels stream theirs in and out
    if (textures_.size() <= kTexturesKept) return;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.frame + kIdleFrames < presents_) {
            Retire(it->second.res);
            if (it->second.lm) Retire(it->second.lm);
            if (it->second.font) Retire(it->second.font);
            if (it->second.repl_img) Retire(it->second.repl_img);
            if (it->second.redraw_img) Retire(it->second.redraw_img);
            if (it->second.pack_img) Retire(it->second.pack_img);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

// the caches by size and what their images hold, then the device memory VMA has out, by heap
void VulkanBackend::ReportMemory() {
    auto mb = [](VkDeviceSize b) { return double(b) / 1048576.0; };
    auto size = [this](const ImageRef& im) -> VkDeviceSize {
        if (!im || !im->alloc) return 0;
        VmaAllocationInfo info;
        vmaGetAllocationInfo(vma_, im->alloc, &info);
        return info.size;
    };
    VkDeviceSize tex_b = 0, lm_b = 0;
    size_t lms = 0, idle = 0;
    for (const auto& [k, t] : textures_) {
        tex_b += size(t.res);
        if (t.lm) lms++, lm_b += size(t.lm);
        idle += t.frame + 600 < presents_;
    }
    VkDeviceSize tgt_b = 0;
    for (const auto& [k, t] : targets_) tgt_b += size(t.res) + size(t.fb) + size(t.zb) + size(t.ms) + size(t.wide);
    size_t lates;
    VkDeviceSize late_b = 0;
    {
        std::lock_guard<std::mutex> lock(late_lock_);
        lates = late_.size();
        for (const auto& [k, l] : late_) {
            late_b += size(l.down);
            for (const BufferRef& b : l.rb)
                if (b) late_b += b->size;
        }
    }
    size_t garbage = 0;
    for (const Frame& f : frames_) garbage += f.garbage.size();
    LOGR("mem: vulkan textures %zu %.1f MB (%zu unused 10 s), lightmaps %zu %.1f MB; targets %zu %.1f MB, used by "
         "address %zu; late readbacks %zu %.1f MB; garbage %zu",
         textures_.size(), mb(tex_b), idle, lms, mb(lm_b), targets_.size(), mb(tgt_b), target_used_.size(), lates,
         mb(late_b), garbage);
    LOGR("mem: vulkan pipelines %zu, blit %zu; shader blobs %zu, sources %zu; samplers %zu; program fields %zu; held %zu",
         psos_.size(), blit_psos_.size(), blobs_.size(), shader_src_.size(), samplers_.size(), fields_.size(),
         held_.size());
    VmaTotalStatistics st;
    vmaCalculateStatistics(vma_, &st);
    VmaBudget budget[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(vma_, budget);
    const VkPhysicalDeviceMemoryProperties* props;
    vmaGetMemoryProperties(vma_, &props);
    std::string heaps;
    for (uint32_t i = 0; i < props->memoryHeapCount; i++) {
        if (!budget[i].usage && !budget[i].statistics.blockBytes) continue;
        char t[160];
        std::snprintf(t, sizeof t, "; heap %u%s: blocks %.0f MB, process usage %.0f MB of budget %.0f MB", i,
                      props->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " (device)" : "",
                      mb(budget[i].statistics.blockBytes), mb(budget[i].usage), mb(budget[i].budget));
        heaps += t;
    }
    LOGR("mem: vulkan VMA %u allocations %.1f MB in %u blocks %.1f MB%s", st.total.statistics.allocationCount,
         mb(st.total.statistics.allocationBytes), st.total.statistics.blockCount, mb(st.total.statistics.blockBytes),
         heaps.c_str());
}

void VulkanBackend::ResetFrame() {
    Frame& f = CurrentFrame();
    if (f.fence && Completed() < f.fence) {
        auto perf_wait = PerfClock::now();
        WaitTimeline(f.fence);
        g_perf.wait += PerfMs(perf_wait);
    }
    GpuFrameDone();  // its fence passed: the frame this one drew before
    Adapt();
    vkResetCommandPool(dev_, f.pool, 0);
    if (!push_desc_) f.sets.Reset(dev_);
    f.fbs.Destroy(dev_);
    f.garbage.clear();
    f.used = 0;
    BeginCommands(f.cmd);
    Begin();
    GpuStamp(true);
    RecordQueryResets();
    EyeBegin();  // the frame to come's own draws
}

// a timestamp at the start (true) or end of one of the frame's own command buffers; the pools made the first time
void VulkanBackend::GpuStamp(bool start) {
    if (gpu_failed_ || (!start && !gpu_open_)) return;
    if (!gpu_pool_[0]) {
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, nullptr);
        std::vector<VkQueueFamilyProperties> fams(n);
        vkGetPhysicalDeviceQueueFamilyProperties(phys_, &n, fams.data());
        if (qfam_ >= n || !fams[qfam_].timestampValidBits || props_.limits.timestampPeriod <= 0) {
            gpu_failed_ = true;
            LOGI("vulkan: no GPU timestamps, Super fur shading Auto stays at its rate");
            return;
        }
        gpu_ns_per_tick_ = props_.limits.timestampPeriod;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = kGpuStamps;
        for (VkQueryPool& q : gpu_pool_) {
            if (vkCreateQueryPool(dev_, &qi, nullptr, &q) != VK_SUCCESS) {
                gpu_failed_ = true;
                return;
            }
            if (host_query_reset_) vkResetQueryPool(dev_, q, 0, kGpuStamps);
        }
        if (!host_query_reset_) std::fill(std::begin(gpu_dirty_), std::end(gpu_dirty_), true);
    }
    const uint32_t slot = uint32_t(frame_ % kFrames);
    uint32_t& n = gpu_stamps_[slot];
    if (start) {
        // without host query reset: this frame's pools reset by a command, the first time its slot's stamp is made
        if (std::exchange(gpu_dirty_[slot], false)) vkCmdResetQueryPool(cmd_, gpu_pool_[slot], 0, kGpuStamps);
        if (pass_pool_[slot] && std::exchange(pass_dirty_[slot], false))
            vkCmdResetQueryPool(cmd_, pass_pool_[slot], 0, kPassStamps);
        gpu_open_ = n + 2 <= kGpuStamps;
        if (gpu_open_) vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gpu_pool_[slot], n++);
    } else if (gpu_open_) {  // no start stamp (the pool full): no end stamp either, past the pool's end
        vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpu_pool_[slot], n++);
        gpu_open_ = false;
    }
}

// the frame in flight that last used this slot is done: its command buffers' times summed, the pool reset for this
// one, and Auto told
void VulkanBackend::GpuFrameDone() {
    // the time since the last frame's call, every frame, whether or not its GPU time is read
    const auto now = std::chrono::steady_clock::now();
    if (frame_done_t_ != std::chrono::steady_clock::time_point{}) {
        frame_ms_ = std::chrono::duration<double, std::milli>(now - frame_done_t_).count();
        frame_ms_smooth_ = frame_ms_smooth_ > 0 ? frame_ms_smooth_ + (frame_ms_ - frame_ms_smooth_) * 0.2 : frame_ms_;
    }
    frame_done_t_ = now;
    if (diag::Perf()) PassFrameDone(uint32_t(frame_ % kFrames));
    if (gpu_open_) return;  // the frame's command buffer began without its stamp being closed: none to read
    const uint32_t slot = uint32_t(frame_ % kFrames);
    uint32_t& n = gpu_stamps_[slot];
    if (!gpu_pool_[slot] || n < 2) {
        if (n && gpu_pool_[slot] && !host_query_reset_) gpu_dirty_[slot] = true;  // a stamp was written: reset before the next
        n = 0;
        return;
    }
    uint64_t t[kGpuStamps] = {};
    const uint32_t pairs = n / 2;
    const VkResult r = vkGetQueryPoolResults(dev_, gpu_pool_[slot], 0, pairs * 2, sizeof(t), t, sizeof(uint64_t),
                                             VK_QUERY_RESULT_64_BIT);
    if (host_query_reset_) vkResetQueryPool(dev_, gpu_pool_[slot], 0, kGpuStamps);
    else gpu_dirty_[slot] = true;
    n = 0;
    if (r != VK_SUCCESS) return;
    uint64_t ticks = 0;
    for (uint32_t i = 0; i < pairs; i++)
        if (t[2 * i + 1] > t[2 * i]) ticks += t[2 * i + 1] - t[2 * i];
    gpu_ms_ = double(ticks) * gpu_ns_per_tick_ / 1e6;
    gpu_ms_smooth_ = gpu_ms_smooth_ > 0 ? gpu_ms_smooth_ + (gpu_ms_ - gpu_ms_smooth_) * 0.2 : gpu_ms_;
    // XBE_PERF: the GPU's time a frame (its command buffers', the pictures' included) against the frame's, once a second
    if (diag::Perf() || diag::Bench()) {
        static double sum_gpu = 0, sum_frame = 0, most = 0, most_frame = 0;
        static uint32_t frames = 0;
        static auto since = now;
        sum_gpu += gpu_ms_;
        sum_frame += frame_ms_;
        most = std::max(most, gpu_ms_);
        most_frame = std::max(most_frame, frame_ms_);
        frames++;
        if (now - since >= std::chrono::seconds(1)) {
            LOGR("perf: gpu %.2f ms a frame (most %.2f), the frame %.2f ms (most %.2f, %.1f fps): busy %.0f%%",
                 sum_gpu / frames, most, sum_frame / frames, most_frame,
                 frames / std::chrono::duration<double>(now - since).count(),
                 sum_frame > 0 ? sum_gpu / sum_frame * 100 : 0.0);
            sum_gpu = sum_frame = most = most_frame = 0;
            frames = 0;
            since = now;
        }
    }
}

namespace {
// the waits were longer (15 / 180 / 120 / 120) while the measure counted pictures that never reached the screen
constexpr uint32_t kFurOverFrames = 5;    // frames over, less frames under since, before a step coarser (a hitch alone
                                          // doesn't step)
constexpr uint32_t kFurUnderFrames = 60;  // frames under in a row before a try finer
constexpr uint32_t kFurSettle = 30;       // frames after a step coarser before another step, either way (after a
                                          // try finer none: a try that fails steps back as soon as it can)
constexpr uint32_t kFurTrial = 60;        // a step back coarser within this many frames of a try finer: the try failed
constexpr uint32_t kFurHoldLeast = 60;    // the first wait before trying finer again after a try failed, doubling
constexpr uint32_t kFurHoldMost = 1200;   // the longest wait before trying finer again
constexpr double kPaceMissed = 0.95, kPaceMet = 0.98;  // a rate of its target's: missed, met (UpdatePace)
constexpr auto kPaceWindow = std::chrono::seconds(1);  // the rates are counted over this long
constexpr double kPaceSlackFrames = 1, kPaceSlackPictures = 2;  // what the window's ends may leave out
constexpr double kFurGpuBound = 0.8;      // the GPU's time a frame past this share of the time between frames
constexpr double kFurOver = 0.92, kFurUnder = 0.75;  // uncapped: the GPU's share of the time between frames
constexpr double kFurLighter = 0.85;  // the GPU's time under this share of a failed try's: a lighter scene, try again
constexpr double kFurSeenMissed = 0.95, kFurSeenMet = 0.99;  // uncapped: the share of queued pictures seen
}  // namespace

// whether the game keeps up, from this frame's numbers: the one answer AutoFurRate and AutoInterp go by
void VulkanBackend::UpdatePace() {
    const uint64_t wait = g_render_wait_ns.load(std::memory_order_relaxed);
    const double wait_ms = double(wait - render_wait_at_) / 1e6;
    render_wait_at_ = wait;
    // pictures queued and seen a frame, smoothed alike with the time between frames
    fur_drawn_ += (double(pics_drawn_ - fur_drawn_at_) - fur_drawn_) * 0.2;
    fur_seen_ += (double(pics_seen_ - fur_seen_at_) - fur_seen_) * 0.2;
    fur_drawn_at_ = pics_drawn_;
    fur_seen_at_ = pics_seen_;
    if (frame_ms_ <= 0 || frame_ms_smooth_ <= 0) {
        pace_ = {};
        pace_window_.clear();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    pace_window_.push_back({now, pics_seen_});
    while (pace_window_.size() > 2 && now - pace_window_[1].at >= kPaceWindow) pace_window_.pop_front();
    const double span = std::chrono::duration<double>(now - pace_window_.front().at).count();
    const double frames = double(pace_window_.size() - 1);
    const double seen = double(pics_seen_ - pace_window_.front().seen);
    const app::Settings& set = app::Get();
    const uint32_t pics = std::max(Pictures(), 1u);
    // in step with the refresh (InStep) the game holds its own rate under the pictures
    const bool in_step = swap_vsync_ && InStep() > 0;
    const uint32_t display = !swap_vsync_ ? 0 : in_step ? set.fps_cap : std::max(app::MonitorRefresh() / pics, 1u);
    const uint32_t fps = set.fps_cap && display ? std::min(set.fps_cap, display) : set.fps_cap ? set.fps_cap : display;
    Pace p;
    p.game_rate = span > 0 ? frames / span : 1000.0 / frame_ms_smooth_;
    p.game_target = fps;
    p.shown_rate = span > 0 ? seen / span : 0;
    p.shown_target = !fps ? 0 : in_step ? app::MonitorHz() : double(fps) * pics;
    p.gpu_share = gpu_ms_ / frame_ms_;
    p.render_share = std::clamp(1.0 - wait_ms / frame_ms_, 0.0, 1.0);
    // judged once the window is half full, against what the targets give over it, give or take the frame or pictures
    // at its ends (a picture's wait ends a refresh or two after it is queued)
    if (fps && span >= 0.5 * std::chrono::duration<double>(kPaceWindow).count()) {
        const double want_frames = p.game_target * span, want_seen = p.shown_target * span;
        p.game_behind = frames < want_frames * kPaceMissed - kPaceSlackFrames;
        p.game_ahead = frames >= want_frames * kPaceMet - kPaceSlackFrames;
        p.behind = p.game_behind || seen < want_seen * kPaceMissed - kPaceSlackPictures;
        p.ahead = p.game_ahead && seen >= want_seen * kPaceMet - kPaceSlackPictures;
    }
    pace_ = p;
}

void VulkanBackend::Adapt() {
    UpdatePace();
    AutoFurRate();
    AutoInterp();
}

namespace {
constexpr uint32_t kInterpOverFrames = 5;   // frames behind (less frames on time since) before a step down
constexpr uint32_t kInterpUnderFrames = 60; // frames ahead in a row before a try up
constexpr uint32_t kInterpSettle = 30;      // frames after a step down before another step
constexpr uint32_t kInterpTest = 60;        // frames after a step down before judging whether it helped
constexpr uint32_t kInterpTrial = 60;       // a step down within this many frames of a step up: the try up failed
constexpr uint32_t kInterpHoldLeast = 60, kInterpHoldMost = 1200;  // waits before trying again, doubling
constexpr double kInterpHelped = 1.03;      // the game's rate up by this much after a step down: it helped
constexpr double kInterpRenderBound = 0.9;  // the render thread busy past this share of the time between frames
}  // namespace

bool VulkanBackend::InterpAdapting() const {
    return app::kAdaptiveInterp && app::Get().adaptive_interp && swap_gen_ > 1 && !cap_ && HaveChain() && !minimised_;
}

// Adaptive frame interpolation (app::Settings::adaptive_interp). The pictures drawn between the game's frames cost
// the GPU and the render thread (each is the frame's draws again); when the game falls behind (UpdatePace) with
// either busy, a picture fewer a frame, down to the frame's own alone. Whether that helped is judged kInterpTest
// frames on: the game's rate no better and still behind, the pictures weren't what held it back (the game's own
// work), and the step goes back up, no step down again for a while (doubling each time). Ahead a second running, a
// try up, which a step down soon after makes wait twice as long the next time. The swap chain keeps its images for
// the setting's count: a step is no more than the next frame drawing fewer pictures. Without a target (uncapped, no
// vsync) the setting's count. It goes before adaptive fur shading, which steps coarser only once this is down to the
// frame's own picture and the game's own frames still miss their rate (AutoFurRate)
void VulkanBackend::AutoInterp() {
    const uint32_t was = interp_pics_;
    const auto changed = [&] {
        if (interp_pics_ == was) return;
        pic_slot_ = Pictures() - 1;  // the next frame's own slot, as Present set it
        pace_window_.clear();        // the target changes with the count: counted afresh
        if (diag::Perf() || AcquireTrace())
            LOGR("perf: adaptive frame interpolation: %u pictures a frame (game %.1f of %.1f FPS, pictures shown %.1f a "
                 "second of %.1f, GPU busy %.0f%%, render thread %.0f%%)",
                 interp_pics_, pace_.game_rate, pace_.game_target, pace_.shown_rate, pace_.shown_target,
                 pace_.gpu_share * 100, pace_.render_share * 100);
    };
    if (!InterpAdapting() || pace_.game_target <= 0) {
        interp_pics_ = swap_gen_;
        interp_over_ = interp_under_ = interp_settle_ = interp_test_ = 0;
        interp_since_up_ = ~0u;
        changed();
        return;
    }
    const bool fur_on = app::Get().dlss_fur_auto && shading_rate_;
    const bool gpu_bound = pace_.gpu_share > kFurGpuBound;
    // the first to go: down at once; up only once adaptive fur shading is back at full
    const bool may_up = !fur_on || fur_auto_ == 0;
    const bool over = pace_.behind && (gpu_bound || pace_.render_share > kInterpRenderBound);
    interp_over_ = over ? interp_over_ + 1 : interp_over_ ? interp_over_ - 1 : 0;
    interp_under_ = pace_.ahead ? interp_under_ + 1 : 0;
    if (interp_since_up_ != ~0u) interp_since_up_++;
    if (interp_hold_) interp_hold_--;
    if (interp_down_hold_) interp_down_hold_--;
    // the last step down judged: no better and still behind, it goes back
    if (interp_test_ && --interp_test_ == 0) {
        if (pace_.behind && pace_.game_rate < interp_test_rate_ * kInterpHelped && interp_pics_ < swap_gen_) {
            interp_pics_++;
            interp_down_hold_ = interp_down_hold_least_;
            interp_down_hold_least_ = std::min(interp_down_hold_least_ * 2, kInterpHoldMost);
            interp_over_ = interp_under_ = 0;
            changed();
            return;
        }
        interp_down_hold_least_ = kInterpHoldLeast;
    }
    if (interp_settle_) {
        interp_settle_--;
        return;
    }
    if (interp_over_ >= kInterpOverFrames && interp_pics_ > 1 && !interp_down_hold_) {
        const bool failed_up = interp_since_up_ <= kInterpTrial;
        if (failed_up) {  // the picture just added held the game back: no test needed
            interp_hold_least_ = std::min(interp_hold_least_ * 2, kInterpHoldMost);
            interp_hold_ = interp_hold_least_;
        }
        interp_since_up_ = ~0u;
        interp_pics_--;
        interp_over_ = interp_under_ = 0;
        interp_settle_ = kInterpSettle;
        interp_test_ = failed_up ? 0 : kInterpTest;
        interp_test_rate_ = pace_.game_rate;
        changed();
        return;
    }
    if (interp_since_up_ != ~0u && interp_since_up_ > kInterpTrial) {  // the try up held
        interp_hold_least_ = kInterpHoldLeast;
        interp_since_up_ = ~0u;
    }
    if (interp_pics_ < swap_gen_ && may_up && !interp_hold_ && !interp_test_ && interp_under_ >= kInterpUnderFrames) {
        interp_since_up_ = 0;
        interp_pics_++;
        interp_over_ = interp_under_ = 0;
        changed();
    }
}

// Adaptive fur shading (app::Settings::dlss_fur_auto). With a target (vsync, the display's rate a frame's pictures
// take, or the fps cap, whichever is lower) it goes by whether the screen gets the pictures it should a second (the
// target's frames times a frame's pictures, or the refresh in step with it), as CountShown counts them (with vsync the
// display's own count): a late game frame and frame generation's pictures missing the screen alike
// (while AutoInterp runs, the game's frames alone: the in-between pictures are its to drop first). Short of them a
// few frames running with the GPU busy most of them (a CPU missing it gains nothing from coarser fur), a step coarser;
// held a second running, a try finer, which a step back soon after makes wait twice as long the next time. Not the GPU's milliseconds against the
// target: a GPU with time to spare clocks down, and its frame stretches toward the target (a 3060 Ti at 165 Hz stayed
// at quarter with full fur holding the rate easily). Uncapped without vsync there is no target, and the GPU runs flat
// out, so its time is the measure: busy nearly all the time between frames, coarser for more frames; well under it a
// second running (the CPU holding the rate), finer. The rate changes pipelines alone: no hitch, nothing for DLSS to
// start over
void VulkanBackend::AutoFurRate() {
    if (!app::Get().dlss_fur_auto || !shading_rate_) {
        fur_auto_ = 0;  // turned on again, it starts from full
        std::memset(fur_failed_gpu_, 0, sizeof(fur_failed_gpu_));
        return;
    }
    if (frame_ms_ <= 0 || frame_ms_smooth_ <= 0) return;
    // while AutoInterp runs the in-between pictures go first: fur goes by the game's own frames alone (60, or 30 where
    // that's the target), coarser only once interpolation is down to the frame's own picture (or off, or held from stepping
    // down, one fewer having not helped); finer whenever the game's frames are on time, before interpolation goes up
    // With adaptive frame interpolation not running (off, kAdaptiveInterp), nothing else answers for in-between
    // pictures missing the screen: fur goes by the pictures shown as well as the game's frames (pace_.behind/ahead)
    const bool interp = InterpAdapting();
    const bool may_coarser = !interp || Pictures() <= 1 || interp_down_hold_;
    bool over, under;
    if (pace_.game_target > 0) {
        over = may_coarser && (interp ? pace_.game_behind : pace_.behind) && pace_.gpu_share > kFurGpuBound;
        under = interp ? pace_.game_ahead : pace_.ahead;
    } else {
        // no target: late pictures (ShowHeld's) short of those queued are frames missed too
        const bool missing = fur_drawn_ > 0 && fur_seen_ < fur_drawn_ * kFurSeenMissed;
        const bool all_seen = fur_seen_ >= fur_drawn_ * kFurSeenMet;
        over = (gpu_ms_ > frame_ms_ * kFurOver || missing) && gpu_ms_ > frame_ms_ * kFurGpuBound;
        under = gpu_ms_smooth_ < frame_ms_smooth_ * kFurUnder && all_seen;
    }
    if (fur_since_finer_ != ~0u) fur_since_finer_++;
    if (fur_hold_) fur_hold_--;
    for (int i = 0; i < 3; i++)
        if (fur_failed_gpu_[i] > 0 && ++fur_failed_age_[i] > kFurHoldMost) fur_failed_gpu_[i] = 0;
    const auto step = [&](int dir) {
        fur_auto_ = uint32_t(int(fur_auto_) + dir);
        fur_over_ = fur_under_ = 0;
        fur_settle_ = dir > 0 ? kFurSettle : 0;
        if (diag::Perf())
            LOGR("perf: adaptive fur shading: %s (GPU %.2f ms a frame, game %.1f of %.1f FPS, pictures shown %.1f a "
                 "second of %.1f, GPU busy %.0f%%, render thread %.0f%%)",
                 fur_auto_ == 0 ? "full" : fur_auto_ == 1 ? "half" : "quarter", gpu_ms_smooth_, pace_.game_rate,
                 pace_.game_target, pace_.shown_rate, pace_.shown_target, pace_.gpu_share * 100,
                 pace_.render_share * 100);
    };
    fur_over_ = over ? fur_over_ + 1 : fur_over_ ? fur_over_ - 1 : 0;  // a frame on time takes one back
    fur_under_ = under ? fur_under_ + 1 : 0;
    if (fur_settle_) {
        fur_settle_--;
        return;
    }
    if (fur_over_ >= kFurOverFrames && fur_auto_ < 2) {
        if (fur_since_finer_ <= kFurTrial) {  // the try finer didn't hold
            fur_hold_least_ = std::min(fur_hold_least_ * 2, kFurHoldMost);
            fur_hold_ = fur_hold_least_;
            fur_failed_gpu_[fur_auto_ + 1] = fur_tried_gpu_;  // the rate it goes back to
            fur_failed_age_[fur_auto_ + 1] = 0;
        }
        fur_since_finer_ = ~0u;
        step(+1);
        return;
    }
    if (fur_since_finer_ != ~0u && fur_since_finer_ > kFurTrial) {  // the try finer held
        fur_hold_least_ = kFurHoldLeast;
        fur_since_finer_ = ~0u;
        fur_failed_gpu_[fur_auto_ + 1] = 0;
    }
    // a scene that failed a try finer from here, still as heavy: a try would only miss frames again (a hitch and the
    // fur's look changing back and forth, the menu's characters every couple of seconds)
    const bool failed_here = fur_auto_ > 0 && fur_failed_gpu_[fur_auto_] > 0 &&
                             gpu_ms_smooth_ > fur_failed_gpu_[fur_auto_] * kFurLighter;
    if (fur_auto_ > 0 && !fur_hold_ && !failed_here && fur_under_ >= kFurUnderFrames) {
        fur_since_finer_ = 0;
        fur_tried_gpu_ = gpu_ms_smooth_;
        step(-1);
    }
}

// the watch onto a new swap chain (its present ids start again), or off one (null) once no wait is on it
void VulkanBackend::WatchSwap(VkSwapchainKHR sc) {
    std::unique_lock<std::mutex> g(pw_.lock);
    pw_.wake.wait(g, [&] { return !pw_.busy; });
    pw_.swap = sc;
    pw_.queued = pw_.waited = 0;
    pw_.last = {};
    pw_.shown = 0;
    if (!sc) return;
    SetWatchGap(1.0 / 60);
    pw_.trace = diag::Env("XBE_PRESENT_TRACE") != nullptr;
    if (pw_.trace)
        LOGR("present trace: monitor %.3f Hz, vsync %s, a picture shown %.2f ms or more after the last", app::MonitorHz(),
             swap_vsync_ ? "on" : "off", double(pw_.gap_ns.load()) / 1e6);
    if (!pw_.thread.joinable()) pw_.thread = std::thread([this] { WatchPresents(); });
}

// the least time a picture is on screen to be counted: with vsync half a refresh (a picture passed over ends with the
// next), without a quarter of the time pictures are meant to be apart (one queued late is up until the next is done)
void VulkanBackend::SetWatchGap(double spacing_s) {
    double gap;
    if (swap_vsync_) {
        const double hz = app::MonitorHz();
        gap = 0.5 / (hz > 1.0 ? hz : 60.0);
    } else {
        gap = 0.25 * std::clamp(spacing_s, 1.0 / 1000, 0.25);
    }
    pw_.gap_ns.store(int64_t(gap * 1e9), std::memory_order_relaxed);
}

void VulkanBackend::WatchPresents() {
    constexpr uint64_t kTimeout = 20'000'000;  // ns: a swap chain going waits no longer than this for the watch
    std::unique_lock<std::mutex> g(pw_.lock);
    for (;;) {
        pw_.wake.wait(g, [&] { return pw_.stop || (pw_.swap && pw_.waited < pw_.queued); });
        if (pw_.stop) return;
        const VkSwapchainKHR sc = pw_.swap;
        const uint64_t id = pw_.waited + 1;
        pw_.busy = true;
        g.unlock();
        const VkResult r = vkWaitForPresentKHR(dev_, sc, id, kTimeout);
        const auto now = std::chrono::steady_clock::now();
        g.lock();
        pw_.busy = false;
        pw_.wake.notify_all();
        if (pw_.swap != sc || r == VK_TIMEOUT) continue;
        pw_.waited = id;  // shown, or the swap chain out of date (passed over)
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) continue;
        const auto prev = pw_.last;
        const bool counted = prev == std::chrono::steady_clock::time_point{} ||
                             now - prev >= std::chrono::nanoseconds(pw_.gap_ns.load(std::memory_order_relaxed));
        if (counted) {
            pw_.shown++;
            pw_.last = now;
        }
        if (pw_.trace) {
            using ms = std::chrono::duration<double, std::milli>;
            const auto at = pw_.queued_at[id % 64];
            LOGR("present %llu: queued %.2f ms ago, done %.2f ms after the last counted, %llu queued since, %s",
                 (unsigned long long)id, ms(now - at).count(),
                 prev == std::chrono::steady_clock::time_point{} ? 0.0 : ms(now - prev).count(),
                 (unsigned long long)(pw_.queued - id), counted ? "counted" : "not counted");
        }
    }
}

// the pictures the display showed (PresentWatch), not the ones drawn: frame generation behind on the game's frames
// draws pictures it then can't show. Without present waits, those queued on time (Show) and the last of a late batch
// (ShowHeld)
void VulkanBackend::CountFps(uint32_t pictures) {
    fps_n_ += pictures;
    auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - fps_t_).count();
    if (el >= 0.5) {
        fps_ = fps_n_ / el;
        fps_n_ = 0;
        fps_t_ = now;
    }
}

// The frame's draws go to the GPU first; the swap chain image is acquired after, and only its picture and the overlay
// wait for it
void VulkanBackend::Present(const Surface& front) {
    // a new scene (a warp, the frontend's menu): the pictures between made so far are the one before's, and their
    // history has no place in this one -- without the reset they keep being mixed in, garbage that never goes away
    {
        static uint32_t scene_seen = app::SceneGeneration();
        if (const uint32_t scene = app::SceneGeneration(); scene != scene_seen) {
            scene_seen = scene;
            fg_reset_ = true;
            xr_fg_reset_ = true;
        }
    }
    held_since_ = {};
    ReadShot();
    light_ = false;  // foreseen again at the end for the next frame
    if (!std::exchange(world_fog_seen_, false)) std::memset(world_fog_, 0, sizeof(world_fog_));
    // XBE_PERF: the VR present's phases, where its time goes (the perf's "the rest")
    auto ph_t = PerfClock::now();
    double ph[6] = {};
    double xr_end = 0;
    auto ph_next = [&](int i) {
        ph[i] = PerfMs(ph_t);
        ph_t = PerfClock::now();
    };
    FlushRun();
    if (!std::exchange(hud_.rolled, false)) hud_.Roll(guest_w_);
    PerfScope perf_present{g_perf.present};
    if (cap_) {
        // g_hud_split: the HUD's elements, as the next frame places them
        static const char kAnchor[] = "-LMR";
        for (const auto& [id, e] : hud_.elements)
            if (!e.last.Empty())
                fprintf(cap_, "hud element %08X edge %c box %.1f %.1f %.1f %.1f against %u\n", id, kAnchor[e.anchor],
                        e.last.x0, e.last.y0, e.last.x1, e.last.y1, e.against);
        FinishCapture(front);
        // XBE_CAPTURE_FRAMES=N: one F3 captures N frames in a row, to compare frames that alternate
        if (cap_more_) {
            cap_more_--;
            cap_seq_++;
            StartCapture();
        }
    } else if ((g_capture.exchange(false) || BootCaptureDue()) && CaptureOn()) {
        const char* n = diag::Env("XBE_CAPTURE_FRAMES");
        cap_more_ = n ? uint32_t(std::max(1l, std::strtol(n, nullptr, 10)) - 1) : 0;
        cap_seq_ = 0;
        StartCapture();
    }
    if (g_mem_report.exchange(false)) ReportMemory();
    auto perf_t = PerfClock::now();
    CarryHeld();
    g_perf.p_held += PerfLap(perf_t);
    ph_next(0);
    if (g_record_dump.exchange(false)) SaveRecorded();
    // frame generation: the pictures Keep and Between took, in turn, its own last; else the front buffer alone. With
    // their notes for XBE_INTERP_RECORD
    std::vector<VkImageView> pictures;
    std::vector<Image*> sources;
    std::vector<std::string> notes;
    std::vector<Image*> masks;  // each source's highlights mask (MakeHdrMask), null without
    std::vector<Image*> copies;  // each source's 3D copy for HudApart, null without
    std::vector<Image*> rights, right_masks, right_copies;  // the right eye's of each, null without (stereoscopic 3D)
    ImageRef last, last_mask, last_right, last_right_mask;
    std::vector<uint32_t> slots;
    double spacing = 1.0;  // the time between two of the frame's pictures, in frames
    if (!gen_pics_.empty() && std::exchange(gen_frame_, false) && gen_taken_) {
        spacing = gen_step_;
        for (size_t i = 0; i < gen_pics_.size(); i++) {
            if (!(gen_taken_ >> i & 1)) continue;
            pictures.push_back(gen_pics_[i]->view);
            sources.push_back(gen_pics_[i].get());
            last_mask = i < gen_masks_.size() ? gen_masks_[i] : nullptr;
            masks.push_back(last_mask.get());
            copies.push_back(i < gen_3d_.size() ? gen_3d_[i].get() : nullptr);
            slots.push_back(uint32_t(i));
            notes.push_back(i + 1 < gen_pics_.size() || !gen_own_ ? interp::Note(uint32_t(i)) : "the frame's own");
            last = gen_pics_[i];
            const bool two = right_taken_ >> i & 1 && i < right_pics_.size();
            last_right = two ? right_pics_[i] : nullptr;
            last_right_mask = two && i < right_masks_.size() ? right_masks_[i] : nullptr;
            rights.push_back(last_right.get());
            right_masks.push_back(last_right_mask.get());
            right_copies.push_back(two && i < right_3d_.size() ? right_3d_[i].get() : nullptr);
        }
    }
    gen_taken_ = right_taken_ = 0;
    ResizeSwap();
    Target* t = EnsureTarget(front, false);
    if (pictures.empty() && t) {
        if (LatchCpuWrite(*t)) UploadTarget(*t, front);
        FinishFront(*t, &front_mask_, &front_3d_, int(pic_slot_));
        pictures.push_back(t->res->view);
        sources.push_back(t->res.get());
        masks.push_back(front_mask_.get());
        copies.push_back(front_3d_.get());
        last_mask = front_mask_;
        slots.push_back(pic_slot_);
        notes.push_back("the frame's own, alone");
        last = t->res;
    }
    // what each picture's DrawFrame shows: its source, or what DLSS or the motion view made of it
    std::vector<Image*> shows = sources;
    perf_t = PerfClock::now();
    fg_raw_ = fg_raw_right_ = nullptr;
    // the pictures as the game drew them (the right eye's, before the upscaler's replace them)
    const std::vector<Image*> right_drawn = rights;
    if (upscale_ && !MotionView() && !sources.empty()) Upscale(shows, rights, last_right, sources, copies, masks, right_copies, right_masks, slots, last);
    g_perf.p_dlss += PerfLap(perf_t);
    // VR: from here the pictures are shown by the presenter thread, one a display frame, while this one draws the next
    if (xr::Active() && !xr_presenter_.started) StartXrPresenter();
    bool xr_show = xr_presenter_.started && xr::Active();
    // FSR 3's frame generation: the picture between the frame before and this one, shown first
    perf_t = PerfClock::now();
    bool fg_made = false;
    bool xr_fg = false;
    uint32_t xr_between = 0;
    if (fg_on_ && !MotionView() && sources.size() == 1) {
        if (xr::Active()) {
            // made in the loop, after the overlay is drawn: the pictures it generates between are the game's own
            xr_fg = true;
            xr_between = std::clamp<uint32_t>(fg_between_, 1, fsr3::kMaxBetween);
            // the presenter's side makes them an eye each, the generator's images made here, the device idle
            if (xr_show && !shows.empty() && shows[0]) {
                // the eye's own motion when its pass was drawn this picture, as XrGenerateEye picks it: the slot's
                // holds what the swap left there, which may be another size than the eye's
                const MotionSlot& m = xr_motion_[0].drawn == presents_ + 1
                                          ? xr_motion_[0]
                                          : motion_[(slots.empty() ? 0 : slots[0]) % kMaxGen];
                if (m.depth && m.depth->w && m.depth->h && (m.depth->w > shows[0]->w || m.depth->h > shows[0]->h)) {
                    // a picture smaller than the render (another target's, a cut): no pictures between for this one
                    xr_fg = false;
                } else if (m.depth && m.depth->w && m.depth->h &&
                    !XrPrepareFrameGen(m.depth->w, m.depth->h, shows[0]->w, shows[0]->h)) {
                    LOG_FIRST(1, "frame generation: no FSR 3 for the VR pictures, the game's own instead (render %ux%u, picture "
                         "%ux%u)", m.depth->w, m.depth->h, shows[0]->w, shows[0]->h);
                    xr_fg = false;
                }
            }
        } else {
            fg_made = FrameGenerate(shows, masks, copies, sources, slots);
        }
    }
    if (fg_made) {
        const uint32_t between = std::clamp<uint32_t>(fg_between_, 1, fsr3::kMaxBetween);
        pictures.insert(pictures.begin(), between, VK_NULL_HANDLE);
        notes.insert(notes.begin(), between, fg_ngx_ ? "DLSS's picture between" : "FSR 3's picture between");
        spacing = 1.0 / double(between + 1);
        gen_step_ = spacing;
    }
    if (xr_fg) {
        // the generated pictures first (the picture nearest the one before), the frame's own last
        pictures.assign(xr_between + 1, VK_NULL_HANDLE);
        spacing = 1.0 / double(xr_between + 1);
        gen_step_ = spacing;
    }
    g_perf.p_dlss += PerfLap(perf_t);
    // kept past a remade target or frame generation's pictures going, for Redisplay; the one before goes with this
    // frame's garbage, once the GPU is done with it
    if (shown_ != last) Retire(std::exchange(shown_, std::move(last)));
    shown_mask_ = std::move(last_mask);
    if (shown_right_ != last_right) Retire(std::exchange(shown_right_, std::move(last_right)));
    shown_right_mask_ = std::move(last_right_mask);
    post_rt_ = 0;
    post_done_ = false;
    hdr_3d_rt_ = 0;
    hdr_part_n_ = -1;
    hdr_stale_ = false;
    occlusion_done_ = world_done_ = view_ok_ = many_views_ = false;
    fsr_copies_ = 0;
    fsr_solid_since_ = fsr_gave_up_ = false;
    // what each picture showed: the upscaler's result with the HUD drawn again over it, else its source
    // (XBE_MOTION_VIEW: the pictures as that shows them, motion vectors over them, as the record keeps them too)
    if (MotionView() && !sources.empty()) ShowMotion(shows, sources, slots);
    if (t && interp::Recording()) RecordPictures(shows, notes, t->gw, t->gh);
    if (pictures.empty()) pictures.push_back(VK_NULL_HANDLE);
    // the frame's pictures share out the time to the next frame, the first shown now; the time between frames is
    // measured
    auto now = std::chrono::steady_clock::now();
    double since = gen_last_ == decltype(gen_last_){} ? 1.0 : std::chrono::duration<double>(now - gen_last_).count();
    gen_last_ = now;
    if (since < 0.25) gen_period_ += (since - gen_period_) * 0.1;
    if (pw_.swap) SetWatchGap(gen_period_ * spacing);
    ApplyFade();
    if (ramp_dirty_) UploadGammaRamp();
    perf_t = PerfClock::now();
    Submit(false);
    ph_next(1);
    trace_main_ = fence_value_;
    trace_images_.clear();
    g_perf.p_submit += PerfLap(perf_t);

    // the overlay is laid out at the picture the frame composes (the render scale's, or the upscaler's output), as the
    // eye pass draws it
    if (xr::Active() && !shows.empty() && shows[0]) xr::SetEyeSize(shows[0]->w, shows[0]->h);
    BuildUi();
    g_perf.p_ui += PerfLap(perf_t);
    ph_next(2);
    // the composed pictures the presenter shows: at the frame's rendered size (render_percent and all). Once the
    // presenter is started the runtime's frames are its thread's alone, so a frame without them shows nothing new
    // rather than taking them back
    const bool xr_slots = xr_show && !shows.empty() && shows[0] && XrSlotsReady(shows[0]->w, shows[0]->h);
    Frame& f = CurrentFrame();
    uint64_t first = 0;  // the first picture's timeline value
    for (size_t i = 0; i < pictures.size(); i++) {
        // a picture coming due while these are drawn (one carried from the frame before) keeps its time
        if (present_apart_ && !defer_presents_) Show();
        uint32_t bi = 0;
        perf_t = PerfClock::now();
        const auto acquire_t = std::chrono::steady_clock::now();
        // VR: no image is acquired here, the presenter thread's is; the composition goes to the slot it is handed
        const bool acquired = xr_show || AcquireImage(bi, f.acquired[i]);
        const double pp_acq = PerfLap(perf_t);
        g_perf.p_acquire += pp_acq;
        if (AcquireTrace()) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acquire_t).count();
            if (ms > 20)
                LOGR("acquire trace: present %llu picture %zu of %zu waited %.1f ms for image %u (%s); pictures a frame "
                     "%u (adaptive %u, swap chain's %u), %zu images, %zu held, GPU done %llu of %llu",
                     (unsigned long long)presents_, i, pictures.size(), ms, bi, acquired ? "got" : "failed", Pictures(),
                     interp_pics_, swap_gen_, bb_.size(), held_.size(), (unsigned long long)Completed(),
                     (unsigned long long)fence_value_);
        }
        if (!acquired) break;
        BeginCommands(f.present[i]);
        auto at = [i](const std::vector<Image*>& v) { return i < v.size() ? v[i] : nullptr; };
        shot_wait_ = i + 1 < pictures.size();
        if (xr_show && i == 0) RecordPanel();
        if (xr_show) {
            // VR: the picture composed into a slot here and handed over; the presenter draws it into the headset's
            // image on the display's frame, so this tick's drawing is not held back by that wait
            uint32_t slot = 0;
            if (xr_fg) {
                // The pictures between are made from the game's own, as the monitor's generation makes them: the flow
                // sees the picture the game drew, not the composition of it (its gamma, its sharpening, the overlay
                // over it). What is made is composed like any picture after, overlay and all, and it and the frame's
                // own go over together in the order the display shows them.
                if (i != 0) {
                    SubmitPicture(0, f.acquired[i]);  // its commands were the first picture's
                    continue;
                }
                Image* left = at(shows);
                Image* right = at(rights);
                uint32_t made_slot[fsr3::kMaxBetween] = {};
                uint32_t n = 0;
                // the frame's own slot first: the made pictures are made from its picture and its slot holds them
                const bool have = left && xr_slots && XrTakeSlot(slot);
                if (have) {
                    const uint32_t pic_slot = slots.empty() ? 0 : slots[0];
                    // the time the two pictures are apart, measured once: a generator an eye, each told the same, or
                    // the second one's would be the microseconds since the first's and its flow would run at that rate
                    const auto fg_now = std::chrono::steady_clock::now();
                    float picture_ms = std::chrono::duration<float, std::milli>(fg_now - xr_fg_last_).count();
                    if (!(picture_ms > 0 && picture_ms < 1000)) picture_ms = 16.7f;
                    xr_fg_last_ = fg_now;
                    bool made = right != nullptr;
                    for (uint32_t eye = 0; eye < 2 && made; eye++)
                        made = XrGenerateEye(eye, eye ? *right : *left, eye ? at(right_masks) : at(masks),
                                             eye ? (fg_raw_right_ ? fg_raw_right_ : at(right_copies)) : (fg_raw_ ? fg_raw_ : at(copies)),
                                             eye ? (i < right_drawn.size() ? right_drawn[i] : nullptr) : at(sources), slot, pic_slot,
                                             picture_ms);
                    // the picture before is this one now: no reset the frame after (both eyes saw the same reset)
                    if (made) xr_fg_reset_ = false;
                    // each made picture composed into a slot of its own, so the screen pass draws it as the frame's
                    for (uint32_t k = 0; k < xr_between && made; k++) {
                        uint32_t gs = 0;
                        if (!XrTakeSlot(gs)) break;
                        XrCompose(gs, xr_fg_show_[slot][0][k], xr_fg_show_[slot][1][k], at(masks), at(right_masks));
                        made_slot[n++] = gs;
                    }
                    XrCompose(slot, left, right, at(masks), at(right_masks));  // the frame's own, last
                }
                const double pp_draw = PerfLap(perf_t);
                g_perf.p_frame += pp_draw;
                SubmitPicture(0, f.acquired[i]);
                const double pp_sub = PerfLap(perf_t);
                g_perf.p_submit += pp_sub;
                // the made pictures first (the one nearest the picture before), the frame's own last, each holding its
                // slot until the display has shown it
                for (uint32_t k = 0; k < n; k++) XrQueue(made_slot[k], fence_value_, true);
                if (have) XrQueue(slot, fence_value_, right != nullptr);
                pics_drawn_ += n + (have ? 1u : 0u);
                CountShown(n + (have ? 1u : 0u));
                continue;
            }
            if (xr_slots && XrTakeSlot(slot)) {
                XrCompose(slot, at(shows), at(rights), at(masks), at(right_masks));
                const double pp_draw = PerfLap(perf_t);
                g_perf.p_frame += pp_draw;
                SubmitPicture(0, f.acquired[i]);
                const double pp_sub = PerfLap(perf_t);
                g_perf.p_submit += pp_sub;
                // the composition's timeline value the presenter waits out
                XrQueue(slot, fence_value_, at(rights) != nullptr);
                pics_drawn_++;
                CountShown(1);
            } else {
                // the runtime has every slot and is behind: the picture is dropped, the game's tick is not held
                SubmitPicture(0, f.acquired[i]);  // the command buffer open, nothing in it
                static auto last = std::chrono::steady_clock::now();
                static uint32_t dropped = 0;
                dropped++;
                if (const auto t = std::chrono::steady_clock::now(); t - last >= std::chrono::seconds(2)) {
                    if (diag::Perf()) LOGR("openxr: %u VR pictures dropped (every picture a slot is taken for is shown)", dropped);
                    dropped = 0;
                    last = t;
                }
            }
            continue;
        }
        if (xr_fg) {
            if (i == 0) {
                // the game's eyes drawn once, then FSR 3's pictures between them from the side by side pair
                const bool eyes = RenderEyePictures(at(shows), at(rights), true, at(masks), at(right_masks));
                const bool made = eyes && XrFrameGenerate(slots.empty() ? 0 : slots[0]);
                if (made && xr_sbs_outs_[0]) ShowProjectionSbs(*xr_sbs_outs_[0], bi);
                else if (xr_sbs_color_) ShowProjectionSbs(*xr_sbs_color_, bi);
            } else if (i < xr_between && xr_sbs_outs_[i]) {
                ShowProjectionSbs(*xr_sbs_outs_[i], bi);
            } else if (xr_sbs_color_) {
                ShowProjectionSbs(*xr_sbs_color_, bi);
            }
        } else if (xr::Active()) {
            ShowProjection(at(shows), at(rights), bi, true, at(masks), at(right_masks));
        } else {
            ShowPicture(at(shows), at(rights), bi, true, at(masks), at(right_masks));
        }
        shot_wait_ = false;
        const double pp_draw = PerfLap(perf_t);
        g_perf.p_frame += pp_draw;
        const auto offset = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(gen_period_ * spacing * double(i)));
        if (defer_presents_) {
            // submitted when the frame's own command buffer is done (SubmitHeld)
            EndRendering();
            vkEndCommandBuffer(cmd_);
            Held h{bi, now + offset, trace_main_, offset};
            h.cmd = f.present[i];
            h.wait = f.acquired[i];
            h.slot = uint32_t(frame_ % kFrames);
            held_.push_back(h);
            if (AcquireTrace()) trace_images_ += std::to_string(bi) + "@held ";
            continue;
        }
        SubmitPicture(bi, f.acquired[i]);
        const double pp_sub = PerfLap(perf_t);
        g_perf.p_submit += pp_sub;
        if (AcquireTrace()) trace_images_ += std::to_string(bi) + "@" + std::to_string(fence_value_) + " ";
        if (xr::Active()) {
            // VR: each of the frame's pictures is a frame of the headset's own, released and ended now; the next one's
            // xrWaitFrame paces it (two at 120 Hz fill a 60 Hz game tick). Nothing is held for a later show.
            auto xr_end_t = PerfClock::now();
            xr::EndFrame(bi);
            const double pp_end = PerfMs(xr_end_t);
            xr_end += pp_end;
            if (diag::Perf() && presents_ % 10 == 0)
                LOGR("perf: XR picture %zu of %zu: acquire %.2f, draw %.2f, submit %.2f, end %.2f ms", i,
                     pictures.size(), pp_acq, pp_draw, pp_sub, pp_end);
            pics_drawn_++;
            CountShown(1);
            continue;
        }
        if (!i) first = fence_value_;
        // timed from the GPU finishing the first with V-Sync too: a GPU slower than the pictures' spacing (Lab, 11 ms a
        // frame at 120) had both ready in one refresh, and the compositor showed the later alone (present trace: done
        // 1-2 ms apart). XBE_GEN_GPU_TIMED=0: with V-Sync timed from their submission, as before
        static const bool vsync_timed = [] {
            const char* e = diag::Env("XBE_GEN_GPU_TIMED");
            return !(e && *e == '0');
        }();
        held_.push_back({bi, now + offset, i && (!swap_vsync_ || vsync_timed) ? first : 0, offset});
        held_.back().value = fence_value_;
        held_.back().made = std::chrono::steady_clock::now();
    }
    PublishPanel();  // the loop's submissions are in: the presenter may take the panel drawn with them
    if (AcquireTrace())
        LOGR("acquire trace: present %llu: %zu pictures, pictures a frame %u, %zu held after, %s; submitted %llu (main "
             "%llu), GPU done %llu, images %s",
             (unsigned long long)presents_, pictures.size(), Pictures(), held_.size(), upscale_ ? (fsr3_on_ ? "FSR 3.1" : "DLSS") : "no upscaler",
             (unsigned long long)fence_value_, (unsigned long long)trace_main_, (unsigned long long)Completed(),
             trace_images_.c_str());
    ph_next(3);
    DeliverReports();
    {
        auto perf_swap = PerfClock::now();
        Show();
        g_perf.swap += PerfMs(perf_swap);
    }
    ph_next(4);

    presents_++;
    app::g_heartbeat.fetch_add(1, std::memory_order_relaxed);
    presents_seen_.store(presents_);
    frame_++;
    shown_base_ += std::max<size_t>(sources.size(), 1);
    pic_slot_ = Pictures() - 1;
    if (diag::Env("XBE_FRAME_LOG"))
        LOGI("frame %llu: %u draws, %u opaque, %u counted, %zu reports left", (unsigned long long)presents_,
             frame_draws_, frame_opaque_, frame_counted_, reports_.size());
    frame_draws_ = frame_opaque_ = frame_counted_ = 0;
    kept_runs_.clear();
    kept_draws_.clear();
    pass_serial_ = 0;
    perf_t = PerfClock::now();
    EndShadingFrame();
    ReleaseOldTextures();
    ResetFrame();
    g_perf.p_end += PerfLap(perf_t);
    dlss_src_ = {};  // the pictures they point at are this Present's
    dlss_src_right_ = {};
    if (diag::Perf()) LogPerf();
    ApplySettings();
    pic_slot_ = Pictures() - 1;  // frame generation by FSR 3 may have changed the count
    light_ = LightAhead();
    ph_next(5);
    static uint32_t ph_n = 0;
    if (xr::Active() && diag::Perf() && ++ph_n % 30 == 0)
        LOGR("perf: VR present ms: prologue %.2f, sources+submit %.2f, ui %.2f, pictures %.2f (xr end %.2f), show "
             "%.2f, end %.2f", ph[0], ph[1], ph[2], ph[3], xr_end, ph[4], ph[5]);
}

// the title held: its last picture again under the overlay, a frame with no draws of its own, blurred a little more as
// the hold goes on
// g_fade into the gamma ramp, the picture's last step on its way to the window
void VulkanBackend::ApplyFade() {
    float fade = std::clamp(g_fade.load(std::memory_order_relaxed), 0.0f, 1.0f);
    if (fade == fade_) return;
    fade_ = fade;
    ramp_dirty_ = true;
}

void VulkanBackend::Redisplay(bool blur) {
    constexpr float kBlurSeconds = 0.11f, kBlurSpread = 1.5f;  // to full, and a tap's reach in half size pixels
    using Clock = std::chrono::steady_clock;
    if (blur && held_since_ == Clock::time_point{}) held_since_ = Clock::now();
    float k = blur ? std::min(std::chrono::duration<float>(Clock::now() - held_since_).count() / kBlurSeconds, 1.0f) : 0.0f;
    k = k * k * (3.0f - 2.0f * k);
    ReadShot();
    ShowHeld();
    ResizeSwap();
    ApplyFade();
    if (ramp_dirty_) UploadGammaRamp();
    Submit(false);
    BuildUi();
    if (xr::Active() && !xr_presenter_.started) StartXrPresenter();
    const bool xr_show = xr_presenter_.started && xr::Active();
    Frame& f = CurrentFrame();
    uint32_t bi = 0;
    uint32_t shown = 0;
    const auto acquire_t = std::chrono::steady_clock::now();
    const bool got = xr_show || AcquireImage(bi, f.acquired[0]);
    if (AcquireTrace()) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acquire_t).count();
        if (ms > 20)
            LOGR("acquire trace: redisplay waited %.1f ms for image %u (%s); pictures a frame %u, %zu images",
                 ms, bi, got ? "got" : "failed", Pictures(), bb_.size());
    }
    if (got) {
        BeginCommands(f.present[0]);
        if (xr_show) RecordPanel();
        auto blurred = [&](const ImageRef& from, int eye) -> Image* {
            if (!from) return nullptr;
            Transition(*from, kRead);  // a remade target copied its picture out of it
            if (k <= 0.0f) return from.get();
            const uint32_t w = std::max(from->w / 2, 1u), h = std::max(from->h / 2, 1u);
            for (ImageRef* im : {&menu_blur_[0], &menu_blur_[1 + eye]}) {
                if (*im && (*im)->w == w && (*im)->h == h) continue;
                if (*im) Retire(std::move(*im));
                *im = NewImage({.fmt = kBgra, .w = w, .h = h,
                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT});
                if (!*im) return from.get();
            }
            Image &half = *menu_blur_[0], &to = *menu_blur_[1 + eye];
            const float p[8] = {1.0f / w, 1.0f / h, kBlurSpread * k, 0};
            const VkImageView from_picture[3] = {from->Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE};
            Pass(kMenuBlurGlsl, "hblur", kBgra, half, w, h, from_picture, p, -1);
            Transition(half, kRead);
            const VkImageView from_half[3] = {half.Sampled(), VK_NULL_HANDLE, VK_NULL_HANDLE};
            Pass(kMenuBlurGlsl, "vblur", kBgra, to, w, h, from_half, p, -1);
            Transition(to, kRead);
            return &to;
        };
        Image* pic = blurred(shown_, 0);
        Image* right = StereoOn() ? blurred(shown_right_, 1) : nullptr;
        if (xr_show) {
            // the held picture handed to the presenter as the game's are: one a display frame, the menu at 120
            // the slot's size is the picture's own, not the blurred half size the menu draws from
            uint32_t slot = 0;
            const bool ok = pic && shown_ && XrSlotsReady(shown_->w, shown_->h) && XrTakeSlot(slot);
            if (ok) XrCompose(slot, pic, right, shown_mask_.get(), shown_right_mask_.get(), pic == shown_.get());
            SubmitPicture(0, f.acquired[0]);
            if (ok) {
                XrQueue(slot, fence_value_, right != nullptr);
                shown = 1;
            } else if (!pic) {
                // no picture yet (the welcome screen): a frame of black all the same, as the runtime's session only
                // starts for an app that polls and begins frames, and the panel rides on them
                XrQueueImages(nullptr, nullptr, fence_value_);
            }
        } else {
            if (xr::Active())
                ShowProjection(pic, right, bi, pic == shown_.get(), shown_mask_.get(), shown_right_mask_.get());
            else
                ShowPicture(pic, right, bi, pic == shown_.get(), shown_mask_.get(), shown_right_mask_.get());
            SubmitPicture(bi, f.acquired[0]);
            QueuePresent(bi);
            shown = 1;
        }
    }
    PublishPanel();
    frame_++;
    ResetFrame();
    pics_drawn_ += shown;
    CountShown(shown);  // queued at once, not held
    ApplySettings();
}

// every target made again at the scale and samples, keeping its picture: a texture the title drew once (an
// environment map) is read from its target for the rest of the level, and guest memory never had it
void VulkanBackend::RemakeTargets(app::Scale scale, app::Scale aside, uint32_t samples) {
    std::unordered_map<uint64_t, Target> old;
    old.swap(targets_);
    bound_rt_ = bound_ds_ = nullptr;
    EyeForget();
    for (auto& [key, o] : old) ResolveSamples(o);
    scale_ = scale;
    aside_ = aside;
    msaa_ = samples;
    VkPipeline depth_pso = EnsureDepthCopyPipeline();
    for (auto& [key, o] : old) {
        for (ImageRef* r : {&o.res, &o.ms, &o.fb, &o.zb, &o.wide}) {
            if (*r) Retire(*r);
        }
        Target t;
        t.depth = o.depth;
        t.gw = o.gw;
        t.gh = o.gh;
        t.fmt = o.fmt;
        t.data = o.data;
        if (!CreateTargetResource(t)) continue;
        CreateSampledTarget(t);
        if (t.depth) {
            if (depth_pso) DrawDepthCopy(o, t, depth_pso);
        } else {
            WriteRes(t, true);
            Transition(*o.res, kRead);
            SetBlitTarget(*t.res, t.w, t.h);
            float uv[4] = {0, 0, 1, 1};
            uint32_t taps = uint32_t(std::ceil(std::max(float(o.w) / t.w, 1.0f) - kTapsSlack));
            Blit(o.res->view, uv, {.alpha = true, .taps = taps, .rtv = t.fmt});
        }
        t.data = o.data;
        t.bytes = o.bytes;
        t.epoch = o.epoch;
        t.sig = o.sig;
        t.drawn = o.drawn;
        t.guest = o.guest;
        t.read = std::move(o.read);
        targets_[key] = std::move(t);
    }
    bound_rt_ = bound_ds_ = nullptr;
    LOGI("vulkan: %zu targets made again at render scale %.3f x %.3f (others %.3f x %.3f), %ux msaa", targets_.size(),
         scale_.x, scale_.y, aside_.x, aside_.y, msaa_);
}

void VulkanBackend::ApplySettings() {
    // VR theater mode: the setting's pictures a frame may have moved since the screen was made (the menu's frame rate)
    if (xr::Active()) {
        const uint32_t gen = std::clamp<uint32_t>(app::Get().frame_generation, 1, kMaxGen);
        if (gen != swap_gen_) {
            swap_gen_ = gen;
            interp_pics_ = gen;
            LOGI("vulkan: XR screen now %u pictures a frame", swap_gen_);
        }
    }
    UpdateUpscaler();
    UpdateFrameGen();
    const app::Scale upscaled = UpscaleScale();
    const app::Scale want = upscaled.x > 0 ? upscaled : app::RenderScale(guest_w_, guest_h_);
    const app::Scale aside = AsideScale(want);
    uint32_t samples = WantSamples();
    if (std::fabs(want.x - scale_.x) > 1e-4f || std::fabs(want.y - scale_.y) > 1e-4f ||
        std::fabs(aside.x - aside_.x) > 1e-4f || std::fabs(aside.y - aside_.y) > 1e-4f || samples != msaa_) {
        Flush();
        RemakeTargets(want, aside, samples);
    }
    CheckWarmUp();
}

// the target resolved, then shrunk with o when it is not guest sized BGRA; res null on failure
VulkanBackend::CopySource VulkanBackend::PrepareCopySource(Target& t, const ShrinkOptions& o) {
    ResolveSamples(t);
    CopySource out{t.res.get(), nullptr};
    if (t.w != t.gw || t.h != t.gh || t.fmt != kBgra) {
        out.down = Shrink(*t.res, t.res->Sampled(), t.gw, t.gh, o);
        out.res = out.down.get();
    } else {
        Transition(*t.res, kSrc);
    }
    return out;
}

// long unused: the title freed it and other data is at this address now
bool VulkanBackend::TargetStale(uint32_t data) const {
    auto it = target_used_.find(data);
    uint64_t used = it == target_used_.end() ? 0 : it->second;
    return frame_ - used > kStaleFrames;
}

// the CPU reads a surface the GPU drew: bring the pixels back
void VulkanBackend::Sync(uint32_t data, uint32_t) {
    FlushRun();
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || !it->second.drawn || TargetStale(data)) return;
    PerfScope perf_sync{g_perf.sync};
    g_perf.syncs++;
    if (diag::Perf()) {
        LOG_FIRST(16, "perf: read-back of %08X (%ux%u guest, %ux%u host)", data, it->second.gw, it->second.gh,
                  it->second.w, it->second.h);
    }
    Target& t = it->second;
    // src.down, when there is one, stays alive until ReadBack is done
    CopySource src = PrepareCopySource(t, {});
    if (!src.res) return;
    std::vector<uint8_t> px;
    if (!ReadBack(*src.res, t.gw, t.gh, px)) return;
    // color targets are 32 bit linear in guest memory, the pitch rounds to 64 bytes
    uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    t.read = std::move(px);
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

// A save state copies guest memory, where a surface drawn and never locked holds whatever was there before: a state
// loaded in another run had noise for Conker's light probes. The live targets stay as they are (drawn, at their size);
// one whose memory was written since it was last matched has other data there now and is left alone
void VulkanBackend::SyncAll() {
    FlushRun();
    std::vector<std::pair<uint64_t, Target*>> drawn;  // by the frame last used: of two that overlap, the newer first
    for (auto& [key, t] : targets_)
        if (t.drawn && t.res && t.guest.width) drawn.push_back({target_used_[t.data], &t});
    std::sort(drawn.begin(), drawn.end(), [](auto& a, auto& b) { return a.first > b.first; });
    for (auto& [used, t] : drawn) {
        if (MemSig(t->data, t->bytes) != t->sig) continue;
        CopySource src = PrepareCopySource(*t, {});
        std::vector<uint8_t> px;
        if (!src.res || !ReadBack(*src.res, t->gw, t->gh, px)) continue;
        StoreBgra(t->guest, px.data(), static_cast<uint8_t*>(kernel::HostPtr(t->data)));
        t->read.clear();
        t->sig = MemSig(t->data, t->bytes);
    }
}

// A NOOVERWRITE lock: the console reads whatever the GPU has finished, so a surface locked every frame gets the newest
// finished copy (a frame or two old) and the CPU never waits on the GPU; one locked now and then still waits in Sync
void VulkanBackend::SyncLate(uint32_t data) {
    FlushRun();
    if (!DeliverLate(data)) Sync(data, 0);
    RecordLate(data);
}

bool VulkanBackend::DeliverLate(uint32_t data) {
    std::lock_guard lock(late_lock_);
    auto it = late_.find(data);
    if (it == late_.end()) return false;
    Late& l = it->second;
    uint64_t done = Completed();
    uint64_t now = presents_seen_.load();
    int best = -1;
    for (int i = 0; i < kFrames; i++) {
        bool finished = l.fence[i] && l.fence[i] <= done;
        bool recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        bool newest = best < 0 || l.fence[i] > l.fence[best];
        if (finished && recent && newest) best = i;
    }
    if (best < 0) {
        if (diag::Perf()) {
            LOG_FIRST(16, "perf: late %08X nothing finished: done %llu now %llu, slots %llu/%llu %llu/%llu %llu/%llu",
                      data, (unsigned long long)done, (unsigned long long)now, (unsigned long long)l.fence[0],
                      (unsigned long long)l.frame[0], (unsigned long long)l.fence[1], (unsigned long long)l.frame[1],
                      (unsigned long long)l.fence[2], (unsigned long long)l.frame[2]);
        }
        return false;
    }
    if (l.fence[best] > l.delivered) {
        const Buffer& rb = *l.rb[best];
        vmaInvalidateAllocation(vma_, rb.alloc, 0, VK_WHOLE_SIZE);
        uint32_t pitch = GuestPitch(l.gw);
        uint8_t* dst = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(dst + size_t(y) * pitch, rb.map + size_t(y) * l.gw * 4, l.gw * 4);
        l.delivered = l.fence[best];
    }
    return true;
}

// a slot set for another size: its buffers go with the frame
void VulkanBackend::ResetLate(Late& l, const Target& t) {
    for (auto& r : l.rb) {
        if (r) Retire(r);
    }
    if (l.down) Retire(l.down);
    l = Late{};
    l.gw = t.gw;
    l.gh = t.gh;
}

// the target as a guest sized BGRA copy source, shrunk into l.down when it is not one already
Image* VulkanBackend::PrepareLateSource(Target& t, Late& l) {
    CopySource src = PrepareCopySource(t, {.into = l.down});
    if (src.down) l.down = src.down;
    return src.res;
}

// src into the readback buffer of the slot, made on first use
void VulkanBackend::RecordLateCopy(Late& l, uint32_t slot, Image& src) {
    if (!l.rb[slot]) {
        l.rb[slot] = NewBuffer(uint64_t(l.gw) * l.gh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        if (!l.rb[slot]) return;
    }
    Transition(src, kSrc);
    Barrier();
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {l.gw, l.gh, 1};
    vkCmdCopyImageToBuffer(cmd_, src.image, kSrc, l.rb[slot]->buf, 1, &r);
    HostBarrier();
    l.fence[slot] = fence_value_ + 1;  // the next Submit carries it
    l.frame[slot] = presents_;
    l.next = (slot + 1) % kFrames;
}

void VulkanBackend::RecordLate(uint32_t data) {
    FlushRun();
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || TargetStale(data)) return;
    Target& t = it->second;
    PerfScope perf_sync{g_perf.sync};
    g_perf.lates++;
    // what DeliverLate or Sync left in guest memory is no CPU write to upload back
    t.sig = MemSig(t.data, t.bytes);
    t.read.clear();
    std::lock_guard lock(late_lock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh) {
        if (diag::Perf()) LOG_FIRST(16, "perf: late %08X ring reset, %ux%u -> %ux%u", data, l.gw, l.gh, t.gw, t.gh);
        ResetLate(l, t);
    }
    // a copy for a later lock, unless the GPU is a whole ring behind
    uint32_t slot = l.next;
    if (l.fence[slot] > Completed()) return;
    Image* src = PrepareLateSource(t, l);
    if (!src) return;
    RecordLateCopy(l, slot, *src);
}

// filters src (through view) into a w x h BGRA image, left as a copy source; o.into is drawn over again when given
ImageRef VulkanBackend::Shrink(Image& src, VkImageView view, uint32_t w, uint32_t h, const ShrinkOptions& o) {
    g_perf.shrinks++;
    ImageRef down = o.into;
    if (!down) {
        down = NewImage({.w = w, .h = h,
                         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT});
        if (!down) return nullptr;
    }
    Transition(src, kRead);
    SetBlitTarget(*down, w, h);
    float uv[4] = {0, 0, 1, 1};
    Blit(view, uv, {.alpha = true, .taps = o.taps, .mul = o.mul});
    Transition(*down, kSrc);
    return down;
}

// a BGRA copy source to the CPU, rows packed; waits for the GPU
bool VulkanBackend::ReadBack(Image& im, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    uint64_t bytes = uint64_t(w) * h * 4;
    BufferRef rb = NewBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    if (!rb) return false;
    Transition(im, kSrc);
    Barrier();
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd_, im.image, kSrc, rb->buf, 1, &r);
    HostBarrier();
    Flush();
    vmaInvalidateAllocation(vma_, rb->alloc, 0, VK_WHOLE_SIZE);
    out.assign(rb->map, rb->map + bytes);
    return true;
}

void VulkanBackend::CapSave(const CapImage& img, const char* name) {
    ImageRef down = Shrink(*img.res, img.view, img.w, img.h, {.mul = img.mul});
    std::vector<uint8_t> px;
    if (!down || !ReadBack(*down, img.w, img.h, px)) return;
    WriteBmp(cap_dir_ / (std::string(name) + ".bmp"), px, img.w, img.h);
}

// XBE_CAPTURE_FULL=1: at the target's own size, upscaled as drawn, rather than the console's
void VulkanBackend::CapSave(Target& t, const char* name) {
    static const bool full = diag::Env("XBE_CAPTURE_FULL") && std::atoi(diag::Env("XBE_CAPTURE_FULL"));
    ResolveSamples(t);
    CapSave({.res = t.res.get(), .view = t.res->Sampled(), .w = full ? t.w : t.gw, .h = full ? t.h : t.gh}, name);
}

// XBE_CAPTURE_VS=<hex shader handle>, XBE_CAPTURE_RT=<hex surface address>: the color and depth targets before each
// draw with that vertex shader or into that surface, and before the draw after the last of them
void VulkanBackend::CapAround(const State& s) {
    static const char* env = diag::Env("XBE_CAPTURE_VS");
    static const char* env_rt = diag::Env("XBE_CAPTURE_RT");
    if (!env && !env_rt) return;
    static const uint32_t vs = env ? uint32_t(std::strtoul(env, nullptr, 16)) : 0;
    static const uint32_t rt = env_rt ? mem::VirtualFromPhysical(uint32_t(std::strtoul(env_rt, nullptr, 16))) : 0;
    bool match = (env && s.vs_handle == vs) || (env_rt && s.rt.header && mem::VirtualFromPhysical(s.rt.data) == rt);
    if (!match && !cap_after_) return;
    cap_after_ = match;
    char name[48];
    if (Target* t = FindTarget(s.rt, false)) {
        snprintf(name, sizeof(name), "%04u_pre_%08X", cap_i_, t->data);
        CapSave(*t, name);
    }
    if (Target* z = FindTarget(s.zs, true)) {
        snprintf(name, sizeof(name), "%04u_pre_%08X_z", cap_i_, z->data);
        CapSave(*z, name);
    }
}

// the frame moves to another target: save the one it leaves
void VulkanBackend::CapStep(const Surface& rt) {
    uint32_t d = rt.header ? mem::VirtualFromPhysical(rt.data) : 0;
    if (d == cap_rt_) return;
    auto it = targets_.find(TargetMapKey(cap_rt_, false));
    if (cap_rt_ && it != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X", cap_i_, cap_rt_);
        CapSave(it->second, name);
    }
    auto z = targets_.find(TargetMapKey(cap_rt_, true));
    if (cap_rt_ && z != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X_z", cap_i_, cap_rt_);
        CapSave(z->second, name);
    }
    cap_rt_ = d;
}

void VulkanBackend::SetGamma(const uint8_t* ramp) {
    FlushRun();
    std::memcpy(ramp_.data(), ramp, ramp_.size());
    ramp_dirty_ = true;
}

}  // namespace

std::unique_ptr<Backend> CreateVulkanBackend() { return std::make_unique<VulkanBackend>(); }
bool VulkanUsable() {
    xr::Hold(true);  // the probe is no VR session: the instance and device it makes are the plain ones
    const bool usable = std::make_unique<VulkanBackend>()->Probe();
    xr::Hold(false);
    return usable;
}

}  // namespace gpu
