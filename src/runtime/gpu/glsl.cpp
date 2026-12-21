#include "gpu/glsl.h"

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include <cstring>
#include <mutex>

namespace gpu::fsr3 {
struct SourceFile {
    const char* path;
    const char* text;
    size_t size;
};
extern const SourceFile kSources[];  // xbe_ffx_sources.cpp, made from src/runtime/gpu/ffx by CMake
extern const size_t kSourceCount;
}  // namespace gpu::fsr3

namespace gpu::glsl {
namespace {

EShLanguage StageOf(char profile) {
    switch (profile) {
        case 'v': return EShLangVertex;
        case 'g': return EShLangGeometry;
        case 'h': return EShLangTessControl;
        case 'd': return EShLangTessEvaluation;
        case 'c': return EShLangCompute;
        default: return EShLangFragment;
    }
}

const char* StageDefine(char profile) {
    switch (profile) {
        case 'v': return "#define XBE_STAGE_VS\n";
        case 'g': return "#define XBE_STAGE_GS\n";
        case 'h': return "#define XBE_STAGE_HS\n";
        case 'd': return "#define XBE_STAGE_DS\n";
        case 'c': return "#define XBE_STAGE_CS\n";
        default: return "#define XBE_STAGE_PS\n";
    }
}

const char* kHelpers = R"(
float saturate(float x) { return clamp(x, 0.0, 1.0); }
vec2 saturate(vec2 x) { return clamp(x, 0.0, 1.0); }
vec3 saturate(vec3 x) { return clamp(x, 0.0, 1.0); }
vec4 saturate(vec4 x) { return clamp(x, 0.0, 1.0); }
#define SAMPLE(T, S, UV) texture(sampler2D(T, S), UV)
#define SAMPLE_LOD(T, S, UV, L) textureLod(sampler2D(T, S), UV, L)
)";

// #include from the files the executable embeds from ffx/, by their path under it
class Includer : public glslang::TShader::Includer {
public:
    IncludeResult* includeSystem(const char* name, const char*, size_t) override { return Find(name); }
    IncludeResult* includeLocal(const char* name, const char*, size_t) override { return Find(name); }
    void releaseInclude(IncludeResult* r) override { delete r; }

private:
    static IncludeResult* Find(const char* name) {
        for (size_t i = 0; i < fsr3::kSourceCount; i++)
            if (std::strcmp(fsr3::kSources[i].path, name) == 0)
                return new IncludeResult(fsr3::kSources[i].path, fsr3::kSources[i].text, fsr3::kSources[i].size, nullptr);
        return nullptr;
    }
};

}  // namespace

void Init() {
    static std::once_flag once;
    std::call_once(once, [] { glslang::InitializeProcess(); });
}

std::string Define(const std::string& src, const char* lines) {
    const size_t eol = src.find('\n');
    return eol == std::string::npos ? src : src.substr(0, eol + 1) + lines + src.substr(eol + 1);
}

bool IsGlsl(const std::string& src) { return src.compare(0, 8, "#version") == 0; }

bool Compile(const std::string& src, const char* entry, const char* profile, const Target& target,
             std::vector<uint32_t>& spirv, std::string& err) {
    const EShLanguage stage = StageOf(profile[0]);
    // the preamble goes after the #version line; #line puts the errors at the source's own lines
    const size_t eol = src.find('\n');
    if (eol == std::string::npos) {
        err = "no source";
        return false;
    }
    std::string text = src.substr(0, eol + 1);
    text += "#extension GL_EXT_samplerless_texture_functions : require\n";
    text += "#extension GL_GOOGLE_include_directive : require\n";
    text += "#define XBE_CB " + std::to_string(target.cb) + "\n";
    text += "#define XBE_TEX " + std::to_string(target.tex) + "\n";
    text += "#define XBE_SMP " + std::to_string(target.smp) + "\n";
    text += "#define CBUF(n) std140, set = 0, binding = (XBE_CB + (n))\n";
    text += "#define SBUF(n) std430, set = 0, binding = (XBE_CB + (n))\n";
    text += "#define TEXB(n) set = 0, binding = (XBE_TEX + (n))\n";
    text += "#define SMPB(n) set = 0, binding = (XBE_SMP + (n))\n";
    text += StageDefine(profile[0]);
    text += std::string("#define XBE_ENTRY_") + entry + "\n";
    text += target.defines;
    text += kHelpers;
    text += "#line 2\n";
    text.append(src, eol + 1, std::string::npos);

    glslang::TShader sh(stage);
    const char* strings = text.c_str();
    int len = int(text.size());
    sh.setStringsWithLengths(&strings, &len, 1);
    sh.setEntryPoint("main");
    sh.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 450);
    sh.setEnvClient(glslang::EShClientVulkan, target.vulkan13 ? glslang::EShTargetVulkan_1_3 : glslang::EShTargetVulkan_1_1);
    sh.setEnvTarget(glslang::EShTargetSpv, target.vulkan13 ? glslang::EShTargetSpv_1_6 : glslang::EShTargetSpv_1_3);
    const auto msgs = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    Includer includer;
    if (!sh.parse(GetDefaultResources(), 450, false, msgs, includer)) {
        err = sh.getInfoLog();
        return false;
    }
    glslang::TProgram prog;
    prog.addShader(&sh);
    if (!prog.link(msgs)) {
        err = prog.getInfoLog();
        return false;
    }
    glslang::SpvOptions opt;
    opt.disableOptimizer = true;  // the driver optimizes; glslang is built without SPIRV-Tools
    spirv.clear();
    glslang::GlslangToSpv(*prog.getIntermediate(stage), spirv, &opt);
    if (spirv.empty()) {
        err = "no SPIR-V";
        return false;
    }
    return true;
}

}  // namespace gpu::glsl
