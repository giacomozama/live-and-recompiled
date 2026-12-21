// The Metal renderer's HLSL to MSL (metal_msl.h): glslang, then SPIRV-Cross
#include "gpu/metal_msl.h"

#include "gpu/glsl.h"

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <spirv_msl.hpp>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <utility>

namespace gpu {
namespace {

// the registers a shader can name: bN, tN and sN each at N
constexpr uint32_t kRegisters = 16;

// the MSL's texture arguments, from their declarations ("texture2d<float> tex0 [[texture(0)]]"): SPIRV-Cross writes
// them in one regular form, and which of its types an argument gets (a comparison makes a depth texture of an image)
// is known only once it has compiled
void ScanTextures(const std::string& src, MslStage& out) {
    struct Type {
        std::string_view keyword;
        MslTextureKind kind;
    };
    static constexpr Type kTypes[] = {{"texture2d<", kMslTexture2D},   {"texture3d<", kMslTexture3D},
                                      {"texturecube<", kMslTextureCube}, {"depth2d<", kMslDepth2D}};
    constexpr std::string_view kAttribute = "[[texture(";
    for (size_t at = 0; (at = src.find(kAttribute, at)) != std::string::npos; at += kAttribute.size()) {
        const unsigned index = unsigned(std::strtoul(src.c_str() + at + kAttribute.size(), nullptr, 10));
        const size_t from = at > 160 ? at - 160 : 0;
        const std::string_view before(src.data() + from, at - from);
        size_t best = std::string_view::npos;
        MslTextureKind kind = kMslTexture2D;
        for (const Type& t : kTypes) {
            const size_t p = before.rfind(t.keyword);
            if (p != std::string_view::npos && (best == std::string_view::npos || p > best)) {
                best = p;
                kind = t.kind;
            }
        }
        if (best == std::string_view::npos || index >= kRegisters) continue;
        // an integer 2D texture reads a stencil view
        const std::string_view rest = before.substr(best);
        const size_t open = rest.find('<');
        if (kind == kMslTexture2D && open != std::string_view::npos &&
            (rest.substr(open + 1, 4) == "uint" || rest.substr(open + 1, 3) == "int"))
            kind = kMslTexture2DUint;
        out.textures.push_back({uint8_t(index), uint8_t(kind)});
    }
}

uint32_t ScanSamplers(const std::string& src) {
    constexpr std::string_view kAttribute = "[[sampler(";
    uint32_t mask = 0;
    for (size_t at = 0; (at = src.find(kAttribute, at)) != std::string::npos; at += kAttribute.size()) {
        const unsigned index = unsigned(std::strtoul(src.c_str() + at + kAttribute.size(), nullptr, 10));
        if (index < kRegisters) mask |= 1u << index;
    }
    return mask;
}

}  // namespace

void MslInit() {
    static std::once_flag once;
    std::call_once(once, [] { glslang::InitializeProcess(); });
    glsl::Init();
}

bool HlslToMsl(const std::string& src, const char* entry, const char* profile, MslStage& out, std::string& err) {
    const bool vertex = profile[0] == 'v';
    const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
    std::vector<uint32_t> spirv;
    const bool glsl_source = glsl::IsGlsl(src);
    if (glsl_source) {
        glsl::Target target;
        target.cb = glsl::kCrossCb, target.tex = glsl::kCrossTex, target.smp = glsl::kCrossSmp;
        // Metal refuses a point size written for any other primitive, so a vertex shader has it only when its profile
        // ends in 'p' (vs_5_0p, for points); the pixel shader reads the corner of the sprite whatever it is drawn with
        if (profile[0] != 'v' || profile[std::strlen(profile) - 1] == 'p') target.defines = "#define XBE_POINT_SIZE\n";
        if (!glsl::Compile(src, entry, profile, target, spirv, err)) return false;
    }
    if (!glsl_source) {
        glslang::TShader sh(stage);
        const char* text = src.c_str();
        int len = int(src.size());
        sh.setStringsWithLengths(&text, &len, 1);
        sh.setEntryPoint("main");
        sh.setSourceEntryPoint(entry);
        // the Vulkan renderer's preamble, and points as the API's own (it has no geometry shader to size them): the vertex
        // shader hands on the point's size and the pixel shader reads the corner of the sprite it is at (shaders.cpp)
        // Metal refuses a point size written for any other primitive, so a vertex shader has it only when its profile ends
        // in 'p' (vs_5_0p, for points); the pixel shader reads the corner whatever it is drawn with
        const bool points = !vertex || profile[std::strlen(profile) - 1] == 'p';
        std::string preamble = "#define VK_LOC(n) [[vk::location(n)]]\n";
        if (points) preamble += "#define XBE_POINT_SIZE\n";
        preamble += vertex ? "#define XBE_STAGE_VS\n" : "#define XBE_STAGE_PS\n";
        sh.setPreamble(preamble.c_str());
        sh.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
        sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
        sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
        sh.setHlslIoMapping(true);
        sh.setAutoMapLocations(true);
        const auto msgs = EShMessages(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl | EShMsgHlslOffsets);
        if (!sh.parse(GetDefaultResources(), 100, false, msgs)) {
            err = sh.getInfoLog();
            return false;
        }
        glslang::TProgram prog;
        prog.addShader(&sh);
        if (!prog.link(msgs) || !prog.mapIO()) {
            err = prog.getInfoLog();
            return false;
        }
        glslang::SpvOptions opt;
        opt.disableOptimizer = true;
        glslang::GlslangToSpv(*prog.getIntermediate(stage), spirv, &opt);
        if (spirv.empty()) {
            err = "no SPIR-V";
            return false;
        }
    }
    try {
        spirv_cross::CompilerMSL c(std::move(spirv));
        auto o = c.get_msl_options();
        o.set_msl_version(2, 3);
        o.platform = spirv_cross::CompilerMSL::Options::macOS;
        o.argument_buffers = false;
        o.enable_decoration_binding = false;  // the bindings below, by register
        // HLSL's precise (the vertex shaders' positions, for EQUAL depth passes) reaches SPIRV-Cross as NoContraction,
        // which it wraps by itself; invariant_float_math would wrap every float operation of every shader
        o.invariant_float_math = false;
        c.set_msl_options(o);
        // every register at its own index in each of the three tables: bN buffer(N), tN texture(N), sN sampler(N)
        for (uint32_t n = 0; n < kRegisters; n++) {
            spirv_cross::MSLResourceBinding b;
            b.stage = vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment;
            b.desc_set = 0;
            b.binding = n;
            b.msl_buffer = n;
            b.msl_texture = n;
            b.msl_sampler = n;
            if (!glsl_source) {
                c.add_msl_resource_binding(b);
                continue;
            }
            // GLSL: the three kinds of register at their own bindings (glsl::kCrossCb and the like)
            b.binding = glsl::kCrossCb + n;
            c.add_msl_resource_binding(b);
            b.binding = glsl::kCrossTex + n;
            c.add_msl_resource_binding(b);
            b.binding = glsl::kCrossSmp + n;
            c.add_msl_resource_binding(b);
        }
        out.source = c.compile();
    } catch (const std::exception& e) {
        err = std::string("SPIRV-Cross: ") + e.what();
        return false;
    }
    out.textures.clear();
    ScanTextures(out.source, out);
    out.samplers = ScanSamplers(out.source);
    return true;
}

}  // namespace gpu
