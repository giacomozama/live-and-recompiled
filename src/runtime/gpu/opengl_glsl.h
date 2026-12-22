#pragma once
// The OpenGL renderer's shaders (gpu/opengl.cpp): the GLSL every renderer shares, as GLSL of the driver's version
#include <cstdint>
#include <string>
#include <vector>

namespace gpu {

// the context the OpenGL renderer and its window ask for: desktop GL 4.0 core, on Android OpenGL ES 3.2 (the same
// renderer, opengl_es.h filling in what ES lacks)
#ifdef __ANDROID__
inline constexpr bool kGlEs = true;
inline constexpr int kGlMajor = 3, kGlMinor = 2;
#else
inline constexpr bool kGlEs = false;
inline constexpr int kGlMajor = 4, kGlMinor = 0;
#endif


// the GL targets a sampler reads (GL_TEXTURE_2D, _CUBE_MAP, _3D, _2D_MULTISAMPLE), without GL's headers
constexpr uint32_t kGlTexture2D = 0x0DE1, kGlTextureCube = 0x8513, kGlTexture3D = 0x806F, kGlTexture2DMs = 0x9100;

// a texture unit's (texture register, sampler register) pair, the same unit in every stage and program: a texture read
// with its own sampler (or none, Load and GetDimensions) at its register's unit, one of the full-screen passes'
// other pairs (t0-t3 with s0 or s1) past them. 0xFF: no sampler
inline constexpr uint8_t kNoSampler = 0xFF;
inline constexpr int kUnits = 16;
inline int Unit(uint32_t t, uint32_t s) {
    if (s == kNoSampler || s == t) return t < 8 ? int(t) : -1;
    if (t < 4 && s < 2) return 8 + int(t * 2 + s);
    return -1;
}
struct Bind {
    uint8_t unit, t, s, pad;
    uint32_t target;  // the GL target the stage's sampler type reads
};
static_assert(sizeof(Bind) == 8);

// a compute shader of the FSR 3.1 upscaler (fsr3_passes.h; Vulkan SPIR-V with one descriptor set) as GLSL 4.30: its
// sampled images each paired with the sampler they were read through at a texture unit of their own (t the image's
// binding, linear the sampler's: the shader's 31, else 30 or none), its storage images at image units from 0 in the
// order of their bindings (binding: the shader's); uniform and storage blocks keep their bindings
struct ComputeSampler {
    uint8_t t, linear, unit, pad;
};
struct ComputeImage {
    uint8_t binding, unit;  // unit kImageIsBuffer: no image but a storage buffer at binding (ES, below)
};
inline constexpr uint8_t kImageIsBuffer = 0xFF;
// es: GLSL ES 3.20, whose storage images take only rgba32f/16f/8 (and snorm), the 32-bit and 16-bit and 8-bit integer
// rgba formats, and r32f/i/ui: any other format a shader names is written as the nearest of those (r16f, rg16f as
// rgba16f; r8, rg8 as rgba8; r8ui as r32ui; rg16i as rgba16i), the textures made so by the caller (the same
// mapping, EsStorageFormat); a read-write image takes a second unit for its reads (same binding), the one-texel
// frame info image of the upscaler's luma pyramid a storage buffer of its own (kImageIsBuffer). err: a format with no such stand-in
bool ComputeToDriverGlsl(const std::vector<uint32_t>& spirv, uint32_t version, std::string& glsl,
                         std::vector<ComputeSampler>& samplers, std::vector<ComputeImage>& images, std::string& err,
                         bool es = false);
// the format a texture is made in for a storage image of GL format f (an internal format's value) on ES: itself, or
// its stand-in (see ComputeToDriverGlsl)
uint32_t EsStorageFormat(uint32_t f);
// glslang started, once for the process (any thread, before SourceToDriverGlsl)
void GlslInit();
// the GLSL source as GLSL of #version version, any thread: SPIR-V (glsl::Compile, the cross bindings) through SPIRV-Cross. Each separate texture and sampler pair becomes one sampler
// at its Unit (binds: what the stage reads); uniform blocks and samplers are named after the stage, so two stages'
// views of one cbuffer needn't match to link. err: why not, on false
// a function that ends in a discard gets a return after it (NVIDIA rejects one without); on cached text too
void ReturnAfterDiscard(std::string& glsl);
bool SourceToDriverGlsl(const std::string& src, const char* entry, const char* profile, uint32_t version, std::string& glsl,
                std::vector<Bind>& binds, std::string& err, bool flip = false, bool pack420 = true);
// pack420 false: for a driver without GLSL 4.20's binding layouts (ARB_shading_language_420pack; macOS's OpenGL 4.1).
// The GLSL then names the bindings instead: a uniform block bN is called B<N>_..., a sampler at unit U u<U>_..., and
// the program sets them after linking (GlslBindingOf)
// what a uniform's or block's name above says to bind it to: 'u' a sampler's texture unit, 'B' a block's binding;
// -1 for another name
int GlslBindingOf(const char* name, char kind);
// flip: for a context without glClipControl, the last vertex stage ('v', 'd' or 'g') mirrors the position's y and
// takes depth 0 to 1 to GL's -1 to 1 itself (the front face to be swapped with it)
// kDepthBytesGlsl multisampled as GL reads it: the stencil texture's value in red, and the depth's size from the pass
// constants (float4 at 8: width, height), as a multisampled texture's GetDimensions asks its sample count too, which
// GLSL before 4.50 asks only with ARB_texture_query_samples
const std::string& GlDepthBytesMultisampled();

}  // namespace gpu
