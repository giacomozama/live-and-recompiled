// OpenGL backend on desktop OpenGL 4.0+ core, for GPUs whose Vulkan is
// missing or incomplete (Ivy Bridge's HD 4000 on Mesa's crocus: GL 4.2). The same GLSL as the other renderers, made
// SPIR-V by glslang and GLSL by SPIRV-Cross. glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE) makes every target hold
// its rows as D3D does (row 0 the top, viewport and scissor rows D3D's, gl_FragCoord SV_Position's, facing kept), so
// the shared shaders and rectangles carry over unchanged; the window alone is flipped, as the picture is put on it.
// Without it (Intel's Windows driver for the HD 4000) the last vertex stage does the same (opengl_glsl.h's flip) and
// the front face is swapped.
#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include "gpu/opengl_es.h"
#else
#define GL_GLEXT_PROTOTYPES 1
#include <SDL3/SDL_opengl.h>
#endif


#include <algorithm>
#include <bit>
#include <condition_variable>
#include <cmath>
#include <ctime>
#include <deque>
#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <imgui.h>
#include <backends/imgui_impl_opengl3.h>

#include "app/app.h"
#include "app/screenshot.h"
#include "app/touch.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/draw.h"
#include "gpu/draw_steps.h"
#include "gpu/frame_pictures.h"
#include "gpu/step_times.h"
#include "gpu/dxgi_formats.h"
#include "gpu/fsr3_fg_passes.h"
#include "gpu/fsr3_passes.h"
#include "gpu/fsr_glsl.h"
#include "gpu/hud_split.h"
#include "gpu/interp.h"
#include "gpu/lightmap_stage.h"
#include "gpu/opengl_glsl.h"
#include "gpu/post_effects.h"
#include "gpu/post_glsl.h"
#include "gpu/fullscreen_glsl.h"
#include "gpu/shader_gen.h"
#include "gpu/shader_record.h"
#include "gpu/targets.h"
#include "gpu/smaa_tex.h"
#include "gpu/texture_pack.h"
#include "kernel/memory.h"

namespace gpu {
namespace {

// two byte ranges the same. The runtime's memcmp (bcmp) goes a byte or a word at a time: compared for every draw
// (the vertex and draw constants, up to 2.4 KB) it was 14% of the render thread. Eight words at a time, no branch inside
inline bool SameBytes(const void* x, const void* y, size_t n) {
    const unsigned char* a = static_cast<const unsigned char*>(x);
    const unsigned char* b = static_cast<const unsigned char*>(y);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint64_t d = 0;
        for (size_t k = 0; k < 64; k += 8) {
            uint64_t p, q;
            std::memcpy(&p, a + i + k, 8);
            std::memcpy(&q, b + i + k, 8);
            d |= p ^ q;
        }
        if (d) return false;
    }
    for (; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

// the GL functions drawn with, loaded from the context (SDL_GL_GetProcAddress); none is linked
#define XBE_GL_FUNCTIONS(X)                                                                                            \
    X(GetString) X(GetStringi) X(GetIntegerv) X(GetError) X(Enable) X(Disable) X(Viewport) X(ViewportIndexedf)         \
    X(Scissor) X(ClearBufferfv) X(ClearBufferfi) X(ClearBufferiv) X(ColorMask) X(DepthMask) X(StencilMask)            \
    X(DepthFunc) X(StencilFunc) X(StencilOp) X(BlendFuncSeparate) X(BlendEquationSeparate) X(BlendColor) X(CullFace)   \
    X(FrontFace) X(PolygonMode) X(PolygonOffset) X(PixelStorei) X(GenTextures) X(DeleteTextures) X(BindTexture)        \
    X(ActiveTexture) X(TexImage2D) X(TexImage3D) X(TexSubImage2D) X(CompressedTexImage2D) X(TexImage2DMultisample)    \
    X(TexParameteri) X(GenerateMipmap) X(GenSamplers) X(DeleteSamplers) X(BindSampler) X(SamplerParameteri)           \
    X(SamplerParameterf) X(SamplerParameterfv) X(GenFramebuffers) X(DeleteFramebuffers) X(BindFramebuffer)            \
    X(FramebufferTexture) X(CheckFramebufferStatus) X(DrawBuffer) X(ReadBuffer) X(BlitFramebuffer) X(ReadPixels)      \
    X(GenBuffers) X(DeleteBuffers) X(BindBuffer) X(BufferData) X(MapBufferRange) X(UnmapBuffer) X(BindBufferRange)    \
    X(GenVertexArrays) X(BindVertexArray) X(DeleteVertexArrays) X(EnableVertexAttribArray)                           \
    X(DisableVertexAttribArray) X(VertexAttribPointer) X(VertexAttribIPointer) X(CreateShader) X(ShaderSource)        \
    X(CompileShader) X(GetShaderiv) X(GetShaderInfoLog) X(DeleteShader) X(CreateProgram) X(AttachShader)              \
    X(LinkProgram) X(GetProgramiv) X(GetProgramInfoLog) X(DeleteProgram) X(UseProgram) X(DrawArrays)                  \
    X(DrawElementsBaseVertex) X(PatchParameteri) X(GenQueries) X(DeleteQueries) X(BeginQuery) X(EndQuery)             \
    X(GetQueryObjectuiv) X(QueryCounter) X(GetQueryObjectui64v) X(Flush) X(FenceSync) X(ClientWaitSync) X(DeleteSync) X(ClipControl) X(DebugMessageCallback) \
    X(BufferStorage) X(GetActiveUniform) X(GetUniformLocation) X(Uniform1i) X(GetActiveUniformBlockName)            \
    X(UniformBlockBinding) X(Finish) X(GetProgramBinary) X(ProgramBinary) X(ProgramParameteri)         \
    X(GenProgramPipelines) X(BindProgramPipeline) X(UseProgramStages) X(DrawBuffers) X(ColorMaski) X(Disablei) \
    X(DispatchCompute) X(BindImageTexture) X(MemoryBarrier) X(ClearBufferuiv) X(TexStorage2D)
namespace gl {
#define XBE_GL_DECLARE(name) decltype(&::gl##name) name = nullptr;
XBE_GL_FUNCTIONS(XBE_GL_DECLARE)
#undef XBE_GL_DECLARE
bool Load() {
#define XBE_GL_LOAD(name) name = reinterpret_cast<decltype(name)>(SDL_GL_GetProcAddress("gl" #name));
    XBE_GL_FUNCTIONS(XBE_GL_LOAD)
#undef XBE_GL_LOAD
#ifdef __ANDROID__
    es::tex_image = TexImage2D, es::tex_sub_image = TexSubImage2D, es::tex_image_3d = TexImage3D;
    es::read_pixels = ReadPixels, es::pixel_store = PixelStorei, es::sampler_f = SamplerParameterf;
    es::draw_buffers = reinterpret_cast<PFNGLDRAWBUFFERSPROC>(SDL_GL_GetProcAddress("glDrawBuffers"));
    es::storage_multisample = reinterpret_cast<PFNGLTEXSTORAGE2DMULTISAMPLEPROC>(SDL_GL_GetProcAddress("glTexStorage2DMultisample"));
    TexImage2D = es::TexImage2D, TexSubImage2D = es::TexSubImage2D, TexImage3D = es::TexImage3D;
    ReadPixels = es::ReadPixels, PixelStorei = es::PixelStorei, SamplerParameterf = es::SamplerParameterf;
    DrawBuffer = es::DrawBuffer, TexImage2DMultisample = es::TexImage2DMultisample, PolygonMode = es::PolygonMode;
    QueryCounter = es::QueryCounter, GetQueryObjectui64v = es::GetQueryObjectui64v;
    ClipControl = nullptr;  // the fallback draws
    BufferStorage = reinterpret_cast<decltype(BufferStorage)>(SDL_GL_GetProcAddress("glBufferStorageEXT"));  // EXT_buffer_storage's, used where Init finds it
    // float viewports (the upscaler's jitter) are OES_viewport_array's here, used where Init finds the extension
    ViewportIndexedf = reinterpret_cast<decltype(ViewportIndexedf)>(SDL_GL_GetProcAddress("glViewportIndexedfOES"));
#endif
    // those a 4.0 context may lack, used only where present: ClipControl (ARB_clip_control),
    // ViewportIndexedf (else integer viewports), DebugMessageCallback (XBE_GL_DEBUG), BufferStorage (else the rings
    // mapped a piece at a time)
    bool ok = true;
#define XBE_GL_CHECK(name)                                                                                             \
    if (!name && std::strcmp(#name, "ClipControl") && std::strcmp(#name, "ViewportIndexedf") &&                       \
        std::strcmp(#name, "DebugMessageCallback") && std::strcmp(#name, "BufferStorage") &&                               \
        std::strcmp(#name, "GetProgramBinary") && std::strcmp(#name, "ProgramBinary") &&               \
        std::strcmp(#name, "ColorMaski") && std::strcmp(#name, "Disablei") && std::strcmp(#name, "DispatchCompute") &&  \
        std::strcmp(#name, "BindImageTexture") && std::strcmp(#name, "MemoryBarrier") && std::strcmp(#name, "ClearBufferuiv")) {                                                                  \
        LOGE("opengl: gl%s missing", #name);                                                                           \
        ok = false;                                                                                                    \
    }
    XBE_GL_FUNCTIONS(XBE_GL_CHECK)
#undef XBE_GL_CHECK
    return ok;
}
}  // namespace gl


void APIENTRY DebugMessage(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar* message, const void*) {
    if (severity == GL_DEBUG_SEVERITY_NOTIFICATION) return;
    static std::atomic<int> n{0};
    if (n++ < 1000) LOGW("opengl: %s%s", type == GL_DEBUG_TYPE_ERROR ? "error: " : "", message);
}


// a texture name, deleted with its owner; what referred to it (framebuffers, unit bindings) is dropped with it
void (*g_forget)(GLuint) = nullptr;
class Tex {
    GLuint id_ = 0;

public:
    Tex() = default;
    explicit Tex(GLuint id) : id_(id) {}
    ~Tex() { reset(); }
    Tex(const Tex&) = delete;
    Tex& operator=(const Tex&) = delete;
    Tex(Tex&& o) noexcept : id_(std::exchange(o.id_, 0)) {}
    Tex& operator=(Tex&& o) noexcept {
        if (this != &o) {
            reset();
            id_ = std::exchange(o.id_, 0);
        }
        return *this;
    }
    GLuint get() const { return id_; }
    explicit operator bool() const { return id_ != 0; }
    void reset() {
        if (!id_) return;
        if (g_forget) g_forget(id_);
        gl::DeleteTextures(1, &id_);
        id_ = 0;
    }
};

struct Rect {
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};
struct Viewport {
    float x = 0, y = 0, w = 0, h = 0;
};
bool Empty(const Rect& r) { return r.right <= r.left || r.bottom <= r.top; }

// a texture as a shader stage reads it: the name and the target it is bound to
struct View {
    GLuint tex = 0;
    GLenum target = GL_TEXTURE_2D;
};

struct Image {
    enum class Newest { Both, Single, Multisampled };
    Tex tex;
    // a depth snapshot's depth and stencil as a stencil texture reads them (StencilView): a copy, as one texture's
    // depth and stencil can't both be read at once without texture views
    Tex stencil;
    GLenum target = GL_TEXTURE_2D;
    uint32_t w = 0, h = 0, data = 0;
    uint32_t samples = 1;
    std::unique_ptr<Image> ms;
    Newest newest = Newest::Both;
    GuestExtent guest{};  // Xbox dimensions, independent of the allocated texture
    uint64_t epoch = 0, signature = 0, frame = 0, palette_hash = 0;
    uint64_t fur_frame = UINT64_MAX;
    bool depth = false, drawn = false;
    float boost = 1.0f;  // its size past the render scale as made (SizeBoost)
    Surface surface{};
    TextureDesc layout;  // a color surface as it was when the target was made (Targets::SyncDrawn)
    View view() const { return {tex.get(), target}; }
};

Rect RenderRect(const Image& im, GuestRect rect) {
    auto edge = [](int32_t x, uint32_t guest, uint32_t render) {
        const uint32_t bounded = uint32_t(std::clamp(x, 0, int32_t(guest)));
        return int32_t((uint64_t(bounded) * render + guest / 2) / guest);
    };
    return {edge(rect.left, im.guest.w, im.w), edge(rect.top, im.guest.h, im.h), edge(rect.right, im.guest.w, im.w),
            edge(rect.bottom, im.guest.h, im.h)};
}
Rect WholeImage(const Image& im) { return {0, 0, int32_t(im.w), int32_t(im.h)}; }

// a texture unit beyond those a shader reads (Unit), where textures are bound to be made or filled
constexpr GLenum kEditUnit = GL_TEXTURE0 + kUnits;

// a stage linked into a separable program of its own, and what it reads
struct Stage {
    uint64_t hash = 0;
    GLuint program = 0;
    GLbitfield bit = 0;  // its place in a pipeline
    std::vector<Bind> binds;
    std::string glsl;  // ES: the stage's text, linked into each program it is part of (no program of its own)
    char profile = 0;
};
// the stages of a draw together: a program pipeline object (the render thread's context's: they are not shared)
struct Program {
    GLuint id = 0;
    std::vector<Bind> binds;
};

GLbitfield StageBit(char profile) {
    switch (profile) {
        case 'v': return GL_VERTEX_SHADER_BIT;
        case 'g': return GL_GEOMETRY_SHADER_BIT;
        case 'h': return GL_TESS_CONTROL_SHADER_BIT;
        case 'd': return GL_TESS_EVALUATION_SHADER_BIT;
        default: return GL_FRAGMENT_SHADER_BIT;
    }
}

GLenum ShaderType(char profile) {
    switch (profile) {
        case 'v': return GL_VERTEX_SHADER;
        case 'g': return GL_GEOMETRY_SHADER;
        case 'h': return GL_TESS_CONTROL_SHADER;
        case 'd': return GL_TESS_EVALUATION_SHADER;
        default: return GL_FRAGMENT_SHADER;
    }
}

const char* kBlit = R"(#version 450
layout(TEXB(0)) uniform texture2D picture;
layout(SMPB(0)) uniform sampler samp;
layout(CBUF(0)) uniform Fade { float fade; float gamma; float brightness; float spare; };
)" GPU_FS_BEGIN R"(
void main() {
    vec3 c = SAMPLE(picture, samp, uv).rgb;
    frag = vec4(saturate(pow(saturate(c), vec3(gamma)) * fade + brightness), 1.0);
}
)" GPU_FS_END R"(
)";
// the display calibration's test patterns (g_calibrate) in the picture's place, as a signal put through the gamma and
// brightness settings as the picture is (kBlit). p: the window's size, the pattern, the gamma power; q.x the brightness.
// 1 black level: squares a little above black; 2 gamma: a square at the grey that has half of white's light against
// lines of black and white, alike at gamma 2.2
const char* kCalibGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; };
)" GPU_FS_BEGIN R"(
bool Box(vec2 v, vec2 at, vec2 half_size) { return all(lessThanEqual(abs(v - at), half_size)); }
float Pattern(vec2 px) {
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
    return 0.0;
}
void main() {
    float c = saturate(pow(saturate(Pattern(gl_FragCoord.xy)), p.w) + q.x);
    frag = vec4(c, c, c, 1.0);
}
)" GPU_FS_END R"(
)";
// the lightmap smoother (vulkan.cpp's kLightmapSmoothGlsl as a pixel pass): the larger picture from PrepareLightmap's
// field (lightmap.cpp), a pixel per texel of it. t0 the lightmap's texels (B, G, R, A) and t1 their structure tensor
// (xx, xy, yy), both read with clamped texels and sampled bilinearly here; the direction followed along the edge both
// ways. p: w, h, scale, steps; q.x along, q.y step. The lightmap's B, G, R, A go out as the target's R, G, B, A
const char* kLightmapSmoothGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; };
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D ten;
)" GPU_FS_BEGIN R"(
vec4 AtImg(int x, int y) { return texelFetch(img, ivec2(clamp(x, 0, int(p.x) - 1), clamp(y, 0, int(p.y) - 1)), 0); }
vec4 AtTen(int x, int y) { return texelFetch(ten, ivec2(clamp(x, 0, int(p.x) - 1), clamp(y, 0, int(p.y) - 1)), 0); }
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
    vec2 id = floor(gl_FragCoord.xy);
    float x = (id.x + 0.5) / p.z - 0.5, y = (id.y + 0.5) / p.z - 0.5;
    vec4 base = SampleImg(x, y);
    float tx, ty, coh;
    Tangent(x, y, tx, ty, coh);
    vec4 acc = base;
    float wsum = 1.0;
    for (int side = -1; side <= 1; side += 2) {
        float px = x, py = y, dx = tx * float(side), dy = ty * float(side);
        for (int k = 1; k <= int(p.w); k++) {
            px += dx * q.y;
            py += dy * q.y;
            if (px < -0.5 || py < -0.5 || px > p.x - 0.5 || py > p.y - 0.5) break;
            float dd = float(k) * q.y;
            float wk = exp(-0.5 * dd * dd / (q.x * q.x));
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
    frag = v.zyxw;
}
)" GPU_FS_END R"(
)";
const char* kCopyColor = R"(#version 450
layout(TEXB(0)) uniform texture2D source;
layout(SMPB(0)) uniform sampler filter_;
layout(CBUF(0)) uniform Copy { vec4 window; };
)" GPU_FS_BEGIN R"(
void main() { frag = SAMPLE_LOD(source, filter_, window.xy + window.zw * uv, 0.0); }
)" GPU_FS_END R"(
)";
// a single sampled depth and stencil into a multisampled target: the depth written, the stencil a bit a pass (no
// stencil export on GL 4.2), its stencil texture's value in red
const char* kCopyDepthStencil = R"(#version 450
layout(TEXB(0)) uniform texture2D depth;
layout(TEXB(1)) uniform utexture2D stencil;
layout(CBUF(0)) uniform Copy { uint bit; };
)" GPU_FS_BEGIN R"(
ivec2 SourcePixel(vec2 uv) {
    ivec2 size = textureSize(depth, 0);
    return min(ivec2(saturate(uv) * vec2(size)), size - 1);
}
#if defined(XBE_ENTRY_copy_depth)
void main() { gl_FragDepth = texelFetch(depth, SourcePixel(uv), 0).x; }
#elif defined(XBE_ENTRY_copy_stencil)
void main() { if ((texelFetch(stencil, SourcePixel(uv), 0).x & bit) == 0u) discard; }
#endif
)" GPU_FS_END R"(
)";

struct HostFormat {
    GLenum internal = 0, format = 0, type = 0;
    bool compressed = false;
    uint32_t bytes = 4;  // per texel, uncompressed
};
HostFormat GlFormat(Host h) {
    switch (h) {
        case Host::BGRA8: return {GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE, false, 4};
        case Host::BC1: return {GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 0, 0, true, 0};
        case Host::BC2: return {GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 0, 0, true, 0};
        case Host::BC3: return {GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 0, 0, true, 0};
        case Host::R32F: return {GL_R32F, GL_RED, GL_FLOAT, false, 4};
        case Host::R16Unorm: return {GL_R16, GL_RED, GL_UNSIGNED_SHORT, false, 2};
        default: return {};
    }
}
// a vertex element's DXGI format as glVertexAttrib(I)Pointer takes it
struct AttribFormat {
    GLint size = 0;
    GLenum type = 0;
    bool normalized = false, integer = false;
    uint32_t bytes = 0;
};
AttribFormat Attrib(uint32_t format) {
    switch (DXGI_FORMAT(format)) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return {4, GL_FLOAT, false, false, 16};
        case DXGI_FORMAT_R32G32B32_FLOAT: return {3, GL_FLOAT, false, false, 12};
        case DXGI_FORMAT_R32G32_FLOAT: return {2, GL_FLOAT, false, false, 8};
        case DXGI_FORMAT_R32_FLOAT: return {1, GL_FLOAT, false, false, 4};
        case DXGI_FORMAT_R32_UINT: return {1, GL_UNSIGNED_INT, false, true, 4};
        case DXGI_FORMAT_R16G16_FLOAT: return {2, GL_HALF_FLOAT, false, false, 4};
        case DXGI_FORMAT_R16G16B16A16_SNORM: return {4, GL_SHORT, true, false, 8};
        case DXGI_FORMAT_R16G16B16A16_SINT: return {4, GL_SHORT, false, true, 8};
        case DXGI_FORMAT_R16G16_SNORM: return {2, GL_SHORT, true, false, 4};
        case DXGI_FORMAT_R16G16_SINT: return {2, GL_SHORT, false, true, 4};
        case DXGI_FORMAT_R16_SNORM: return {1, GL_SHORT, true, false, 2};
        case DXGI_FORMAT_R16_SINT: return {1, GL_SHORT, false, true, 2};
        case DXGI_FORMAT_R8G8B8A8_UNORM: return {4, GL_UNSIGNED_BYTE, true, false, 4};
        #ifdef __ANDROID__  // red and blue swapped as the stream is put in (SwapColors)
        case DXGI_FORMAT_B8G8R8A8_UNORM: return {4, GL_UNSIGNED_BYTE, true, false, 4};
#else
        case DXGI_FORMAT_B8G8R8A8_UNORM: return {GL_BGRA, GL_UNSIGNED_BYTE, true, false, 4};
#endif
        case DXGI_FORMAT_R8G8_UNORM: return {2, GL_UNSIGNED_BYTE, true, false, 2};
        case DXGI_FORMAT_R8_UNORM: return {1, GL_UNSIGNED_BYTE, true, false, 1};
        default: return {};
    }
}
// the title's blend, stencil and compare values are GL's own (the NV2A's methods); anything else as D3D11 takes it
GLenum BlendFactor(uint32_t v) {
    if (v <= 1 || (v >= 0x300 && v <= 0x308) || (v >= 0x8001 && v <= 0x8004)) return v;
    return GL_ONE;
}
GLenum BlendEquation(uint32_t v) {
    switch (v) {
        case 0x800A: case 0x800B: case 0x8007: case 0x8008: return v;
        default: return GL_FUNC_ADD;
    }
}
GLenum StencilOperation(uint32_t v) {
    switch (v) {
        case 0: case 0x1E01: case 0x1E02: case 0x1E03: case 0x150A: case 0x8507: case 0x8508: return v;
        default: return GL_KEEP;
    }
}
GLenum Compare(uint32_t v) { return GL_NEVER + CmpIndex(v); }

// the fixed state of a draw (D3D11's blend, depth and rasterizer state objects)
struct Raster {
    bool blend = false;
    GLenum src = GL_ONE, dst = GL_ZERO, src_alpha = GL_ONE, dst_alpha = GL_ZERO, op = GL_FUNC_ADD,
           op_alpha = GL_FUNC_ADD;
    uint8_t mask = 15;
    bool zen = false, zwrite = false;
    GLenum zfunc = GL_ALWAYS;
    bool sten = false;
    GLenum sfunc = GL_ALWAYS;
    uint32_t smask = 255, swmask = 255;
    GLenum sfail = GL_KEEP, szfail = GL_KEEP, spass = GL_KEEP;
    bool cull = false;
    GLenum front = GL_CW;
    bool wire = false;
    float zslope = 0, zbias = 0;
};
enum class DepthPass { Original, Color, Depth, Wire };

struct SampleQuery {
    GLuint query = 0;
    double guest_per_sample = 1;
    ~SampleQuery() {
        if (query) gl::DeleteQueries(1, &query);
    }
};
using Query = std::shared_ptr<SampleQuery>;
struct Report {
    uint32_t address;
    std::vector<Query> queries;
};
struct CacheRecord {
    uint64_t key, checksum;
    uint32_t bytes, reserved;
};
static_assert(sizeof(CacheRecord) == 24);
constexpr uint64_t kPairsMagic = 0x3153525041474C4Full;  // opengl-pairs.bin: pairs of record ids
constexpr uint64_t kProgramCacheMagic = 0x3150474C43415250ull;  // opengl-programs.bin: the driver's binary of each program
constexpr uint64_t kShaderCacheMagic = 0x3145484341434C47ull;  // GLCACHE1: a stage's binds then its GLSL
// a stage's or program's key apart when it does glClipControl's work
constexpr uint64_t kFlipKey = 0x9E3779B97F4A7C15ull;
// bump when SourceToDriverGlsl makes other GLSL of the same source
constexpr uint64_t kGlslRevision = 7;
constexpr size_t kPassConstantFloats = 32;  // a full-screen pass's constant buffer: 8 float4, kMotionBlurGlsl's

// a buffer written a piece at a time behind the GPU (D3D11's NO_OVERWRITE maps), started over, orphaned, when full
struct Ring {
    GLenum target = GL_ARRAY_BUFFER;
    GLuint buffer = 0;
    uint32_t capacity = 0, next = 0, least = 0;
    // stores the buffer has had: a new one (grown, or orphaned when full) leaves what was written before behind, so a
    // range bound from the old one reads nothing written
    uint64_t generation = 0;
    uint32_t frame_bytes = 0;  // put since the last Present
    // persistently mapped (ARB_buffer_storage): written in place with a copy, no map and unmap a piece (on NVIDIA
    // microseconds each, several a draw: the render thread's whole frame); a store left full waits in spare behind a
    // fence until the GPU is past it, then is written again
    uint8_t* mapped = nullptr;
    struct Spare {
        GLuint buffer;
        uint8_t* mapped;
        GLsync done;
    };
    std::deque<Spare> spare;
};
constexpr size_t kRingStores = 6;  // stores a ring keeps behind the GPU before it waits for the oldest

class OpenGLBackend final : public Backend, Targets<OpenGLBackend, Image>, FramePictures<OpenGLBackend, Image>, DrawSteps<OpenGLBackend, Image>, PostEffects<OpenGLBackend, Image, View> {
    friend class Targets<OpenGLBackend, Image>;
    friend class FramePictures<OpenGLBackend, Image>;
    friend class DrawSteps<OpenGLBackend, Image>;
    friend class PostEffects<OpenGLBackend, Image, View>;
    static constexpr const char* kName = "opengl";
    SDL_Window* window_ = nullptr;
    SDL_GLContext context_ = nullptr;
    std::thread::id owner_{};
    // the warm-up's own context, sharing the render thread's objects, on a hidden window of its own (a surface can be
    // current on one thread only); its results wait in warm_ until a draw asks for them
    std::vector<SDL_Window*> warm_windows_;
    std::vector<SDL_GLContext> warm_contexts_;  // [0] is the warm-up thread's; the rest are its helpers'

    struct Warm {
        std::thread thread;
        std::atomic<bool> stop{false};
        std::mutex lock;
        std::unordered_map<uint64_t, Stage> stages;  // by CachedStage's key
    } warm_;
    // what this renderer's draws met, kept for the next run's warm-up: stages in shaders.rec (the records every
    // renderer shares)
    shader_record::Recorder record_;
    std::vector<shader_record::Entry> warm_entries_;
    shader_record::Programs warm_programs_;
    std::mutex cache_lock_;  // shader_cache_ and its file: the warm-up translates beside the render thread
    uint32_t glsl_version_ = 420;
    bool clip_control_ = true;
    bool pack420_ = true;  // GLSL binding layouts (4.20 or ARB_shading_language_420pack); else set after linking
    bool stencil_texturing_ = false, s3tc_ = false, anisotropic_ = false;
    int ubo_align_ = 256;
    int vsync_ = -1;
    GLuint vao_ = 0;
    bool persistent_ = false;  // the rings persistently mapped (Ring::mapped)
    Ring vertices_{GL_ARRAY_BUFFER, 0, 0, 0, 8u << 20}, indices_{GL_ELEMENT_ARRAY_BUFFER, 0, 0, 0, 2u << 20},
        uniforms_{GL_UNIFORM_BUFFER, 0, 0, 0, 4u << 20};
    // texture levels staged for the driver to copy on its own time: a TexImage from client memory has to be done with
    // its copy when it returns, which in a busy frame waited behind the GPU's queued work (4 ms for a 20 KB texture);
    // from this buffer the copy is queued and the call returns
    Ring pixels_{GL_PIXEL_UNPACK_BUFFER, 0, 0, 0, 8u << 20};
    double driver_timing_[9]{};
    // XBE_PERF: the GPU's time by what it drew, from timestamps where the kind of draw changes (kind 0 the plain draws,
    // a shading's entry in g_program_shading from 1, then the passes of Present); a frame's read once its last is done
    struct GpuMark {
        GLuint query;
        int kind;  // what drew from here to the next mark, -1 the frame's end
    };
    static constexpr int kGpuKinds = 160, kGpuPasses = kGpuKinds - 1, kGpuPlain = 64;  // shadings below, plain draws above
    std::unordered_map<uint64_t, int> gpu_plain_;  // a plain draw's target and state to its kind
    std::vector<std::string> gpu_plain_names_;
    // a plain draw's kind: its target's size, samples, and whether it blends, writes depth, tests alpha
    int GpuPlainKind(const State& s, const Image& target, uint32_t samples) {
        const bool blend = SimpleState(s, kMBlendEnable) != 0, zw = SimpleState(s, kMZWriteEnable) != 0,
                   at = SimpleState(s, kMAlphaTestEnable) != 0;
        const uint64_t key = uint64_t(target.w) << 40 | uint64_t(target.h) << 20 | uint64_t(samples) << 8 |
                             uint64_t(blend) << 2 | uint64_t(zw) << 1 | uint64_t(at);
        auto [it, added] = gpu_plain_.try_emplace(key, kGpuPlain + int(gpu_plain_names_.size()));
        if (added) {
            char b[96];
            std::snprintf(b, sizeof(b), "plain %ux%u %ux%s%s%s", target.w, target.h, samples, blend ? " blend" : "",
                          zw ? " zwrite" : "", at ? " atest" : "");
            gpu_plain_names_.push_back(b);
            if (it->second >= kGpuPasses) it->second = kGpuPasses - 1;
        }
        return it->second;
    }
    std::vector<GpuMark> gpu_marks_;
    std::deque<std::vector<GpuMark>> gpu_frames_;
    int gpu_kind_ = -2;
    double gpu_ms_[kGpuKinds]{};
    uint64_t gpu_draws_[kGpuKinds]{}, gpu_verts_[kGpuKinds]{};  // the draws of each kind and their vertices
    uint32_t gpu_count_ = 0;
    void GpuMarkKind(int kind) {
        if (!diag::Perf() || kind == gpu_kind_) return;
        gpu_kind_ = kind;
        GLuint q = 0;
        gl::GenQueries(1, &q);
        gl::QueryCounter(q, GL_TIMESTAMP);
        gpu_marks_.push_back({q, kind});
    }
    void GpuFrameEnd() {
        if (!diag::Perf()) return;
        GpuMarkKind(-1);
        gpu_kind_ = -2;
        gpu_frames_.push_back(std::move(gpu_marks_));
        gpu_marks_.clear();
        while (!gpu_frames_.empty()) {
            auto& f = gpu_frames_.front();
            GLuint ready = 0;
            if (f.size() >= 2) gl::GetQueryObjectuiv(f.back().query, GL_QUERY_RESULT_AVAILABLE, &ready);
            if (!ready && f.size() >= 2 && gpu_frames_.size() <= 6) break;
            if (ready) {
                for (size_t i = 0; i + 1 < f.size(); i++) {
                    GLuint64 a = 0, b = 0;
                    gl::GetQueryObjectui64v(f[i].query, GL_QUERY_RESULT, &a);
                    gl::GetQueryObjectui64v(f[i + 1].query, GL_QUERY_RESULT, &b);
                    gpu_ms_[std::clamp(f[i].kind, 0, kGpuKinds - 1)] += double(b - a) / 1e6;
                }
                gpu_count_++;
            }
            for (const GpuMark& m : f) gl::DeleteQueries(1, &m.query);
            gpu_frames_.pop_front();
        }
    }
    void LogGpu() {
        if (!gpu_count_) return;
        std::string line;
        double total = 0;
        for (int k = 0; k < kGpuKinds; k++) {
            if (gpu_ms_[k] <= 0) continue;
            total += gpu_ms_[k];
            char b[192];
            std::string name = k == kGpuPasses ? "passes"
                               : k >= kGpuPlain ? (size_t(k - kGpuPlain) < gpu_plain_names_.size() ? gpu_plain_names_[size_t(k - kGpuPlain)] : "other plain")
                                                : "shading " + std::to_string(k) + " (" + std::string(g_program_shading[size_t(k) - 1].match).substr(0, 28) + ")";
            std::snprintf(b, sizeof(b), "[%s: %.0f draws, %.0fk verts] %.2f, ", name.c_str(),
                          double(gpu_draws_[k]) / gpu_count_, double(gpu_verts_[k]) / gpu_count_ / 1000.0,
                          gpu_ms_[k] / gpu_count_);
            line += b;
        }
        LOGR("opengl gpu ms/frame: %stotal %.2f over %u frames", line.c_str(), total / gpu_count_, gpu_count_);
        std::fill(std::begin(gpu_ms_), std::end(gpu_ms_), 0.0);
        std::fill(std::begin(gpu_draws_), std::end(gpu_draws_), 0);
        std::fill(std::begin(gpu_verts_), std::end(gpu_verts_), 0);
        gpu_count_ = 0;
    }
    double replay_timing_[9]{};  // the same steps for the draws of a frame drawn again
    uint64_t replay_draws_ = 0;  // 9: FillDrawConstants alone, 10: the blocks' compare and upload (both inside 6)
    uint64_t vsc_puts_ = 0, dc_puts_ = 0, vsc_skips_ = 0;  // XBE_PERF: blocks written, fixed-function draws that kept the last one
    uint32_t last_vsc_span_ = 0;  // registers of last_vsc_ the bound block holds (a program's draw writes the ones it reads)
    bool last_dc_whole_ = true;  // the bound draw block holds xc and xs too
    bool vsc_bound_ = false;  // binding 0 has held a block
    uint32_t driver_frames_ = 0;
    PerfClock::time_point driver_start_ = PerfClock::now();
    std::unordered_map<uint64_t, Image> textures_;
    // a picture drawn in a texture's place (gpu::Replacement, a game's redrawn HUD art), found by the texels' hash at
    // each upload, kept with the texture's entry in textures_ (its key)
    struct Replaced {
        int index = -1;
        bool checked = false;  // looked for since the last upload
        uint64_t tags = 0;     // ReplacementTags when looked for
        Image image;
    };
    std::unordered_map<uint64_t, Replaced> replaced_;
    // a picture drawn from the texture's own texels changed (gpu::SetRedraw, a game's recolouring), found by the
    // texels' pack key, worked out at a bind after each upload while a redraw is set
    struct Redrawn {
        uint64_t key = 0;
        bool key_due = true;   // uploaded since the key was worked out
        bool dynamic = false;  // written again within seconds (a movie, a scrolling sign): never keyed
        uint32_t uploads = 0;
        uint64_t last_upload = 0;
        RedrawTrack track;
        Image image;
    };
    std::unordered_map<uint64_t, Redrawn> redrawn_;
    // a glyph atlas drawn again from the player's font (gpu::FontAtlas), made again when the atlas or the title's
    // texels changed
    struct FontPicture {
        uint64_t id = 0, signature = 0;
        Image image;
    };
    std::unordered_map<uint64_t, FontPicture> fonts_;
    // a texture pack's picture (gpu::pack), found by the texels' key at each upload, kept with the texture's entry in
    // textures_ (its key)
    struct Packed {
        uint64_t key = 0, last_upload = 0;
        uint32_t uploads = 0, shift = 0;  // shift: levels the picture has above the title's level 0
        bool wait = false;                // the pack is making it: asked again at each bind
        bool dynamic = false;             // written again within seconds (a movie, a scrolling sign): never keyed
        Image image;
    };
    std::unordered_map<uint64_t, Packed> packed_;
    uint32_t lod_[6] = {};  // the stage's texture is a pack's picture: levels it has above the title's level 0 (Sampler)
    // a level's baked lightmap made larger with its edges smoothed (app::Settings::smooth_lightmaps, lightmap.cpp): the
    // field made on a worker, the picture by a pass here once it is ready
    struct LightmapJob {
        Host host = Host::BGRA8;
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0, scale = 1;
        float along = 5;
        LightmapField field;
        std::atomic<bool> done{false};
    };
    struct Lightmap {
        uint32_t layers = 0;  // LightLayersGeneration it was looked up at
        bool layer = false, lightmap = false, failed = false;
        uint32_t params = 0;  // LightmapParams the job or image was made with
        std::shared_ptr<LightmapJob> job;
        Image image;
    };
    std::unordered_map<uint64_t, Lightmap> lightmaps_;
    struct {
        std::mutex lock;
        std::condition_variable wake;
        std::deque<std::shared_ptr<LightmapJob>> queue;
        std::thread thread;
        bool stop = false;
    } lmw_;
    // Character shadows (smooth_character_shadows): a silhouette the title draws small, at about the size it covers
    // on screen, was a staircase at its edge. Once a draw multiplies one onto the frame its target is made again
    // SilhouetteSupersample() times larger, and its reads average that back down (NoteStageReads)
    std::unordered_set<uint32_t> silhouettes_;
    static float SilhouetteSupersample() {
        static const float n = [] {
            const char* v = diag::Env("XBE_SHADOW_SS");  // 1 leaves them at the render scale, for an A/B
            return v ? std::clamp(float(std::atof(v)), 1.0f, 4.0f) : 2.0f;
        }();
        return n;
    }
    // what Targets::Target makes the surface at data larger by
    float SizeBoost(uint32_t data, bool depth) const {
        return !depth && app::Get().smooth_character_shadows && silhouettes_.count(data) ? SilhouetteSupersample() : 1.0f;
    }
    // a draw's textures read: a draw multiplying a small target onto the frame notes it a silhouette, and a read of a
    // larger one averages its texels, as the console's taps did
    void NoteStageReads(const State& s, const Image* rt, StageTextures& t) {
        const auto sm = [&](uint32_t method) { return s.simple[method >> 2]; };
        const bool multiplies = sm(kMBlendEnable) && ((sm(kMSrcBlend) == 0x306 && sm(kMDestBlend) == 0) ||
                                                      (sm(kMSrcBlend) == 0 && sm(kMDestBlend) == 0x300));
        const bool to_frame = rt && !rt->depth && rt->guest.w == guest_frame_.w && rt->guest.h == guest_frame_.h;
        for (int i = 0; i < 4; i++) {
            const Image* tx = t.images[i];
            if (!tx || !t.is_rt[i] || tx->depth) continue;
            const bool off_frame = tx->guest.w != guest_frame_.w || tx->guest.h != guest_frame_.h;
            if (multiplies && to_frame && off_frame && tx != rt && app::Get().smooth_character_shadows &&
                SilhouetteSupersample() > 1.0f && silhouettes_.insert(tx->data).second)
                LOGR("opengl: shadow silhouette %08X (%ux%u) drawn %gx larger from the next frame", tx->data, tx->guest.w,
                     tx->guest.h, SilhouetteSupersample());
            const float boost = tx->boost;
            const float k = std::max(float(tx->w) / tx->guest.w, float(tx->h) / tx->guest.h);
            if (boost <= 1.0f || k <= kUpscaledMin) continue;
            // its softening reads its own target (a copy of it): each tap averages its console texel
            if (rt && tx->data == rt->data) {
                t.wide[i] = k;
                t.box[i] = 1;
                t.info[i].flags |= kTexWide;
            } else if (multiplies) {
                // laid onto the ground: each tap averages the boost's texels, one render scale texel
                t.wide[i] = k;
                t.box[i] = boost / k;
                t.info[i].flags |= kTexWide;
            }
        }
    }
    bool smooth_[6] = {};  // the stage's texture is a replacement: sampled linear across all its levels (Sampler)
    // stages by source hash, programs by their stages' hashes
    std::unordered_map<uint64_t, Stage> stages_;
    std::unordered_map<uint64_t, Stage*> vertex_stages_, pixel_stages_;
    std::unordered_map<uint32_t, std::pair<Stage*, Stage*>> tessellation_;
    std::unordered_map<uint64_t, Program> programs_;
    std::unordered_map<ShadingField (*)(), Image> fields_;
    Image dof_[4];  // SmoothDepthOfField's: the half size picture, near h and v, the gather
    std::unordered_map<uint64_t, std::vector<uint8_t>> shader_cache_;
    std::filesystem::path shader_cache_path_;
    bool shader_cache_valid_ = false;
    std::array<std::array<float, 4>, 192> last_vsc_{};
    DrawConstants last_dc_{};
    bool last_vsc_valid_ = false, last_dc_valid_ = false;
    uint32_t vc_offset_ = 0, dc_offset_ = 0;
    std::unordered_map<uint64_t, GLuint> framebuffers_;
    std::map<std::array<GLuint, 3>, GLuint> vel_framebuffers_;  // VelocityFramebuffer's, by colour, depth, velocity
    std::unordered_map<uint64_t, Raster> rasters_;
    std::unordered_map<uint64_t, GLuint> samplers_;
    // the GL state as last set (Set*): what is set again only when it differs
    struct Bound {
        bool valid = false;
        GLuint pipeline = 0, draw_fbo = 0, read_fbo = 0;
        bool blend = false, depth = false, stencil = false, cull = false, scissor = false, offset = false;
        GLenum src = 0, dst = 0, src_alpha = 0, dst_alpha = 0, op = 0, op_alpha = 0;
        float blend_color[4]{};
        uint8_t mask = 0;
        int vel_mask = -1;  // the velocity attachment's colour mask (VelocityMask), -1 not known
        bool zwrite = false;
        GLenum zfunc = 0, sfunc = 0, sfail = 0, szfail = 0, spass = 0, front = 0, polygon = 0;
        uint32_t sref = 0, smask = 0, swmask = 0;
        float zslope = 0, zbias = 0;
        Viewport viewport{};
        Rect scissor_rect{};
        GLuint unit_tex[kUnits]{};
        GLenum unit_target[kUnits]{};
        GLuint unit_sampler[kUnits]{};
        uint16_t attribs = 0;  // vertex attribute arrays enabled
        struct Attribute {
            uint32_t format = 0, stride = 0, offset = 0;
            GLuint buffer = 0;  // a new store of the vertex ring is another buffer (persistent stores)
        } attrib[16];
        GLint patch = 0;
    } bound_;
    Stage *blit_vs_ = nullptr, *blit_ps_ = nullptr, *copy_ps_ = nullptr, *copy_depth_ps_ = nullptr,
          *copy_stencil_ps_ = nullptr;
    std::unordered_map<std::string, Stage*> pass_stages_;  // full-screen passes by entry and source
    Image screen_;  // the window's picture as drawn, upside down for the window (Display)
    HudSplit hud_;  // g_hud_split: the HUD's elements, and the draw's remap (its viewport and scissor)
    Image smaa_area_, smaa_search_;
    GLuint blit_sampler_ = 0, copy_sampler_ = 0;
    std::vector<Query> counted_;
    struct Recorded {
        Image im;
        std::string note;
    };
    std::vector<Recorded> recorded_;  // XBE_INTERP_RECORD's ring, the next written at recorded_next_
    uint64_t recorded_next_ = 0;
    std::vector<Report> reports_;
    uint32_t poll_draws_ = 0;  // Draw looks at reports_ every 32nd draw
    // drawing again: the frame's draws' geometry where they put it in the rings, by their serial (Draw calls in the
    // pass, Pass and Uncounted as Vulkan's pass_serial_), for a draw drawn again as the frame drew it (AsDrawn) to
    // draw from instead of putting the same bytes in again, while the stores they went to are the rings' still
    struct KeptGeometry {
        uint32_t serial = 0;
        uint64_t vertex_store = 0, index_store = 0;  // the rings' generations
        uint32_t buffer_count = 0, index_bytes = 0, index_offset = 0;
        GLenum index_type = 0;
        uint32_t base[16]{}, bytes[16]{};
        // as assembled, before Draw repacked misaligned streams, and the strides and element offsets after
        uint32_t source_bytes[16]{}, stride[16]{};
        uint16_t offset[16]{};
    };
    std::vector<KeptGeometry> kept_geometry_;
    size_t kept_next_ = 0;
    uint32_t serial_ = 0;
    bool as_drawn_ = false, uncounted_ = false;  // AsDrawn and Uncounted, for the next Draw
    bool keep_geometry_ = false;
    uint32_t ww_ = 0, wh_ = 0;
    int max_texture_ = 8192;
    bool ui_ = false;
    State sprite_;
    Assembled assembled_;
    std::array<std::vector<uint8_t>, 16> color_buffers_;

    static OpenGLBackend*& Self() {
        static OpenGLBackend* self = nullptr;
        return self;
    }

    // ---- the context: current on the thread drawing, handed over when another starts to
    void Current() {
        const auto me = std::this_thread::get_id();
        if (owner_ == me || !context_) return;
        if (!SDL_GL_MakeCurrent(window_, context_)) LOGE("opengl: context not current: %s", SDL_GetError());
        owner_ = me;
    }
    // Current, and a render size SetGuestSize changed worked out before anything is drawn at it
    bool rescale_ = false;
    bool first_frame_ = true;  // no picture shown yet
    // The window takes the display mode asked for after the context is made, the compositor animating its size: the
    // first frame (the boot logo, drawn once) is made at the size the window has when it settles (the desktop's, or
    // the size it holds for 150 ms, 2 s at most), or it is stretched to that size when the frame is shown
    void SettleWindow() {
        const auto start = std::chrono::steady_clock::now();
        // a Wayland window gets its fullscreen size once it has shown a picture: a black one, to wait for the size after
        SetDrawFbo(0);
        const float black[4] = {0, 0, 0, 1};
        gl::ClearBufferfv(GL_COLOR, 0, black);
        SDL_GL_SwapWindow(window_);
        const app::Mode desk = app::Desktop();
        uint32_t w = 0, h = 0, last_w = 0, last_h = 0;
        auto changed = std::chrono::steady_clock::now();
        while (SinceMs(start) < 2000) {
            app::PixelSize(w, h);
            if (w != last_w || h != last_h) {
                last_w = w, last_h = h;
                changed = std::chrono::steady_clock::now();
            }
            if (w && h && ((w == desk.width && h == desk.height) || SinceMs(changed) > 150)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (w && h && (w != ww_ || h != wh_) && Resize()) {
            requested_frame_ = {};
            rescale_ = true;
        }
        LOGR("opengl: the window settled at %ux%u after %.0f ms", w, h, SinceMs(start));
    }
    void Begin() {
        Current();
        if (first_frame_ && context_ && !app::Welcoming()) {
            first_frame_ = false;
            SettleWindow();
        }
        if (std::exchange(rescale_, false)) ApplyRenderScale();
    }
    void Release() {
        if (!context_ || owner_ != std::this_thread::get_id()) return;
        SDL_GL_MakeCurrent(window_, nullptr);
        owner_ = {};
    }

    // ---- the shader cache: each stage's binds and GLSL by its source's hash
    void LoadShaderCache() {
        shader_cache_path_ = app::CacheDir() / "opengl-shaders-v1.bin";
        FILE* f = OpenFile(shader_cache_path_, "rb");
        if (!f) return;
        std::fseek(f, 0, SEEK_END);
        const long length = std::ftell(f);
        std::rewind(f);
        uint64_t magic = 0;
        if (length < 8 || length > 128 * 1024 * 1024 || std::fread(&magic, 8, 1, f) != 1 ||
            magic != kShaderCacheMagic) {
            std::fclose(f);
            return;
        }
        shader_cache_valid_ = true;
        for (;;) {
            CacheRecord r{};
            const size_t got = std::fread(&r, 1, sizeof(r), f);
            if (!got && std::feof(f)) break;
            if (got != sizeof(r) || !r.bytes || r.bytes > 8 * 1024 * 1024 || r.reserved) {
                shader_cache_valid_ = false;
                break;
            }
            std::vector<uint8_t> bytes(r.bytes);
            if (std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size() ||
                Hash(bytes.data(), bytes.size()) != r.checksum) {
                shader_cache_valid_ = false;
                break;
            }
            shader_cache_[r.key] = std::move(bytes);
        }
        std::fclose(f);
        LOGR("opengl: loaded %zu cached shaders", shader_cache_.size());
    }
    void SaveShader(uint64_t key, std::vector<uint8_t> bytes) {
        FILE* f = OpenFile(shader_cache_path_, shader_cache_valid_ ? "ab" : "wb");
        shader_cache_[key] = std::move(bytes);
        if (!f) return;
        bool ok = true;
        auto put = [&](uint64_t k, const std::vector<uint8_t>& b) {
            const CacheRecord r{k, Hash(b.data(), b.size()), uint32_t(b.size()), 0};
            ok = ok && std::fwrite(&r, sizeof(r), 1, f) == 1 && std::fwrite(b.data(), 1, b.size(), f) == b.size();
        };
        if (!shader_cache_valid_) {
            ok = std::fwrite(&kShaderCacheMagic, 8, 1, f) == 1;
            for (const auto& [k, b] : shader_cache_) put(k, b);
        } else {
            put(key, shader_cache_[key]);
        }
        ok = std::fclose(f) == 0 && ok;
        shader_cache_valid_ = ok;
    }

    // ---- the program cache: each stage program's binary as the driver made it (glGetProgramBinary), by the key of
    // its stage. A link is the warm-up's cost (4 ms or more each, serialized by the driver); a binary loads in a
    // fraction of that. The file holds a tag of the driver and translator; another tag starts it over.
    struct ProgramBin {
        uint64_t offset, checksum;
        uint32_t bytes, format;
    };
    std::unordered_map<uint64_t, ProgramBin> program_index_;
    std::filesystem::path program_cache_path_;
    std::mutex program_lock_;  // the index and the file
    FILE* program_read_ = nullptr;
    bool program_cache_on_ = false, program_cache_valid_ = false;
    uint64_t program_tag_ = 0;
    std::atomic<size_t> program_hits_{0};
    // where the warm-up's time went: loading binaries and linking ; us and counts
    std::atomic<uint64_t> bin_us_{0}, bin_max_us_{0}, link_fresh_us_{0}, link_fresh_n_{0};
    void LoadProgramCache() {
        if (!program_cache_on_) return;
        program_cache_path_ = app::CacheDir() / "opengl-programs.bin";
        FILE* f = OpenFile(program_cache_path_, "rb");
        if (!f) return;
        uint64_t head[2] = {};
        std::fseek(f, 0, SEEK_END);
        const uint64_t length = uint64_t(std::ftell(f));
        std::rewind(f);
        if (std::fread(head, 8, 2, f) != 2 || head[0] != kProgramCacheMagic || head[1] != program_tag_) {
            std::fclose(f);
            return;
        }
        uint64_t at = 16;
        while (at + 24 <= length) {
            uint64_t rec[2];
            uint32_t sizes[2];
            if (std::fread(rec, 8, 2, f) != 2 || std::fread(sizes, 4, 2, f) != 2 || at + 24 + sizes[0] > length) break;
            program_index_[rec[0]] = {at + 24, rec[1], sizes[0], sizes[1]};
            at += 24 + sizes[0];
            if (std::fseek(f, long(at), SEEK_SET)) break;
        }
        program_cache_valid_ = at == length;  // a torn tail: start over at the next save
        if (!program_cache_valid_) program_index_.clear();
        program_read_ = f;
        LOGR("opengl: %zu cached program binaries", program_index_.size());
    }
    // the program id made from its cached binary, 0 when there is none or the driver refuses it
    GLuint LoadProgramBinary(uint64_t key, bool separable = true) {
        std::vector<uint8_t> data;
        ProgramBin b;
        {
            std::lock_guard lock(program_lock_);
            auto it = program_index_.find(key);
            if (it == program_index_.end() || !program_read_) return 0;
            b = it->second;
            data.resize(b.bytes);
            if (std::fseek(program_read_, long(b.offset), SEEK_SET) ||
                std::fread(data.data(), 1, data.size(), program_read_) != data.size() ||
                Hash(data.data(), data.size()) != b.checksum)
                return 0;
        }
        const GLuint id = gl::CreateProgram();
        if (separable) gl::ProgramParameteri(id, GL_PROGRAM_SEPARABLE, GL_TRUE);
        gl::ProgramBinary(id, b.format, data.data(), GLsizei(data.size()));
        GLint ok = 0;
        gl::GetProgramiv(id, GL_LINK_STATUS, &ok);
        if (ok) return id;
        gl::DeleteProgram(id);
        return 0;
    }
    void SaveProgramBinary(uint64_t key, GLuint id) {
        if (!program_cache_on_) return;
        GLint length = 0;
        gl::GetProgramiv(id, GL_PROGRAM_BINARY_LENGTH, &length);
        if (length <= 0) return;
        std::vector<uint8_t> data(static_cast<size_t>(length));
        GLenum format = 0;
        GLsizei got = 0;
        gl::GetProgramBinary(id, length, &got, &format, data.data());
        if (got <= 0) return;
        data.resize(size_t(got));
        std::lock_guard lock(program_lock_);
        if (program_index_.count(key)) return;
        FILE* f = OpenFile(program_cache_path_, program_cache_valid_ ? "ab" : "wb");
        if (!f) return;
        if (!program_cache_valid_) {
            program_index_.clear();
            const uint64_t head[2] = {kProgramCacheMagic, program_tag_};
            std::fwrite(head, 8, 2, f);
        }
        std::fseek(f, 0, SEEK_END);
        const uint64_t at = uint64_t(std::ftell(f));
        const uint64_t checksum = Hash(data.data(), data.size());
        const uint32_t sizes[2] = {uint32_t(data.size()), uint32_t(format)};
        bool ok = std::fwrite(&key, 8, 1, f) == 1 && std::fwrite(&checksum, 8, 1, f) == 1 &&
                  std::fwrite(sizes, 4, 2, f) == 2 && std::fwrite(data.data(), 1, data.size(), f) == data.size();
        ok = std::fclose(f) == 0 && ok;
        program_cache_valid_ = ok;
        if (ok) program_index_[key] = {at + 24, checksum, sizes[0], sizes[1]};
        else program_index_.clear();
        if (!program_read_) program_read_ = OpenFile(program_cache_path_, "rb");
    }

    // ---- stages and programs
    uint64_t CacheKey(uint64_t hash) const {
        return hash ^ (uint64_t(glsl_version_) << 48) ^ (kGlslRevision << 40) ^ (pack420_ ? 0 : uint64_t(1) << 39);
    }
    // a stage's GLSL and binds, from the disk cache or else made from the GLSL and saved there; any thread. main: the
    // render thread, whose counts and timings these are. fresh: set when the GLSL had to be translated
    bool Translate(const std::string& source, const char* entry, const char* profile, bool flip, bool main,
                   std::string& glsl, std::vector<Bind>& binds, bool* fresh = nullptr) {
        const uint64_t key = CacheKey(SourceHash(source, entry, profile) ^ (flip ? kFlipKey : 0));
        {
            std::lock_guard lock(cache_lock_);
            if (auto it = shader_cache_.find(key); it != shader_cache_.end() && !it->second.empty()) {
                const auto& b = it->second;
                const size_t n = b[0];
                if (b.size() >= 1 + n * sizeof(Bind)) {
                    binds.resize(n);
                    if (n) std::memcpy(binds.data(), b.data() + 1, n * sizeof(Bind));
                    glsl.assign(reinterpret_cast<const char*>(b.data() + 1 + n * sizeof(Bind)),
                                b.size() - 1 - n * sizeof(Bind));
                }
            }
        }
        if (!glsl.empty()) return true;
        if (main) g_perf.shaders++;
        if (fresh) *fresh = true;
        const auto start = std::chrono::steady_clock::now();
        std::string err;
        if (!SourceToDriverGlsl(source, entry, profile, glsl_version_, glsl, binds, err, flip, pack420_)) {
            LOGE("opengl: shader %s/%s: %s", entry, profile, err.c_str());
            return false;
        }
        const double ms = SinceMs(start);
        if (ms >= 100) LOGR("opengl: translating %s took %.0f ms (saved for next launch)", profile, ms);
        std::vector<uint8_t> bytes(1 + binds.size() * sizeof(Bind));
        bytes[0] = uint8_t(binds.size());
        if (!binds.empty()) std::memcpy(bytes.data() + 1, binds.data(), binds.size() * sizeof(Bind));
        AppendBytes(bytes, glsl.data(), glsl.size());
        std::lock_guard lock(cache_lock_);
        SaveShader(key, std::move(bytes));
        return true;
    }
    // the GL shader of a stage's GLSL; the driver's verdict is asked for only if its link fails (asking waits for
    // the compile)
    static GLuint MakeShader(const std::string& glsl, char profile) {
        const GLuint shader = gl::CreateShader(ShaderType(profile));
        const char* text = glsl.c_str();
        gl::ShaderSource(shader, 1, &text, nullptr);
        gl::CompileShader(shader);
        return shader;
    }
    // st made from its cached binary, if there is one the driver takes (st.hash and st.binds set)
    bool TakeBinary(Stage& st, bool main) {
        if (!program_cache_on_) return false;
        const auto start = std::chrono::steady_clock::now();
        const GLuint cached = LoadProgramBinary(st.hash);
        if (!cached) return false;
        const uint64_t us = uint64_t(SinceMs(start) * 1000);
        bin_us_ += us;
        for (uint64_t m = bin_max_us_; us > m && !bin_max_us_.compare_exchange_weak(m, us););
        if (!pack420_) BindByName(cached);
        st.program = cached;
        program_hits_++;
        return true;
    }
    // a stage's separable program on its way: compile and link issued. The driver may still be at it when LinkBegin
    // returns (ARB_parallel_shader_compile): LinkEnd waits for it
    struct Linking {
        GLuint program, shader;
        Stage stage;
        std::string glsl;  // for a failed link's log
    };
    Linking LinkBegin(Stage&& st, std::string&& glsl, char profile) {
        const auto start = std::chrono::steady_clock::now();
        ReturnAfterDiscard(glsl);
        Linking l{gl::CreateProgram(), MakeShader(glsl, profile), std::move(st), std::move(glsl)};
        gl::ProgramParameteri(l.program, GL_PROGRAM_SEPARABLE, GL_TRUE);
        gl::AttachShader(l.program, l.shader);
        gl::LinkProgram(l.program);
        link_fresh_us_ += uint64_t(SinceMs(start) * 1000);
        return l;
    }
    bool LinkEnd(Linking& l) {
        const auto start = std::chrono::steady_clock::now();
        GLint ok = 0;
        gl::GetProgramiv(l.program, GL_LINK_STATUS, &ok);
        link_fresh_us_ += uint64_t(SinceMs(start) * 1000);
        link_fresh_n_++;
        if (!ok) {
            char log[2048]{};
            gl::GetShaderiv(l.shader, GL_COMPILE_STATUS, &ok);
            if (!ok) gl::GetShaderInfoLog(l.shader, sizeof(log), nullptr, log);
            else gl::GetProgramInfoLog(l.program, sizeof(log), nullptr, log);
            LOGE("opengl: GLSL: %s", log);
            static std::atomic<int> shown{0};
            if (shown.fetch_add(1) < 2) LOGR("opengl: the GLSL:\n%s", l.glsl.c_str());
            gl::DeleteShader(l.shader);
            gl::DeleteProgram(l.program);
            return false;
        }
        gl::DeleteShader(l.shader);  // the program keeps what it needs
        if (!pack420_) BindByName(l.program);
        SaveProgramBinary(l.stage.hash, l.program);
        l.stage.program = l.program;
        return true;
    }
    // the driver's own threads for the links and compiles issued before their results are asked for, on the
    // context current now (without the extension each link runs on the thread that issues it)
    static void UseCompilerThreads() {
        using Fn = void(APIENTRY*)(GLuint);
        const bool arb = SDL_GL_ExtensionSupported("GL_ARB_parallel_shader_compile");
        if (!arb && !SDL_GL_ExtensionSupported("GL_KHR_parallel_shader_compile")) return;
        if (const auto set = reinterpret_cast<Fn>(SDL_GL_GetProcAddress(arb ? "glMaxShaderCompilerThreadsARB"
                                                                           : "glMaxShaderCompilerThreadsKHR")))
            set(0xFFFFFFFFu);  // as many as the driver likes
    }
    // a stage or program the warm-up made, handed over once (its objects were finished before it was put here)
    template <typename T>
    bool TakeWarm(std::unordered_map<uint64_t, T>& from, uint64_t key, T& into) {
        std::lock_guard lock(warm_.lock);
        auto it = from.find(key);
        if (it == from.end()) return false;
        into = std::move(it->second);
        from.erase(it);
        return true;
    }
    // the render thread's stage, linked now. flip: it does glClipControl's work (opengl_glsl.h)
    bool Compile(const std::string& source, const char* entry, const char* profile, bool flip, Stage& out) {
        PerfScope timing{g_perf.compile};
        std::string glsl;
        if (!Translate(source, entry, profile, flip, true, glsl, out.binds)) return false;
        if (kGlEs) {  // no program pipelines on ES (Link): the text waits for the programs it is linked into
            ReturnAfterDiscard(glsl);
            out.glsl = std::move(glsl);
            out.profile = profile[0];
            out.program = 1;
            return true;
        }
        if (TakeBinary(out, true)) return true;
        g_perf.psos++;
        Linking l = LinkBegin(std::move(out), std::move(glsl), profile[0]);
        const bool ok = LinkEnd(l);
        out = std::move(l.stage);
        return ok;
    }
    // last: no tessellation or geometry stage follows this vertex stage
    Stage* CachedStage(const std::string& source, const char* entry, const char* profile, bool last = true) {
        const bool flip = !clip_control_ && last && (profile[0] == 'v' || profile[0] == 'd' || profile[0] == 'g');
        const uint64_t key = SourceHash(source, entry, profile) ^ (flip ? kFlipKey : 0);
        auto [it, added] = stages_.try_emplace(key);
        Stage& st = it->second;
        if (added) {
            const auto start = std::chrono::steady_clock::now();
            const bool warm = TakeWarm(warm_.stages, key, st);
            if (!warm) {
                st.hash = key;
                if (!Compile(source, entry, profile, flip, st)) st.program = 0;
            }
            st.bit = StageBit(profile[0]);
            if (const double ms = SinceMs(start); ms >= 20)
                LOGR("opengl: the render thread's %s stage %s took %.0f ms (warm-up %s)", profile, warm ? "from the warm-up" : "compiled", ms,
                     warm_running_ ? "running" : "done");
        }
        return st.program ? &st : nullptr;
    }
    Program* Link(std::initializer_list<const Stage*> stages) {
        uint64_t key = 0x51ED27;
        for (const Stage* s : stages)
            if (s) key = Hash(&s->hash, sizeof(s->hash), key);
        auto [it, added] = programs_.try_emplace(key);
        Program& p = it->second;
        if (!added) return p.id ? &p : nullptr;
        if (kGlEs) return LinkWhole(key, p, stages);
        gl::GenProgramPipelines(1, &p.id);
        for (const Stage* s : stages) {
            if (!s) continue;
            gl::BindProgramPipeline(p.id);  // the object exists from its first bind on
            bound_.pipeline = p.id;
            gl::UseProgramStages(p.id, s->bit, s->program);
            for (const Bind& b : s->binds)
                if (std::none_of(p.binds.begin(), p.binds.end(), [&](const Bind& o) { return o.unit == b.unit; }))
                    p.binds.push_back(b);
        }
        return &p;
    }
    // ES: the draw's stages linked into one program, as before the pipelines. Mali links the stages of a pipeline when a
    // draw first uses them and again at other times, seconds of frames; a program is linked once, here
    Program* LinkWhole(uint64_t key, Program& p, std::initializer_list<const Stage*> stages) {
        for (const Stage* s : stages)
            if (s)
                for (const Bind& b : s->binds)
                    if (std::none_of(p.binds.begin(), p.binds.end(), [&](const Bind& o) { return o.unit == b.unit; }))
                        p.binds.push_back(b);
        GLuint id = program_cache_on_ ? LoadProgramBinary(key, false) : 0;
        if (id) program_hits_++;
        if (!id) {
            id = gl::CreateProgram();
            GLuint shaders[5];
            int n = 0;
            for (const Stage* s : stages)
                if (s) gl::AttachShader(id, shaders[n++] = MakeShader(s->glsl, s->profile));
            gl::LinkProgram(id);
            GLint ok = 0;
            gl::GetProgramiv(id, GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[2048]{};
                GLint compiled = 1;
                for (int i = 0; i < n && compiled; i++) {
                    gl::GetShaderiv(shaders[i], GL_COMPILE_STATUS, &compiled);
                    if (!compiled) gl::GetShaderInfoLog(shaders[i], sizeof(log), nullptr, log);
                }
                if (compiled) gl::GetProgramInfoLog(id, sizeof(log), nullptr, log);
                LOGE("opengl: GLSL: %s", log);
            }
            for (int i = 0; i < n; i++) gl::DeleteShader(shaders[i]);
            if (!ok) {
                gl::DeleteProgram(id);
                p.id = 0;
                return nullptr;
            }
            SaveProgramBinary(key, id);
        }
        p.id = id;
        return &p;
    }
    // a program's samplers and uniform blocks bound as their names say (opengl_glsl.h: pack420 false)
    void BindByName(GLuint id) {
        gl::UseProgram(id);
        GLint count = 0;
        gl::GetProgramiv(id, GL_ACTIVE_UNIFORMS, &count);
        for (GLint i = 0; i < count; i++) {
            char name[128] = {};
            GLint size = 0;
            GLenum type = 0;
            gl::GetActiveUniform(id, GLuint(i), sizeof(name), nullptr, &size, &type, name);
            const int unit = GlslBindingOf(name, 'u');
            if (unit < 0) continue;
            const GLint at = gl::GetUniformLocation(id, name);
            if (at >= 0) gl::Uniform1i(at, unit);
        }
        count = 0;
        gl::GetProgramiv(id, GL_ACTIVE_UNIFORM_BLOCKS, &count);
        for (GLint i = 0; i < count; i++) {
            char name[128] = {};
            gl::GetActiveUniformBlockName(id, GLuint(i), sizeof(name), nullptr, name);
            const int binding = GlslBindingOf(name, 'B');
            if (binding >= 0) gl::UniformBlockBinding(id, GLuint(i), GLuint(binding));
        }
        gl::UseProgram(0);  // a program in use would hide the pipeline
    }
    // ---- the warm-up: the stages the shipped records (app::GameInfo::base_shaders), the disc's (shader_gen) and
    // those another renderer on this PC recorded list, made on a thread of its own before a draw asks for them. Each
    // is a program of its own, so their pairing (the records' pipelines) costs no link
    // the records earlier runs left, and their file open for this run's (a second instance on this PC only reads)
    void OpenRecords() {
        record_.Open(app::CacheDir(), RecordLayout(), app::Instance() <= 1);
        warm_entries_ = record_.TakeEntries();
        warm_programs_ = record_.TakePrograms();
    }
    // a draw's new stages, noted for the warm-up of the next run (not a point sprite's pixel stage: Metal's rule)
    void RecordVertex(const shader_record::VertexEntry& ve, const State& s, bool program) {
        record_.Add(shader_record::kVertex, &ve, sizeof(ve));
        if (program) record_.AddProgram(s.vs->hash, s.vs->program);
    }
    void RecordPixel(const Stage* stage, const PixelKey& pk) {
        if (!stage || (pk.proj & kProjPointSprite)) return;
        record_.Add(shader_record::kPixel, &pk, sizeof(pk));
    }
    // the warm-up on its thread: the first from the records the last run left, a later one (the settings changed) from
    // the file as this run has it
    void StartWarmUp(bool again = false) {
        if (warm_contexts_.empty()) return;
        warm_stamp_ = shader_gen::Stamp(shader_gen::Context{});
        warm_.stop = false;
        warm_running_ = true;
        // the first warm-up waits for the logo: the render thread starts it, and parks itself, after the first
        // present with real draws (HoldForWarmUp); XBE_GL_WARM_HOLD=0 starts it at once, beside the frames
        const char* hold = diag::Env("XBE_GL_WARM_HOLD");
        hold_pending_ = !again && !(hold && *hold == '0');
        warm_go_ = !hold_pending_;
        warm_.thread = std::thread([this, again] {
            if (!SDL_GL_MakeCurrent(warm_windows_[0], warm_contexts_[0])) {
                LOGR("opengl: the warm-up's context is not current: %s", SDL_GetError());
                warm_running_ = false;
                return;
            }
            WarmUp(again);
            gl::Finish();
            SDL_GL_MakeCurrent(warm_windows_[0], nullptr);
            warm_running_ = false;
        });
    }
    // the warm-up again once the settings menu has shut on settings that draw with other shaders (fog, a shading on or
    // off), so they are made now and not as first drawn. A few frames after, for the settings to have settled; one
    // still running for the old settings is stopped, and waited for over further frames
    void CheckWarmUp() {
        if (warm_contexts_.empty()) return;
        if (shader_record::g_settings_closed.exchange(false)) warm_check_ = 3;
        if (!warm_check_ || (warm_check_ > 1 && --warm_check_)) return;
        const uint64_t stamp = shader_gen::Stamp(shader_gen::Context{});
        if (!app::Get().shader_warmup || stamp == warm_stamp_) {
            warm_check_ = 0;
            return;
        }
        if (warm_running_) {
            warm_.stop = true;
            warm_stamp_ = 0;
            return;
        }
        if (warm_.thread.joinable()) warm_.thread.join();
        warm_check_ = 0;
        LOGR("shaders: the settings changed, warming up again");
        StartWarmUp(true);
    }
    uint64_t warm_stamp_ = 0;
    int warm_check_ = 0;
    std::atomic<bool> warm_running_{false};
    void StopWarmUp() {
        warm_.stop = true;
        if (warm_.thread.joinable()) warm_.thread.join();
    }
    // contexts on windows of their own to share objects with the context current now, one per thread making them
    void MakeWarmContexts() {
        const char* off = diag::Env("XBE_GL_WARMUP");  // 0: none, to compare with
        if (!app::Get().shader_warmup || (off && *off == '0')) return;
        // one by default: the driver serializes their compiles, and several held the render thread's first frames
        // for as long as the warm-up ran; XBE_GL_WARM_CONTEXTS=N to compare
        unsigned n = 1;
        if (const char* e = diag::Env("XBE_GL_WARM_CONTEXTS")) n = std::clamp(unsigned(std::atoi(e)), 1u, 4u);
        for (unsigned i = 0; i < n; i++) {
            SDL_Window* w = SDL_CreateWindow("", 1, 1, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
            SDL_GLContext c = nullptr;
            if (w) {
                SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
                c = SDL_GL_CreateContext(w);
                SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
                SDL_GL_MakeCurrent(window_, context_);  // the new one was made current
            }
            if (!c) {
                if (!i) LOGR("opengl: no context for the shader warm-up: %s", SDL_GetError());
                if (w) SDL_DestroyWindow(w);
                break;
            }
            warm_windows_.push_back(w);
            warm_contexts_.push_back(c);
        }
    }
    // ---- the hold: the logo's frame is shown, then the render thread only presents that frame again, the overlay
    // over it, until the warm-up is done: the warm-up has the driver nearly to itself (its 3000 loads take 2.6 s
    // instead of stalling every call of the game's frames)
    std::atomic<bool> warm_go_{true};  // the warm-up's GL work may start
    bool hold_pending_ = false;        // the render thread's: no present has started the warm-up yet
    static constexpr unsigned kHoldMinDraws = 4;    // draws a present needs to be the logo's
    unsigned present_index_ = 0;
    uint64_t frame_draws_ = 0;
    void WaitWarmGo() {  // the warm-up's threads, before their first GL call; a render thread that never presents lets go
        for (int i = 0; i < 7500 && !warm_go_ && !warm_.stop; i++) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    bool hold_text_ = false;  // the "Loading..." over the picture while the game waits
    // centred, a quarter of the window's height above its bottom
    void DrawLoadingText() {
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const char* text = "Loading...";
        const float height = std::max(16.0f, size.y * 0.045f);
        ImFont* font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(height, FLT_MAX, 0.0f, text);
        const ImVec2 at(std::floor((size.x - extent.x) * 0.5f), std::floor(size.y * 0.75f - extent.y * 0.5f));
        ImDrawList* list = ImGui::GetForegroundDrawList();
        list->AddText(font, height, ImVec2(at.x + height * 0.05f, at.y + height * 0.05f), IM_COL32(0, 0, 0, 200), text);
        list->AddText(font, height, at, IM_COL32(255, 255, 255, 235), text);
    }
    // at the start of a present: is this the one to hold at? Its own picture then draws the text, in its own swap
    // (a second draw of the picture afterwards showed black: the picture is not what shown_ names any more)
    void HoldCandidate() {
        if (!hold_pending_ || !warm_running_) return;
        const unsigned index = present_index_ + 1;
        hold_text_ = frame_draws_ >= kHoldMinDraws || index >= 30;
    }
    // the composed picture (screen_) on the window, and the overlay over it
    void DrawToWindow() {
        // onto the window, flipped: its rows run bottom up
        Neutral();
        SetReadFbo(FramebufferOf(screen_));
        SetDrawFbo(0);
        gl::BlitFramebuffer(0, 0, GLint(ww_), GLint(wh_), 0, GLint(wh_), GLint(ww_), 0, GL_COLOR_BUFFER_BIT,
                            GL_NEAREST);
        if (ui_) {
            std::lock_guard lock(app::UiLock());
            app::UiNewFrame();
            app::UiFontResize();
            ImGui_ImplOpenGL3_NewFrame();
            ImGui::NewFrame();
            if (app::Welcoming()) app::DrawWelcome();
            else if (app::kGame.ui) app::kGame.ui(fps_);
            if (hold_text_) DrawLoadingText();
            touch::Draw();
            ImGui::Render();
            if (clip_control_) gl::ClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);  // ImGui draws the window's way up
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            if (clip_control_) gl::ClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
            Invalidate();
            gl::BindVertexArray(vao_);
            gl::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices_.buffer);
        }
    }
    // after a present, on the render thread
    void HoldForWarmUp() {
        const uint64_t draws = std::exchange(frame_draws_, 0);
        present_index_++;
        if (!hold_text_) return;  // decided when the present began (HoldCandidate): its picture carries the text
        hold_pending_ = false;
        const auto start = std::chrono::steady_clock::now();
        LOGR("opengl: the game waits at present %u (%llu draws) for the shaders", present_index_, (unsigned long long)draws);
        warm_go_ = true;
        // the held picture presented again and again meanwhile, for the overlay over it to keep moving
        while (warm_running_ && SinceMs(start) < 20000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            DrawToWindow();
            SDL_GL_SwapWindow(window_);
        }
        hold_text_ = false;
        if (!warm_running_) TouchTextures();
        LOGR("opengl: the game goes on after %.0f ms", SinceMs(start));
    }
    // one small texture of each kind the game makes (2D, cube and volume, each format), made on the render thread as
    // Texture() makes them: the first of a kind costs the driver milliseconds, which is a frame dropped in the middle
    // of the game otherwise. Each is logged with its time (the first 2D one costs about 12 ms). XBE_GL_TOUCH=0 leaves it out
    void TouchTextures() {
        const char* off = diag::Env("XBE_GL_TOUCH");
        if (off && off[0] == '0') return;
        struct Kind {
            const char* name;
            Host host;
            GLenum target;
        };
        const Kind kinds[] = {{"2D BGRA8", Host::BGRA8, GL_TEXTURE_2D},   {"2D BC1", Host::BC1, GL_TEXTURE_2D},
                              {"2D BC2", Host::BC2, GL_TEXTURE_2D},       {"2D BC3", Host::BC3, GL_TEXTURE_2D},
                              {"2D R32F", Host::R32F, GL_TEXTURE_2D},     {"2D R16", Host::R16Unorm, GL_TEXTURE_2D},
                              {"cube BGRA8", Host::BGRA8, GL_TEXTURE_CUBE_MAP}, {"cube BC1", Host::BC1, GL_TEXTURE_CUBE_MAP},
                              {"cube BC3", Host::BC3, GL_TEXTURE_CUBE_MAP}, {"3D BGRA8", Host::BGRA8, GL_TEXTURE_3D}};
        std::vector<uint8_t> zeros(32 * 32 * 32 * 4);  // the largest level: a 32x32x32 BGRA8 volume (BC blocks and the rest are smaller)
        for (const Kind& k : kinds) {
            const HostFormat fmt = GlFormat(k.host);
            if (!fmt.internal || (fmt.compressed && (!s3tc_ || k.target == GL_TEXTURE_3D))) continue;
            const GLuint id = NewTexture(k.target);
            const uint32_t levels = 4;
            for (uint32_t face = 0; face < (k.target == GL_TEXTURE_CUBE_MAP ? 6u : 1u); face++)
                for (uint32_t level = 0; level < levels; level++) {
                    const uint32_t w = 32u >> level, h = 32u >> level, slices = k.target == GL_TEXTURE_3D ? w : 1u;
                    const GLenum face_target = k.target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : k.target;
                    if (fmt.compressed) {
                        const uint32_t size = std::max((w + 3) / 4, 1u) * std::max((h + 3) / 4, 1u) * (k.host == Host::BC1 ? 8u : 16u);
                        gl::CompressedTexImage2D(face_target, GLint(level), fmt.internal, GLsizei(w), GLsizei(h), 0,
                                                 GLsizei(size), zeros.data());
                    } else if (k.target == GL_TEXTURE_3D) {
                        gl::TexImage3D(k.target, GLint(level), GLint(fmt.internal), GLsizei(w), GLsizei(h), GLsizei(slices), 0,
                                       fmt.format, fmt.type, zeros.data());
                    } else {
                        gl::TexImage2D(face_target, GLint(level), GLint(fmt.internal), GLsizei(w), GLsizei(h), 0, fmt.format,
                                       fmt.type, zeros.data());
                    }
                }
            Complete(k.target, levels);
            gl::Finish();
            gl::DeleteTextures(1, &id);
        }
        Invalidate();
    }
    // what a context has in the works: handed to the draws a batch at a time, so warm_.lock is seldom taken while
    // the context works
    struct Bunch {
        std::vector<Stage> made;
        std::deque<Linking> linking;  // issued, their results not asked for yet
    };
    void Publish(Bunch& bunch) {
        if (bunch.made.empty()) return;
        gl::Finish();  // complete for the other contexts
        std::lock_guard lock(warm_.lock);
        for (Stage& st : bunch.made) {
            const uint64_t hash = st.hash;
            warm_.stages.emplace(hash, std::move(st));
        }
        bunch.made.clear();
    }
    // fn(i, bunch) for each i below n, then end(bunch) once per context: the range split in as many slices as there are contexts, each context (the
    // warm-up's own thread among them) taking one, until stopped
    template <typename Fn, typename End>
    void WarmParallel(size_t n, Fn fn, End end_slice) {
        const size_t contexts = warm_contexts_.size();
        auto run = [&](size_t c) {
            if (c) {
                LowerThreadPriority();
                if (!SDL_GL_MakeCurrent(warm_windows_[c], warm_contexts_[c])) return;
            }
            WaitWarmGo();
            UseCompilerThreads();
            Bunch bunch;
            for (size_t i = n * c / contexts, end = n * (c + 1) / contexts; !warm_.stop && i < end; i++) {
                fn(i, bunch);
            }
            end_slice(bunch);
            Publish(bunch);
            if (c) SDL_GL_MakeCurrent(warm_windows_[c], nullptr);
        };
        std::vector<std::thread> pool;
        for (size_t c = 1; c < contexts; c++) pool.emplace_back(run, c);
        run(0);
        for (auto& t : pool) t.join();
    }
    using WarmMade = std::unordered_set<uint64_t>;  // the stages made or on their way, by hash
    void WarmUp(bool again) {
        struct Done {
            ~Done() { shader_record::SetWork(shader_record::Work::None); }
        } done;
        // what runs before recorded, by this renderer or another on this PC
        std::vector<shader_record::Entry> entries = std::move(warm_entries_);
        if (again) shader_record::ReadRecords(app::CacheDir() / "shaders.rec", RecordLayout(), entries);
        shader_record::Programs programs = warm_programs_;
        shader_record::AddDiscPrograms(programs);  // the recorded vertex programs this machine hasn't run yet
        std::unordered_set<uint64_t> ids;
        for (const auto& e : entries) ids.insert(e.id);
        if (app::kGame.base_shaders) {
            std::vector<shader_record::Entry> base;
            if (shader_record::ReadRecords(app::kGame.base_shaders, app::kGame.base_shaders_size, kRecordLayout, base)) {
                for (auto& e : base)
                    if (ids.insert(e.id).second) entries.push_back(std::move(e));
            } else {
                LOGR("shaders: the shipped records are of another layout, left out");
            }
        }
        const shader_gen::Context ctx;
        std::vector<shader_record::Entry> disc;
        const bool kept = shader_gen::Load(ctx, false, warm_.stop, disc);
        for (auto& e : disc)
            if (ids.insert(e.id).second) entries.push_back(std::move(e));
        WarmMade made;
        WarmEntries(entries, programs, made, kept ? "recorded and disc" : "recorded");
        if (kept || warm_.stop) return;
        shader_record::SetWork(shader_record::Work::Generating);
        if (!shader_gen::Load(ctx, true, warm_.stop, disc)) return;
        std::vector<shader_record::Entry> fresh;
        for (auto& e : disc)
            if (ids.insert(e.id).second) fresh.push_back(std::move(e));
        WarmEntries(fresh, programs, made, "disc");
    }
    void WarmEntries(const std::vector<shader_record::Entry>& entries, const shader_record::Programs& programs,
                     WarmMade& made, const char* what) {
        if (entries.empty()) return;
        const auto t = std::chrono::steady_clock::now();
        std::vector<const shader_record::Entry*> shaders;
        for (const auto& e : entries)
            if (e.kind == shader_record::kVertex || e.kind == shader_record::kPixel) shaders.push_back(&e);
        shader_record::SetWork(shader_record::Work::Compiling, uint32_t(shaders.size() * 2));  // translated, then linked
        // the GLSL of each, translated on a few threads (the driver's part needs this context)
        struct Translated {
            uint64_t hash = 0;
            char profile = 0;
            std::string glsl;
            std::vector<Bind> binds;
        };
        std::vector<Translated> list(shaders.size());
        ParallelFor(shaders.size(), warm_.stop, [&](size_t i) {
            struct Tick {
                bool fresh = false;
                ~Tick() {
                    if (fresh) shader_record::g_work_real.store(true, std::memory_order_relaxed);
                    shader_record::g_work_done.fetch_add(1, std::memory_order_relaxed);
                }
            } tick;
            const shader_record::Entry& e = *shaders[i];
            static const std::vector<uint32_t> none;
            std::string src;
            const char* profile = "vs_5_0";
            if (e.kind == shader_record::kVertex && e.bytes.size() == sizeof(shader_record::VertexEntry)) {
                shader_record::VertexEntry v;
                std::memcpy(&v, e.bytes.data(), sizeof(v));
                if (v.shading > g_program_shading.size()) return;
                auto p = programs.find(v.program);
                if (v.program && p == programs.end()) return;  // a program this machine has not run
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
            // as CachedStage keys them: a vertex stage with a last stage's flip
            const bool flip = !clip_control_ && profile[0] == 'v';
            Translated& m = list[i];
            m.hash = SourceHash(src, "main", profile) ^ (flip ? kFlipKey : 0);
            if (Translate(src, "main", profile, flip, false, m.glsl, m.binds, &tick.fresh)) m.profile = profile[0];
        });
        const double translated_ms = SinceMs(t);
        // one program for each stage, several links issued before the first one's result is asked for, so the driver's
        // threads work on them side by side
        std::vector<Translated*> jobs;
        for (Translated& m : list)
            if (m.profile && made.insert(m.hash).second) jobs.push_back(&m);
        shader_record::g_work_done.fetch_add(uint32_t(shaders.size() - jobs.size()), std::memory_order_relaxed);
        std::atomic<size_t> stage_made{0};
        constexpr size_t kLinksAhead = 32;
        const auto job_done = [&](Stage&& st, Bunch& bunch) {
            stage_made++;
            shader_record::g_work_done.fetch_add(1, std::memory_order_relaxed);
            bunch.made.push_back(std::move(st));
            if (bunch.made.size() >= kLinksAhead) Publish(bunch);
        };
        const auto finish_oldest = [&](Bunch& bunch) {
            Linking l = std::move(bunch.linking.front());
            bunch.linking.pop_front();
            if (LinkEnd(l)) job_done(std::move(l.stage), bunch);
            else shader_record::g_work_done.fetch_add(1, std::memory_order_relaxed);
        };
        WarmParallel(
            jobs.size(),
            [&](size_t i, Bunch& bunch) {
                Translated& m = *jobs[i];
                Stage st;
                st.hash = m.hash;
                st.binds = std::move(m.binds);
                if (TakeBinary(st, false)) return job_done(std::move(st), bunch);
                shader_record::g_work_real.store(true, std::memory_order_relaxed);
                bunch.linking.push_back(LinkBegin(std::move(st), std::move(m.glsl), m.profile));
                if (bunch.linking.size() >= kLinksAhead) finish_oldest(bunch);
            },
            [&](Bunch& bunch) {
                while (!bunch.linking.empty()) finish_oldest(bunch);
            });
        LOGR("shaders: opengl warm-up: %zu %s stages translated in %.0f ms; %zu of %zu programs made by %.0f ms "
             "(%zu contexts)%s",
             shaders.size(), what, translated_ms, stage_made.load(), jobs.size(), SinceMs(t), warm_contexts_.size(),
             warm_.stop ? ", stopped" : "");
        LOGR("shaders: warm-up time: %zu binaries loaded in %.0f ms (%.2f ms each, slowest %.1f ms), %zu linked (the "
             "thread waited %.2f ms each)",
             program_hits_.load(), bin_us_ / 1000.0, bin_us_ / 1000.0 / std::max<size_t>(program_hits_, 1),
             bin_max_us_ / 1000.0, size_t(link_fresh_n_), link_fresh_us_ / 1000.0 / std::max<uint64_t>(link_fresh_n_, 1));
    }
    Stage* PassStage(const char* source, const char* entry) {
        std::string name = std::string(entry) + '\n' + source;
        auto it = pass_stages_.find(name);
        if (it != pass_stages_.end()) return it->second;
        Stage* s = CachedStage(source, entry, "ps_5_0");
        pass_stages_.emplace(std::move(name), s);
        return s;
    }

    // ---- state, set only when it differs from what is set
    void SetEnable(GLenum cap, bool on, bool& cur) {
        if (bound_.valid && cur == on) return;
        on ? gl::Enable(cap) : gl::Disable(cap);
        cur = on;
    }
    void SetProgram(GLuint id) {
        if (bound_.valid && bound_.pipeline == id) return;
        if (kGlEs) gl::UseProgram(id);
        else gl::BindProgramPipeline(id);
        bound_.pipeline = id;
    }
    void SetDrawFbo(GLuint fbo) {
        if (bound_.valid && bound_.draw_fbo == fbo) return;
        gl::BindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        bound_.draw_fbo = fbo;
    }
    void SetReadFbo(GLuint fbo) {
        if (bound_.valid && bound_.read_fbo == fbo) return;
        gl::BindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        bound_.read_fbo = fbo;
    }
    void SetViewport(const Viewport& v) {
        if (bound_.valid && !std::memcmp(&bound_.viewport, &v, sizeof(v))) return;
        if (gl::ViewportIndexedf) gl::ViewportIndexedf(0, v.x, v.y, v.w, v.h);
        else gl::Viewport(GLint(std::lround(v.x)), GLint(std::lround(v.y)), GLsizei(std::lround(v.w)),
                          GLsizei(std::lround(v.h)));
        bound_.viewport = v;
    }
    void SetScissor(const Rect& r) {
        SetEnable(GL_SCISSOR_TEST, true, bound_.scissor);
        if (bound_.valid && !std::memcmp(&bound_.scissor_rect, &r, sizeof(r))) return;
        gl::Scissor(r.left, r.top, std::max(r.right - r.left, 0), std::max(r.bottom - r.top, 0));
        bound_.scissor_rect = r;
    }
    void SetMasks(uint8_t color, bool depth, uint32_t stencil) {
        if (!bound_.valid || bound_.mask != color) {
            gl::ColorMask(color & 1, (color >> 1) & 1, (color >> 2) & 1, (color >> 3) & 1);
            bound_.mask = color;
            bound_.vel_mask = -1;  // every attachment's
        }
        if (!bound_.valid || bound_.zwrite != depth) {
            gl::DepthMask(depth);
            bound_.zwrite = depth;
        }
        if (!bound_.valid || bound_.swmask != stencil) {
            gl::StencilMask(stencil);
            bound_.swmask = stencil;
        }
    }
    void SetBlend(bool on, GLenum src, GLenum dst, GLenum src_alpha, GLenum dst_alpha, GLenum op, GLenum op_alpha,
                  const float* color = nullptr) {
        SetEnable(GL_BLEND, on, bound_.blend);
        if (!on) return;
        if (!bound_.valid || bound_.src != src || bound_.dst != dst || bound_.src_alpha != src_alpha ||
            bound_.dst_alpha != dst_alpha) {
            gl::BlendFuncSeparate(src, dst, src_alpha, dst_alpha);
            bound_.src = src, bound_.dst = dst, bound_.src_alpha = src_alpha, bound_.dst_alpha = dst_alpha;
        }
        if (!bound_.valid || bound_.op != op || bound_.op_alpha != op_alpha) {
            gl::BlendEquationSeparate(op, op_alpha);
            bound_.op = op, bound_.op_alpha = op_alpha;
        }
        if (color && (!bound_.valid || std::memcmp(bound_.blend_color, color, sizeof(bound_.blend_color)))) {
            gl::BlendColor(color[0], color[1], color[2], color[3]);
            std::memcpy(bound_.blend_color, color, sizeof(bound_.blend_color));
        }
    }
    void SetDepth(bool test, GLenum func) {
        SetEnable(GL_DEPTH_TEST, test, bound_.depth);
        if (test && (!bound_.valid || bound_.zfunc != func)) {
            gl::DepthFunc(func);
            bound_.zfunc = func;
        }
    }
    void SetStencil(bool on, GLenum func, uint32_t ref, uint32_t mask, GLenum fail, GLenum zfail, GLenum pass) {
        SetEnable(GL_STENCIL_TEST, on, bound_.stencil);
        if (!on) return;
        if (!bound_.valid || bound_.sfunc != func || bound_.sref != ref || bound_.smask != mask) {
            gl::StencilFunc(func, GLint(ref), mask);
            bound_.sfunc = func, bound_.sref = ref, bound_.smask = mask;
        }
        if (!bound_.valid || bound_.sfail != fail || bound_.szfail != zfail || bound_.spass != pass) {
            gl::StencilOp(fail, zfail, pass);
            bound_.sfail = fail, bound_.szfail = zfail, bound_.spass = pass;
        }
    }
    void SetRaster(bool cull, GLenum front, bool wire, float zslope, float zbias) {
        SetEnable(GL_CULL_FACE, cull, bound_.cull);
        if (!bound_.valid || bound_.front != front) {
            gl::FrontFace(clip_control_ ? front : front == GL_CW ? GL_CCW : GL_CW);  // mirrored by the vertex stage
            bound_.front = front;
        }
        const GLenum polygon = wire ? GL_LINE : GL_FILL;
        if (!bound_.valid || bound_.polygon != polygon) {
            gl::PolygonMode(GL_FRONT_AND_BACK, polygon);
            bound_.polygon = polygon;
        }
        const bool offset = zslope != 0 || zbias != 0;
        if (!bound_.valid || bound_.offset != offset) {
            for (GLenum cap : {GL_POLYGON_OFFSET_FILL, GL_POLYGON_OFFSET_LINE, GL_POLYGON_OFFSET_POINT})
                offset ? gl::Enable(cap) : gl::Disable(cap);
            bound_.offset = offset;
        }
        if (offset && (!bound_.valid || bound_.zslope != zslope || bound_.zbias != zbias)) {
            gl::PolygonOffset(zslope, zbias);
            bound_.zslope = zslope, bound_.zbias = zbias;
        }
    }
    void SetTexture(int unit, GLenum target, GLuint tex) {
        if (bound_.valid && bound_.unit_tex[unit] == tex && bound_.unit_target[unit] == target) return;
        gl::ActiveTexture(GL_TEXTURE0 + unit);
        // another target's texture left on the unit would be read by nothing, but is unbound so a deleted name's
        // binding never lingers in what is cached
        if (bound_.unit_tex[unit] && bound_.unit_target[unit] != target)
            gl::BindTexture(bound_.unit_target[unit], 0);
        gl::BindTexture(target, tex);
        bound_.unit_tex[unit] = tex;
        bound_.unit_target[unit] = target;
    }
    void SetSampler(int unit, GLuint sampler) {
        if (bound_.valid && bound_.unit_sampler[unit] == sampler) return;
        gl::BindSampler(unit, sampler);
        bound_.unit_sampler[unit] = sampler;
    }
    // the GL state as nothing of ours knows it (ImGui drew, or nothing was set yet): everything set again
    void Invalidate() {
        bound_ = Bound{};
        last_vsc_valid_ = last_dc_valid_ = false;
    }
    void Validate() { bound_.valid = true; }
    // what a clear or a blit is affected by, off: every channel written, no scissor
    // (after Invalidate the cache isn't true yet: only the scissor and masks are set here, so it stays invalid until
    // a pass or draw has set the rest; validated early, a pass's blend, depth and raster state were left as the
    // last draw had them, a frame generation picture's seed pass added to the picture under it)
    void Neutral() {
        const bool was = bound_.valid;
        SetEnable(GL_SCISSOR_TEST, false, bound_.scissor);
        SetMasks(15, true, 255);
        if (was) Validate();
    }
    // a full-screen triangle's state: Neutral, nothing tested or blended, no culling
    void PassState() {
        Neutral();
        SetBlend(false, 0, 0, 0, 0, 0, 0);
        SetDepth(false, GL_ALWAYS);
        SetStencil(false, 0, 0, 0, 0, 0, 0);
        SetRaster(false, GL_CW, false, 0, 0);
        Validate();
    }
    void BindViews(const Program& p, const View* views, size_t view_count, const GLuint* samplers,
                   size_t sampler_count) {
        for (const Bind& b : p.binds) {
            const View v = b.t < view_count ? views[b.t] : View{};
            SetTexture(b.unit, b.target, v.target == b.target ? v.tex : 0);
            SetSampler(b.unit, b.s < sampler_count ? samplers[b.s] : 0);
        }
    }

    // ---- framebuffers: one for each pair of color and depth textures drawn to
    GLuint Framebuffer(GLuint color, GLuint depth) {
        const uint64_t key = uint64_t(color) | uint64_t(depth) << 32;
        auto it = framebuffers_.find(key);
        if (it != framebuffers_.end()) return it->second;
        GLuint fbo = 0;
        g_perf.targets++;
        gl::GenFramebuffers(1, &fbo);
        gl::BindFramebuffer(GL_FRAMEBUFFER, fbo);
        bound_.draw_fbo = bound_.read_fbo = fbo;
        if (color) gl::FramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, color, 0);
        if (depth) gl::FramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0);
        if (!color) {
            gl::DrawBuffer(GL_NONE);
            gl::ReadBuffer(GL_NONE);
        }
        const GLenum status = gl::CheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) LOG_FIRST(8, "opengl: framebuffer incomplete (0x%X)", unsigned(status));
        framebuffers_.emplace(key, fbo);
        return fbo;
    }
    // the frame's colour and depth with the picture's velocity beside the colour (MotionInDraw), drawn into together
    GLuint VelocityFramebuffer(GLuint color, GLuint depth, GLuint velocity) {
        const std::array<GLuint, 3> key{color, depth, velocity};
        auto it = vel_framebuffers_.find(key);
        if (it != vel_framebuffers_.end()) return it->second;
        GLuint fbo = 0;
        g_perf.targets++;
        gl::GenFramebuffers(1, &fbo);
        gl::BindFramebuffer(GL_FRAMEBUFFER, fbo);
        bound_.draw_fbo = bound_.read_fbo = fbo;
        gl::FramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, color, 0);
        gl::FramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, velocity, 0);
        if (depth) gl::FramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0);
        const GLenum buffers[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        gl::DrawBuffers(2, buffers);
        const GLenum status = gl::CheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) LOG_FIRST(8, "opengl: velocity framebuffer incomplete (0x%X)", unsigned(status));
        vel_framebuffers_.emplace(key, fbo);
        return fbo;
    }
    GLuint FramebufferOf(const Image& im) { return im.depth ? Framebuffer(0, im.tex.get()) : Framebuffer(im.tex.get(), 0); }
    void Forget(GLuint tex) {
        for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {
            if (GLuint(it->first) == tex || GLuint(it->first >> 32) == tex) {
                if (bound_.draw_fbo == it->second) bound_.draw_fbo = ~0u;
                if (bound_.read_fbo == it->second) bound_.read_fbo = ~0u;
                gl::DeleteFramebuffers(1, &it->second);
                it = framebuffers_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = vel_framebuffers_.begin(); it != vel_framebuffers_.end();) {
            if (it->first[0] == tex || it->first[1] == tex || it->first[2] == tex) {
                if (bound_.draw_fbo == it->second) bound_.draw_fbo = ~0u;
                if (bound_.read_fbo == it->second) bound_.read_fbo = ~0u;
                gl::DeleteFramebuffers(1, &it->second);
                it = vel_framebuffers_.erase(it);
            } else {
                ++it;
            }
        }
        for (int u = 0; u < kUnits; u++)
            if (bound_.unit_tex[u] == tex) bound_.unit_tex[u] = 0;
    }

    // ---- buffers
    // room for bytes more in one store: grown or orphaned now if it hasn't, so the Puts that follow (a draw's streams,
    // its two constant blocks) land in the same store; one started over between them leaves those before behind
    void Reserve(Ring& r, uint32_t bytes) {
        if (bytes > r.capacity / 4 || !r.capacity) {
            const uint32_t wanted = std::max(r.least, std::bit_ceil(bytes * 4));
            if (wanted > r.capacity) {
                NewStore(r, wanted);
                return;
            }
        }
        if (uint64_t(r.next) + bytes > r.capacity) NewStore(r, r.capacity);
    }
    // a new store of capacity bytes, written from its start: the old one orphaned (the GPU keeps it), or, mapped,
    // fenced and kept for when the GPU is past it (a grown ring's old ones deleted, the driver keeping them as long)
    void NewStore(Ring& r, uint32_t capacity) {
        r.generation++;
        r.next = 0;
        if (!persistent_) {
            if (!r.buffer) gl::GenBuffers(1, &r.buffer);
            gl::BindBuffer(r.target, r.buffer);
            gl::BufferData(r.target, capacity, nullptr, GL_STREAM_DRAW);
            r.capacity = capacity;
            return;
        }
        if (r.buffer) {
            if (r.mapped && capacity == r.capacity)
                r.spare.push_back({r.buffer, r.mapped, gl::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)});
            else gl::DeleteBuffers(1, &r.buffer);
            r.buffer = 0;
            r.mapped = nullptr;
        }
        if (capacity != r.capacity) {
            for (const auto& old : r.spare) {
                gl::DeleteSync(old.done);
                gl::DeleteBuffers(1, &old.buffer);
            }
            r.spare.clear();
            r.capacity = capacity;
        }
        // the oldest kept store, once the GPU is past it; waited for when there are many (the GPU frames behind)
        while (!r.spare.empty()) {
            const Ring::Spare old = r.spare.front();
            const bool many = r.spare.size() >= kRingStores;
            const GLenum w = gl::ClientWaitSync(old.done, GL_SYNC_FLUSH_COMMANDS_BIT, many ? 1'000'000'000ull : 0);
            if (w != GL_ALREADY_SIGNALED && w != GL_CONDITION_SATISFIED) {
                if (many) LOG_FIRST(4, "opengl: a ring's store still in use after a second (0x%X)", unsigned(w));
                break;
            }
            r.spare.pop_front();
            gl::DeleteSync(old.done);
            r.buffer = old.buffer;
            r.mapped = old.mapped;
            gl::BindBuffer(r.target, r.buffer);
            return;
        }
        constexpr GLbitfield kFlags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        gl::GenBuffers(1, &r.buffer);
        gl::BindBuffer(r.target, r.buffer);
        gl::GetError();
        gl::BufferStorage(r.target, capacity, nullptr, kFlags);
        const GLenum storage_error = gl::GetError();
        r.mapped = static_cast<uint8_t*>(gl::MapBufferRange(r.target, 0, capacity, kFlags));
        if (!r.mapped || storage_error)
            LOGR("opengl: persistent map of %u bytes (target 0x%X): storage 0x%X, map 0x%X", capacity, unsigned(r.target),
                 unsigned(storage_error), unsigned(gl::GetError()));
    }
    // copy: the bytes of them written, the rest left as the store had it (a block its shader reads only the start of)
    bool Put(Ring& r, const void* data, uint32_t bytes, uint32_t align, uint32_t& offset, uint32_t copy = ~0u) {
        const uint32_t written = std::min(bytes, copy);
        if (bytes > r.capacity / 4 || !r.capacity) {
            const uint32_t wanted = std::max(r.least, std::bit_ceil(bytes * 4));
            if (wanted > r.capacity) NewStore(r, wanted);
        }
        uint32_t at = (r.next + align - 1) / align * align;
        if (uint64_t(at) + bytes > r.capacity) {
            NewStore(r, r.capacity);
            at = 0;
        }
        if (r.mapped) {
            // the index list's binding is the vertex array's: set as before; the others are bound by range or
            // attribute
            if (r.target == GL_ELEMENT_ARRAY_BUFFER) gl::BindBuffer(r.target, r.buffer);
            std::memcpy(r.mapped + at, data, written);
        } else {
            gl::BindBuffer(r.target, r.buffer);
            void* p = gl::MapBufferRange(r.target, at, bytes,
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (!p) {
                LOG_FIRST(8, "opengl: buffer map failed (0x%X)", unsigned(gl::GetError()));
                return false;
            }
            std::memcpy(p, data, written);
            gl::UnmapBuffer(r.target);
        }
        offset = at;
        r.next = at + bytes;
        r.frame_bytes += bytes;
        g_perf.upload += bytes;
        return true;
    }
    // a uniform block's constants at binding, from the ring (at least min bytes bound, zeros past size)
    bool Constants(GLuint binding, const void* data, uint32_t size, uint32_t* where = nullptr, uint32_t copy = ~0u) {
        // the draws' registers (b0) and draw constants (b1) bound again by the next draw: a pass took the binding
        (binding ? last_dc_valid_ : last_vsc_valid_) = false;
        if (!binding) vsc_bound_ = true;
        uint32_t offset = 0;
        const uint64_t generation = uniforms_.generation;
        if (!Put(uniforms_, data, size, uint32_t(ubo_align_), offset, copy)) return false;
        gl::BindBufferRange(GL_UNIFORM_BUFFER, binding, uniforms_.buffer, offset, size);
        if (where) *where = offset;
        // a new store: the draws' other block, kept bound from draw to draw while unchanged (or under a fur draw's
        // shells), written to it again; its range in the old store now reads unwritten bytes (flickering draws)
        if (uniforms_.generation != generation) {
            if (binding != 0 && last_vsc_valid_) {
                if (Put(uniforms_, last_vsc_.data(), sizeof(last_vsc_), uint32_t(ubo_align_), offset)) {
                    gl::BindBufferRange(GL_UNIFORM_BUFFER, 0, uniforms_.buffer, offset, sizeof(last_vsc_));
                    last_vsc_span_ = 192;  // all of it written
                }
                else last_vsc_valid_ = false;
            }
            if (binding != 1 && last_dc_valid_) {
                if (Put(uniforms_, &last_dc_, sizeof(last_dc_), uint32_t(ubo_align_), offset)) {
                    gl::BindBufferRange(GL_UNIFORM_BUFFER, 1, uniforms_.buffer, offset, sizeof(last_dc_));
                    last_dc_whole_ = true;
                }
                else last_dc_valid_ = false;
            }
        }
        return true;
    }

    // ---- textures
    GLuint NewTexture(GLenum target) {
        GLuint id = 0;
        g_perf.newtex++;
        gl::GenTextures(1, &id);
        gl::ActiveTexture(kEditUnit);
        gl::BindTexture(target, id);
        return id;
    }
    // the texture just made: complete with levels levels, filtered nearest (a unit without a sampler reads it so)
    void Complete(GLenum target, uint32_t levels) {
        if (target == GL_TEXTURE_2D_MULTISAMPLE) return;
        gl::TexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl::TexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl::TexParameteri(target, GL_TEXTURE_BASE_LEVEL, 0);
        gl::TexParameteri(target, GL_TEXTURE_MAX_LEVEL, GLint(levels ? levels - 1 : 0));
    }
    bool ColorTexture(Image& im, GLenum internal, GLenum format, GLenum type, const void* pixels = nullptr,
                      uint32_t row = 0) {
        im.target = GL_TEXTURE_2D;
        im.tex = Tex(NewTexture(GL_TEXTURE_2D));
        if (row) gl::PixelStorei(GL_UNPACK_ROW_LENGTH, GLint(row));
        gl::TexImage2D(GL_TEXTURE_2D, 0, GLint(internal), GLsizei(im.w), GLsizei(im.h), 0, format, type, pixels);
        if (row) gl::PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        Complete(GL_TEXTURE_2D, 1);
        return true;
    }
    View GetField(ShadingField (*read)()) {
        if (!read) return {};
        const auto data = read();
        if (!data.data || !data.w || !data.h) return {};
        auto& field = fields_[read];
        if (!field.tex || field.w != data.w || field.h != data.h || field.epoch != data.version) {
            if (!field.tex || field.w != data.w || field.h != data.h) {
                field = Image{};
                field.w = data.w;
                field.h = data.h;
            }
            ColorTexture(field, GL_R32F, GL_RED, GL_FLOAT, data.data);
            field.epoch = data.version;
        }
        return field.view();
    }
    uint32_t RenderSize(float size) const {
        return uint32_t(std::clamp(std::lround(size), 1L, long(max_texture_)));
    }
    bool CreateTargetImage(Image& im) {
        im.target = im.samples > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
        im.tex = Tex(NewTexture(im.target));
        const GLenum internal = im.depth ? GL_DEPTH24_STENCIL8 : GL_RGBA8;
        if (im.samples > 1) {
            gl::TexImage2DMultisample(im.target, GLsizei(im.samples), internal, GLsizei(im.w), GLsizei(im.h), GL_TRUE);
        } else {
            if (kGlEs && !im.depth && gl::TexStorage2D) {  // a storage image (the frame generation's) must be immutable on ES
                gl::TexStorage2D(im.target, 1, internal, GLsizei(im.w), GLsizei(im.h));
            } else {
                gl::TexImage2D(im.target, 0, GLint(internal), GLsizei(im.w), GLsizei(im.h), 0,
                               im.depth ? GL_DEPTH_STENCIL : GL_BGRA,
                               im.depth ? GL_UNSIGNED_INT_24_8 : GL_UNSIGNED_BYTE, nullptr);
            }
            Complete(im.target, 1);
        }
        if (im.depth) {
            SetDrawFbo(Framebuffer(0, im.tex.get()));
            Neutral();
            gl::ClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
        }
        return true;
    }
    // what a framebuffer's attachments are read as, copied so drawing into one while reading it is no feedback loop
    void Blit(const Image& source, const Rect& from, const Image& destination, const Rect& to, GLbitfield mask,
              GLenum filter) {
        Neutral();
        // both made before either is bound: making one binds it as the read and the draw framebuffer
        const GLuint read = FramebufferOf(source), draw = FramebufferOf(destination);
        SetReadFbo(read);
        SetDrawFbo(draw);
        gl::BlitFramebuffer(from.left, from.top, from.right, from.bottom, to.left, to.top, to.right, to.bottom, mask,
                            filter);
    }
    static GLbitfield Mask(const Image& im) {
        return im.depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT;
    }
    // a half float colour target of this size, made anew only when the size changes
    bool HalfFloatTarget(Image& im, uint32_t w, uint32_t h) {
        if (im.tex && im.w == w && im.h == h) return true;
        Image next;
        next.w = w;
        next.h = h;
        next.target = GL_TEXTURE_2D;
        next.tex = Tex(NewTexture(GL_TEXTURE_2D));
        gl::TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, GLsizei(w), GLsizei(h), 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
        Complete(GL_TEXTURE_2D, 1);
        im = std::move(next);
        return true;
    }
    // Smooth depth of field (vulkan.cpp's SmoothDepthOfField, kSmoothDofGlsl): the title's composite (NoteDepthOfField's
    // table) drawn over the frame as a lens blur at half size in its place; false when it can't be, the draw goes on
    bool SmoothDepthOfField(const State& s, Image& rt) {
        TextureDesc d;
        if (rt.depth || !s.textures[0] || !Describe(s.textures[0], d)) return false;
        auto zit = targets_.find(ResourceKey(d.data, true));
        if (zit == targets_.end() || zit->second.guest.w != d.width || zit->second.guest.h != d.height) return false;
        Image& z = zit->second;
        if (z.w != rt.w || z.h != rt.h) return false;
        const ShadingField table = FocusField();
        if (!table.data || table.w < 2) return false;
        const uint32_t hw = (rt.w + 1) / 2, hh = (rt.h + 1) / 2;
        for (Image& im : dof_)
            if (!HalfFloatTarget(im, hw, hh)) return false;
        const View field = GetField(&FocusField);
        Image* frame = Snapshot(rt);
        Image* depth = Snapshot(z);
        if (!field.tex || !frame || !depth) return false;
        NoteSmoothDepthOfField();  // super fur's haze by the lens blur's (HazeField)
        // fur marked the frame's alpha this frame: it lends its depth to its edge
        const bool furred = rt.fur_frame == frame_;
        const float k = float(rt.h) / float(std::max<uint32_t>(rt.guest.h, 1));  // host pixels per console pixel
        const float most = std::min(DofRadius() * k * 0.5f, 16.0f);               // half size pixels
        const float p[12] = {1.0f / rt.w, 1.0f / rt.h, float(rt.w), float(rt.h),
                             1.0f / hw,   1.0f / hh,   float(hw),   float(hh),
                             most,        DofFocus(table), furred ? 1.0f : 0.0f, std::max(k, 1.0f)};
        const Viewport half{0, 0, float(hw), float(hh)};
        const bool ok =
            FullScreenPass(kSmoothDofGlsl, "down", dof_[0], half, {depth->view(), frame->view(), field}, p) &&
            FullScreenPass(kSmoothDofGlsl, "nearh", dof_[1], half, {dof_[0].view()}, p) &&
            FullScreenPass(kSmoothDofGlsl, "nearv", dof_[2], half, {dof_[1].view()}, p) &&
            FullScreenPass(kSmoothDofGlsl, "gather", dof_[3], half, {dof_[0].view(), dof_[2].view()}, p) &&
            FullScreenPass(kSmoothDofGlsl, "apply", rt, {0, 0, float(rt.w), float(rt.h)},
                           {frame->view(), dof_[3].view(), depth->view(), field}, p);
        if (ok) MarkWritten(rt);
        return ok;
    }
    Image* SnapshotResource(Image& source) {
        auto& copy = feedback_[ResourceKey(source.data, source.depth) | (uint64_t(source.samples) << 40)];
        if (!copy.tex || copy.w != source.w || copy.h != source.h || copy.samples != source.samples) {
            copy = Image{};
            copy.w = source.w;
            copy.h = source.h;
            copy.depth = source.depth;
            copy.data = source.data;
            copy.guest = source.guest;
            copy.samples = source.samples;
            if (!CreateTargetImage(copy)) return nullptr;
        }
        Blit(source, WholeImage(source), copy, WholeImage(copy), Mask(source), GL_NEAREST);
        copy.drawn = false;  // its stencil copy (StencilView) stale
        return &copy;
    }
    // a depth snapshot's stencil, as a stencil texture (a copy in stencil index mode); none without stencil textures
    View StencilView(Image& snapshot) {
        if (!stencil_texturing_ || !snapshot.depth) return {};
        if (!snapshot.stencil) {
            Image s;
            s.w = snapshot.w;
            s.h = snapshot.h;
            s.depth = true;
            s.samples = snapshot.samples;
            if (!CreateTargetImage(s)) return {};
            gl::ActiveTexture(kEditUnit);
            gl::BindTexture(s.target, s.tex.get());
            gl::TexParameteri(s.target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
            snapshot.stencil = std::move(s.tex);
            snapshot.drawn = false;
        }
        if (!snapshot.drawn) {
            Neutral();
            SetReadFbo(FramebufferOf(snapshot));
            SetDrawFbo(Framebuffer(0, snapshot.stencil.get()));
            gl::BlitFramebuffer(0, 0, GLint(snapshot.w), GLint(snapshot.h), 0, 0, GLint(snapshot.w),
                                GLint(snapshot.h), GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
            snapshot.drawn = true;
        }
        return {snapshot.stencil.get(), snapshot.target};
    }
    Image* DepthBytes(Image& source, uint32_t format, Image* furred = nullptr) {
        const uint64_t key = uint64_t(source.data) << 32 | format;
        auto& out = depth_bytes_[key];
        if (!out.tex || out.w != source.w || out.h != source.h) {
            out = Image{};
            out.w = source.w;
            out.h = source.h;
            out.guest = source.guest;
            if (!CreateTargetImage(out)) return nullptr;
        }
        const bool multisampled = source.ms && source.newest == Image::Newest::Multisampled;
        Image* sampled = SnapshotResource(multisampled ? *source.ms : source);
        if (!sampled) return nullptr;
        if (furred && !Resolve(*furred)) furred = nullptr;
        // GL's stencil texture has the stencil in red; multisampled, the size in constants 8 and 9
        float constants[12]{};
        constants[8] = float(source.w);
        constants[9] = float(source.h);
        DepthByteOrder(format, constants);
        constants[7] = g_outlines.load(std::memory_order_relaxed) ? 1.0f : 0.0f;  // the marks left out
        if (furred) {
            constants[4] = 1;
            constants[5] = float(furred->w) / source.w;
            constants[6] = float(source.w) / source.guest.w;
        }
        const Viewport viewport{0, 0, float(out.w), float(out.h)};
        const View stencil = StencilView(*sampled);
        return FullScreenPass(multisampled ? GlDepthBytesMultisampled().c_str() : kDepthBytesGlsl, "psmain", out, viewport,
                              {sampled->view(), stencil, furred ? furred->view() : View{}}, constants)
                   ? &out
                   : nullptr;
    }
    // a full-screen triangle of ps into destination's viewport, views at t0 up, the pass constants at b1 and b0
    bool Pass(Stage* ps, Image& destination, const Viewport& viewport, std::initializer_list<View> views,
              const void* b0 = nullptr, uint32_t b0_size = 0, const float* b1 = nullptr) {
        if (!ps) return false;
        Program* p = Link({blit_vs_, ps});
        if (!p) return false;
        PassState();
        SetDrawFbo(destination.depth ? Framebuffer(0, destination.tex.get()) : Framebuffer(destination.tex.get(), 0));
        SetViewport(viewport);
        SetProgram(p->id);
        if (b0 && !Constants(0, b0, b0_size)) return false;
        if (b1 && !Constants(1, b1, sizeof(float) * kPassConstantFloats)) return false;
        const GLuint samplers[] = {blit_sampler_, copy_sampler_};
        BindViews(*p, views.begin(), views.size(), samplers, 2);
        gl::DrawArrays(GL_TRIANGLES, 0, 3);
        return true;
    }
    bool FullScreenPass(const char* source, const char* entry, Image& destination, const Viewport& viewport,
                        std::initializer_list<View> views, std::span<const float> constants) {
        float padded[kPassConstantFloats]{};
        if (constants.size() > kPassConstantFloats) return false;
        std::copy(constants.begin(), constants.end(), padded);
        return Pass(PassStage(source, entry), destination, viewport, views, nullptr, 0, padded);
    }
    // source's from into destination's to, scaled with sampler's filter: a blit, or a draw into a multisampled one
    bool BlitColor(const Image& source, const Rect& from, Image& destination, const Rect& to, GLuint sampler) {
        if (destination.samples == 1 && source.samples == 1) {
            Blit(source, from, destination, to, GL_COLOR_BUFFER_BIT, sampler == copy_sampler_ ? GL_NEAREST : GL_LINEAR);
            return true;
        }
        const float uv[] = {float(from.left) / source.w, float(from.top) / source.h,
                            float(from.right - from.left) / source.w, float(from.bottom - from.top) / source.h};
        const Viewport vp{float(to.left), float(to.top), float(to.right - to.left), float(to.bottom - to.top)};
        if (!copy_ps_) return false;
        Program* p = Link({blit_vs_, copy_ps_});
        if (!p) return false;
        PassState();
        SetDrawFbo(Framebuffer(destination.tex.get(), 0));
        SetViewport(vp);
        SetProgram(p->id);
        if (!Constants(0, uv, sizeof(uv))) return false;
        const View view = source.view();
        BindViews(*p, &view, 1, &sampler, 1);
        gl::DrawArrays(GL_TRIANGLES, 0, 3);
        return true;
    }
    // source's depth and stencil into destination: a blit (resolving, or scaled), or into a multisampled target from a
    // single sampled one, drawn (the stencil a bit a pass, kept only with stencil textures)
    bool PreserveDepth(Image& source, Image& destination) {
        if (destination.samples == 1 || destination.samples == source.samples) {
            if (source.samples > 1 && (source.w != destination.w || source.h != destination.h)) return false;
            Blit(source, WholeImage(source), destination, WholeImage(destination),
                 GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
            return true;
        }
        if (source.samples != 1 || !copy_depth_ps_) return false;
        Image* sampled = SnapshotResource(source);
        if (!sampled) return false;
        const View stencil = StencilView(*sampled);
        const View views[] = {sampled->view(), stencil};
        SetDrawFbo(Framebuffer(0, destination.tex.get()));
        Neutral();
        gl::ClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
        Program* depth = Link({blit_vs_, copy_depth_ps_});
        if (!depth) return false;
        PassState();
        SetViewport({0, 0, float(destination.w), float(destination.h)});
        SetDepth(true, GL_ALWAYS);
        SetMasks(0, true, 0);
        SetProgram(depth->id);
        BindViews(*depth, views, 2, nullptr, 0);
        gl::DrawArrays(GL_TRIANGLES, 0, 3);
        Program* bits = stencil.tex && copy_stencil_ps_ ? Link({blit_vs_, copy_stencil_ps_}) : nullptr;
        if (bits) {
            SetDepth(false, GL_ALWAYS);
            SetProgram(bits->id);
            BindViews(*bits, views, 2, nullptr, 0);
            for (uint32_t i = 0; i < 8; ++i) {
                const uint32_t constants[4] = {1u << i};
                if (!Constants(0, constants, sizeof(constants))) break;
                SetMasks(0, false, 1u << i);
                SetStencil(true, GL_ALWAYS, 255, 255, GL_KEEP, GL_KEEP, GL_REPLACE);
                gl::DrawArrays(GL_TRIANGLES, 0, 3);
            }
        }
        return true;
    }
    Viewport PictureViewport() const {
        const float aspect = app::FrameAspect();
        const float width = std::min(float(ww_), wh_ * aspect);
        const float height = width / aspect;
        return {(ww_ - width) / 2, (wh_ - height) / 2, width, height};
    }
    bool SmaaLookup(Image& image, GLenum internal, GLenum format, uint32_t width, uint32_t height,
                    const uint8_t* pixels) {
        if (image.tex) return true;
        image.w = width;
        image.h = height;
        gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        return ColorTexture(image, internal, format, GL_UNSIGNED_BYTE, pixels);
    }
    // what Targets asks of a backend, beside the images' own making and copying
    static bool HasTexture(const Image& image) { return bool(image.tex); }
    bool BlitWhole(const Image& source, Image& destination, bool linear) {
        return BlitColor(source, WholeImage(source), destination, WholeImage(destination),
                         linear ? blit_sampler_ : copy_sampler_);
    }
    void ResolveColor(const Image& source, Image& destination) {
        Blit(source, WholeImage(source), destination, WholeImage(destination), GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    bool CopyPixels(const Image& source, GuestRect source_rect, Image& destination, GuestRect destination_rect) {
        const auto from = RenderRect(source, source_rect);
        const auto to = RenderRect(destination, destination_rect);
        if (Empty(from) || Empty(to)) return false;
        Blit(source, from, destination, to, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        return true;
    }
    void BeforeResize() {}
    // what DrawSteps asks of a backend
    bool VertexConstants(const void* data, size_t size) { return Constants(0, data, uint32_t(size), &vc_offset_); }
    // what PostEffects asks of a backend, beside FullScreenPass
    static Viewport ViewportOf(uint32_t width, uint32_t height) { return {0, 0, float(width), float(height)}; }
    static std::pair<float, float> ViewportSize(const Viewport& viewport) { return {viewport.w, viewport.h}; }
    static View In(const Image& image) { return image.view(); }
    View StencilIn(Image& image) { return StencilView(image); }
    bool SmaaLookups(View& area, View& search) {
        if (!SmaaLookup(smaa_area_, GL_RG8, GL_RG, kSmaaAreaW, kSmaaAreaH, kSmaaArea) ||
            !SmaaLookup(smaa_search_, GL_R8, GL_RED, kSmaaSearchW, kSmaaSearchH, kSmaaSearch))
            return false;
        area = smaa_area_.view();
        search = smaa_search_.view();
        return true;
    }
    void ClearColor(Image& image) {
        SetDrawFbo(FramebufferOf(image));
        Neutral();
        const float zero[4] = {};
        gl::ClearBufferfv(GL_COLOR, 0, zero);
    }
    // none without stencil textures
    Image* StencilSnapshot(Image& depth) { return stencil_texturing_ ? Snapshot(depth) : nullptr; }
    static const char* OutlineSource() { return kOutlineGlsl; }
    // no HDR output here
    bool HdrHighlights() const { return false; }
    void KeepHdrWorld(Image&) {}
    void Fill(const Image& im, const std::vector<uint8_t>& px, uint32_t pitch) {
        if (hud_pending_ && im.data == hud_frame_) hud_unsafe_ = true;
        gl::ActiveTexture(kEditUnit);
        gl::BindTexture(GL_TEXTURE_2D, im.tex.get());
        gl::PixelStorei(GL_UNPACK_ROW_LENGTH, GLint(pitch / 4));
        gl::TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(im.w), GLsizei(im.h), GL_BGRA, GL_UNSIGNED_BYTE, px.data());
        gl::PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
    // ---- pictures drawn in a guest texture's place (Metal's ReplacedTexture and what it calls)
    // a BGRA texture of levels levels, none filled yet
    bool NewBgra(Image& im, uint32_t w, uint32_t h, uint32_t levels) {
        im = Image{};
        im.target = GL_TEXTURE_2D;
        im.w = w;
        im.h = h;
        im.tex = Tex(NewTexture(GL_TEXTURE_2D));
        return bool(im.tex);
    }
    void PutBgra(uint32_t level, uint32_t w, uint32_t h, const void* px) {
        gl::PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl::TexImage2D(GL_TEXTURE_2D, GLint(level), GL_RGBA8, GLsizei(w), GLsizei(h), 0, GL_BGRA, GL_UNSIGNED_BYTE, px);
    }
    // a replacement's picture as a texture: its levels as made (BGRA, straight alpha, rows tight)
    bool MakeReplacement(Image& im, const gpu::Replacement& r) {
        if (r.levels.empty() || !r.w || !r.h) return false;
        for (uint32_t l = 0; l < r.levels.size(); l++)
            if (r.levels[l].size() < size_t(std::max(r.w >> l, 1u)) * std::max(r.h >> l, 1u) * 4) return false;
        if (!NewBgra(im, r.w, r.h, uint32_t(r.levels.size()))) return false;
        for (uint32_t l = 0; l < r.levels.size(); l++)
            PutBgra(l, std::max(r.w >> l, 1u), std::max(r.h >> l, 1u), r.levels[l].data());
        Complete(GL_TEXTURE_2D, uint32_t(r.levels.size()));
        return true;
    }
    // the player's font's picture of a glyph atlas (ComposeFontAtlas over the title's level 0), each level after a box
    // over the one before
    bool MakeFontAtlas(Image& out, const TextureDesc& d, const FontAtlas& a, const uint8_t* guest,
                       const uint32_t* colors) {
        std::vector<uint8_t> px, up;
        uint32_t pitch = 0;
        DecodeLevel(d, 0, 0, guest, colors, px, pitch);
        if (pitch != d.width * 4)
            for (uint32_t y = 0; y < d.height && size_t(y + 1) * pitch <= px.size(); y++)
                std::memmove(&px[size_t(y) * d.width * 4], &px[size_t(y) * pitch], d.width * 4);
        px.resize(size_t(d.width) * 4 * d.height);
        ComposeFontAtlas(a, px, up);
        const uint32_t levels = FontAtlasLevels(a);
        uint32_t uw = a.w * a.scale, uh = a.h * a.scale;
        if (up.size() < size_t(uw) * uh * 4) return false;
        const uint32_t w0 = uw, h0 = uh;
        if (!NewBgra(out, w0, h0, levels)) return false;
        PutBgra(0, uw, uh, up.data());
        for (uint32_t l = 1; l < levels; l++) {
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
            PutBgra(l, w, h, px.data());
            up.swap(px);
            uw = w;
            uh = h;
        }
        Complete(GL_TEXTURE_2D, levels);
        return true;
    }
    // level 0 of a lightmap to the worker, which prepares its field
    void QueueLightmap(Lightmap& l, const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest,
                       const uint32_t* colors) {
        auto job = std::make_shared<LightmapJob>();
        job->host = fi.host;
        job->w = d.width;
        job->h = d.height;
        // lightmap_size texels across at most: at 512, 128 four times its size, 256 twice, 512 smoothed at its own
        const app::Settings& set = app::Get();
        job->scale = std::max(set.lightmap_size / std::max(d.width, d.height), 1u);
        job->along = float(set.lightmap_smoothing);
        l.params = LightmapParams(set);
        uint32_t pitch = 0;
        DecodeLevel(d, 0, 0, guest, colors, job->px, pitch);
        if (fi.host == Host::BGRA8) {
            if (pitch != d.width * 4)
                for (uint32_t y = 0; y < d.height && size_t(y + 1) * pitch <= job->px.size(); y++)
                    std::memmove(&job->px[size_t(y) * d.width * 4], &job->px[size_t(y) * pitch], d.width * 4);
            job->px.resize(size_t(d.width) * 4 * d.height);
        }
        l.job = job;
        std::lock_guard<std::mutex> lock(lmw_.lock);
        lmw_.queue.push_back(job);
        if (!lmw_.thread.joinable())
            lmw_.thread = std::thread([this] {
                for (;;) {
                    std::shared_ptr<LightmapJob> j;
                    {
                        std::unique_lock<std::mutex> lock(lmw_.lock);
                        lmw_.wake.wait(lock, [&] { return lmw_.stop || !lmw_.queue.empty(); });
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
                    PrepareLightmap(j->px, j->w, j->h, j->along, j->field);
                    j->px = {};
                    j->done.store(true, std::memory_order_release);
                }
            });
        lmw_.wake.notify_one();
    }
    // the worker's field as the larger picture, with its levels
    bool SmoothLightmap(Lightmap& l) {
        const LightmapJob& j = *l.job;
        const LightmapField& f = j.field;
        const uint32_t w = j.w, h = j.h, ow = w * j.scale, oh = h * j.scale;
        const size_t floats = size_t(w) * h * 4;
        if (f.img.size() < floats || f.tensor.size() < floats) return false;
        Image img, ten, out;
        img.w = ten.w = w;
        img.h = ten.h = h;
        gl::PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (!ColorTexture(img, GL_RGBA32F, GL_RGBA, GL_FLOAT, f.img.data()) ||
            !ColorTexture(ten, GL_RGBA32F, GL_RGBA, GL_FLOAT, f.tensor.data()))
            return false;
        uint32_t levels = 1;
        while ((std::max(ow, oh) >> levels) > 0) levels++;
        out.target = GL_TEXTURE_2D;
        out.w = ow;
        out.h = oh;
        out.tex = Tex(NewTexture(GL_TEXTURE_2D));
        for (uint32_t lv = 0; lv < levels; lv++)
            gl::TexImage2D(GL_TEXTURE_2D, GLint(lv), GL_RGBA8, GLsizei(std::max(ow >> lv, 1u)),
                           GLsizei(std::max(oh >> lv, 1u)), 0, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
        Complete(GL_TEXTURE_2D, levels);
        const float p[8] = {float(w), float(h), float(j.scale), float(std::max(f.steps, 0)), f.along, f.step, 0, 0};
        if (!FullScreenPass(kLightmapSmoothGlsl, "ps", out, ViewportOf(ow, oh), {img.view(), ten.view()}, p))
            return false;
        gl::ActiveTexture(kEditUnit);
        gl::BindTexture(GL_TEXTURE_2D, out.tex.get());
        gl::GenerateMipmap(GL_TEXTURE_2D);  // each level a box over the one above
        l.image = std::move(out);
        return true;
    }
    // a lightmap's smoothed copy once made, null while it is made or where the texture is none
    Image* LightmapTexture(uint64_t key, const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                           const uint32_t* colors) {
        constexpr uint32_t kMin = 16, kMax = 512;
        const app::Settings& set = app::Get();
        auto it = lightmaps_.find(key);
        const bool eligible = set.smooth_lightmaps && !d.linear &&
                              (fi.host == Host::BGRA8 || fi.host == Host::BC1 || fi.host == Host::BC2 ||
                               fi.host == Host::BC3) &&
                              std::min(d.width, d.height) >= kMin && std::max(d.width, d.height) <= kMax;
        if (!eligible) {
            if (it != lightmaps_.end()) lightmaps_.erase(it);
            return nullptr;
        }
        Lightmap& l = it != lightmaps_.end() ? it->second : lightmaps_[key];
        if (const uint32_t gen = LightLayersGeneration(); l.layers != gen) {
            l.layers = gen;
            l.layer = LightLayer(d.data);
            if (!l.layer) l.lightmap = false;
        }
        if (!l.lightmap && l.layer && MultipliesStage(s, stage)) l.lightmap = true;
        if (!l.lightmap) return nullptr;
        if ((l.image.tex || l.job || l.failed) && l.params != LightmapParams(set)) {
            l.image = Image{};
            l.job.reset();
            l.failed = false;
        }
        if (!l.image.tex && !l.job && !l.failed)
            QueueLightmap(l, d, fi, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colors);
        if (l.job && l.job->done.load(std::memory_order_acquire)) {
            // a failed one stays failed, so the texture isn't queued again until it changes
            if (!SmoothLightmap(l)) l.failed = true;
            l.job.reset();
        }
        if (!l.image.tex) return nullptr;
        smooth_[stage] = true;
        l.image.frame = frame_;
        return &l.image;
    }
    // a glyph atlas's picture from the player's font, null where the texture is none (or it can't be made)
    Image* FontTexture(uint64_t key, const TextureDesc& d, const FormatInfo& fi, int stage, Image* own,
                       const uint32_t* colors) {
        auto it = fonts_.find(key);
        if (!AnyFontAtlas() && it == fonts_.end()) return nullptr;
        std::shared_ptr<const FontAtlas> atlas;
        if (fi.host == Host::BGRA8 && !fi.compressed) atlas = FontAtlasFor(d.data);
        if (atlas && (atlas->w != d.width || atlas->h != d.height)) atlas.reset();
        if (!atlas) {
            if (it != fonts_.end()) fonts_.erase(it);
            return nullptr;
        }
        FontPicture& f = it != fonts_.end() ? it->second : fonts_[key];
        if (!f.image.tex || f.id != atlas->id || f.signature != own->signature) {
            f.id = atlas->id;
            f.signature = own->signature;
            if (!MakeFontAtlas(f.image, d, *atlas, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colors))
                f.image = Image{};
        }
        if (!f.image.tex) return nullptr;
        smooth_[stage] = true;
        f.image.frame = frame_;
        return &f.image;
    }
    // the picture drawn in place of the guest texture own (the title's, found by its key), once made: the title's until
    // then
    Image* ReplacedTexture(uint64_t key, const TextureDesc& d, const FormatInfo& fi, const TexInfo& info, int stage,
                           Image* own, const uint32_t* colors, uint64_t palette_hash, const State& s) {
        if (!own || info.sign || fi.depth || d.cube || d.depth > 1) return own;
        auto it = replaced_.find(key);
        if (!AnyReplacement() && (it == replaced_.end() || it->second.index < 0))
            return RedrawnOr(key, stage, d, fi, own, colors, palette_hash, s);
        Replaced& r = it != replaced_.end() ? it->second : replaced_[key];
        if (const uint64_t tags = ReplacementTags(); !r.checked || r.tags != tags) {
            r.checked = true;
            r.tags = tags;
            const int index = FindReplacement(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)));
            if (index != r.index) r.image = Image{};
            r.index = index;
        }
        if (r.index >= 0 && !r.image.tex)
            if (const std::shared_ptr<const gpu::Replacement> picture = ReplacementPicture(r.index)) {
                if (MakeReplacement(r.image, *picture)) LOGI("textures: %08X drawn as its replacement, %ux%u", d.data, picture->w, picture->h);
                else r.index = -1;  // the title's texture stays, until its bytes change
            }
        if (!r.image.tex) return RedrawnOr(key, stage, d, fi, own, colors, palette_hash, s);
        smooth_[stage] = true;
        r.image.frame = frame_;
        return &r.image;
    }
    // the texture's recoloured picture (Redrawn), once made; the last one made while a newer is, the title's until then
    Image* RedrawnOr(uint64_t key, int stage, const TextureDesc& d, const FormatInfo& fi, Image* own,
                     const uint32_t* colors, uint64_t palette_hash, const State& s) {
        auto it = redrawn_.find(key);
        if (!AnyRedraw() && (it == redrawn_.end() || !it->second.image.tex))
            return PackedOr(key, s, stage, d, fi, own, colors);
        Redrawn& r = it != redrawn_.end() ? it->second : redrawn_[key];
        const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        if (r.key_due && AnyRedraw()) {
            r.key_due = false;
            r.key = !r.dynamic && pack::Keyable(d) ? pack::Key(d, guest, palette_hash) : 0;
        }
        TrackRedraw(
            r.track, r.dynamic ? 0 : r.key, d, guest, colors, bool(r.image.tex), [&] { r.image = Image{}; },
            [&](const gpu::Replacement& picture) { return MakeReplacement(r.image, picture); });
        if (!r.image.tex) return PackedOr(key, s, stage, d, fi, own, colors);
        smooth_[stage] = true;
        r.image.frame = frame_;
        return &r.image;
    }
    // a texture pack's picture as a texture: BC1 or BC3 as the pack made them, or decoded where the GPU has no S3TC (or
    // a level is under 4 texels, as the title's own textures are)
    bool MakePackImage(Image& im, const pack::Picture& r) {
        if (!r.width || !r.height || !r.levels || r.mips.size() < r.levels) return false;
        const uint32_t block = r.alpha ? 16 : 8;
        const Host host = r.alpha ? Host::BC3 : Host::BC1;
        uint32_t levels = r.levels;
        const bool compressed = s3tc_;
        if (compressed) {
            levels = 0;
            while (levels < r.levels && (r.width >> levels) >= 4 && (r.height >> levels) >= 4) levels++;
        }
        if (!levels) return false;
        for (uint32_t l = 0; l < levels; l++) {
            const uint32_t w = std::max(r.width >> l, 1u), h = std::max(r.height >> l, 1u);
            if (r.mips[l].size() < size_t((w + 3) / 4) * ((h + 3) / 4) * block) return false;
        }
        if (!NewBgra(im, r.width, r.height, levels)) return false;
        std::vector<uint8_t> px;
        for (uint32_t l = 0; l < levels; l++) {
            const uint32_t w = std::max(r.width >> l, 1u), h = std::max(r.height >> l, 1u);
            if (compressed) {
                gl::PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                gl::CompressedTexImage2D(GL_TEXTURE_2D, GLint(l), GlFormat(host).internal, GLsizei(w), GLsizei(h), 0,
                                         GLsizei(size_t((w + 3) / 4) * ((h + 3) / 4) * block), r.mips[l].data());
            } else {
                DecodeBlocks(host, r.mips[l].data(), w, h, px);
                if (px.size() < size_t(w) * h * 4) return false;
                PutBgra(l, w, h, px.data());
            }
        }
        Complete(GL_TEXTURE_2D, levels);
        return true;
    }
    // the texture pack's picture for the texture, once made; a glyph atlas's from the player's font next, the title's
    // texture until then
    Image* PackedOr(uint64_t key, const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, Image* own,
                    const uint32_t* colors) {
        if (auto it = packed_.find(key); it != packed_.end()) {
            Packed& p = it->second;
            if (p.wait) {
                pack::PictureRef r;
                const pack::State st = pack::Find(p.key, d, r);
                if (st != pack::State::Pending) p.wait = false;
                if (st == pack::State::Ready && r) {
                    if (MakePackImage(p.image, *r)) p.shift = r->shift;
                    else p.image = Image{};  // the title's texture stays, until its bytes change
                }
            }
            if (p.image.tex && app::Get().texture_pack) {
                lod_[stage] = p.shift;
                p.image.frame = frame_;
                return &p.image;
            }
        }
        if (Image* font = FontTexture(key, d, fi, stage, own, colors)) return font;
        if (Image* lm = LightmapTexture(key, s, stage, d, fi, colors)) return lm;
        return own;
    }

    Image* Texture(const State& s, int stage, TexInfo& info, bool& target, bool sampled) {
        PerfScope timing{g_perf.bind};
        TextureDesc d;
        info = {};
        target = false;
        smooth_[stage] = false;
        lod_[stage] = 0;
        if (!s.textures[stage] || !Describe(s.textures[stage], d)) return nullptr;
        const auto& fi = Format(d.format);
        info.kind = TextureKind(d);
        info.rect = d.linear;
        auto ti = targets_.find(ResourceKey(d.data, fi.depth));
        auto surface_format = [](uint32_t f) {
            switch (f) {
                case 0x02: case 0x03: case 0x05: case 0x06: case 0x07: case 0x10: case 0x11: case 0x12: case 0x1C:
                case 0x1E: return true;
                default: return false;
            }
        };
        if (ti != targets_.end() && !fi.depth && frame_ > ti->second.frame + 8 &&
            (ti->second.guest.w != d.width || ti->second.guest.h != d.height || !surface_format(d.format))) {
            targets_.erase(ti);
            ti = targets_.end();
        }
        if (ti != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed && ti->second.guest.w == d.width &&
            ti->second.guest.h == d.height) {
            info.shadow = fi.depth ? ShadowDepthKind(d.format) : 0;
            target = true;
            if (!sampled) return nullptr;
            CpuWrite(ti->second);
            return Resolve(ti->second) ? &ti->second : nullptr;
        }
        if (!fi.depth && !fi.compressed && fi.bits == 32 && !d.cube && d.depth == 1) {
            auto z = targets_.find(ResourceKey(d.data, true));
            if (z != targets_.end() && z->second.guest.w == d.width && z->second.guest.h == d.height) {
                info.kind = kTex2D;
                info.flags = uint8_t(kTexDepthBytes | (DepthByteLayout(d.format) << kTexDepthLayoutShift));
                auto color = targets_.find(ResourceKey(s.rt.data, false));
                Image* furred =
                    color != targets_.end() && color->second.fur_frame == frame_ ? &color->second : nullptr;
                target = true;
                return sampled ? DepthBytes(z->second, d.format, furred) : nullptr;
            }
        }
        info.sign = OffsetSigned(d.format, s.tss[stage][kTssColorSign]);
        info.shadow = fi.depth ? ShadowDepthKind(d.format) : 0;
        if (!sampled) return nullptr;
        StagePalette pal;
        ReadStagePalette(s, stage, d, pal);
        const uint32_t layout[] = {d.data,  d.format, d.width, d.height, d.depth, d.levels, d.pitch,
                                   uint32_t(d.cube), uint32_t(d.linear)};
        uint64_t key = Hash(layout, sizeof(layout));
        key = Hash(&pal.va, sizeof(pal.va), key);
        key = Hash(&info.sign, sizeof(info.sign), key);
        auto& im = textures_[key];
        const uint64_t epoch = DirtyEpoch(d.data);
        if (im.tex && im.frame == frame_ && im.epoch == epoch && im.palette_hash == pal.hash) return ReplacedTexture(key, d, fi, info, stage, &im, pal.va ? pal.colors : nullptr, pal.hash, s);
        im.frame = frame_;
        auto check_start = PerfClock::now();
        const uint32_t texture_bytes = TotalSize(d);
        const uint64_t signature = MemSig(d.data, texture_bytes) ^ pal.hash;
        g_perf.sig += PerfMs(check_start);
        g_perf.sigs++;
        g_perf.sig_bytes += texture_bytes;
        if (im.tex && im.signature == signature && im.epoch == epoch) return ReplacedTexture(key, d, fi, info, stage, &im, pal.va ? pal.colors : nullptr, pal.hash, s);
        PerfScope uploading{g_perf.texup};
        // new bytes: the replacement looked up again, the recoloured picture's key worked out again
        if (auto r = replaced_.find(key); r != replaced_.end()) r->second.checked = false;
        if (auto r = redrawn_.find(key); r != redrawn_.end()) {
            constexpr uint64_t kRewriteFrames = 180;
            if (r->second.uploads++ && frame_ - r->second.last_upload < kRewriteFrames) r->second.dynamic = true;
            r->second.last_upload = frame_;
            r->second.key_due = true;
        }
        // the pack's picture for them looked up again
        if (auto r = packed_.find(key); r != packed_.end()) {
            r->second.image = Image{};
            r->second.wait = false;
            r->second.key = 0;
        }
        if (!info.sign && !fi.depth && pack::Keyable(d) && (pack::Active() || packed_.count(key))) {
            constexpr uint64_t kRewriteFrames = 180;
            Packed& p = packed_[key];
            if (p.uploads++ && frame_ - p.last_upload < kRewriteFrames) p.dynamic = true;
            p.last_upload = frame_;
            if (!p.dynamic && pack::Active()) {
                p.key = pack::Key(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), pal.hash);
                p.wait = true;
            }
        }
        if (auto m = lightmaps_.find(key); m != lightmaps_.end()) {
            m->second.image = Image{};
            m->second.job.reset();
            m->second.failed = false;
        }
        g_perf.texups++;
        g_perf.texup_bytes += texture_bytes;
        im.frame = frame_;
        im.signature = signature;
        im.epoch = DirtyEpoch(d.data);
        im.w = d.width;
        im.h = d.height;
        im.palette_hash = pal.hash;
        HostFormat fmt = GlFormat(fi.host);
        if (!fmt.internal) return nullptr;
        // BC textures of fewer than 4x4 texels, volumes (no S3TC 3D textures in GL) and S3TC missing: decoded
        const bool expand = fmt.compressed && (!s3tc_ || d.width < 4 || d.height < 4 || d.depth > 1);
        if (expand) fmt = GlFormat(Host::BGRA8);
        const uint32_t levels =
            std::min(d.levels, uint32_t(std::bit_width(std::max({d.width, d.height, d.depth}))));
        const GLenum gl_target = d.cube ? GL_TEXTURE_CUBE_MAP : d.depth > 1 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
        if (!im.tex || im.target != gl_target) {
            im.tex = Tex(NewTexture(gl_target));
            im.target = gl_target;
        } else {
            gl::ActiveTexture(kEditUnit);
            gl::BindTexture(gl_target, im.tex.get());
        }
        const auto* guest = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        std::vector<uint8_t> bytes, slice, all;
        static const bool staging = [] {
            const char* e = diag::Env("XBE_GL_UNPACK");  // 0: uploads from client memory, to compare
            return !(e && e[0] == '0');
        }();
        struct Unbind {
            bool on = false;
            ~Unbind() {
                if (on) gl::BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            }
        } unbind;
        for (uint32_t face = 0; face < (d.cube ? 6u : 1u); face++)
            for (uint32_t level = 0; level < levels; level++) {
                uint32_t pitch = 0;
                DecodeLevel(d, level, face, guest, pal.va ? pal.colors : nullptr, bytes, pitch);
                if (bytes.empty()) return nullptr;
                const uint32_t w = std::max(d.width >> level, 1u), h = std::max(d.height >> level, 1u),
                               slices = std::max(d.depth >> level, 1u);
                if (expand) {
                    const size_t block_slice = size_t(pitch) * std::max((h + 3) / 4, 1u);
                    all.clear();
                    for (uint32_t z = 0; z < slices; z++) {
                        DecodeBlocks(fi.host, bytes.data() + z * block_slice, w, h, slice);
                        AppendBytes(all, slice.data(), slice.size());
                    }
                    bytes.swap(all);
                    pitch = w * 4;
                }
                if (info.sign) {
                    const uint8_t mask[4] = {uint8_t(info.sign & 4 ? 128 : 0), uint8_t(info.sign & 2 ? 128 : 0),
                                             uint8_t(info.sign & 1 ? 128 : 0), uint8_t(info.sign & 8 ? 128 : 0)};
                    for (size_t i = 0; i < bytes.size(); i++) bytes[i] ^= mask[i & 3];
                }
                const GLenum face_target = d.cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : gl_target;
                // the level's bytes as the GL call takes them: in the pixel buffer when it can be, else client memory
                auto stage = [&]() -> const void* {
                    uint32_t at = 0;
                    if (staging && persistent_ && !kGlEs && !bytes.empty() &&  // (ES: its BGRA stand-ins read the client's memory, es::Swapped)
                         Put(pixels_, bytes.data(), uint32_t(bytes.size()), 16, at)) {
                        gl::BindBuffer(GL_PIXEL_UNPACK_BUFFER, pixels_.buffer);
                        unbind.on = true;
                        return reinterpret_cast<const void*>(uintptr_t(at));
                    }
                    if (unbind.on) gl::BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                    unbind.on = false;
                    return bytes.data();
                };
                if (fmt.compressed) {
                    // the block rows tight: GL takes no pitch for compressed data
                    const uint32_t row = std::max((w + 3) / 4, 1u) * (fi.host == Host::BC1 ? 8u : 16u);
                    const uint32_t rows = std::max((h + 3) / 4, 1u);
                    if (pitch > row && bytes.size() >= size_t(pitch) * rows) {
                        for (uint32_t y = 1; y < rows; y++)
                            std::memmove(bytes.data() + size_t(y) * row, bytes.data() + size_t(y) * pitch, row);
                    }
                    bytes.resize(std::min(bytes.size(), size_t(row) * rows));
                    const void* data = stage();
                    gl::CompressedTexImage2D(face_target, GLint(level), fmt.internal, GLsizei(w), GLsizei(h), 0,
                                             GLsizei(bytes.size()), data);
                } else {
                    const void* data = stage();
                    gl::PixelStorei(GL_UNPACK_ROW_LENGTH, GLint(pitch / fmt.bytes));
                    if (gl_target == GL_TEXTURE_3D) {
                        gl::PixelStorei(GL_UNPACK_IMAGE_HEIGHT, GLint(bytes.size() / slices / pitch));
                        gl::TexImage3D(gl_target, GLint(level), GLint(fmt.internal), GLsizei(w), GLsizei(h),
                                       GLsizei(slices), 0, fmt.format, fmt.type, data);
                        gl::PixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
                    } else {
                        gl::TexImage2D(face_target, GLint(level), GLint(fmt.internal), GLsizei(w), GLsizei(h), 0,
                                       fmt.format, fmt.type, data);
                    }
                    gl::PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                }
            }
        Complete(gl_target, levels);
        // the pixel buffer let go before a picture of another kind is made
        if (unbind.on) {
            gl::BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            unbind.on = false;
        }
        return ReplacedTexture(key, d, fi, info, stage, &im, pal.va ? pal.colors : nullptr, pal.hash, s);
    }
    GLuint Sampler(const State& s, int stage, bool shadow, bool clamp = false, bool smooth = false,
                   uint32_t lod = 0) {
        const auto& t = s.tss[stage];
        struct Desc {
            uint32_t min, mag, wrap_s, wrap_t, wrap_r, aniso, compare, func;
            float bias, min_lod, max_lod, border[4];
        } d{};
        bool min = t[kTssMinFilter] >= 2, mag = t[kTssMagFilter] >= 2, mip = t[kTssMipFilter] >= 2;
        const bool mips = t[kTssMipFilter] != 0;
        d.min = mips ? (min ? (mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST)
                            : (mip ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST))
                     : (min ? GL_LINEAR : GL_NEAREST);
        d.mag = mag ? GL_LINEAR : GL_NEAREST;
        const uint32_t aniso = app::Get().aniso ? app::Get().aniso : t[kTssMaxAnisotropy];
        d.aniso = std::clamp(aniso, 1u, 16u);
        if (!(aniso > 1 && t[kTssMinFilter] == 3 && !shadow)) d.aniso = 1;
        auto address = [](uint32_t a) -> uint32_t {
            switch (a == 5 ? 3 : std::clamp(a, 1u, 4u)) {
                case 1: return GL_REPEAT;
                case 2: return GL_MIRRORED_REPEAT;
                case 4: return GL_CLAMP_TO_BORDER;
                default: return GL_CLAMP_TO_EDGE;
            }
        };
        auto unit = [&](uint32_t mode) { return clamp && (mode == 1 || mode == 4) ? 3u : mode; };
        d.wrap_s = address(unit(t[kTssAddressU]));
        d.wrap_t = address(unit(t[kTssAddressV]));
        d.wrap_r = address(t[kTssAddressW]);
        d.bias = std::clamp(Bits(t[kTssMipLodBias]) + fsr_bias_, -16.0f, 15.99f);
        d.min_lod = float(t[kTssMaxMipLevel] ? t[kTssMaxMipLevel] + lod : 0);
        d.max_lod = mips ? 1000.0f : 0.0f;
        d.max_lod = std::max(d.max_lod, d.min_lod);
        d.compare = shadow ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE;
        d.func = Compare(s.rs[kRsShadowFunc]);
        if (smooth) {
            // a replacement's levels go down from its own size: linear across them all, as Vulkan's
            d.min = GL_LINEAR_MIPMAP_LINEAR;
            d.mag = GL_LINEAR;
            d.min_lod = 0;
            d.max_lod = 1000.0f;
            d.bias = 0;
            d.aniso = app::Get().aniso > 1 ? std::min(app::Get().aniso, 16u) : 1;
        }
        Color(t[kTssBorderColor], d.border);
        auto& sampler = samplers_[Hash(&d, sizeof(d))];
        if (!sampler) {
            gl::GenSamplers(1, &sampler);
            gl::SamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GLint(d.min));
            gl::SamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GLint(d.mag));
            gl::SamplerParameteri(sampler, GL_TEXTURE_WRAP_S, GLint(d.wrap_s));
            gl::SamplerParameteri(sampler, GL_TEXTURE_WRAP_T, GLint(d.wrap_t));
            gl::SamplerParameteri(sampler, GL_TEXTURE_WRAP_R, GLint(d.wrap_r));
            gl::SamplerParameterf(sampler, GL_TEXTURE_LOD_BIAS, d.bias);
            gl::SamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, d.min_lod);
            gl::SamplerParameterf(sampler, GL_TEXTURE_MAX_LOD, d.max_lod);
            gl::SamplerParameteri(sampler, GL_TEXTURE_COMPARE_MODE, GLint(d.compare));
            gl::SamplerParameteri(sampler, GL_TEXTURE_COMPARE_FUNC, GLint(d.func));
            gl::SamplerParameterfv(sampler, GL_TEXTURE_BORDER_COLOR, d.border);
            if (anisotropic_) gl::SamplerParameterf(sampler, GL_TEXTURE_MAX_ANISOTROPY_EXT, float(d.aniso));
        }
        return sampler;
    }
    GLuint FixedSampler(GLenum filter) {
        GLuint sampler = 0;
        gl::GenSamplers(1, &sampler);
        gl::SamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GLint(filter));
        gl::SamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GLint(filter));
        for (GLenum wrap : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R})
            gl::SamplerParameteri(sampler, wrap, GL_CLAMP_TO_EDGE);
        return sampler;
    }
    const Raster& RasterOf(const State& s, const Assembled& a, uint64_t vs, uint32_t samples,
                           DepthPass pass = DepthPass::Original, bool fur_mask = false) {
        PerfScope timing{g_perf.d_pso};
        PsoKey k{};
        k.vs = vs;
        k.regs = a.regs;
        k.topo = uint32_t(a.topology);
        k.samples = samples;
        KeyBlend(s, k);
        KeyDepthStencil(s, a, k);
        KeyRasterizer(s, a, k);
        if (fur_mask && (k.wmask & 7)) k.wmask |= 8 | kWmaskAlphaMax;
        if (pass != DepthPass::Original) k.zwrite = pass == DepthPass::Depth || pass == DepthPass::Wire;
        if (pass == DepthPass::Depth) k.blend = k.wmask = k.sten = 0;
        k.vs = k.regs = 0;  // what the state takes alone
        auto [it, added] = rasters_.try_emplace(Hash(&k, sizeof(k)));
        Raster& r = it->second;
        if (!added) return r;
        r.blend = k.blend;
        r.src = BlendFactor(k.src);
        r.dst = BlendFactor(k.dst);
        r.src_alpha = r.src;
        r.dst_alpha = r.dst;
        r.op = r.op_alpha = BlendEquation(k.op);
        r.mask = uint8_t(k.wmask & 15);
        if (k.wmask & kWmaskAlphaMax) {
            if (!k.blend) {
                r.blend = true;
                r.src = GL_ONE;
                r.dst = GL_ZERO;
                r.op = GL_FUNC_ADD;
            }
            r.src_alpha = r.dst_alpha = GL_ONE;
            r.op_alpha = GL_MAX;
        }
        r.zen = k.zen;
        r.zwrite = k.zwrite;
        r.zfunc = Compare(k.zfunc);
        r.sten = k.sten;
        r.smask = k.smask & 255;
        r.swmask = k.swmask & 255;
        r.sfunc = Compare(k.sfunc);
        r.sfail = StencilOperation(k.sfail);
        r.szfail = StencilOperation(k.szfail);
        r.spass = StencilOperation(k.spass);
        // Expanded points have the geometry shader's winding, independent of
        // the last triangle cull mode. Match the original renderer's front face.
        const bool points = a.topology == Topology::Points;
        r.wire = !points && k.fill == kFillWireframe;
        r.cull = k.cull;
        r.front = !points && k.ccw ? GL_CCW : GL_CW;
        r.zbias = float(k.zbias);
        r.zslope = k.zslope;
        return r;
    }
    void ApplyRaster(const Raster& r, uint32_t stencil_ref, const float* blend) {
        SetBlend(r.blend, r.src, r.dst, r.src_alpha, r.dst_alpha, r.op, r.op_alpha, blend);
        SetDepth(r.zen, r.zfunc);
        SetMasks(r.mask, r.zen && r.zwrite, r.sten ? r.swmask : 255);
        SetStencil(r.sten, r.sfunc, stencil_ref, r.smask, r.sfail, r.szfail, r.spass);
        SetRaster(r.cull, r.front, r.wire, r.zslope, r.zbias);
    }
    GLenum mode_ = GL_TRIANGLES;
    GLenum index_type_ = GL_UNSIGNED_SHORT;
    uint32_t index_offset_ = 0;
    // the frame's geometry for the draw drawn again at serial_, when it is a's as assembled (the same streams' sizes
    // and indices)
    // and still in the rings' stores; null to put it in again
    const KeptGeometry* KeptFor(const Assembled& a, uint32_t index_bytes) {
        while (kept_next_ < kept_geometry_.size() && kept_geometry_[kept_next_].serial < serial_) kept_next_++;
        if (kept_next_ >= kept_geometry_.size()) return nullptr;
        const KeptGeometry& k = kept_geometry_[kept_next_];
        if (k.serial != serial_ || k.vertex_store != vertices_.generation || k.buffer_count != a.buffer_count ||
            k.index_bytes != index_bytes || (index_bytes && k.index_store != indices_.generation) ||
            a.buffer_count > 16)
            return nullptr;
        for (uint32_t i = 0; i < a.buffer_count; i++)
            if (k.source_bytes[i] != a.buffers[i].bytes) return nullptr;
        return &k;
    }
    // the registers of the vertex block the draw's shaders read: a program's (counted once), else all of them
    static uint32_t VertexSpan(const State& s, const ShaderChoice& sh) {
        if (!sh.prog || sh.shading || !s.vs) return 192;
        if (s.vs->constant_span < 0) s.vs->constant_span = int16_t(ProgramConstantSpan(s.vs->program));
        return uint32_t(s.vs->constant_span);
    }
    // vertices the draw's streams start in: a stream put at a multiple of its stride leaves the attribute pointers as
    // the draw before had them and takes the start in the draw call (Draw's rebased)
    uint32_t vertex_shift_ = 0;
    void IssueGeometry(const Assembled& a) {
        if (a.index_count)
            gl::DrawElementsBaseVertex(mode_, GLsizei(a.index_count), index_type_,
                                       reinterpret_cast<const void*>(uintptr_t(index_offset_)),
                                       a.base_vertex + GLint(vertex_shift_));
        else
            gl::DrawArrays(mode_, GLint(vertex_shift_), GLsizei(a.draw_count));
    }
    // the reports whose queries are done, written in the order made: the GPU ends them in that order, so the first
    // not done ends the look (each look is a driver call per query, once asked every draw for every report)
    void PollReports(bool wait = false) {
        for (auto it = reports_.begin(); it != reports_.end();) {
            double samples = 0;
            bool ready = true;
            for (const auto& q : it->queries) {
                GLuint available = 0;
                for (;;) {
                    gl::GetQueryObjectuiv(q->query, GL_QUERY_RESULT_AVAILABLE, &available);
                    if (available || !wait) break;
                    gl::Flush();
                    std::this_thread::yield();
                }
                if (!available) {
                    ready = false;
                    break;
                }
                GLuint n = 0;
                gl::GetQueryObjectuiv(q->query, GL_QUERY_RESULT, &n);
                samples += double(n) * q->guest_per_sample;
            }
            if (!ready) break;
            kernel::W32(it->address, uint32_t(frame_));
            kernel::W32(it->address + 4, 0);
            kernel::W32(it->address + 8, uint32_t(std::min(std::ceil(samples), double(UINT32_MAX))));
            std::atomic_thread_fence(std::memory_order_release);
            kernel::W32(it->address + 12, 0);
            it = reports_.erase(it);
        }
    }
    bool Resize() {
        uint32_t w = 0, h = 0;
        app::PixelSize(w, h);
        if (!w || !h) return false;
        if (screen_.tex && w == ww_ && h == wh_) return true;
        screen_ = Image{};
        screen_.w = w;
        screen_.h = h;
        if (!CreateTargetImage(screen_)) return false;
        ww_ = w;
        wh_ = h;
        return true;
    }
#ifdef __ANDROID__
    // The app in the background has no surface: the thread drawing lets go of the context and waits here (the title
    // with it, once the render queue fills), then binds it to the new surface. A trip missed between two pictures is
    // seen by the count. False (nothing to draw onto) on the window's thread, which may not wait: the events that end
    // it are its own
    bool AwaitForeground() {
        if (!app::SurfacePaused() && app::SurfaceLosses() == surface_losses_) return true;
        SDL_GL_MakeCurrent(window_, nullptr);
        if (SDL_IsMainThread()) {
            owner_ = {};  // bound again by the next to draw
            return false;
        }
        app::SurfaceReleased();
        while (app::SurfacePaused()) SDL_Delay(10);
        surface_losses_ = app::SurfaceLosses();
        if (!SDL_GL_MakeCurrent(window_, context_)) LOGE("opengl: context not current: %s", SDL_GetError());
        vsync_ = -1;  // a new surface's swap interval
        return true;
    }
    uint32_t surface_losses_ = 0;
#endif
    void Display(Image* picture = nullptr, bool count = true) {
#ifdef __ANDROID__
        if (context_ && !AwaitForeground()) return;
#endif
        if (!context_ || !Resize()) return;
        SetDrawFbo(FramebufferOf(screen_));
        Neutral();
        const float black[4] = {0, 0, 0, 1};
        gl::ClearBufferfv(GL_COLOR, 0, black);
        if (!picture) {
            auto it = targets_.find(shown_);
            if (it != targets_.end()) picture = &it->second;
        }
        // the calibration's test pattern instead of the picture, through the same gamma and brightness settings
        const uint32_t calib = g_calibrate.load(std::memory_order_relaxed);
        if (calib) {
            const float p[8] = {float(ww_), float(wh_), float(calib), float(app::Get().gamma) / 220.0f,
                                float(app::Get().brightness) / 100.0f, 0.0f, 0.0f, 0.0f};
            FullScreenPass(kCalibGlsl, "ps", screen_, ViewportOf(ww_, wh_), {}, p);
            picture = nullptr;
        }
        const auto vp = PictureViewport();
        if (picture && picture->tex && !picture->depth && picture->samples == 1) {
            // an upscaled picture (the frame's, or a kept one) is at the upscaler's output size: RCAS at its sharpness,
            // no EASU
            const bool upscaled = fsr_want_ && fsr_size_.w && picture->w == fsr_size_.out_w && picture->h == fsr_size_.out_h;
            const bool sharpened = upscaled ? app::Get().dlss_sharpness > 0 : app::Get().fsr;
            if (!sharpened || !DrawFsr(*picture, screen_, vp, false, upscaled ? app::Get().dlss_sharpness / 100.0f : -1.0f)) {
                const float constants[4] = {g_fade.load(), float(app::Get().gamma) / 220.0f,
                                            float(app::Get().brightness) / 100.0f, 0};
                Pass(blit_ps_, screen_, vp, {picture->view()}, constants, sizeof(constants));
            }
        }
        // the screenshot: the picture as it is here, before the overlay
        if (picture && screenshot::Take()) {
            const uint32_t x = uint32_t(std::lround(vp.x)), y = uint32_t(std::lround(vp.y));
            const uint32_t w = std::min<uint32_t>(uint32_t(std::lround(vp.w)), ww_ - x);
            const uint32_t h = std::min<uint32_t>(uint32_t(std::lround(vp.h)), wh_ - y);
            std::vector<uint8_t> pixels(size_t(w) * h * 4);
            SetReadFbo(FramebufferOf(screen_));
            gl::ReadPixels(GLint(x), GLint(y), GLsizei(w), GLsizei(h), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            screenshot::Save(std::move(pixels), w, h, size_t(w) * 4, false);
        }
        DrawToWindow();
        const int vsync = app::Vsync(app::Get()) ? 1 : 0;
        if (vsync != vsync_) {
            SDL_GL_SetSwapInterval(vsync);
            vsync_ = vsync;
        }
        PerfScope timing{g_perf.swap};
        PollSwaps();
        const auto swap_from = std::chrono::steady_clock::now();
        const auto call_from = swap_from;
        if (!SDL_GL_SwapWindow(window_)) {
            LOG_FIRST(4, "opengl: swap failed: %s", SDL_GetError());
            return;
        }
        TraceSwap(call_from);
        // fenced behind the swap: counted in the frame rate once the GPU is done with it, not as the swap call returns
        // (at once, whatever the GPU is doing: the counter showed the rate pictures were submitted at)
        swaps_.push_back({gl::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), count});
        if (swaps_.size() > 8) {  // the GPU far behind: the oldest counted as it goes
            gl::DeleteSync(swaps_.front().fence);
            if (swaps_.front().count) CountPicture();
            swaps_.pop_front();
        }
    }
    struct Swap {
        GLsync fence;
        bool count;
    };
    std::deque<Swap> swaps_;
    // the swaps the GPU is done with counted, in order, tested without waiting
    void PollSwaps() {
        while (!swaps_.empty()) {
            const GLenum w = gl::ClientWaitSync(swaps_.front().fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if (w == GL_TIMEOUT_EXPIRED) return;
            gl::DeleteSync(swaps_.front().fence);
            if (swaps_.front().count) CountPicture();
            swaps_.pop_front();
        }
    }
    // The GPU done with the last picture swapped (ShowDue holds the frame's next one until it is).
    // XBE_GL_ANCHOR=0 times the pictures from the CPU alone, as before
    bool anchor_ = [] {
        const char* e = diag::Env("XBE_GL_ANCHOR");
        return !e || *e != '0';
    }();
    bool SwapDone() {
        PollSwaps();
        return !anchor_ || swaps_.empty();
    }
    // XBE_PRESENT_TRACE=1: a line a second of how long the swap call blocked and how far apart the swaps returned
    // (min, mean, max in ms), the pictures swapped, with the monitor's rate and vsync, for a look at VRR pacing
    struct SwapTrace {
        std::chrono::steady_clock::time_point since{}, last{};
        uint32_t n = 0;
        double block_sum = 0, block_max = 0, gap_sum = 0, gap_min = 1e9, gap_max = 0;
    } swap_trace_;
    void TraceSwap(std::chrono::steady_clock::time_point from) {
        static const bool on = diag::Env("XBE_PRESENT_TRACE") != nullptr;
        if (!on) return;
        auto& t = swap_trace_;
        const auto now = std::chrono::steady_clock::now();
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        if (t.last != decltype(t.last){}) {
            const double gap = ms(now - t.last);
            t.gap_sum += gap, t.gap_min = std::min(t.gap_min, gap), t.gap_max = std::max(t.gap_max, gap);
        }
        const double block = ms(now - from);
        t.block_sum += block, t.block_max = std::max(t.block_max, block);
        t.n++;
        t.last = now;
        if (t.since == decltype(t.since){}) t.since = now;
        if (now - t.since < std::chrono::seconds(1)) return;
        LOGR("present trace: %u swaps, swap call %.2f ms (max %.2f), between swaps %.2f ms (%.2f to %.2f), monitor %.3f Hz, "
             "vsync %s, interval %d",
             t.n, t.block_sum / t.n, t.block_max, t.n > 1 ? t.gap_sum / (t.n - 1) : 0.0, t.n > 1 ? t.gap_min : 0.0,
             t.gap_max, app::MonitorHz(), vsync_ ? "on" : "off", vsync_);
        t = SwapTrace{};
        t.last = now;
        t.since = now;
    }
    // PausePicture: the picture kept, and a keep asked for this frame
    Image pause_pic_;
    bool pause_keep_ = false;
    // the frame target's picture as the 2D comes to draw over it, once, into pause_pic_
    void KeepPause(Image& t) {
        if (!pause_keep_ || !t.tex) return;
        pause_keep_ = false;
        if (!Resolve(t)) return;
        if (!pause_pic_.tex || pause_pic_.w != t.w || pause_pic_.h != t.h) {
            pause_pic_ = Image{};
            pause_pic_.w = t.w;
            pause_pic_.h = t.h;
            pause_pic_.guest = t.guest;
            if (!CreateTargetImage(pause_pic_)) {
                pause_pic_ = Image{};
                return;
            }
        }
        Blit(t, WholeImage(t), pause_pic_, WholeImage(pause_pic_), GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    // keep: KeepPause at this frame's 2D; else the kept picture written over target, the back buffer now, whole, as a
    // surface copy would. shown: it is the frame's finished 3D as it shows, the effects in it: none run over it again
    void PausePicture(bool keep, const Surface& target, bool shown) override {
        if (!context_) return;
        if (keep) {
            pause_keep_ = true;
            pause_pic_ = Image{};  // never the picture of an earlier pause
            return;
        }
        Begin();
        Image* t = pause_pic_.tex ? Target(target, false) : nullptr;
        if (!t || !t->tex || t->w != pause_pic_.w || t->h != pause_pic_.h) {
            LOGR("opengl: pause picture not written back (%s)", !pause_pic_.tex ? "none kept" : "its target changed");
            return;
        }
        Blit(pause_pic_, WholeImage(pause_pic_), *t, WholeImage(*t), GL_COLOR_BUFFER_BIT, GL_NEAREST);
        MarkWritten(*t);
        // the picture has the 3D's effects in it (kept after them): none run over it again, nor over what the camera loop
        // drew under it (its depth and view are not the picture's)
        post_done_ = occlusion_done_ = true;
        (void)shown;
    }
    bool PausePictures() const override { return true; }
    void FinishPicture(Image& image) {
        FinishPost(image);
        Compose(image);
        Resolve(image);
        ResetView();
        ResetMotion();
    }
    // what FramePictures asks of a backend
    void FinishPicture(Image& image, uint32_t slot) {
        vel_slot_ = slot;
        FinishPicture(image);
    }
    void CopyPicture(const Image& source, Image& destination) {
        Blit(source, WholeImage(source), destination, WholeImage(destination), GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    void DisplayKept(int slot, bool count) { Display(&generated_[slot], count); }
    void DisplayAlone(Image* image, bool count) { Display(image, count); }
#ifdef __ANDROID__
    // ES takes no BGRA vertex colors: the streams holding them copied, red and blue swapped
    void SwapColors(Assembled& a) {
        for (uint32_t slot = 0; slot < a.buffer_count && slot < 16; slot++) {
            auto& b = a.buffers[slot];
            std::vector<uint8_t>& copy = swapped_[slot];
            bool copied = false;
            for (int r = 0; r < 16; r++) {
                const auto& e = a.elements[r];
                if (!((a.regs >> r) & 1) || e.buffer != slot || e.format != DXGI_FORMAT_B8G8R8A8_UNORM || !b.stride) continue;
                if (!copied) copy.assign(b.src, b.src + b.bytes), copied = true;
                for (size_t at = e.offset; at + 4 <= copy.size(); at += b.stride) std::swap(copy[at], copy[at + 2]);
            }
            if (copied) b.src = copy.data();
        }
    }
    std::array<std::vector<uint8_t>, 16> swapped_;
#endif
    // a vertex attribute at its register's location, set again only when it changed
    bool Attribute(int r, const VertexElement& e, uint32_t stride, uint32_t base) {
        const uint32_t offset = base + e.offset;
        auto& b = bound_.attrib[r];
        if (bound_.valid && (bound_.attribs >> r & 1) && b.format == e.format && b.stride == stride &&
            b.offset == offset && b.buffer == vertices_.buffer)
            return true;
        const AttribFormat f = Attrib(e.format);
        if (!f.size) {
            LOG_FIRST(8, "opengl: vertex format %u unknown", unsigned(e.format));
            return false;
        }
        gl::BindBuffer(GL_ARRAY_BUFFER, vertices_.buffer);
        const void* at = reinterpret_cast<const void*>(uintptr_t(offset));
        if (f.integer) gl::VertexAttribIPointer(GLuint(r), f.size, f.type, GLsizei(stride), at);
        else gl::VertexAttribPointer(GLuint(r), f.size, f.type, f.normalized, GLsizei(stride), at);
        b = {e.format, stride, offset, vertices_.buffer};
        return true;
    }
    void Attributes(uint16_t wanted) {
        const uint16_t was = bound_.valid ? bound_.attribs : uint16_t(~wanted);
        for (int r = 0; r < 16; r++) {
            const bool on = wanted >> r & 1;
            if (bound_.valid && (was >> r & 1) == on) continue;
            on ? gl::EnableVertexAttribArray(GLuint(r)) : gl::DisableVertexAttribArray(GLuint(r));
        }
        bound_.attribs = wanted;
    }

public:
    OpenGLBackend() {
        Self() = this;
        g_forget = [](GLuint tex) {
            if (Self()) Self()->Forget(tex);
        };
    }
    ~OpenGLBackend() override {
        StopWarmUp();
        {
            std::lock_guard<std::mutex> lock(lmw_.lock);
            lmw_.stop = true;
        }
        lmw_.wake.notify_all();
        if (lmw_.thread.joinable()) lmw_.thread.join();
        g_lightmap_smoothing = false;
        for (SDL_GLContext c : warm_contexts_) SDL_GL_DestroyContext(c);
        for (SDL_Window* w : warm_windows_) SDL_DestroyWindow(w);
        if (context_) {
            Current();
            if (ui_) {
                std::lock_guard lock(app::UiLock());
                ImGui_ImplOpenGL3_Shutdown();
            }
            // every texture deleted while the context is current
            targets_.clear();
            textures_.clear();
            replaced_.clear();
            redrawn_.clear();
            fonts_.clear();
            packed_.clear();
            lightmaps_.clear();
            feedback_.clear();
            depth_bytes_.clear();
            fields_.clear();
            generated_ = {};
            recorded_.clear();
            for (Image* im : {&post_edges_, &post_weights_, &post_blend_, &fsr_easu_, &occlusion_, &occlusion_blur_,
                              &motion_blur_, &outline_, &screen_, &smaa_area_, &smaa_search_, &native_color_, &fsr_color_, &fsr_out_, &fsr_final_, &fsr_hud_})
                *im = Image{};
            for (HudSlot& hs : hud_slot_) hs.out = Image{}, hs.color = Image{}, hs.depth = Image{};
            FsrDestroy();
            FgDestroy();
            Release();
            SDL_GL_DestroyContext(context_);
        }
        g_forget = nullptr;
        Self() = nullptr;
    }
    bool Init(uint32_t width, uint32_t height) override {
        g_dlss_state = 4;  // no DLSS here: the menu says so and keeps the render size and FSR 1 (ui.cpp)
        g_opengl = true;
        pack::Start();
        g_font_atlases = true;  // the game patches its fonts only where a renderer draws their atlases
        g_lightmap_smoothing = true;
        if (!width || !height) return false;
        guest_frame_ = {width, height};
        window_ = static_cast<SDL_Window*>(app::Window());
        if (!window_ || !(SDL_GetWindowFlags(window_) & SDL_WINDOW_OPENGL)) {
            LOGE("opengl: the window was made for another renderer");
            return false;
        }
        const bool debug = diag::Env("XBE_GL_DEBUG") != nullptr;
                SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, kGlEs ? SDL_GL_CONTEXT_PROFILE_ES : SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, debug ? SDL_GL_CONTEXT_DEBUG_FLAG : 0);
        for (int minor : {6, 5, 4, 3, 2, 1, 0}) {  // the newest first: FSR 3.1's compute shaders want 4.3
            if (minor < kGlMinor) break;  // ES 3.2: geometry and tessellation shaders
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, kGlMajor);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
            if ((context_ = SDL_GL_CreateContext(window_))) break;
        }
        if (!context_) {
            LOGE("opengl: no OpenGL 4.0 (ES 3.2) context: %s", SDL_GetError());
            return false;
        }
        owner_ = std::this_thread::get_id();
        if (!gl::Load()) return false;
        GLint major = 0, minor = 0;
        gl::GetIntegerv(GL_MAJOR_VERSION, &major);
        gl::GetIntegerv(GL_MINOR_VERSION, &minor);
        const char* renderer = reinterpret_cast<const char*>(gl::GetString(GL_RENDERER));
        const char* version = reinterpret_cast<const char*>(gl::GetString(GL_VERSION));
        LOGR("opengl: %s, %s", renderer ? renderer : "?", version ? version : "?");
        if (renderer && std::find(Adapters().begin(), Adapters().end(), renderer) == Adapters().end())
            Adapters().push_back(renderer);
        std::unordered_set<std::string> extensions;
        GLint count = 0;
        gl::GetIntegerv(GL_NUM_EXTENSIONS, &count);
        for (GLint i = 0; i < count; i++)
            if (auto* e = reinterpret_cast<const char*>(gl::GetStringi(GL_EXTENSIONS, GLuint(i)))) extensions.insert(e);
        const auto has = [&](const char* e) { return extensions.count(e) != 0; };
        const auto since = [&](GLint v) { return major > 4 || (major == 4 && minor >= v); };
        // GLSL 4.00 gets its binding and location layouts from these
        // GLSL 4.00 gets its location layouts from ARB_separate_shader_objects; without 4.20's binding layouts
        // (macOS: 4.1, no ARB_shading_language_420pack) the program binds its samplers and blocks by name
        pack420_ = since(2) || has("GL_ARB_shading_language_420pack");
        if (major >= 4 && !since(1) && (!has("GL_ARB_separate_shader_objects") || !pack420_)) {
            LOGE("opengl: the driver lacks ARB_shading_language_420pack or ARB_separate_shader_objects");
            return false;
        }
        {
            const char* e = diag::Env("XBE_GL_CLIP_CONTROL");  // 0: as on a driver without it
            clip_control_ = gl::ClipControl && (since(5) || has("GL_ARB_clip_control")) && !(e && *e == '0');
        }
        if (kGlEs ? !has("GL_OES_viewport_array") : (!since(1) && !has("GL_ARB_viewport_array"))) gl::ViewportIndexedf = nullptr;
        stencil_texturing_ = has("GL_ARB_stencil_texturing") || major > 4 || (major == 4 && minor >= 3);
        s3tc_ = has("GL_EXT_texture_compression_s3tc");
        anisotropic_ = has("GL_EXT_texture_filter_anisotropic") || has("GL_ARB_texture_filter_anisotropic");
        glsl_version_ = since(2) ? 420 : since(1) ? 410 : 400;
        {
            // FSR 3.1 runs as compute shaders over image units: GL 4.3, or ES 3.1 and up (ES 3.2 here: its storage images take
            // other formats and can't be read and written, opengl_glsl.h's ComputeToDriverGlsl), its calls there
            GLint images = 0;
            const bool compute = kGlEs ? (major > 3 || minor >= 1) : since(3);
            if (compute) gl::GetIntegerv(GL_MAX_IMAGE_UNITS, &images);
            const char* off = diag::Env("XBE_GL_FSR3");
            fsr_gl_ok_ = compute && images >= 8 && gl::DispatchCompute && gl::BindImageTexture && gl::MemoryBarrier &&
                         gl::ClearBufferuiv && gl::ColorMaski && gl::Disablei && gl::DrawBuffers && !(off && *off == '0');
            if (fsr_gl_ok_) g_fsr3_state = 1, g_fsr3_fg_state = 1;
            else LOGR("opengl: no FSR 3.1 here (GL %s%d.%d, %d image units)", kGlEs ? "ES " : "", major, minor, images);
        }
#ifdef __ANDROID__
        // what 4.x has and ES 3.2 too
        pack420_ = stencil_texturing_ = true;
        glsl_version_ = 320;
#endif
        {
            GLint formats = 0;
            if (gl::GetProgramBinary && gl::ProgramBinary && (major == 3 || since(1) || has("GL_ARB_get_program_binary")))
                gl::GetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
            const char* off = diag::Env("XBE_GL_PROGRAM_CACHE");
            program_cache_on_ = formats > 0 && !(off && *off == '0');
            // the driver and translator these binaries belong to
            uint64_t tag = Hash(renderer ? renderer : "", renderer ? std::strlen(renderer) : 0);
            tag = Hash(version ? version : "", version ? std::strlen(version) : 0, tag);
            const uint64_t more[4] = {glsl_version_, kGlslRevision, pack420_, clip_control_};
            program_tag_ = Hash(more, sizeof(more), tag);
        }
        LOGR("opengl: GLSL %u%s, clip control %s, stencil textures %s, S3TC %s", glsl_version_,
             pack420_ ? "" : " (bindings by name)", clip_control_ ? "yes" : "no", stencil_texturing_ ? "yes" : "no", s3tc_ ? "yes" : "no");
        {
            const char* e = diag::Env("XBE_GL_PERSISTENT");
            persistent_ = gl::BufferStorage &&
                          (kGlEs ? has("GL_EXT_buffer_storage")
                                 : (major > 4 || (major == 4 && minor >= 4) || has("GL_ARB_buffer_storage"))) &&
                          !(e && *e == '0');
            if (persistent_) {  // written a frame or more ahead of the GPU: room for a few frames' worth per store
                vertices_.least = 32u << 20;
                indices_.least = 4u << 20;
                uniforms_.least = 16u << 20;
            }
            LOGR("opengl: streamed buffers %s", persistent_ ? "persistently mapped" : "mapped a piece at a time");
        }
        if (!stencil_texturing_) LOGR("opengl: no stencil textures: the outlines and depth's stencil bytes are left out");
        if (debug && gl::DebugMessageCallback) {
            gl::Enable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
            gl::DebugMessageCallback(DebugMessage, nullptr);
        }
        if (clip_control_) gl::ClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
        gl::GetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align_);
        ubo_align_ = std::max(ubo_align_, 16);
        gl::GetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture_);
        GLint color_samples = 1, depth_samples = 1, max_samples = 1;
        gl::GetIntegerv(GL_MAX_COLOR_TEXTURE_SAMPLES, &color_samples);
        gl::GetIntegerv(GL_MAX_DEPTH_TEXTURE_SAMPLES, &depth_samples);
        gl::GetIntegerv(GL_MAX_SAMPLES, &max_samples);
        for (uint32_t samples : {2u, 4u, 8u})
            if (GLint(samples) <= std::min({color_samples, depth_samples, max_samples})) supported_samples_ |= samples;
        SetHdrAvailable(false);
        gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        gl::PixelStorei(GL_PACK_ALIGNMENT, 1);
        gl::GenVertexArrays(1, &vao_);
        gl::BindVertexArray(vao_);
        Invalidate();
        GlslInit();
        LoadShaderCache();
        LoadProgramCache();
        blit_sampler_ = FixedSampler(GL_LINEAR);
        copy_sampler_ = FixedSampler(GL_NEAREST);
        blit_vs_ = CachedStage(kBlit, "vs", "vs_5_0");
        blit_ps_ = CachedStage(kBlit, "ps", "ps_5_0");
        copy_ps_ = CachedStage(kCopyColor, "main", "ps_5_0");
        copy_depth_ps_ = CachedStage(kCopyDepthStencil, "copy_depth", "ps_5_0");
        copy_stencil_ps_ = stencil_texturing_ ? CachedStage(kCopyDepthStencil, "copy_stencil", "ps_5_0") : nullptr;
        if (!blit_vs_ || !blit_ps_ || !Link({blit_vs_, blit_ps_})) return false;
        {
            std::lock_guard lock(app::UiLock());
            ui_ = ImGui_ImplOpenGL3_Init(glsl_version_ == 320 ? "#version 300 es" : "#version 400 core");
        }
        Invalidate();
        gl::BindVertexArray(vao_);
        if (!ui_ || !Resize()) return false;
        ApplyRenderScale();
        OpenRecords();
        MakeWarmContexts();
        Release();  // the thread drawing takes it (Current)
        StartWarmUp();
        return true;
    }
    // the title's thread, before the render thread takes the backend over: the context stays with whoever draws, the
    // render size worked out again by the next to (Begin)
    void SetGuestSize(uint32_t width, uint32_t height) override {
        if (!width || !height || (width == guest_frame_.w && height == guest_frame_.h)) return;
        guest_frame_ = {width, height};
        requested_frame_ = {};
        rescale_ = true;
    }
    // g_hud_split: the sides a frame wide HUD draw no longer covers, black (kHudInPlaceBars), on color (target's
    // attachment); over the draw's own edge by a console pixel: its outermost texels blend with what lies under, a
    // hairline where the frame's edge hid it
    void HudBars(Image& color, const Image& target) {
        const float W = float(target.w), sc = W / float(std::max<uint32_t>(target.guest.w, 1));
        const float inset = std::ceil(hud_.scale * sc);
        const float l = std::ceil(hud_.shift * sc + inset), r = std::floor(hud_.shift * sc + W * hud_.scale - inset);
        SetDrawFbo(Framebuffer(color.tex.get(), 0));
        SetMasks(15, bound_.zwrite, bound_.swmask);
        const float black[4] = {0, 0, 0, 1};
        const int32_t H = int32_t(target.h);
        if (l > 0) {
            SetScissor({0, 0, int32_t(std::min(l, W)), H});
            gl::ClearBufferfv(GL_COLOR, 0, black);
        }
        if (r < W) {
            SetScissor({int32_t(std::max(r, 0.0f)), 0, int32_t(W), H});
            gl::ClearBufferfv(GL_COLOR, 0, black);
        }
    }
    // ---- the upscaler's inputs (FSR 3.1, as vulkan.cpp has them): the jitter each picture's 3D is drawn with, and
    // its camera and depth. XBE_JITTER=1 with XBE_MOTION_VIEW shows the jitter without an upscaler
    bool Jittering() const {
        static const bool on = [] {
            const char* e = diag::Env("XBE_JITTER");
            return e && *e && *e != '0';
        }();
        return (on || fsr_want_) && MotionWanted() && gl::ViewportIndexedf;  // a viewport in whole pixels has none to move
    }
    static float Halton(uint32_t i, uint32_t b) {
        float f = 1, r = 0;
        for (; i; i /= b) {
            f /= float(b);
            r += f * float(i % b);
        }
        return r;
    }
    // each picture shown takes the next point of Halton's (2, 3) in a cycle of jitter_phases_, within half a pixel each
    // way, in render pixels, x right and y down
    std::array<float, 2> Jitter(uint32_t slot) const {
        if (!Jittering()) return {};
        const uint32_t i = uint32_t((shown_base_ + slot) % jitter_phases_) + 1;
        return {Halton(i, 2) - 0.5f, Halton(i, 3) - 0.5f};
    }
    // the frame's 3D, jittered; never its 2D, a target not of the frame's size, or a HUD draw (g_hud_split)
    std::array<float, 2> DrawJitter(bool flat, const Image* rt, bool hud) const {
        if (flat || hud || hud_replay_ || !rt || rt->guest.w != guest_frame_.w || rt->guest.h != guest_frame_.h) return {};
        return Jitter(pic_slot_);
    }
    // the camera a picture's 3D draws had (PostEffects::TrackView): depth turns into the view as distance =
    // [1] / (depth - [0]), across, ndc x and y (y up) times [2] and [3] times distance, in units of 0.01 m
    struct ViewCamera {
        float depth_to_view[4] = {};
        uint64_t frame = 0;  // frame_ + 1 it was seen in
    };
    void NoteViewCamera(const float (&d)[4]) {
        ViewCamera& cam = view_cam_[pic_slot_ % 8];
        std::copy(d, d + 4, cam.depth_to_view);
        cam.frame = frame_ + 1;
        view_cam_last_ = cam;
    }
    // what a temporal upscaler is given for a picture, filled in with its motion (ResolveMotion): its depth as the
    // 3D left it, its motion, the jitter its draws took and its camera: the picture's own, else the latest one's,
    // else none (valid false)
    struct UpscalerInputs {
        bool valid = false;
        Image* depth = nullptr;
        Image* motion = nullptr;
        std::array<float, 2> jitter{};
        float depth_to_view[4] = {};
        float meters_per_unit = 0.01f;
    };
    UpscalerInputs Inputs(uint32_t slot, Image* depth) const {
        UpscalerInputs in;
        const ViewCamera& own = view_cam_[slot % 8];
        const ViewCamera* cam = own.frame == frame_ + 1 ? &own : view_cam_last_.frame ? &view_cam_last_ : nullptr;
        if (!depth || !cam) return in;
        in.valid = true;
        in.depth = depth;
        in.motion = const_cast<Image*>(&velocity_);
        in.jitter = Jitter(slot);
        std::copy(cam->depth_to_view, cam->depth_to_view + 4, in.depth_to_view);
        return in;
    }
    UpscalerInputs inputs_;  // the picture last resolved (ResolveMotion)
    ViewCamera view_cam_[8], view_cam_last_;
    uint32_t pic_slot_ = 0, replays_ = 0;  // the picture being drawn: its place among the frame's, and the redraws so far
    uint64_t shown_base_ = 0;              // the pictures shown before this frame's
    uint32_t jitter_phases_ = 16;          // Jitter's cycle
#include "gpu/opengl_fsr3.inc"
#include "gpu/opengl_fsr3_fg.inc"

    // ---- MotionInDraw (Backend): each 3D draw into the frame writes its motion as a second colour attachment, into the
    // picture's velocity (RG16F at the picture's size, UV units, the picture before's position less this one's, y
    // down). It is cleared at the picture's first draw to a value past 60000 that says no draw's: a draw that stands
    // still, or moves as the camera does, writes that value too where it writes depth, so what it covers lets go of a
    // moving draw's motion under it, and ResolveMotion fills those pixels from the depth and the camera's rows. A
    // moving draw (DrawWas: found in the picture before) takes the motion variant of its vertex shader, which runs the
    // program again on the constants the picture before had. A picture drawn again writes its own, against the frame
    // before's and scaled by its time (MotionScale). Not multisampled targets: the temporal upscalers it is for take MSAA off.
    // XBE_MOTION=1, or XBE_MOTION_VIEW=1 to see it, turns it on until an upscaler asks for it
    bool MotionWanted() const {
        static const bool on = [] {
            const char* e = diag::Env("XBE_MOTION");
            return (e && *e && *e != '0') || MotionView() != 0;
        }();
        return on || fsr_want_ || fg_want_;
    }
    static int MotionView() {
        static const int view = [] {
            const char* e = diag::Env("XBE_MOTION_VIEW");
            return e ? std::clamp(std::atoi(e), 0, 3) : 0;
        }();
        return view;
    }
    bool MotionInDraw() override {
        return MotionWanted() && gl::ColorMaski && gl::Disablei && gl::DrawBuffers && samples_ <= 1;
    }
    // the velocity of a picture's draws is against the frame before's, at the picture's time; scale is its share of the
    // way to the picture shown before it (slots as Keep and Between number them)
    void MotionScale(uint32_t slot, float scale) override { vel_scale_[slot % 8] = scale; }
    bool MotionKept() { return MotionInDraw(); }  // PostEffects: the view and depth the fill needs
    void DrawWas(bool paired, const Before& was) override {
        was_in_ = &was;
        was_paired_ = paired;
    }
    // whether a draw moves of itself: a register or transform of it beside the camera's rows differs from the picture
    // before's (a draw not found there is taken as standing in the world)
    static bool DrawMoves(bool paired, const Before* was) {
        if (!paired || !was) return false;
        if (!was->xf.empty()) return true;
        const int cam = g_view_constants.camera;
        for (const auto& [r, v] : was->vsc)
            if (cam < 0 || r < uint32_t(cam) || r >= uint32_t(cam) + 4) return true;
        return false;
    }
    static constexpr float kNoVelocity = 65504.0f;
    // a half float image of two channels of this size, made anew only when the size changes
    bool VelocityTexture(Image& im, uint32_t w, uint32_t h) {
        if (im.tex && im.w == w && im.h == h) return true;
        Image next;
        next.w = w;
        next.h = h;
        next.target = GL_TEXTURE_2D;
        next.tex = Tex(NewTexture(GL_TEXTURE_2D));
        gl::TexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, GLsizei(w), GLsizei(h), 0, GL_RG, GL_HALF_FLOAT, nullptr);
        Complete(GL_TEXTURE_2D, 1);
        im = std::move(next);
        return true;
    }
    // the velocity a draw into rt writes, when it is the frame's own picture: made and cleared at the picture's first
    // draw (and again when the frame clears the target whole), null when the draw writes none
    Image* VelocityFor(const State& s, const Image& rt) {
        if (rt.guest.w != guest_frame_.w || rt.guest.h != guest_frame_.h || vel_resolved_ ||
            !interp::IsPresented(s.rt.data) || (vel_target_ && vel_target_ != rt.data))
            return nullptr;
        if (!velocity_.tex || velocity_.w != rt.w || velocity_.h != rt.h) {
            if (!VelocityTexture(velocity_, rt.w, rt.h)) return nullptr;
            vel_fresh_ = false;
        }
        if (!vel_fresh_) {
            SetDrawFbo(Framebuffer(velocity_.tex.get(), 0));
            Neutral();
            const float none[4] = {kNoVelocity, kNoVelocity, 0, 0};
            gl::ClearBufferfv(GL_COLOR, 0, none);
            vel_fresh_ = true;
        }
        vel_target_ = rt.data;  // the image's (virtual address), as ResolveMotion's target has it
        return &velocity_;
    }
    // the velocity attachment's mask for the draw about to be issued, its blending off: written where the draw's pixel
    // shader writes it, else left as it is
    void VelocityMask(bool write) {
        const int mask = write ? 3 : 0;
        if (bound_.vel_mask != mask) {
            gl::ColorMaski(1, write, write, GL_FALSE, GL_FALSE);
            bound_.vel_mask = mask;
        }
        if (bound_.blend) gl::Disablei(GL_BLEND, 1);
    }
    // the picture's 3D is done (its effects start, or it is shown): the pixels no draw wrote take the camera's motion
    // at their depth, else none
    void ResolveMotion(Image& target) {
        if (!vel_fresh_ || vel_resolved_ || !vel_target_ || target.depth || target.data != vel_target_) return;
        vel_resolved_ = true;
        if (velocity_.w != target.w || velocity_.h != target.h || !VelocityTexture(velocity_copy_, target.w, target.h))
            return;
        Blit(velocity_, WholeImage(velocity_), velocity_copy_, WholeImage(velocity_copy_), GL_COLOR_BUFFER_BIT,
             GL_NEAREST);
        Image* depth = PostDepth(target);
        inputs_ = Inputs(vel_slot_, depth);
        float params[kPassConstantFloats] = {};
        const char* entry = "fill";
        float path[12];
        if (depth && camera_seen_ && previous_camera_seen_ &&
            ((camera_frame_ - previous_camera_frame_) & 0xFFFFFF) == 1 && CameraMotion(camera_, previous_camera_, path)) {
            const auto view = ViewParams(target, 1.0f, 0.0f);
            std::copy(view.begin(), view.end(), params);
            std::copy(std::begin(path), std::end(path), params + 20);
            entry = "resolve";
        }
        // the picture's time against the picture shown before it (MotionScale): 1 for the frame's own
        params[0] = vel_scale_[vel_slot_ % 8];
        vel_scale_[vel_slot_ % 8] = 1.0f;
        const View copy = velocity_copy_.view();
        if (!FullScreenPass(kMotionCameraGlsl, entry, velocity_, ViewportOf(target.w, target.h),
                            {copy, depth ? depth->view() : copy}, params))
            return;
        if (MotionView() == 1) {
            // XBE_MOTION_VIEW=1: the motion coloured by its direction over the picture in grey
            Image* now = Snapshot(target);
            const float view[8] = {float(target.w), float(target.h), 0, 0, 1, 0, 0, 0};
            if (now && FullScreenPass(kMotionViewGlsl, "view", target, ViewportOf(target.w, target.h),
                                      {now->view(), velocity_.view(), now->view()}, view))
                MarkWritten(target);
        }
    }
    // the picture's velocity forgotten for the next picture
    void ResetMotion() {
        hud_pending_ = hud_total_set_ = false;
        vel_target_ = 0;
        vel_fresh_ = vel_resolved_ = false;
    }
    // the motion block a moving draw's vertex shader reads as b0 (kMotionVc): the draw's registers, those the picture
    // before had (its found draw's over the draw's own), and the fixed function's transform as the picture before had it
    bool MotionConstants(const State& s, const Before& was, const ShaderChoice& sh, const DrawConstants& c,
                         GuestExtent size) {
        constexpr size_t kVc = sizeof(s.vsc.v);
        constexpr size_t kWvp = sizeof(DrawConstants::wvp);
        motion_block_.resize(kVc * 2 + kWvp);
        uint8_t* block = motion_block_.data();
        std::memcpy(block, s.vsc.data(), kVc);
        std::memcpy(block + kVc, s.vsc.data(), kVc);
        auto* before = reinterpret_cast<std::array<float, 4>*>(block + kVc);
        for (const auto& [r, v] : was.vsc)
            if (r < s.vsc.size()) before[r] = v;
        float wvp[16];
        std::memcpy(wvp, c.wvp, kWvp);
        if (sh.fixed_transform && !was.xf.empty()) {
            // the render thread's own state, its matrices the picture before's for the time it takes to work it out
            State& w = const_cast<State&>(s);
            std::vector<std::pair<uint32_t, std::array<float, 16>>> put;
            for (const auto& [i, mtx] : was.xf) {
                put.emplace_back(i, w.transforms[i]);
                w.transforms[i] = mtx;
            }
            DrawConstants pc{};
            FillTransformConstants(w, size, pc);
            for (const auto& [i, mtx] : put) w.transforms[i] = mtx;
            std::memcpy(wvp, pc.wvp, kWvp);
        }
        std::memcpy(block + kVc * 2, wvp, kWvp);
        return Constants(0, block, uint32_t(motion_block_.size()), &vc_offset_);
    }
    Image velocity_, velocity_copy_;
    std::vector<uint8_t> motion_block_;
    const Before* was_in_ = nullptr;  // DrawWas: where the next draw was in the picture before
    bool was_paired_ = false;
    uint32_t vel_target_ = 0;                           // the presented target the picture's velocity belongs to
    bool vel_fresh_ = false, vel_resolved_ = false;     // cleared since the picture began; filled in
    float vel_scale_[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    uint32_t vel_slot_ = 0;  // the picture being finished (FinishPicture's slot)

    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override {
        PerfScope timing{g_perf.clear};
        if (!context_) return;
        Begin();
        Image* rt = (flags & kClearTarget) ? Target(s.rt, false) : nullptr;
        Image* ds = (flags & (kClearZ | kClearStencil)) ? Target(s.zs, true) : nullptr;
        if (rt && hud_recording_ && !hud_replay_ && rt->data != hud_frame_) hud_writes_[rt->data] = ++hud_wseq_;
        if (hud_replay_) {
            // the HUD drawn again: the frame's colour is the upscaled picture, only its depth is cleared (the 3D's kept)
            if (ds && ds->data != hud_zs_) ds = nullptr;
            rt = nullptr;
            if (!ds) return;
            flags &= kClearZ | kClearStencil;
        } else if (hud_pending_ && rt && rt->data == hud_frame_) {
            hud_unsafe_ = true;
        }
        if (count && rects && rt && ds && (rt->w != ds->w || rt->h != ds->h)) {
            Clear(s, count, rects, flags & kClearTarget, color, z, stencil);
            Clear(s, count, rects, flags & (kClearZ | kClearStencil), color, z, stencil);
            return;
        }
        const bool multi = (!rt || rt->ms) && (!ds || ds->ms);
        const bool partial = count && rects;
        Image* color_target = rt && multi && !partial ? rt->ms.get() : Attachment(rt, multi);
        const bool both_depth = (flags & (kClearZ | kClearStencil)) == (kClearZ | kClearStencil);
        Image* depth_target = ds && multi && !partial && both_depth ? ds->ms.get() : Attachment(ds, multi);
        if ((rt && !color_target) || (ds && !depth_target)) return;
        if (!rt && !ds) return;
        float c[4];
        Color(color, c);
        SetDrawFbo(Framebuffer(color_target ? color_target->tex.get() : 0, depth_target ? depth_target->tex.get() : 0));
        Neutral();
        const GLint s8 = GLint(stencil & 255);
        auto clear = [&] {
            if (rt) gl::ClearBufferfv(GL_COLOR, 0, c);
            if (ds && (flags & kClearZ) && (flags & kClearStencil)) gl::ClearBufferfi(GL_DEPTH_STENCIL, 0, z, s8);
            else if (ds && (flags & kClearZ)) gl::ClearBufferfv(GL_DEPTH, 0, &z);
            else if (ds && (flags & kClearStencil)) gl::ClearBufferiv(GL_STENCIL, 0, &s8);
        };
        if (partial) {
            const Image& target = rt ? *rt : *ds;
            for (uint32_t i = 0; i < count; ++i) {
                int32_t r[4];
                std::memcpy(r, rects + size_t(i) * 16, 16);
                const auto area = RenderRect(target, {r[0], r[1], r[2], r[3]});
                if (Empty(area)) continue;
                SetScissor(area);
                clear();
            }
        } else {
            clear();
            if (rt) rt->fur_frame = UINT64_MAX;
        }
        if (rt) MarkWritten(*rt, multi);
        if (ds) MarkWritten(*ds, multi);
        // MotionInDraw: the frame's colour cleared whole, the picture starts over: its velocity is cleared at its next draw
        if (rt && (flags & kClearTarget) && !partial && vel_target_ && rt->data == vel_target_ && !vel_resolved_ &&
            s.viewport.x == 0 && s.viewport.y == 0 && s.viewport.w >= rt->guest.w && s.viewport.h >= rt->guest.h)
            vel_fresh_ = false;
    }
    void Draw(const State& original, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        PerfScope timing{g_perf.draw};
        g_perf.draws++;
        frame_draws_++;
        g_perf.verts += count;
        if (!context_) return;
        Begin();
        in_draw_ = true;
        struct InDraw {
            bool& flag;
            ~InDraw() { flag = false; }
        } in_draw{in_draw_};
        const DrawKeys draw_keys;  // the textures' keys worked out once for the draw
        hud_.Reset();
        // MotionInDraw: where the draw was in the picture before (a draw DrawWas wasn't told of is new to the picture)
        const Before* was = std::exchange(was_in_, nullptr);
        const bool paired = std::exchange(was_paired_, false) && was;
        auto step_start = PerfClock::now();
        auto step = [&](unsigned part) {
            (replaying_ ? replay_timing_ : driver_timing_)[part] += PerfMs(step_start);
            step_start = PerfClock::now();
        };
        if (replaying_) replay_draws_++;
        const State& s = SpriteState(original, prim);
        const bool uncounted = std::exchange(uncounted_, false);
        if (!uncounted) serial_++;
        const bool as_drawn = std::exchange(as_drawn_, false) && replaying_ && !uncounted;
        if (!reports_.empty() && (++poll_draws_ & 31) == 0) PollReports();
        if (!replaying_ && !hud_replay_) WatchDraw(s, start, count, indices);
        auto assembly_start = PerfClock::now();
        const bool patches = TessellatedDraw(s, prim);
        Assembled& a = assembled_;
        if (!Assemble(s, prim, start, count, indices, a, patches)) return;
        g_perf.assemble += PerfMs(assembly_start);
        const uint32_t index_bytes = a.index_count * (a.index16 ? 2 : 4);
        uint32_t source_bytes[16]{};
        for (uint32_t i = 0; i < a.buffer_count && i < 16; i++) source_bytes[i] = a.buffers[i].bytes;
        // drawn again as the frame drew it: its geometry as the frame put it in the rings, repacked as it was (a left
        // as assembled, its vertices read through its own layout; the attributes take the kept one)
        const KeptGeometry* kept = as_drawn ? KeptFor(a, index_bytes) : nullptr;
        if (!kept && !AlignStreams(a, color_buffers_, [](uint32_t format) { return Attrib(format).bytes; })) return;
#ifdef __ANDROID__
        if (!kept) SwapColors(a);
#endif
        step(0);
        Image* rt = nullptr;
        Image* ds = nullptr;
        bool hud = false;
        if (hud_replay_) hud_count_[0]++;
        if (!DrawTargets(s, a, start, count, indices, rt, ds, hud)) {
            if (hud_replay_) hud_count_[1]++;
            return;
        }
        // the HUD drawn again at the output's size: only what is drawn into the frame (and its depth)
        if (hud_replay_ && (rt ? rt->data != hud_rt_ : ds->data != hud_zs_)) {
            hud_count_[2]++;
            return;
        }
        if (hud_replay_) {
            hud_count_[3]++;
            hud_count_[4] += hud;
            hud_size_ = rt ? rt->w : 0;
        }
        if (hud_replay_ && ds && ds->data != hud_zs_) ds = nullptr;
        const Image& target = rt ? *rt : *ds;
        step(1);
        ShaderChoice sh;
        ClassifyShaders(s, a, count, sh);
        if (sh.prog) EnsureProgramHash(s);
        TrackPost(s, a, sh.prog, rt, ds);
        sh.shading = DrawShading(s, sh);
        const ProgramShading* shading = sh.shading ? &g_program_shading[sh.shading - 1] : nullptr;
        StartFurOcclusion(s, shading, rt);
        // MotionInDraw: a 3D draw that writes depth writes its motion with it (in the pass that writes its depth: its
        // own, or the one after its colour where fur's shells and surfaces have one), a moving one its own, the rest
        // the value that leaves it to the camera. Not points, screen space draws, quads
        const bool flat = ScreenSpace(s, a, sh.prog ? PosW(s) : kPosWUnknown);
        const float depth_alpha = DepthPassAlpha(s, start, count, indices, ds, shading);
        const float wire_alpha = WireAlpha(s, ds, shading);
        Image* velocity = nullptr;
        bool vel_color = false, vel_depth = false, vel_moving = false;
        if (rt && MotionInDraw() && !hud_replay_) velocity = VelocityFor(s, *rt);
        if (velocity && s.rs[kRsZEnable] && !sh.quad && a.topology != Topology::Points && !flat) {
            vel_color = (SimpleState(s, kMZWriteEnable) || wire_alpha > 0) && depth_alpha <= 0;
            vel_depth = depth_alpha > 0;
            // the vertex shader's second run needs its stage to hand it on: not tessellated, not screen space; and the
            // shells a shading draws between and beyond its draw (drawn with the vertex constants alone) are the colour
            // pass's, which only a plain shading with none may make a moving draw
            const bool shells = shading && (shading->between > 0 || shading->between_live || shading->between_of ||
                                            shading->beyond_of);
            vel_moving = DrawMoves(paired, was) && a.topology != Topology::Patches && !(!sh.prog && a.pretransformed) &&
                         (vel_depth || !shells) && (vel_color || vel_depth) && wire_alpha <= 0;
        }
        sh.motion = vel_color && vel_moving;
        Stage *hull = nullptr, *domain = nullptr;
        if (a.topology == Topology::Patches && shading) {
            auto [it, inserted] = tessellation_.try_emplace(sh.shading);
            if (inserted) {
                const auto src = TessGlsl(sh.shading);
                it->second = {CachedStage(src, "hs", "hs_5_0"), CachedStage(src, "ds", "ds_5_0")};
            }
            hull = it->second.first;
            domain = it->second.second;
            if (!hull || !domain) hull = domain = nullptr;
        }
        // without glClipControl a vertex stage differs when tessellation or the points' geometry stage follows it
        const bool vs_last = !hull && a.topology != Topology::Points;
        auto vertex_stage = [&](const ShaderChoice& choice) -> Stage* {
            auto [vit, new_vs] =
                vertex_stages_.try_emplace(VertexKey(s, a, choice) ^ (!clip_control_ && vs_last ? kFlipKey : 0));
            if (new_vs) {
                const auto ve = MakeVertexEntry(s, a, choice);
                vit->second = CachedStage(VertexGlsl(ve, DrawProgram(s, choice)), "main", "vs_5_0", vs_last);
                if (vit->second) RecordVertex(ve, s, choice.prog);
            }
            return vit->second;
        };
        Stage* vs = vertex_stage(sh);
        if (!vs) return;
        step(2);
        const bool clamp = UnitTexcoords(s, a);
        StageTextures t;
        auto& info = t.info;
        View views[6]{};
        GLuint samplers[6]{};
        ReadStageTextures(s, rt, ds, target, t, views);
        HudReads(s, rt, ds, t, views);
        const uint32_t sampled = SampledStages(s);
        for (int i = 0; i < 4; i++)
            if ((sampled >> i) & 1) samplers[i] = Sampler(s, i, info[i].shadow != 0, clamp, smooth_[i], lod_[i]);
        step(3);
        if (shading) {
            views[4] = GetField(shading->field);
            if (rt && shading->screen)
                if (Image* screen = Snapshot(*rt)) views[5] = screen->view();
            samplers[4] = samplers[5] = blit_sampler_;
        }
        PixelKey pk = MakePixelKey(s, info);
        pk.quad = sh.quad;
        pk.shading = sh.shading;
        if (vel_color) pk.proj |= vel_moving ? kProjVelMoves : kProjVelStill;
        if (wire_alpha > 0) pk.depth_pass = std::bit_cast<uint32_t>(wire_alpha);
        auto [pit, new_ps] = pixel_stages_.try_emplace(Hash(&pk, sizeof(pk)));
        if (new_ps) {
            pit->second = CachedStage(PixelGlsl(pk), "main", "ps_5_0");
            RecordPixel(pit->second, pk);
        }
        Stage* ps = pit->second;
        if (!ps) return;
        const bool multi = (!rt || rt->ms) && (!ds || ds->ms) && !velocity;
        Image* color_target = Attachment(rt, multi);
        Image* depth_target = Attachment(ds, multi);
        if ((rt && !color_target) || (ds && !depth_target)) return;
        const uint32_t samples = (color_target ? color_target : depth_target)->samples;
        Stage* geometry = a.topology == Topology::Points ? CachedStage(PointGlsl(), "main", "gs_5_0") : nullptr;
        if (a.topology == Topology::Points && !geometry) return;
        Program* program = Link({vs, hull, domain, geometry, ps});
        if (!program) return;
        Program* depth_program = nullptr;
        const Raster* depth_raster = nullptr;
        if (const float alpha = depth_alpha; alpha > 0) {
            PixelKey key = pk;
            key.depth_pass = std::bit_cast<uint32_t>(alpha);
            key.proj &= ~(kProjVelMoves | kProjVelStill);
            if (vel_depth) key.proj |= vel_moving ? kProjVelMoves : kProjVelStill;
            // the pass that writes the depth hands on the picture before's position when it writes the draw's motion
            Stage* depth_vs = vs;
            if (vel_depth && vel_moving) {
                ShaderChoice moving = sh;
                moving.motion = true;
                depth_vs = vertex_stage(moving);
            }
            auto [it, added] = pixel_stages_.try_emplace(Hash(&key, sizeof(key)));
            if (added) {
                it->second = CachedStage(PixelGlsl(key), "main", "ps_5_0");
                RecordPixel(it->second, key);
            }
            if (it->second && depth_vs) {
                depth_program = Link({depth_vs, hull, domain, geometry, it->second});
                if (depth_program) depth_raster = &RasterOf(s, a, vs->hash, samples, DepthPass::Depth);
            }
        }
        const bool fur_mask = rt && shading && shading->unsharpened && (app::Get().fsr || DepthOfFieldLately());
        const Raster& raster =
            RasterOf(s, a, vs->hash, samples,
                     depth_program ? DepthPass::Color : wire_alpha > 0 ? DepthPass::Wire : DepthPass::Original, fur_mask);
        step(4);
        auto record_start = PerfClock::now();
        uint32_t base[16]{};
        if (kept) {
            std::copy(std::begin(kept->base), std::end(kept->base), base);
            if (index_bytes) {
                gl::BindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices_.buffer);
                index_offset_ = kept->index_offset;
                index_type_ = kept->index_type;
            }
            g_perf.redrawn++;
        } else {
            uint32_t streams = 0;  // the draw's streams, each aligned: in one store (Reserve)
            // a stream starts at a multiple of its stride (a whole number of vertices in), else at 16
            auto align = [&](uint32_t i) { return a.buffers[i].stride && !(a.buffers[i].stride & 3) ? a.buffers[i].stride : 16u; };
            for (uint32_t i = 0; i < a.buffer_count; i++)
                streams += ((a.buffers[i].bytes + 15) & ~15u) + (align(i) > 16 ? align(i) : 0);
            Reserve(vertices_, streams + 16);
            for (uint32_t i = 0; i < a.buffer_count; i++) {
                if (!a.buffers[i].bytes) continue;
                if (!Put(vertices_, a.buffers[i].src, a.buffers[i].bytes, align(i), base[i])) return;
            }
            if (index_bytes) {
                if (!Put(indices_, a.index_src, index_bytes, 16, index_offset_)) return;
                index_type_ = a.index16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
            }
            if (!replaying_ && !hud_replay_ && !uncounted && keep_geometry_) {
                KeptGeometry& k = kept_geometry_.emplace_back();
                k.serial = serial_;
                k.vertex_store = vertices_.generation;
                k.index_store = indices_.generation;
                k.buffer_count = a.buffer_count;
                k.index_bytes = index_bytes;
                k.index_offset = index_offset_;
                k.index_type = index_type_;
                for (uint32_t i = 0; i < a.buffer_count && i < 16; i++) {
                    k.base[i] = base[i];
                    k.bytes[i] = a.buffers[i].bytes;
                    k.source_bytes[i] = source_bytes[i];
                    k.stride[i] = a.buffers[i].stride;
                }
                for (int r = 0; r < 16; r++) k.offset[r] = a.elements[r].offset;
            }
        }
        gl::BindVertexArray(vao_);
        Attributes(a.regs);
        // rebased: every stream the draw reads starts a whole number of vertices (the same one) into the store, so the
        // pointers stay where the draw before left them and the draw call starts that far in
        bool rebased = true;
        uint32_t shift = 0;
        bool placed = false;
        for (int r = 0; r < 16 && rebased; r++)
            if ((a.regs >> r) & 1) {
                const uint32_t b = a.elements[r].buffer;
                if (b >= a.buffer_count) return;
                const uint32_t stride = kept ? kept->stride[b] : a.buffers[b].stride;
                if (!stride || base[b] % stride || (placed && base[b] / stride != shift)) rebased = false;
                else shift = base[b] / stride, placed = true;
            }
        vertex_shift_ = rebased ? shift : 0;
        for (int r = 0; r < 16; r++)
            if ((a.regs >> r) & 1) {
                VertexElement e = a.elements[r];
                uint32_t stride = a.buffers[e.buffer].stride;
                if (kept) {
                    e.offset = kept->offset[r];
                    stride = kept->stride[e.buffer];
                }
                if (!Attribute(r, e, stride, rebased ? 0 : base[e.buffer])) return;
            }
        step(5);
        DrawConstants c{};
        const GuestExtent extent = target.guest;
        if (LeaveOutDepthOfField(s, sh, pk)) return;
        FillDrawConstants(s, a, sh, pk, t, target, &s == &sprite_, c);
        // the title's depth of field composite, drawn as a lens blur in its place
        if (rt && !sh.shading && SimpleState(s, kMBlendEnable) && (pk.tex[0].flags & kTexDepthBytes) &&
            app::Get().smooth_depth_of_field) {
            PsoKey blend_key{};
            KeyBlend(s, blend_key);
            if (NoteDepthOfField(pk, c.pc, blend_key.dst) && SmoothDepthOfField(s, *rt)) return;
        }
        auto constants_start = PerfClock::now();
        const uint64_t store = uniforms_.generation;
        const uint32_t motion_bytes = vel_moving ? uint32_t(2 * sizeof(s.vsc.v) + sizeof(c.wvp) + ubo_align_) : 0;
        Reserve(uniforms_, 2 * uint32_t(sizeof(s.vsc.v) + sizeof(c) + ubo_align_) + 2 * motion_bytes);
        if (uniforms_.generation != store) last_vsc_valid_ = last_dc_valid_ = false;  // both written to the new store
        // the fixed function's shaders read no vertex register (the draw's matrices and lights are in b1): its draws
        // leave the block as it is, once one has been bound (a program draw or a shading reads it)
        if (sh.motion) {
            // a moving draw's vertex shader has the picture before's constants beside its own
            if (!MotionConstants(s, *was, sh, c, extent)) return;
        } else if (!sh.prog && !sh.shading && vsc_bound_) {
            vsc_skips_++;
        } else if (uint32_t span = VertexSpan(s, sh);
                   !last_vsc_valid_ || span > last_vsc_span_ ||
                   !SameBytes(last_vsc_.data(), s.vsc.data(), span * sizeof(float) * 4)) {
            if (!Constants(0, s.vsc.data(), sizeof(s.vsc.v), &vc_offset_, span * uint32_t(sizeof(float)) * 4)) return;
            last_vsc_ = s.vsc.v;  // set after Constants, which marks the binding taken
            last_vsc_span_ = span;
            last_vsc_valid_ = true;
            vsc_puts_++;
        }
        // a shading's own values (xc, xs) end the block, declared only in its shaders: the others leave them out
        const bool whole_dc = sh.shading != 0;
        if (!last_dc_valid_ || (whole_dc && !last_dc_whole_) || !SameBytes(&last_dc_, &c, whole_dc || last_dc_whole_ ? sizeof(c) : offsetof(DrawConstants, xc))) {
            if (!Constants(1, &c, sizeof(c), &dc_offset_, whole_dc ? sizeof(c) : offsetof(DrawConstants, xc))) return;
            last_dc_ = c;
            last_dc_whole_ = whole_dc;
            last_dc_valid_ = true;
            dc_puts_++;
        }
        g_perf.d_consts += PerfMs(constants_start);
        step(6);
        SetDrawFbo(velocity ? VelocityFramebuffer(color_target->tex.get(), depth_target ? depth_target->tex.get() : 0,
                                                  velocity->tex.get())
                            : Framebuffer(color_target ? color_target->tex.get() : 0,
                                          depth_target ? depth_target->tex.get() : 0));
        SetProgram(program->id);
        BindViews(*program, views, 6, samplers, 6);
        float blend[4];
        Color(SimpleState(s, kMBlendColor), blend);
        const uint32_t stencil_ref = SimpleState(s, kMStencilRef) & 255;
        ApplyRaster(raster, stencil_ref, blend);
        if (velocity) VelocityMask(vel_color);
        // Shared GLSL already applies the Xbox viewport; the host viewport covers the entire target.
        Viewport vp{0, 0, float(target.w), float(target.h)};
        // g_hud_split's remap: the target narrowed to the draw's place, the scissor with it
        const float hud_sc = float(target.w) / float(std::max<uint32_t>(target.guest.w, 1));
        if (hud) {
            vp.x = hud_.shift * hud_sc;
            vp.w = float(target.w) * hud_.scale;
            vp.y = hud_.shift_y * float(target.h) / float(std::max<uint32_t>(target.guest.h, 1));  // a slot's place (kHudSlot)
            vp.h = float(target.h) * hud_.scale_y;
        }
        const auto jitter = DrawJitter(flat, rt, hud);
        vp.x += jitter[0];
        vp.y += jitter[1];
        SetViewport(vp);
        auto rect = RenderRect(target, DrawClip(s));
        FinishScissor(rect, target, hud);
        SetScissor(rect);
        Validate();
        mode_ = hull && domain                     ? GL_PATCHES
                : a.topology == Topology::Points ? GL_POINTS
                : a.topology == Topology::Lines  ? (a.strip ? GL_LINE_STRIP : GL_LINES)
                                                 : (a.strip ? GL_TRIANGLE_STRIP : GL_TRIANGLES);
        if (mode_ == GL_PATCHES && bound_.patch != 3) {
            gl::PatchParameteri(GL_PATCH_VERTICES, 3);
            bound_.patch = 3;
        }
        step(7);
        if (diag::Perf()) {
            const int kind = sh.shading ? std::min<int>(int(sh.shading), kGpuPlain - 1) : GpuPlainKind(s, target, samples);
            GpuMarkKind(kind);
            gpu_draws_[kind]++;
            gpu_verts_[kind] += a.index_count ? a.index_count : a.draw_count;
        }
        if (!light_ || replaying_) DrawFurShells(s, a, sh.shading, false);  // a frame drawn light: none, as Vulkan's
        Query q;
        if (!replaying_ && SimpleState(s, kMCountEnable)) {
            q = std::make_shared<SampleQuery>();
            q->guest_per_sample = (double(extent.w) * extent.h) / (double(target.w) * target.h * samples);
            gl::GenQueries(1, &q->query);
            gl::BeginQuery(GL_SAMPLES_PASSED, q->query);
        }
        IssueGeometry(a);
        if (q) {
            gl::EndQuery(GL_SAMPLES_PASSED);
            counted_.push_back(std::move(q));
        }
        if (!light_ || replaying_) DrawFurShells(s, a, sh.shading, true);
        if (depth_program) {
            SetProgram(depth_program->id);
            BindViews(*depth_program, views, 6, samplers, 6);
            ApplyRaster(*depth_raster, stencil_ref, blend);
            if (velocity) {
                VelocityMask(vel_depth);
                // the shells drawn between left the plain block bound: the motion block again
                if (vel_depth && vel_moving && !MotionConstants(s, *was, sh, c, extent)) return;
            }
            IssueGeometry(a);
        }
        step(8);
        g_perf.d_record += PerfMs(record_start);
        FinishDraw(s, shading, rt, ds, color_target, target, fur_mask, multi, depth_program != nullptr);
    }
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t rects, uint32_t points) override {
        PerfScope timing{g_perf.copy};
        if (!context_) return;
        Begin();
        // a copy into the frame's own colour would be lost from the HUD drawn again at the output's size
        if (hud_pending_ && mem::VirtualFromPhysical(dst.data) == hud_frame_) hud_unsafe_ = true;
        CopySurfaces(src, dst, count, rects, points);
    }
    void Present(const Surface& front) override {
        light_ = false;  // foreseen again at the end for the next frame
        HoldCandidate();
        struct Hold {
            OpenGLBackend* self;
            ~Hold() { self->HoldForWarmUp(); }
        } hold{this};
        RollWorldFog();
        if (!context_) return;
        // F3 (and DumpThreads) set it for the backend to save a frame; none here, and while it stays set Pictures asks
        // for one picture a frame
        if (g_capture.exchange(false)) LOGR("opengl: the frame capture (F3) is Vulkan's alone");
        Begin();
        Image* image = FrontPicture(front);
        if (image && last_picture_ < 0) FinishPicture(*image);
        HudPass();  // the HUD drawn again at the output's size over the upscaled pictures
        FgFrame(image);  // FSR 3's picture between, kept with the frame's own
        pause_keep_ = false;  // no 3D on the frame: nothing kept, the pause writes nothing back
        if (g_record_dump.exchange(false)) SaveRecorded();
        if (interp::Recording()) {
            if (last_picture_ >= 0) {
                const uint32_t n = uint32_t(std::popcount(taken_));
                for (uint32_t i = 0, k = 0; i < generated_count_; i++)
                    if (taken_ >> i & 1)
                        Record(generated_[i], i + 1 < generated_count_ ? interp::Note(i) : "the frame's own", ++k, n);
            } else if (image) {
                Record(*image, "the frame's own, alone", 1, 1);
            }
        }
        PacePictures();
        {
            PerfScope timing{g_perf.present};
            FsrSettings();
            GpuMarkKind(kGpuPasses);
            ShowFrame(image ? &UpscaledPicture(*image) : image);
            fsr_final_ready_ = false;
            EndShadingFrame();
            PollReports();
            ApplyRenderScale();
            CheckWarmUp();
        }
        light_ = LightAhead();
        if (diag::Perf()) {
            GpuFrameEnd();
            LogPerf();
            driver_frames_++;
            if (PerfMs(driver_start_) >= 1000) {
                const double n = driver_frames_;
                LOGR("opengl timing ms/frame: prepare %.2f targets %.2f vs %.2f textures/samplers %.2f ps/program %.2f "
                     "stream %.2f constants %.2f bind %.2f submit/queries %.2f | per frame "
                     "vertex blocks %.0f (%.0f fixed-function draws kept the last) draw blocks %.0f",
                     driver_timing_[0] / n, driver_timing_[1] / n, driver_timing_[2] / n, driver_timing_[3] / n,
                     driver_timing_[4] / n, driver_timing_[5] / n, driver_timing_[6] / n, driver_timing_[7] / n, driver_timing_[8] / n, vsc_puts_ / n,
                     vsc_skips_ / n, dc_puts_ / n);
                LogGpu();
                LOGR("opengl timing: drawn again (%.0f draws a frame): prepare %.2f targets "
                     "%.2f vs %.2f textures/samplers %.2f ps/program %.2f stream %.2f constants %.2f bind %.2f "
                     "submit/queries %.2f",
                     replay_draws_ / n, replay_timing_[0] / n,
                     replay_timing_[1] / n, replay_timing_[2] / n, replay_timing_[3] / n, replay_timing_[4] / n,
                     replay_timing_[5] / n, replay_timing_[6] / n, replay_timing_[7] / n, replay_timing_[8] / n);
                std::fill(std::begin(replay_timing_), std::end(replay_timing_), 0.0);
                replay_draws_ = 0;
                vsc_puts_ = dc_puts_ = vsc_skips_ = 0;
                std::fill(std::begin(driver_timing_), std::end(driver_timing_), 0.0);
                driver_frames_ = 0;
                driver_start_ = PerfClock::now();
            }
        }
        kept_geometry_.clear();
        serial_ = 0;
        keep_geometry_ = Pictures() > 1;  // the next frame to be drawn again
        // a frame's geometry and its drawing again in one store, as far as it goes: one started over between them
        // leaves the frame's kept geometry behind (KeptFor), so a frame starts a store of its own when the one in use
        // hasn't room for the last frame's, the ring grown when a frame overfills it
        for (Ring* r : {&vertices_, &indices_}) {
            const uint64_t wanted = uint64_t(r->frame_bytes) * 5 / 4;
            if (r->capacity && wanted > r->capacity && r->capacity < (256u << 20))
                NewStore(*r, std::min(256u << 20, std::bit_ceil(uint32_t(wanted * 2))));
            else if (r->capacity && r->capacity - r->next < wanted)
                NewStore(*r, r->capacity);
            r->frame_bytes = 0;
        }
        frame_++;
        shown_base_ += last_picture_ < 0 ? 1 : std::max(std::popcount(taken_), 1);
        replays_ = 0;
        pic_slot_ = vel_slot_ = Pictures() - 1;  // the next frame's own picture is its last
        FsrFrameEnd();
        if (frame_ % 120 == 0) {
            for (auto it = textures_.begin(); it != textures_.end();)
                if (it->second.frame + 120 < frame_) {
                    replaced_.erase(it->first);
                    redrawn_.erase(it->first);
                    fonts_.erase(it->first);
                    packed_.erase(it->first);
                    lightmaps_.erase(it->first);
                    it = textures_.erase(it);
                } else {
                    ++it;
                }
        }
    }
    void Redisplay(bool = true) override {
        if (!context_) return;
        Begin();
        ShowAgain();
        ApplyRenderScale();
        PollReports();
        // the welcome screen draws from the window's thread, the title from its own after it: handed over
        if (app::Welcoming()) Release();
    }
    uint32_t Pictures() override {
        if (!context_ || g_capture.load() || (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED)) return 1;
        FgSettings();
        if (fg_want_) return 1;  // FSR 3 makes the picture between (FgFrame): the frame is drawn once
        return PicturesInStep();
    }
    // the frame's pictures' times: the refresh's steps (InStepRate: 180 at 165 Hz is 3, 3, 3, 2 pictures a frame), else
    // evenly over the frame
    uint32_t PictureTimes(float* t, float& step) override {
        const double r = InStepRate();
        if (r <= 0 || Pictures() <= 1) {
            step_next_ = 1.0;  // in step again later, it starts on a frame's own picture
            return Backend::PictureTimes(t, step);
        }
        const double s = 1.0 / r;
        const uint32_t n = StepTimes(step_next_, s, std::min(Pictures(), kMostPictures), t);
        step = float(s);
        return n;
    }
    double step_next_ = 1.0;
    // the frame being drawn is drawn light: in step with the refresh no picture time falls on its own (the next frame's
    // times are known at this one's Present), so it is never shown and fur's shells between and beyond the game's are
    // left out of it; its pictures drawn again have them. XBE_GEN_LIGHT=0 draws every frame whole
    bool Light() const override { return light_; }
    bool LightAhead() {
        static const bool off = [] {
            const char* e = diag::Env("XBE_GEN_LIGHT");
            return e && *e == '0';
        }();
        const double r = off || fg_want_ ? 0 : InStepRate();
        if (r <= 0 || Pictures() <= 1) return false;
        float t[kMostPictures];
        double next = step_next_;
        const uint32_t n = StepTimes(next, 1.0 / r, std::min(Pictures(), kMostPictures), t);
        return n && t[n - 1] < 1.0f;
    }
    bool light_ = false;
    // the frame's own picture is the last place, shown unless no picture time falls on it (the last time short of 1)
    void Keep(const Surface& front, bool own) override {
        Current();
        KeepFirst(front, own, Pictures());
    }
    void Between(const Surface& front, uint32_t pass) override {
        Current();
        KeepBetween(front, pass);
    }
    void AsDrawn(bool same) override { as_drawn_ = same; }
    void Uncounted() override { uncounted_ = true; }
    void Pass() override {
        if (replaying_) serial_++;
    }
    void Replaying(bool on) override {
        if (on) vel_slot_ = pic_slot_ = replays_++;  // a picture drawn again is its slot's until the next one starts
        if (!on && replaying_) hud_total_ = serial_, hud_total_set_ = true;  // its draws, for the HUD drawn again
        serial_ = 0;
        kept_next_ = 0;
        as_drawn_ = uncounted_ = false;
        SetReplaying(on);
    }
    bool Due(std::chrono::steady_clock::time_point& at) override { return PictureDue(at); }
    void Show() override {
        Current();
        ShowDue();
    }
    void Sync(uint32_t data, uint32_t) override {
        PerfScope timing{g_perf.sync};
        if (!context_) return;
        Current();
        auto it = targets_.find(ResourceKey(data, false));
        if (it == targets_.end() || !it->second.drawn) return;
        Image& im = it->second;
        if (!Resolve(im)) return;
        TextureDesc guest;
        if (!DescribeSurface(im.surface, guest) || Format(guest.format).host != Host::BGRA8 || !guest.linear) return;
        g_perf.syncs++;
        const Image* source = &im;
        if (im.w != im.guest.w || im.h != im.guest.h) {
            if (!NativeColor(im.guest)) return;
            Blit(im, WholeImage(im), native_color_, WholeImage(native_color_), GL_COLOR_BUFFER_BIT, GL_NEAREST);
            source = &native_color_;
        }
        const uint32_t pitch = guest.pitch ? guest.pitch : GuestPitch(im.guest.w);
        auto* out = static_cast<uint8_t*>(kernel::HostPtr(guest.data));
        Neutral();
        SetReadFbo(FramebufferOf(*source));
        gl::PixelStorei(GL_PACK_ROW_LENGTH, GLint(pitch / 4));
        gl::ReadPixels(0, 0, GLsizei(im.guest.w), GLsizei(im.guest.h), GL_BGRA, GL_UNSIGNED_BYTE, out);
        gl::PixelStorei(GL_PACK_ROW_LENGTH, 0);
        im.drawn = false;
        im.epoch = DirtyEpoch(im.data);
        im.signature = MemSig(guest.data, TotalSize(guest));
    }
    void SyncLate(uint32_t data) override { Sync(data, 0); }
    void SyncAll() override {
        if (!context_) return;
        Current();
        std::vector<uint8_t> px;
        SyncDrawn([&](Image& im, const TextureDesc& d) {
            const Image* source = &im;
            if (im.w != im.guest.w || im.h != im.guest.h) {
                if (!NativeColor(im.guest)) return false;
                Blit(im, WholeImage(im), native_color_, WholeImage(native_color_), GL_COLOR_BUFFER_BIT, GL_NEAREST);
                source = &native_color_;
            }
            px.resize(size_t(im.guest.w) * im.guest.h * 4);
            Neutral();
            SetReadFbo(FramebufferOf(*source));
            gl::ReadPixels(0, 0, GLsizei(im.guest.w), GLsizei(im.guest.h), GL_BGRA, GL_UNSIGNED_BYTE, px.data());
            StoreBgra(d, px.data(), static_cast<uint8_t*>(kernel::HostPtr(d.data)));
            return true;
        });
    }
    // XBE_INTERP_RECORD: a picture shown, kept at the console's size with its note in the ring
    void Record(const Image& picture, const std::string& note, uint32_t k, uint32_t n) {
        if (!picture.tex || picture.depth || picture.samples != 1) return;
        recorded_.resize(interp::Recording());
        Recorded& r = recorded_[recorded_next_++ % recorded_.size()];
        if (!ScratchColor(r.im, guest_frame_.w, guest_frame_.h)) return;
        Blit(picture, WholeImage(picture), r.im, WholeImage(r.im), GL_COLOR_BUFFER_BIT, GL_LINEAR);
        char b[96];
        std::snprintf(b, sizeof(b), "frame %llu, picture %u of %u: ", (unsigned long long)frame_, k, n);
        r.note = b + note;
    }
    // F4: the kept pictures, oldest first, as bitmaps beside notes.txt in a folder of their own
    void SaveRecorded() {
        if (recorded_.empty()) {
            LOGR("interp: no pictures kept to save (XBE_INTERP_RECORD)");
            return;
        }
        const std::time_t now = std::time(nullptr);
        const std::tm tm = *std::localtime(&now);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "interp_%02d%02d%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
        std::error_code ec;
        std::filesystem::path dir = app::StateDir() / diag::CaptureDir() / stamp;
        for (int n = 2; std::filesystem::exists(dir, ec); n++)
            dir = app::StateDir() / diag::CaptureDir() / (std::string(stamp) + "-" + std::to_string(n));
        std::filesystem::create_directories(dir, ec);
        FILE* notes = OpenFile(dir / "notes.txt", "w");
        uint32_t saved = 0;
        for (size_t k = 0; k < recorded_.size(); k++) {
            Recorded& r = recorded_[(recorded_next_ + k) % recorded_.size()];
            if (!r.im.tex) continue;
            std::vector<uint8_t> px(size_t(r.im.w) * r.im.h * 4);
            Neutral();
            SetReadFbo(FramebufferOf(r.im));
            gl::ReadPixels(0, 0, GLsizei(r.im.w), GLsizei(r.im.h), GL_BGRA, GL_UNSIGNED_BYTE, px.data());
            char name[16];
            std::snprintf(name, sizeof(name), "%04u", saved++);
            WriteBmp(dir / (std::string(name) + ".bmp"), px, r.im.w, r.im.h);
            if (notes) std::fprintf(notes, "%s: %s\n", name, r.note.c_str());
        }
        if (notes) std::fclose(notes);
        LOGR("interp: %u pictures saved to %s", saved, dir.string().c_str());
    }
    void Flush() override {
        if (!context_) return;
        Current();
        gl::Flush();
        PollReports(true);
    }
    void SetGamma(const uint8_t*) override {}  // Presentation gamma comes from app::Settings.
    void ClearReport() override { counted_.clear(); }
    void GetReport(uint32_t report) override {
        if (!context_) return;
        Current();
        reports_.push_back({report, counted_});
        PollReports();
    }
};
}  // namespace

std::unique_ptr<Backend> CreateOpenGLBackend() { return std::make_unique<OpenGLBackend>(); }

}  // namespace gpu
