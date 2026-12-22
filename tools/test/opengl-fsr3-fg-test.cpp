// The OpenGL renderer's FSR 3 frame generation (gpu/opengl_fsr3_fg.inc, included below into a small stand-in for the
// renderer) on a real GL 4.3 context: every pass of it translated, compiled and linked (the images each takes within the
// context's units), then run over synthetic pictures of a textured plane sliding sideways, the camera's motion and a
// constant depth given as the renderer gives them. The picture made between two is compared with the exact one (the
// plane at the middle of its way) and with a plain blend of the two: the generator has done its work when it is nearer.
// Build from the repository root once the zig-glibc build has fetched its dependencies, with the pinned Zig:
//
//   D=out/build/zig-glibc/obj/_deps; X=$D/spirv_cross-src
//   toolchain/zig-*-linux/zig c++ -target x86_64-linux-gnu.2.31 -std=gnu++20 -O1 \
//     -Isrc/runtime -I$D/glslang-src -I$D/glslang-build/include -I$X -I$D/sdl3-src/include \
//     tools/test/opengl-fsr3-fg-test.cpp src/runtime/gpu/fsr3_fg_shaders.cpp src/runtime/gpu/opengl_glsl.cpp \
//     src/runtime/gpu/glsl.cpp src/runtime/gpu/shaders.cpp out/build/zig-glibc/obj/xbe_ffx_sources.cpp \
//     $X/spirv_cross.cpp $X/spirv_glsl.cpp $X/spirv_cfg.cpp $X/spirv_parser.cpp $X/spirv_cross_parsed_ir.cpp \
//     $D/glslang-build/glslang/libglslang.a $D/glslang-build/glslang/libglslang-default-resource-limits.a \
//     $D/sdl3-build/libSDL3.a -ldl -lpthread -lm -o opengl-fsr3-fg-test
//   ./opengl-fsr3-fg-test        (exit status 0: every pass linked and the generator beat the blend)
#include <SDL3/SDL.h>
#define GL_GLEXT_PROTOTYPES 1
#include <SDL3/SDL_opengl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "app/app.h"
#include "gpu/fsr3_fg_passes.h"
#include "gpu/opengl_glsl.h"

#include <cstdarg>

#include "core/log.h"

namespace logx {
void Write(Level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::printf("\n");
}
}  // namespace logx

namespace app {
Settings& Get() {
    static Settings settings;
    return settings;
}
uint32_t MonitorRefresh() { return 60; }
double MonitorHz() { return 60; }
}  // namespace app
namespace gpu {
void DepthLayoutOrder(int layout, float* order) {
    static const float values[4][4] = {{2, 1, 0, 3}, {0, 1, 2, 3}, {1, 2, 3, 0}, {3, 2, 1, 0}};
    for (int i = 0; i < 4; i++) order[i] = values[layout & 3][i];
}
inline std::atomic<int> g_fsr3_fg_state{0};
}  // namespace gpu

#define FUNCTIONS(X)                                                                                                   \
    X(GetString) X(GetIntegerv) X(GetError) X(PixelStorei) X(GenTextures) X(DeleteTextures) X(BindTexture)            \
    X(ActiveTexture) X(TexImage2D) X(TexParameteri) X(GetTexImage) X(GenSamplers) X(DeleteSamplers) X(BindSampler)    \
    X(SamplerParameteri) X(GenFramebuffers) X(DeleteFramebuffers) X(BindFramebuffer) X(FramebufferTexture)            \
    X(GenBuffers) X(DeleteBuffers) X(BindBuffer) X(BufferData) X(BindBufferRange) X(CreateShader) X(ShaderSource)    \
    X(CompileShader) X(GetShaderiv) X(GetShaderInfoLog) X(DeleteShader) X(CreateProgram) X(AttachShader)             \
    X(LinkProgram) X(GetProgramiv) X(GetProgramInfoLog) X(DeleteProgram) X(UseProgram) X(ClearBufferfv)              \
    X(ClearBufferuiv) X(ClearBufferiv) X(DispatchCompute) X(BindImageTexture) X(MemoryBarrier) X(Finish)
#define DECLARE(name) decltype(&::gl##name) name = nullptr;
namespace gl {
FUNCTIONS(DECLARE)
}

namespace gpu {
namespace {

class Tex {
public:
    Tex() = default;
    explicit Tex(GLuint id) : id_(id) {}
    Tex(Tex&& o) noexcept : id_(std::exchange(o.id_, 0)) {}
    Tex& operator=(Tex&& o) noexcept {
        reset();
        id_ = std::exchange(o.id_, 0);
        return *this;
    }
    ~Tex() { reset(); }
    void reset() {
        if (id_) gl::DeleteTextures(1, &id_);
        id_ = 0;
    }
    GLuint get() const { return id_; }
    explicit operator bool() const { return id_ != 0; }

private:
    GLuint id_ = 0;
};
struct Image {
    Tex tex;
    GLenum target = GL_TEXTURE_2D;
    uint32_t w = 0, h = 0, data = 0, samples = 1;
    bool depth = false;
    uint64_t fur_frame = 0;
};

// the renderer, as far as the generator's code reaches into it
class Renderer {
public:
    // (opengl_fsr3.inc's, the upscaler's)
    struct FsrImage {
        Tex tex;
        GLenum internal = 0;
        uint32_t w = 0, h = 0, levels = 1;
        GLuint id() const { return tex.get(); }
    };
    struct UpscalerInputs {
        bool valid = false;
        Image* depth = nullptr;
        Image* motion = nullptr;
        std::array<float, 2> jitter{};
        float depth_to_view[4] = {};
        float meters_per_unit = 0.01f;
    };
    static constexpr GLenum kEditUnit = GL_TEXTURE0 + 16;
    struct Bound {
        bool valid = false;
    } bound_;
    GLuint NewTexture(GLenum target) {
        GLuint id = 0;
        gl::GenTextures(1, &id);
        gl::ActiveTexture(kEditUnit);
        gl::BindTexture(target, id);
        return id;
    }
    void Complete(GLenum target, uint32_t levels) {
        gl::TexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl::TexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl::TexParameteri(target, GL_TEXTURE_BASE_LEVEL, 0);
        gl::TexParameteri(target, GL_TEXTURE_MAX_LEVEL, GLint(levels ? levels - 1 : 0));
    }
    bool FsrMake(FsrImage& im, GLenum internal, GLenum format, GLenum type, uint32_t w, uint32_t h, uint32_t levels = 1,
                 const void* pixels = nullptr) {
        im.internal = internal;
        im.w = std::max(w, 1u);
        im.h = std::max(h, 1u);
        im.levels = levels;
        im.tex = Tex(NewTexture(GL_TEXTURE_2D));
        gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (uint32_t l = 0; l < levels; l++)
            gl::TexImage2D(GL_TEXTURE_2D, GLint(l), GLint(internal), GLsizei(std::max(im.w >> l, 1u)),
                           GLsizei(std::max(im.h >> l, 1u)), 0, format, type, l ? nullptr : pixels);
        Complete(GL_TEXTURE_2D, levels);
        return true;
    }
    void SetDrawFbo(GLuint fbo) { gl::BindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo); }
    void Neutral() {}
    void Invalidate() { bound_ = Bound{}; }
    // (what FgFrame and FgNote ask of the rest of the renderer: not run here)
    bool ScratchColor(Image&, uint32_t, uint32_t) { return false; }
    void CopyPicture(const Image&, Image&) {}
    bool HudDepthKept(Image&, const Image&, uint32_t, uint32_t) { return false; }
    bool fsr_gl_ok_ = true, fsr_final_ready_ = false, vel_resolved_ = false;
    float fsr_picture_ms_ = 16.7f;
    uint32_t vel_target_ = 0;
    Image fsr_final_;
    UpscalerInputs inputs_;
    std::array<Image, 4> generated_;
    uint32_t taken_ = 0, generated_count_ = 0;
    int last_picture_ = -1;

#include "gpu/opengl_fsr3_fg.inc"
};

// ---- the test

int g_failures = 0;
void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

uint16_t Half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int exp = int((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return uint16_t(sign);
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

// the plane at a sideways shift: smooth texture at several scales, hard edges in rectangles
void Plane(float shift, int x, int y, uint8_t* rgba) {
    const float u = float(x) - shift, v = float(y);
    float r = 0.5f + 0.20f * std::sin(u * 0.045f) * std::cos(v * 0.061f) + 0.12f * std::sin(u * 0.19f + v * 0.11f);
    float g = 0.5f + 0.20f * std::sin(u * 0.037f + v * 0.05f) + 0.10f * std::cos(u * 0.23f - v * 0.17f);
    float b = 0.5f + 0.18f * std::cos(u * 0.052f) * std::sin(v * 0.043f) + 0.10f * std::sin(u * 0.29f);
    const int cell_x = int(std::floor(u / 90.0f)), cell_y = int(std::floor(v / 70.0f));
    if (((cell_x * 7 + cell_y * 13) & 3) == 0) r += 0.25f, g -= 0.15f;
    if (((cell_x * 5 + cell_y * 3) & 7) == 1) b += 0.3f, r -= 0.1f;
    rgba[0] = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
    rgba[1] = uint8_t(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
    rgba[2] = uint8_t(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
    rgba[3] = 255;
}
std::vector<uint8_t> PlaneImage(uint32_t w, uint32_t h, float shift) {
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) Plane(shift, int(x), int(y), &px[(size_t(y) * w + x) * 4]);
    return px;
}

Image Picture(uint32_t w, uint32_t h, const std::vector<uint8_t>& px) {
    Image im;
    im.w = w;
    im.h = h;
    GLuint id = 0;
    gl::GenTextures(1, &id);
    gl::BindTexture(GL_TEXTURE_2D, id);
    gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl::TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GLsizei(w), GLsizei(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, px.empty() ? nullptr : px.data());
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    im.tex = Tex(id);
    return im;
}
Image DepthImage(uint32_t w, uint32_t h, float depth) {
    Image im;
    im.w = w;
    im.h = h;
    im.depth = true;
    const uint32_t texel = uint32_t(depth * 16777215.0f) << 8;
    std::vector<uint32_t> px(size_t(w) * h, texel);
    GLuint id = 0;
    gl::GenTextures(1, &id);
    gl::BindTexture(GL_TEXTURE_2D, id);
    gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl::TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, GLsizei(w), GLsizei(h), 0, GL_DEPTH_STENCIL,
                   GL_UNSIGNED_INT_24_8, px.data());
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    im.tex = Tex(id);
    return im;
}
// the motion every pixel has: where it was less where it is, in the picture's units, y down
Image MotionImage(uint32_t w, uint32_t h, float mx, float my) {
    Image im;
    im.w = w;
    im.h = h;
    std::vector<uint16_t> px(size_t(w) * h * 2);
    for (size_t i = 0; i < size_t(w) * h; i++) px[i * 2] = Half(mx), px[i * 2 + 1] = Half(my);
    GLuint id = 0;
    gl::GenTextures(1, &id);
    gl::BindTexture(GL_TEXTURE_2D, id);
    gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl::TexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, GLsizei(w), GLsizei(h), 0, GL_RG, GL_HALF_FLOAT, px.data());
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl::TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    im.tex = Tex(id);
    return im;
}
std::vector<uint8_t> Read(const Image& im) {
    std::vector<uint8_t> px(size_t(im.w) * im.h * 4);
    gl::BindTexture(GL_TEXTURE_2D, im.tex.get());
    gl::PixelStorei(GL_PACK_ALIGNMENT, 1);
    gl::GetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    return px;
}
// the signal to noise of a picture against another, over the picture but its edges
double Psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t w, uint32_t h, uint32_t margin) {
    double sum = 0;
    size_t n = 0;
    for (uint32_t y = margin; y + margin < h; y++)
        for (uint32_t x = margin; x + margin < w; x++)
            for (int c = 0; c < 3; c++) {
                const double d = double(a[(size_t(y) * w + x) * 4 + c]) - double(b[(size_t(y) * w + x) * 4 + c]);
                sum += d * d;
                n++;
            }
    const double mse = sum / double(std::max<size_t>(n, 1));
    return mse < 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}
std::vector<uint8_t> Blend(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, float t) {
    std::vector<uint8_t> out(a.size());
    for (size_t i = 0; i < a.size(); i++) out[i] = uint8_t(float(a[i]) * (1.0f - t) + float(b[i]) * t + 0.5f);
    return out;
}

// frames of the plane sliding step pixels a frame, a picture made between each: render_scale of the picture's size is
// the depth's and the motion's. Returns whether the generator beat the blend in the frames past the first two
bool Slide(Renderer& r, uint32_t dw, uint32_t dh, float render_scale, float step, uint32_t count, int frames) {
    const uint32_t rw = uint32_t(dw * render_scale), rh = uint32_t(dh * render_scale);
    std::printf("-- %ux%u pictures, %ux%u depth and motion, %.0f px a frame, %u between\n", dw, dh, rw, rh, step, count);
    if (!r.FgCreate(rw, rh, dw, dh)) {
        Check(false, "images made");
        return false;
    }
    Image depth = DepthImage(rw, rh, 0.5f);
    Image motion = MotionImage(rw, rh, -step / float(dw), 0.0f);  // where it was less where it is: left of it
    const float depth_to_view[4] = {0.0f, 5.0f, 1.0f, float(dh) / float(dw)};
    Image out[fsr3::kFgMaxBetween];
    Image* outs[fsr3::kFgMaxBetween];
    for (uint32_t k = 0; k < count; k++) {
        out[k] = Picture(dw, dh, {});
        outs[k] = &out[k];
    }
    bool beat = true;
    double ms_total = 0;
    int ms_n = 0;
    Image previous = Picture(dw, dh, PlaneImage(dw, dh, 0.0f));
    std::vector<uint8_t> previous_px = PlaneImage(dw, dh, 0.0f);
    for (int f = 0; f < frames; f++) {
        const float shift = step * float(f);
        const std::vector<uint8_t> px = PlaneImage(dw, dh, shift);
        Image current = Picture(dw, dh, px);
        const auto t0 = std::chrono::steady_clock::now();
        const std::array<float, 2> jitter{};
        const bool made = r.FgRun(previous, current, depth, motion, outs, count, jitter, depth_to_view, 0.01f, 16.7f, f == 0);
        gl::Finish();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (f >= 2) ms_total += ms, ms_n++;
        if (!made) {
            Check(false, "a frame run");
            return false;
        }
        if (f >= 2) {
            for (uint32_t k = 0; k < count; k++) {
                const float t = float(k + 1) / float(count + 1);
                const std::vector<uint8_t> want = PlaneImage(dw, dh, shift - step + step * t);
                const std::vector<uint8_t> got = Read(out[k]);
                const double generated = Psnr(got, want, dw, dh, 48), blended = Psnr(Blend(previous_px, px, t), want, dw, dh, 48);
                std::printf("   frame %d, picture %u of %u: generated %.1f dB, blend %.1f dB\n", f, k + 1, count, generated, blended);
                if (!(generated > blended + 3.0 && generated > 24.0)) beat = false;
            }
        }
        previous = std::move(current);
        previous_px = px;
    }
    std::printf("   %.2f ms a frame (%u pictures made)\n", ms_n ? ms_total / ms_n : 0.0, count);
    return beat;
}

}  // namespace
}  // namespace gpu

int main() {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SDL: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_Window* window = SDL_CreateWindow("opengl-fsr3-fg-test", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context) {
        std::printf("no GL 4.3 context: %s\n", SDL_GetError());
        return 1;
    }
#define LOAD(name) gl::name = reinterpret_cast<decltype(gl::name)>(SDL_GL_GetProcAddress("gl" #name));
    FUNCTIONS(LOAD)
    GLint images = 0;
    gl::GetIntegerv(GL_MAX_IMAGE_UNITS, &images);
    std::printf("%s, %s; %d image units\n", reinterpret_cast<const char*>(gl::GetString(GL_RENDERER)),
                reinterpret_cast<const char*>(gl::GetString(GL_VERSION)), int(images));
    gpu::GlslInit();

    gpu::Renderer r;
    gpu::Check(r.FgPrepare(), "all passes compiled and linked");
    if (gpu::g_failures) return 1;
    for (int p = 0; p < gpu::fsr3::kFgPassCount; p++)
        std::printf("   %-34s %zu storage images, %zu samplers\n", gpu::fsr3::FgPassName(p), r.fg_images_[p].size(),
                    r.fg_samplers_[p].size());
    gpu::Check(gl::GetError() == GL_NO_ERROR, "no GL error after the passes were made");

    const bool a = gpu::Slide(r, 960, 540, 1.0f, 12.0f, 1, 8);
    gpu::Check(a, "one picture between, render size the picture's");
    const bool b = gpu::Slide(r, 960, 540, 1.0f, 12.0f, 3, 8);
    gpu::Check(b, "three pictures between");
    const bool c = gpu::Slide(r, 960, 540, 2.0f / 3.0f, 12.0f, 1, 8);
    gpu::Check(c, "one picture between, depth and motion at two thirds");
    gpu::Check(gl::GetError() == GL_NO_ERROR, "no GL error after the frames");
    std::printf("%s\n", gpu::g_failures ? "FAILED" : "all passed");
    return gpu::g_failures ? 1 : 0;
}
