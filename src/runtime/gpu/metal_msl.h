#pragma once
// The Metal renderer's shaders (gpu/metal.mm): the HLSL every renderer shares, as Metal Shading Language
#include <cstdint>
#include <string>
#include <vector>

namespace gpu {

// what a texture argument of a translated stage reads: the MSL type the argument has, so a draw with nothing (or another
// kind of texture) bound there gets a stand-in of that kind
enum MslTextureKind : uint8_t {
    kMslTexture2D,      // texture2d<float>
    kMslTexture3D,      // texture3d<float>
    kMslTextureCube,    // texturecube<float>
    kMslDepth2D,        // depth2d<float>, sampled with a comparison
    kMslTexture2DUint,  // texture2d<uint>: a stencil view's value
};
struct MslTexture {
    uint8_t index;  // the register: tN is texture(N)
    uint8_t kind;   // MslTextureKind
};
// a stage translated: the source, the textures and samplers it takes at the registers' own indices (tN texture(N), sN
// sampler(N), bN buffer(N)), and the vertex inputs (a vertex shader's) at attribute(register)
struct MslStage {
    std::string source;
    std::vector<MslTexture> textures;
    uint32_t samplers = 0;  // bit per sampler index
};

// the entry point every translated stage has
inline constexpr const char* kMslEntry = "main0";
// the buffer indices the shaders take: constant buffers at their registers (below kMslVertexBuffer), the vertex streams
// at kMslVertexBuffer + stream
inline constexpr uint32_t kMslVertexBuffer = 14;

// glslang started, once for the process (any thread, before HlslToMsl)
void MslInit();
// the HLSL as MSL, any thread: glslang's SPIR-V (the Vulkan renderer's preamble, with XBE_POINT_SIZE: Metal draws points
// as its own, sized by the vertex shader) through SPIRV-Cross. err: why not, on false
bool HlslToMsl(const std::string& src, const char* entry, const char* profile, MslStage& out, std::string& err);

}  // namespace gpu
