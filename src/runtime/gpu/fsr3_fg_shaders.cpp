// AMD FSR 3's frame generation shaders (the frame interpolation's and optical flow's, FidelityFX SDK 1.1.4, MIT) as the
// renderers compile them (gpu/fsr3_fg_passes.h): the embedded GLSL through glslang to SPIR-V, the shaders unchanged but
// for the callbacks header's declarations (Patched*), and what each pass binds, from its own FFX_*_BIND_* defines by
// their names as the SDK's resource binding tables give them. The Vulkan renderer's dispatch is gpu/fsr3_fg.cpp, the
// OpenGL renderer's opengl_fsr3_fg.inc
#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include "gpu/fsr3_fg_passes.h"

#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "core/log.h"

namespace gpu::fsr3 {

struct SourceFile {
    const char* path;
    const char* text;
    size_t size;
};
extern const SourceFile kSources[];  // xbe_ffx_sources.cpp, made from src/runtime/gpu/ffx by CMake
extern const size_t kSourceCount;

namespace {

const SourceFile* FindSource(const std::string& path) {
    for (size_t i = 0; i < kSourceCount; i++)
        if (path == kSources[i].path) return &kSources[i];
    return nullptr;
}

enum Module { kFi, kOf };

struct PassInfo {
    const char* label;
    const char* file;
    Module module;
};

constexpr PassInfo kPasses[kFgGamePyramidUpper] = {
    {"reconstruct_and_dilate", "passes/ffx_frameinterpolation_reconstruct_and_dilate_pass.glsl", kFi},
    {"setup", "passes/ffx_frameinterpolation_setup_pass.glsl", kFi},
    {"reconstruct_previous_depth", "passes/ffx_frameinterpolation_reconstruct_previous_depth_pass.glsl", kFi},
    {"game_motion_vector_field", "passes/ffx_frameinterpolation_game_motion_vector_field_pass.glsl", kFi},
    {"game_vector_field_pyramid",
     "passes/ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass.glsl", kFi},
    {"optical_flow_vector_field", "passes/ffx_frameinterpolation_optical_flow_vector_field_pass.glsl", kFi},
    {"disocclusion_mask", "passes/ffx_frameinterpolation_disocclusion_mask_pass.glsl", kFi},
    {"interpolate", "passes/ffx_frameinterpolation_pass.glsl", kFi},
    {"inpainting_pyramid", "passes/ffx_frameinterpolation_compute_inpainting_pyramid_pass.glsl", kFi},
    {"inpainting", "passes/ffx_frameinterpolation_inpainting_pass.glsl", kFi},
    {"of_prepare_luma", "passes/ffx_opticalflow_prepare_luma_pass.glsl", kOf},
    {"of_luma_pyramid", "passes/ffx_opticalflow_compute_luminance_pyramid_pass.glsl", kOf},
    {"of_scd_histogram", "passes/ffx_opticalflow_generate_scd_histogram_pass.glsl", kOf},
    {"of_scd_divergence", "passes/ffx_opticalflow_compute_scd_divergence_pass.glsl", kOf},
    {"of_compute", "passes/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl", kOf},
    {"of_filter", "passes/ffx_opticalflow_filter_optical_flow_pass_v5.glsl", kOf},
    {"of_scale", "passes/ffx_opticalflow_scale_optical_flow_advanced_pass_v5.glsl", kOf},
};

// the permutation AMD's backend would pick here: SDR color, motion vectors at the render size and without the jitter,
// depth 0 near
constexpr const char* kPreamble =
    "#define FFX_GPU 1\n"
    "#define FFX_GLSL 1\n"
    "#define FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS 1\n"
    "#define FFX_FRAMEINTERPOLATION_OPTION_JITTERED_MOTION_VECTORS 0\n"
    "#define FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH 0\n";

// the OpenGL renderer's inpainting pyramid declarations: the storage images of one of its two dispatches (the levels
// 0 to 5, or 5 to 12), eight at most (its image units), level 5 the one read back (coherent). Only what a dispatch
// stores is declared, so the pyramid's thirteen images are never all active in a shader
std::string PyramidGl(bool upper) {
    const int first = upper ? 5 : 0, last = upper ? 12 : 5;
    std::string s =
        "#if defined(FFX_FRAMEINTERPOLATION_BIND_UAV_INPAINTING_PYRAMID_MIPMAP_0) && \\\n"
        "    defined(FFX_FRAMEINTERPOLATION_BIND_UAV_INPAINTING_PYRAMID_MIPMAP_12)\n";
    for (int i = first; i <= last; i++) {
        const std::string n = std::to_string(i);
        // level 5 is only read by the dispatch that goes on from it (it stores none: SpdDownsampleMips_0_1 is left out)
        s += "layout(set = 0, binding = FFX_FRAMEINTERPOLATION_BIND_UAV_INPAINTING_PYRAMID_MIPMAP_" + n + ", rgba16f) " +
             (i == 5 ? (upper ? "coherent readonly" : "coherent") : "writeonly") + " uniform image2D rw_inpainting_pyramid" + n + ";\n";
    }
    s += "FfxFloat32x4 RWLoadInpaintingPyramid(FFX_PARAMETER_IN FfxInt32x2 iPxPos, FFX_PARAMETER_IN FfxUInt32 index)\n"
         "{\n    return imageLoad(rw_inpainting_pyramid5, iPxPos);\n}\n"
         "void StoreInpaintingPyramid(FFX_PARAMETER_IN FfxInt32x2 iPxPos, FFX_PARAMETER_IN FfxFloat32x4 outValue, "
         "FFX_PARAMETER_IN FfxUInt32 index)\n{\n";
    for (int i = first; i <= last; i++) {
        if (upper && i == 5) continue;
        const std::string n = std::to_string(i);
        s += "    if (index == " + n + ") { imageStore(rw_inpainting_pyramid" + n + ", iPxPos, outValue); }\n";
    }
    s += "}\n#endif";
    return s;
}

// the frame interpolation callbacks header with two declarations changed: the output's format given (AMD's leaves it
// to shaderStorageImageWriteWithoutFormat) and the sampler's binding within a push descriptor set's reach. And the
// inpainting pyramid's levels write-only but mip 5, the one SPD reads back: the loader's switch over all 13 (kept, the
// optimizer being off) made each a read_write texture in Metal, and MoltenVK's pipeline of the game vector field
// pyramid failed (-3) on macOS.
// phase: -1 for Vulkan; for OpenGL the sampler is the linear one the translation looks for (opengl_glsl.cpp, 31), and
// 0 declares the pyramid's levels 0 to 5, 1 its levels 5 to 12 (PyramidGl)
std::string PatchedFiText(int phase) {
    const SourceFile* f = FindSource("frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h");
    if (!f) return std::string();
    std::string s(f->text, f->size);
    const std::pair<const char*, const char*> edits[] = {
        {"FFX_FRAMEINTERPOLATION_BIND_UAV_OUTPUT /* app controlled format */)",
         "FFX_FRAMEINTERPOLATION_BIND_UAV_OUTPUT, rgba8)"},
        {"binding = 1000)", phase < 0 ? "binding = 30)" : "binding = 31)"},
    };
    for (const auto& [from, to] : edits) {
        const size_t at = s.find(from);
        if (at == std::string::npos) {
            LOGE("fsr3 frame generation: the callbacks header has no '%s'", from);
            return std::string();
        }
        s.replace(at, std::strlen(from), to);
    }
    if (phase >= 0) {
        const std::string from = "#if defined(FFX_FRAMEINTERPOLATION_BIND_UAV_INPAINTING_PYRAMID_MIPMAP_0)";
        const std::string to = "#undef STORE\n    }\n#endif";
        const size_t at = s.find(from);
        const size_t tail = at == std::string::npos ? at : s.find(to, at);
        if (tail == std::string::npos) {
            LOGE("fsr3 frame generation: the callbacks header's inpainting pyramid isn't as expected");
            return std::string();
        }
        s.replace(at, tail + to.size() - at, PyramidGl(phase == 1));
        return s;
    }
    // every level's declaration but mip 5's (coherent) uniform image2D
    const std::string decl = "rgba16f)           uniform image2D  rw_inpainting_pyramid";
    const std::string wo = "rgba16f) writeonly uniform image2D  rw_inpainting_pyramid";
    int n = 0;
    for (size_t at = s.find(decl); at != std::string::npos; at = s.find(decl, at + wo.size()), n++)
        s.replace(at, decl.size(), wo);
    const std::string loads = "        LOAD(0);\n        LOAD(1);\n        LOAD(2);\n        LOAD(3);\n        LOAD(4);\n"
                              "        LOAD(5);\n        LOAD(6);\n        LOAD(7);\n        LOAD(8);\n        LOAD(9);\n"
                              "        LOAD(10);\n        LOAD(11);\n        LOAD(12);\n";
    const size_t at = s.find(loads);
    if (n != 12 || at == std::string::npos) {
        LOGE("fsr3 frame generation: the callbacks header's inpainting pyramid isn't as expected (%d levels)", n);
        return std::string();
    }
    s.replace(at, loads.size(), "        LOAD(5);\n");
    return s;
}

const std::string* PatchedFi(int phase = -1) {
    static const std::string text[3] = {PatchedFiText(-1), PatchedFiText(0), PatchedFiText(1)};
    const std::string& t = text[phase + 1];
    return t.empty() ? nullptr : &t;
}

// OpenGL's second dispatch of a pyramid: SPD's last group alone, from its levels 6 and up. The SDK's SpdDownsample ends
// the first part (levels 0 to 5 of its group, the global counter increased, all but the last group leaving) where
// this dispatch starts, the first dispatch having done it
const std::string* PatchedSpdUpper() {
    static const std::string text = [] {
        const std::string* base = PatchedShared("spd/ffx_spd.h");
        if (!base) return std::string();
        std::string s = *base;
        const std::string from = "    SpdDownsampleMips_0_1(x, y, workGroupID, localInvocationIndex, mips, slice);\n";
        const std::string to = "    SpdResetAtomicCounter(slice);\n";
        const size_t at = s.find(from);
        const size_t tail = at == std::string::npos ? at : s.find(to, at);
        if (tail == std::string::npos) {
            LOGE("fsr3 frame generation: SPD's downsample isn't as expected");
            return std::string();
        }
        s.replace(at, tail + to.size() - at, "");
        return s;
    }();
    return text.empty() ? nullptr : &text;
}

// OpenGL ES has no subgroup operations (no KHR_shader_subgroup): the optical flow search's two sums over its 64 threads,
// of a block's SAD and of the smallest SAD, go through shared memory
const std::string* PatchedOpticalFlowSearch() {
    static const std::string text = [] {
        const SourceFile* f = FindSource("opticalflow/ffx_opticalflow_compute_optical_flow_v5.h");
        if (!f) return std::string();
        std::string s(f->text, f->size);
        const size_t from = s.find("#define MaxWaves 2");
        const size_t to = s.find("void LoadSearchBuffer(");
        if (from == std::string::npos || to == std::string::npos) {
            LOGE("fsr3 frame generation: the optical flow search isn't as expected");
            return std::string();
        }
        s.replace(from, to - from,
                  "FFX_GROUPSHARED FfxUInt32 sReduce[64];\n"
                  "FfxUInt32 ReduceSum64(FfxUInt32 v, FfxInt32 iLocalIndex)\n{\n"
                  "    sReduce[iLocalIndex] = v;\n    FFX_GROUP_MEMORY_BARRIER;\n"
                  "    for (FfxInt32 s = 32; s > 0; s >>= 1)\n    {\n"
                  "        if (iLocalIndex < s) sReduce[iLocalIndex] += sReduce[iLocalIndex + s];\n        FFX_GROUP_MEMORY_BARRIER;\n    }\n"
                  "    const FfxUInt32 r = sReduce[0];\n    FFX_GROUP_MEMORY_BARRIER;\n    return r;\n}\n"
                  "FfxUInt32 ReduceMin64(FfxUInt32 v, FfxInt32 iLocalIndex)\n{\n"
                  "    sReduce[iLocalIndex] = v;\n    FFX_GROUP_MEMORY_BARRIER;\n"
                  "    for (FfxInt32 s = 32; s > 0; s >>= 1)\n    {\n"
                  "        if (iLocalIndex < s) sReduce[iLocalIndex] = ffxMin(sReduce[iLocalIndex], sReduce[iLocalIndex + s]);\n        FFX_GROUP_MEMORY_BARRIER;\n    }\n"
                  "    const FfxUInt32 r = sReduce[0];\n    FFX_GROUP_MEMORY_BARRIER;\n    return r;\n}\n\n"
                  "FfxUInt32 BlockSad64(FfxUInt32 blockSadSum, FfxInt32 iLocalIndex, FfxInt32 iLaneToBlockId, FfxInt32 block)\n{\n"
                  "    return ReduceSum64(iLaneToBlockId != block ? 0u : blockSadSum, iLocalIndex);\n}\n\n"
                  "FfxUInt32 SadMapMinReduction256(FfxInt32x2 iSearchId, FfxInt32 iLocalIndex)\n{\n"
                  "    FfxUInt32 min01 = ffxMin(sadMapBuffer[0][iSearchId.y][iSearchId.x], sadMapBuffer[1][iSearchId.y][iSearchId.x]);\n"
                  "    FfxUInt32 min23 = ffxMin(sadMapBuffer[2][iSearchId.y][iSearchId.x], sadMapBuffer[3][iSearchId.y][iSearchId.x]);\n"
                  "    return ReduceMin64(ffxMin(min01, min23), iLocalIndex);\n}\n\n");
        return s;
    }();
    return text.empty() ? nullptr : &text;
}

// #include "..." from the embedded files: beside the includer, then from ffx/ (the SDK's -I)
class Includer : public glslang::TShader::Includer {
public:
    Includer(int phase, bool es) : phase_(phase), es_(es) {}
    IncludeResult* includeSystem(const char* name, const char* from, size_t) override { return Find(name, from); }
    IncludeResult* includeLocal(const char* name, const char* from, size_t) override { return Find(name, from); }
    void releaseInclude(IncludeResult* r) override { delete r; }

private:
    int phase_;  // PatchedFi's
    bool es_;    // no subgroup operations at all (PatchedOpticalFlowSearch)
    IncludeResult* Find(const char* name, const char* from) {
        std::string dir = from ? from : "";
        const size_t slash = dir.rfind('/');
        dir = slash == std::string::npos ? "" : dir.substr(0, slash + 1);
        for (const std::string& path : {dir + name, std::string(name)}) {
            const SourceFile* f = FindSource(path);
            if (!f) continue;
            if (path == "frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h") {
                const std::string* p = PatchedFi(phase_);
                if (!p) return nullptr;
                return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            }
            if (phase_ == 1 && path == "spd/ffx_spd.h") {
                const std::string* p = PatchedSpdUpper();
                if (!p) return nullptr;
                return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            }
            if (es_ && path == "opticalflow/ffx_opticalflow_compute_optical_flow_v5.h") {
                const std::string* p = PatchedOpticalFlowSearch();
                if (!p) return nullptr;
                return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            }
            if (const std::string* p = PatchedShared(path)) return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            return new IncludeResult(f->path, f->text, f->size, nullptr);
        }
        return nullptr;
    }
};

// what a pass binds: its FFX_*_BIND_{SRV,UAV,CB}_<name> defines, 'S', 'U' or 'C' with the name
using Binding = FgBinding;  // buffer: a storage buffer (the counters)

std::vector<Binding> ParseBindings(const SourceFile& f, Module m) {
    const std::string prefix = m == kFi ? "#define FFX_FRAMEINTERPOLATION_BIND_" : "#define FFX_OPTICALFLOW_BIND_";
    std::vector<Binding> out;
    const std::string text(f.text, f.size);
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.compare(0, prefix.size(), prefix) != 0) continue;
        const char* p = line.c_str() + prefix.size();
        char kind = 0;
        if (!std::strncmp(p, "SRV_", 4)) kind = 'S';
        else if (!std::strncmp(p, "UAV_", 4)) kind = 'U';
        else if (!std::strncmp(p, "CB_", 3)) kind = 'C';
        if (!kind) continue;
        p += kind == 'C' ? 3 : 4;
        const char* q = p;
        while (*q && *q != ' ' && *q != '\t') q++;
        Binding b;
        b.kind = kind;
        b.name.assign(p, q);
        b.binding = uint32_t(std::strtoul(q, nullptr, 10));
        b.buffer = kind != 'C' && b.name == "COUNTERS";
        out.push_back(std::move(b));
    }
    return out;
}

// phase: PatchedFi's. OpenGL's has no subgroup operations to count on: SPD's quad exchanges go through shared memory
bool Compile(const SourceFile& f, Module m, int phase, std::vector<uint32_t>& spv, std::string& err, bool es = false) {
    glslang::TShader sh(EShLangCompute);
    std::string own;  // the pass without its subgroup declarations (es: the search's sums are in shared memory)
    if (es && std::strstr(f.path, "optical_flow_advanced_pass_v5")) {
        own.assign(f.text, f.size);
        for (const char* line : {"#define FFX_WAVE 1\n", "#extension GL_KHR_shader_subgroup_basic : require\n"}) {
            const size_t at = own.find(line);
            if (at != std::string::npos) own.erase(at, std::strlen(line));
        }
    }
    const char* text = own.empty() ? f.text : own.c_str();
    const int len = own.empty() ? int(f.size) : int(own.size());
    const char* name = f.path;
    sh.setStringsWithLengthsAndNames(&text, &len, &name, 1);
    const std::string preamble = std::string(kPreamble) + (phase >= 0 ? "#define FFX_SPD_NO_WAVE_OPERATIONS 1\n" : "");
    sh.setPreamble(preamble.c_str());
    (void)m;
    sh.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    const auto msgs = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    Includer inc(phase, es);
    if (!sh.parse(GetDefaultResources(), 450, false, msgs, inc)) {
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
    opt.disableOptimizer = true;
    spv.clear();
    glslang::GlslangToSpv(*prog.getIntermediate(EShLangCompute), spv, &opt);
    if (spv.empty()) err = "no SPIR-V";
    return !spv.empty();
}

}  // namespace

const std::string* PatchedShared(const std::string& path) {
    auto patch = [](const char* file, std::initializer_list<std::pair<const char*, const char*>> edits) {
        const SourceFile* f = FindSource(file);
        if (!f) return std::string();
        std::string s(f->text, f->size);
        for (const auto& [from, to] : edits) {
            const size_t at = s.find(from);
            if (at == std::string::npos) {
                LOGE("fsr3: %s has no '%s'", file, from);
                return std::string();
            }
            s.replace(at, std::strlen(from), to);
        }
        return s;
    };
    static const std::string core =
        patch("ffx_core_glsl.h", {{"#define FFX_GROUP_MEMORY_BARRIER groupMemoryBarrier(); barrier()",
                                   "#define FFX_GROUP_MEMORY_BARRIER memoryBarrierShared(); barrier()"}});
    // the group's mip stores out before its count, and the last group's reads after it: memoryBarrier, the whole device's
    // (groupMemoryBarrier orders only the group's own, and the last group reads what the others stored)
    static const std::string spd =
        patch("spd/ffx_spd.h", {{"    if (localInvocationIndex == 0)\n    {\n        SpdIncreaseAtomicCounter(slice);\n    }\n\n"
                                 "    ffxSpdWorkgroupShuffleBarrier();",
                                 "    memoryBarrier();\n    barrier();\n"
                                 "    if (localInvocationIndex == 0)\n    {\n        SpdIncreaseAtomicCounter(slice);\n    }\n\n"
                                 "    memoryBarrier();\n    barrier();"}});
    const std::string* p = path == "ffx_core_glsl.h" ? &core : path == "spd/ffx_spd.h" ? &spd : nullptr;
    return p && !p->empty() ? p : nullptr;
}



namespace {
const PassInfo& InfoOf(int pass) {
    return kPasses[pass == kFgGamePyramidUpper ? kFgGameVectorFieldPyramid
                   : pass == kFgInpaintingPyramidUpper ? kFgInpaintingPyramid
                                                       : pass];
}
}  // namespace

const char* FgPassName(int pass) {
    if (pass < 0 || pass >= kFgPassCount) return "?";
    return pass == kFgGamePyramidUpper         ? "game_vector_field_pyramid_upper"
           : pass == kFgInpaintingPyramidUpper ? "inpainting_pyramid_upper"
                                               : kPasses[pass].label;
}

const std::vector<FgBinding>& FgBindings(int pass) {
    static const std::array<std::vector<FgBinding>, kFgPassCount> all = [] {
        std::array<std::vector<FgBinding>, kFgPassCount> a;
        for (int p = 0; p < kFgPassCount; p++)
            if (const SourceFile* f = FindSource(InfoOf(p).file)) a[p] = ParseBindings(*f, InfoOf(p).module);
        return a;
    }();
    static const std::vector<FgBinding> none;
    return pass >= 0 && pass < kFgPassCount ? all[pass] : none;
}

bool CompileFgPass(int pass, bool gl, std::vector<uint32_t>& spv, std::string& err, bool es) {
    if (pass < 0 || pass >= kFgPassCount || (!gl && pass >= kFgGamePyramidUpper)) return false;
    const PassInfo& info = InfoOf(pass);
    const SourceFile* f = FindSource(info.file);
    if (!f) {
        err = std::string(info.file) + " isn't in the executable";
        return false;
    }
    return Compile(*f, info.module, !gl ? -1 : pass == kFgGamePyramidUpper || pass == kFgInpaintingPyramidUpper ? 1 : 0, spv, err, es);
}


}  // namespace gpu::fsr3
