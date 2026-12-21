#pragma once
// The shaders' language: GLSL in one dialect for every renderer. glslang's GLSL front end makes SPIR-V of it (Vulkan
// semantics: separate textures and samplers at bindings, uniform blocks), which the Vulkan renderer runs and SPIRV-Cross
// turns into OpenGL's GLSL (gpu/opengl_glsl.h) and Metal's MSL (gpu/metal_msl.h).
//
// A source starts with its #version line. Compile puts the preamble after it:
//   CBUF(n)  the layout of uniform block register n (std140, its binding)
//   SBUF(n)  the same for a storage buffer (std430) a stage reads or writes
//   TEXB(n)  the binding of texture register n, SMPB(n) of sampler register n; the texture and sampler of one
//            register number stay apart (texture2D tN, sampler sN), SPIRV-Cross pairs them again for OpenGL and Metal
//   saturate(x) for float and vectors, the one name GLSL lacks that the sources use
//   SAMPLE(t, s, uv) and SAMPLE_LOD(t, s, uv, level) read a texture2D with its sampler (a cube or volume writes
//            texture(samplerCube(t, s), ..) out)
//   XBE_STAGE_VS, _PS, _GS, _HS, _DS, _CS for the stage, XBE_ENTRY_<entry> for the entry the renderer asks for (a
//   source with more than one, the full screen passes', picks its main by it)
#include <cstdint>
#include <string>
#include <vector>

namespace gpu::glsl {

void Init();

struct Target {
    bool vulkan13 = false;     // Vulkan 1.3 and SPIR-V 1.6, else Vulkan 1.1 and SPIR-V 1.3
    uint32_t cb = 0;           // the binding of register 0 of each kind
    uint32_t tex = 2;
    uint32_t smp = 8;
    std::string defines;       // more of the preamble: lines of #define
};
// the bindings OpenGL and Metal read their registers back from (past the register numbers they have: 16 each)
inline constexpr uint32_t kCrossCb = 0, kCrossTex = 16, kCrossSmp = 32;

// the source with lines (#define ...) put in after its #version line
std::string Define(const std::string& src, const char* lines);

// a source that is GLSL: it starts with #version
bool IsGlsl(const std::string& src);

// profile: vs_5_0, ps_5_0, gs_5_0, hs_5_0, ds_5_0 or cs_6_0 (the first letter picks the stage)
bool Compile(const std::string& src, const char* entry, const char* profile, const Target& target,
             std::vector<uint32_t>& spirv, std::string& err);

}  // namespace gpu::glsl
