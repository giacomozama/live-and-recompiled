// Arm Accuracy Super Resolution run on the renderer's device (gpu/asr.h). What the library's dispatch does on the CPU
// (ffxm_fsr2.cpp: its images, constants, clears and the order of its passes) is redone here in its terms, with its
// names in the comments; the shaders are Arm's GLSL (src/runtime/gpu/ffx/asr) unchanged but for what Patched says.
//
// The passes, in the library's order (the preset by the render scale: Quality, Balanced from 1.6x, Performance from 1.85x): the luminance pyramid (compute), reconstruct and dilate the
// previous depth and motion, depth clip (fragment, into render targets), the lock pass (compute), and the accumulate
// pass (fragment: the upscaled color, its lock status, the luma history and the output at once). The library's own
// sharpening pass is left out: the renderer's RCAS runs after, as it does after FSR 3.1.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <volk.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include <cstdint>

#include "gpu/asr.h"
#include "gpu/asr_maximum_bias.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "core/diag.h"
#include "core/log.h"

namespace gpu::fsr3 {
struct SourceFile {
    const char* path;
    const char* text;
    size_t size;
};
extern const SourceFile kSources[];  // xbe_ffx_sources.cpp, made from src/runtime/gpu/ffx by CMake
extern const size_t kSourceCount;
}  // namespace gpu::fsr3

namespace gpu::asr {

using fsr3::SourceFile;

namespace {

// the library's shader quality modes (Ultra Performance, with resources of its own, is left out): by the render scale,
// as its modes number theirs (Quality 1.5x, Balanced 1.7x, Performance 2x, Ultra Performance 3x, which takes Performance)
enum Preset : int { kQuality = 0, kBalanced = 1, kPerformance = 2 };
int PresetFor(float ratio) { return ratio < 1.6f ? kQuality : ratio < 1.85f ? kBalanced : kPerformance; }
const char* PresetName(int p) { return p == kBalanced ? "Balanced" : p == kPerformance ? "Performance" : "Quality"; }

// the images the library's dispatch names by FFXM_FSR2_RESOURCE_IDENTIFIER_*, the pairs by the frame's parity (Prev:
// what the frame before left, Cur: what this frame writes), and what a pass binds that is the frame's (the inputs)
enum Res : uint8_t {
    kInColor,
    kInDepth,
    kInMotion,
    kInReactive,       // INPUT_REACTIVE_MASK: the picture's (Evaluate::reactive), else the default
    kReconDepth,       // RECONSTRUCTED_PREVIOUS_NEAREST_DEPTH (R32_UINT, atomics)
    kDilatedDepth,     // DILATED_DEPTH
    kDilatedMvCur,     // DILATED_MOTION_VECTORS
    kDilatedMvPrev,    // PREVIOUS_DILATED_MOTION_VECTORS
    kLockInputLuma,    // LOCK_INPUT_LUMA
    kDilatedReactive,  // DILATED_REACTIVE_MASKS
    kPreparedColor,    // PREPARED_INPUT_COLOR
    kNewLocks,         // NEW_LOCKS
    kUpscaledPrev,     // INTERNAL_UPSCALED_COLOR as SRV
    kUpscaledCur,      // as render target
    kLockPrev,         // LOCK_STATUS as SRV
    kLockCur,          // as render target
    kHistoryPrev,      // LUMA_HISTORY as SRV
    kHistoryCur,       // as render target
    kReactivePrev,     // INTERNAL_TEMPORAL_REACTIVE as SRV (Balanced and Performance: the luma history's place)
    kReactiveCur,      // as render target
    kLanczos,          // LANCZOS_LUT
    kMaxBias,          // UPSAMPLE_MAXIMUM_BIAS_LUT
    kDefaultReactive,  // INTERNAL_DEFAULT_REACTIVITY: the transparency mask, and the reactive mask when none is given
    kExposure,         // INTERNAL_DEFAULT_EXPOSURE: none given (0 reads as 1)
    kAutoExposure,     // AUTO_EXPOSURE: tracked for the lock logic whatever the exposure
    kMips,             // SCENE_LUMINANCE, every level
    kMip4,             // SCENE_LUMINANCE_MIPMAP_SHADING_CHANGE (level 4)
    kMip5,             // SCENE_LUMINANCE_MIPMAP_5
    kSpdAtomic,        // SPD_ATOMIC_COUNT
    kOutput,           // UPSCALED_OUTPUT, the caller's
    kCbMain,           // cbFSR2
    kCbSpd,            // cbSPD
};

enum Kind : uint8_t { kSrv, kUav, kCb };

struct Bind {
    uint8_t binding;  // as the pass's FSR2_BIND_* defines number it
    Res res;
    Kind kind;
};

// a pass: its shader, its bindings, and for a fragment pass the render targets it writes (their locations in order)
struct PassDesc {
    const char* name;
    bool compute;
    std::vector<Bind> binds;
    std::vector<Res> targets;
};

enum Pass { kLumaPyramid, kReconstruct, kDepthClip, kLock, kAccumulate, kPassCount };

const PassDesc& Desc(int pass, int preset) {
    static const PassDesc kPasses[kPassCount] = {
        {"compute_luminance_pyramid_pass", true,
         {{0, kInColor, kSrv}, {1, kSpdAtomic, kUav}, {2, kMip4, kUav}, {3, kMip5, kUav}, {4, kAutoExposure, kUav},
          {0, kCbMain, kCb}, {1, kCbSpd, kCb}},
         {}},
        {"reconstruct_previous_depth_pass_fs", false,
         {{0, kInMotion, kSrv}, {1, kInDepth, kSrv}, {2, kInColor, kSrv}, {3, kExposure, kSrv}, {4, kReconDepth, kUav},
          {0, kCbMain, kCb}},
         {kDilatedDepth, kDilatedMvCur, kLockInputLuma}},
        {"depth_clip_pass_fs", false,
         {{0, kReconDepth, kSrv}, {1, kDilatedMvCur, kSrv}, {2, kDilatedDepth, kSrv}, {3, kInReactive, kSrv},
          {4, kDefaultReactive, kSrv}, {5, kDilatedMvPrev, kSrv}, {6, kInMotion, kSrv}, {7, kInColor, kSrv},
          {8, kInDepth, kSrv}, {9, kExposure, kSrv}, {0, kCbMain, kCb}},
         {kDilatedReactive, kPreparedColor}},
        {"lock_pass", true,
         {{0, kLockInputLuma, kSrv}, {1, kNewLocks, kUav}, {2, kReconDepth, kUav}, {0, kCbMain, kCb}},
         {}},
        {"accumulate_pass_fs", false,
         {{0, kExposure, kSrv}, {1, kDilatedReactive, kSrv}, {2, kDilatedMvCur, kSrv}, {3, kUpscaledPrev, kSrv},
          {4, kLockPrev, kSrv}, {5, kPreparedColor, kSrv}, {6, kLanczos, kSrv}, {7, kMaxBias, kSrv},
          {8, kMips, kSrv}, {9, kAutoExposure, kSrv}, {10, kHistoryPrev, kSrv}, {12, kNewLocks, kUav},
          {0, kCbMain, kCb}},
         {kUpscaledCur, kLockCur, kHistoryCur, kOutput}},
    };
    // Balanced and Performance: no luma history, the temporal reactive factor in an image of its own (binding 11)
    static const PassDesc kAccumulateReduced = {
        "accumulate_pass_fs", false,
        {{0, kExposure, kSrv}, {1, kDilatedReactive, kSrv}, {2, kDilatedMvCur, kSrv}, {3, kUpscaledPrev, kSrv},
         {4, kLockPrev, kSrv}, {5, kPreparedColor, kSrv}, {6, kLanczos, kSrv}, {7, kMaxBias, kSrv},
         {8, kMips, kSrv}, {9, kAutoExposure, kSrv}, {11, kReactivePrev, kSrv}, {12, kNewLocks, kUav},
         {0, kCbMain, kCb}},
        {kUpscaledCur, kReactiveCur, kLockCur, kOutput}};
    return pass == kAccumulate && preset != kQuality ? kAccumulateReduced : kPasses[pass];
}

// the descriptor set: the samplers 0 and 1 (the library's), its constant buffers from 2 (SET_0_CB_START) and its images
// from kImageBase (its second set, moved into the first: a pipeline layout has one push descriptor set)
constexpr uint32_t kBindPoint = 0, kBindLinear = 1, kCbBase = 2, kImageBase = 32;

// the permutation the library's backend would pick here: SDR color, motion vectors at the render size and without the
// jitter, depth 0 near, no sharpening (the renderer's RCAS runs after); half: its fp16 arithmetic; preset: its shader
// quality mode's options (Balanced and Performance drop the luma stability pass, take the 5 tap kernel, and keep the
// temporal reactive factor in an image of its own; Performance also keeps the prepared color tonemapped in 8 bits)
std::string Preamble(bool half, int preset) {
    return std::string("#define FFXM_GPU 1\n#define FFXM_GLSL 1\n") + "#define FFXM_HALF " + (half ? "1" : "0") + "\n" +
           "#define FFXM_FSR2_OPTION_HDR_COLOR_INPUT " + (preset == kPerformance ? "1" : "0") + "\n"
           
           "#define FFXM_FSR2_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1\n"
           "#define FFXM_FSR2_OPTION_JITTERED_MOTION_VECTORS 0\n"
           "#define FFXM_FSR2_OPTION_INVERTED_DEPTH 0\n"
           "#define FFXM_FSR2_OPTION_APPLY_SHARPENING 0\n"
           "#define FFXM_FSR2_OPTION_SHADER_OPT_BALANCED " + (preset == kBalanced ? "1" : "0") + "\n" +
           "#define FFXM_FSR2_OPTION_SHADER_OPT_PERFORMANCE " + (preset == kPerformance ? "1" : "0") + "\n" +
           "#define FFXM_FSR2_OPTION_SHADER_OPT_ULTRA_PERFORMANCE 0\n";
}

const SourceFile* FindSource(const std::string& path) {
    for (size_t i = 0; i < fsr3::kSourceCount; i++)
        if (path == fsr3::kSources[i].path) return &fsr3::kSources[i];
    return nullptr;
}

// text with each edit's first argument replaced (all of them) by its second; empty when one isn't there
std::string Edited(const SourceFile& f, std::initializer_list<std::pair<const char*, const char*>> edits) {
    std::string s(f.text, f.size);
    for (const auto& [from, to] : edits) {
        size_t at = s.find(from);
        if (at == std::string::npos) {
            LOGE("asr: %s has no '%s'", f.path, from);
            return {};
        }
        const size_t n = std::strlen(from), m = std::strlen(to);
        for (; at != std::string::npos; at = s.find(from, at + m)) s.replace(at, n, to);
    }
    return s;
}

// textureGather hands back its four texels in the order HLSL's Gather does, (left, lower), (right, lower), (right,
// upper), (left, upper), but Arm's GLSL callbacks name them the other way round (col01 = .w where their HLSL has .x):
// every quad came out mirrored, the upsample's taps and the history's with it, which smeared and shifted the picture
// by a texel or two. The swizzle of each gathered component is turned to the HLSL's
std::string GatherOrder(std::string s) {
    for (const char* name : {"rrrr.", "gggg.", "bbbb."}) {
        const size_t n = std::strlen(name);
        for (size_t at = s.find(name); at != std::string::npos; at = s.find(name, at + n)) {
            char& c = s[at + n];
            c = c == 'x' ? 'w' : c == 'w' ? 'x' : c == 'y' ? 'z' : c == 'z' ? 'y' : c;
        }
    }
    return s;
}

// the files with what they need: the callbacks header's second descriptor set moved into the first (a pipeline layout
// has one push descriptor set) and its gathers in HLSL's order, the accumulate pass's output a whole texel (the
// renderer's passes after read its alpha)
const std::string* Patched(const std::string& path) {
    static const std::string callbacks = [] {
        const SourceFile* f = FindSource("asr/fsr2/ffxm_fsr2_callbacks_glsl.h");
        return f ? GatherOrder(Edited(*f, {{"set = 1, binding = ", "set = 0, binding = 32 + "}})) : std::string();
    }();
    static const std::string accumulate = [] {
        const SourceFile* f = FindSource("asr/passes/ffxm_fsr2_accumulate_pass_fs.glsl");
        return f ? Edited(*f, {{"layout (location = 3) out FfxFloat32x3 rw_upscaled_output;",
                                "layout (location = 3) out FfxFloat32x4 rw_upscaled_output;"},
                               {"rw_upscaled_output = result.fColor;",
                                "rw_upscaled_output = FfxFloat32x4(result.fColor, 1.0f);"}})
                 : std::string();
    }();
    // the similarity an fp32 dot over an fp16 sum: a conversion stock glslang wants spelled out (the library's own
    // compiler doesn't)
    static const std::string depth_clip = [] {
        const SourceFile* f = FindSource("asr/fsr2/ffxm_fsr2_depth_clip.h");
        return f ? Edited(*f, {{"const FFXM_MIN16_F fSimilarity = dot(fReferenceColor, fColorSample) / fMaxLenSq;",
                                "const FFXM_MIN16_F fSimilarity = FFXM_MIN16_F(dot(fReferenceColor, fColorSample) / fMaxLenSq);"}})
                 : std::string();
    }();
    // the temporal reactive factor of Balanced and Performance is in an image of its own, which the fp32 reprojection never
    // reads (it takes the history's alpha, 1 in the color-only format: the factor stuck at full and nothing accumulated), and
    // whose sign, as the history alpha's, tells whether the pixel moved last frame
    static const std::string reproject = [] {
        const SourceFile* f = FindSource("asr/fsr2/ffxm_fsr2_reproject.h");
        return f ? Edited(*f, {{"    fTemporalReactiveFactor = ffxSaturate(abs(fHistory.w));\n    bInMotionLastFrame = (fHistory.w < 0.0f);\n}",
                                "#if FFXM_SHADER_QUALITY_OPT_SEPARATE_TEMPORAL_REACTIVE\n"
                                "    const FfxFloat32 fReactiveSample = SampleTemporalReactive(params.fReprojectedHrUv);\n"
                                "    fTemporalReactiveFactor = ffxSaturate(abs(fReactiveSample));\n"
                                "    bInMotionLastFrame = (fReactiveSample < 0.0f);\n"
                                "#else\n"
                                "    fTemporalReactiveFactor = ffxSaturate(abs(fHistory.w));\n"
                                "    bInMotionLastFrame = (fHistory.w < 0.0f);\n"
                                "#endif\n}"},
                               {"    fTemporalReactiveFactor = FfxFloat16(ffxSaturate(abs(fHistory.w)));\n#endif\n    bInMotionLastFrame = (fHistory.w < 0.0f);",
                                "    fTemporalReactiveFactor = FfxFloat16(ffxSaturate(abs(fHistory.w)));\n#endif\n"
                                "#if FFXM_SHADER_QUALITY_OPT_SEPARATE_TEMPORAL_REACTIVE && !FFXM_FSR2_OPTION_SHADER_OPT_ULTRA_PERFORMANCE\n"
                                "    bInMotionLastFrame = (SampleTemporalReactive(params.fReprojectedHrUv) < 0.0f);\n"
                                "#else\n    bInMotionLastFrame = (fHistory.w < 0.0f);\n#endif"}})
                 : std::string();
    }();
    const std::string* p = path == "asr/fsr2/ffxm_fsr2_reproject.h"             ? &reproject
                           : path == "asr/fsr2/ffxm_fsr2_depth_clip.h"            ? &depth_clip
                           : path == "asr/fsr2/ffxm_fsr2_callbacks_glsl.h"         ? &callbacks
                           : path == "asr/passes/ffxm_fsr2_accumulate_pass_fs.glsl" ? &accumulate
                                                                                    : nullptr;
    return p && !p->empty() ? p : nullptr;
}

// #include "..." from the embedded files: beside the includer, then from asr/ (the library's -I)
class Includer : public glslang::TShader::Includer {
public:
    IncludeResult* includeSystem(const char* name, const char* from, size_t) override { return Find(name, from); }
    IncludeResult* includeLocal(const char* name, const char* from, size_t) override { return Find(name, from); }
    void releaseInclude(IncludeResult* r) override { delete r; }

private:
    IncludeResult* Find(const char* name, const char* from) {
        std::string n = name;
        while (n.compare(0, 2, "./") == 0) n.erase(0, 2);
        std::string dir = from ? from : "";
        const size_t slash = dir.rfind('/');
        dir = slash == std::string::npos ? "" : dir.substr(0, slash + 1);
        for (const std::string& path : {dir + n, "asr/" + n}) {
            const SourceFile* f = FindSource(path);
            if (!f) continue;
            if (const std::string* p = Patched(path)) return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            return new IncludeResult(f->path, f->text, f->size, nullptr);
        }
        return nullptr;
    }
};

bool Compile(const std::string& path, EShLanguage stage, bool half, int preset, std::vector<uint32_t>& spv, std::string& err) {
    const SourceFile* f = FindSource(path);
    if (!f) {
        err = path + " isn't in the executable";
        return false;
    }
    const std::string* patched = Patched(path);
    const char* text = patched ? patched->c_str() : f->text;
    const int len = patched ? int(patched->size()) : int(f->size);
    const char* name = f->path;
    glslang::TShader sh(stage);
    sh.setStringsWithLengthsAndNames(&text, &len, &name, 1);
    const std::string preamble = Preamble(half, preset);
    sh.setPreamble(preamble.c_str());
    sh.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    const auto msgs = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    Includer inc;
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
    glslang::GlslangToSpv(*prog.getIntermediate(stage), spv, &opt);
    if (spv.empty()) err = "no SPIR-V";
    return !spv.empty();
}

// an image: where it is as the passes leave it (the layout they need it in next is moved to)
struct Tex {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VkImageView view = VK_NULL_HANDLE;  // every level
    VkImageView mip4 = VK_NULL_HANDLE, mip5 = VK_NULL_HANDLE;  // the pyramid's stored levels
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, levels = 1;
    bool storage = false;  // kept in GENERAL: read and written as storage, atomics and all
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

constexpr VkFormat kFmtDepthLike = VK_FORMAT_R32_SFLOAT;
constexpr VkFormat kFmtMv = VK_FORMAT_R16G16_SFLOAT;
constexpr VkFormat kFmtColor = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat kFmtLock = VK_FORMAT_R16G16_SFLOAT;
constexpr VkFormat kFmtHistory = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kFmtOut = VK_FORMAT_R8G8B8A8_UNORM;

// cbFSR2 (Fsr2Constants), std140 as the C struct packs
struct Constants {
    int32_t render_size[2];
    int32_t max_render_size[2];
    int32_t display_size[2];
    int32_t input_color_dimensions[2];
    int32_t luma_mip_dimensions[2];
    int32_t luma_mip_level;
    int32_t frame_index;
    float device_to_view_depth[4];
    float jitter[2];
    float motion_vector_scale[2];
    float downscale_factor[2];
    float motion_vector_jitter_cancellation[2];
    float pre_exposure;
    float previous_pre_exposure;
    float tan_half_fov;
    float jitter_sequence_length;
    float delta_time;
    float dynamic_res_change_factor;
    float view_space_to_meters;
};
static_assert(sizeof(Constants) == 124);

// cbSPD (Fsr2SpdConstants)
struct SpdConstants {
    uint32_t mips;
    uint32_t num_work_groups;
    uint32_t work_group_offset[2];
    uint32_t render_size[2];
};

constexpr uint32_t kRingSlots = 512;  // constant buffer slots, two a picture: far more than are ever in flight
constexpr uint32_t kShadingChangeLevel = 4;  // FFXM_FSR2_SHADING_CHANGE_MIP_LEVEL

float Lanczos2(float x) {
    constexpr float kPi = 3.14159265358979f;
    if (std::fabs(x) < 1e-6f) return 1.0f;
    return (std::sin(kPi * x) / (kPi * x)) * (std::sin(0.5f * kPi * x) / (0.5f * kPi * x));
}

}  // namespace

struct Upscaler::State {
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VmaAllocator vma = nullptr;
    // the passes', made once and kept across sizes
    VkSampler point = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
    std::array<VkDescriptorSetLayout, kPassCount> set_layouts{};
    std::array<VkPipelineLayout, kPassCount> layouts{};
    std::array<VkPipeline, kPassCount> pipes{};
    bool compiled = false, failed = false;
    bool half = false;  // the shaders' fp16 arithmetic (the device has it on): dropped if they won't build
    int preset = kQuality;
    bool reduced_ok = false;  // the GPU can draw into the formats Balanced and Performance keep their history in
    // constant buffers: a host-visible ring of slots
    VkBuffer ring = VK_NULL_HANDLE;
    VmaAllocation ring_alloc = nullptr;
    uint8_t* ring_map = nullptr;
    VkDeviceSize slot_bytes = 256;
    uint32_t ring_next = 0;
    // the sizes' images
    std::array<Tex, 2> upscaled, lock, history, reactive, dilated_mv;
    Tex recon_depth, dilated_depth, lock_input_luma, dilated_reactive, prepared, new_locks, mips, spd_atomic,
        auto_exposure, lanczos, max_bias, default_reactive, exposure;
    VkBuffer lut_upload = VK_NULL_HANDLE;
    VmaAllocation lut_upload_alloc = nullptr;
    uint32_t w = 0, h = 0, out_w = 0, out_h = 0;
    // XBE_BENCH: the GPU's time in each pass, from timestamps around them (a ring of pools read a few pictures later, the
    // ones not done yet skipped), logged once a second
    static constexpr int kPools = 4;
    std::array<VkQueryPool, kPools> pools{};
    std::array<bool, kPools> pool_busy{};
    uint32_t pool_at = 0;
    VkQueryPool stamps = VK_NULL_HANDLE;  // the pool this picture writes, none when it isn't timed
    double period_ns = 0;                 // 0: not set up (or the queue has no timestamps)
    std::array<double, kPassCount> pass_ms{};
    uint32_t timed = 0;
    std::chrono::steady_clock::time_point timed_since = std::chrono::steady_clock::now();

    void StampsBegin(VkCommandBuffer cmd) {
        stamps = VK_NULL_HANDLE;
        static const bool bench = diag::Bench();
        if (!bench || !vkResetQueryPool) return;
        if (!pools[0] && period_ns == 0) {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(gpu, &props);
            period_ns = props.limits.timestampComputeAndGraphics ? double(props.limits.timestampPeriod) : -1.0;
            if (period_ns > 0) {
                VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qci.queryCount = kPassCount + 1;
                for (VkQueryPool& q : pools)
                    if (vkCreateQueryPool(dev, &qci, nullptr, &q) != VK_SUCCESS) q = VK_NULL_HANDLE;
            }
        }
        if (period_ns <= 0) return;
        VkQueryPool q = pools[pool_at % kPools];
        if (!q) return;
        if (pool_busy[pool_at % kPools]) {
            uint64_t t[kPassCount + 1];
            if (vkGetQueryPoolResults(dev, q, 0, kPassCount + 1, sizeof t, t, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) !=
                VK_SUCCESS)
                return;  // still in flight: this picture isn't timed
            for (int i = 0; i < kPassCount; i++) pass_ms[i] += double(t[i + 1] - t[i]) * period_ns / 1e6;
            timed++;
        }
        pool_busy[pool_at % kPools] = false;
        vkResetQueryPool(dev, q, 0, kPassCount + 1);
        stamps = q;
        pool_busy[pool_at % kPools] = true;
        pool_at++;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, q, 0);
        const auto now = std::chrono::steady_clock::now();
        if (now - timed_since >= std::chrono::seconds(1) && timed) {
            static const char* const kNames[kPassCount] = {"pyramid", "reconstruct", "depth clip", "lock", "accumulate"};
            std::string line;
            double total = 0;
            for (int i = 0; i < kPassCount; i++) {
                char part[64];
                std::snprintf(part, sizeof part, "%s%s %.2f", i ? ", " : "", kNames[i], pass_ms[i] / timed);
                line += part;
                total += pass_ms[i] / timed;
            }
            LOGR("asr: %s gpu %.2f ms a picture (%s)", PresetName(preset), total, line.c_str());
            pass_ms = {};
            timed = 0;
            timed_since = now;
        }
    }
    void StampEnd(VkCommandBuffer cmd, int pass) {
        if (stamps) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, stamps, uint32_t(pass) + 1);
    }

    // the dispatch's own (FfxmFsr2Context_Private's)
    Constants c{};
    bool first = true;
    uint32_t frame_index = 0;  // resourceFrameIndex

    std::vector<Tex*> AllTex() {
        std::vector<Tex*> all{&recon_depth, &dilated_depth,  &lock_input_luma, &dilated_reactive, &prepared,
                              &new_locks,   &mips,           &spd_atomic,      &auto_exposure,    &lanczos,
                              &max_bias,    &default_reactive, &exposure};
        for (auto* pair : {&upscaled, &lock, &history, &reactive, &dilated_mv})
            for (Tex& t : *pair) all.push_back(&t);
        // the ones this preset made
        all.erase(std::remove_if(all.begin(), all.end(), [](const Tex* t) { return !t->image; }), all.end());
        return all;
    }

    // an image; target: drawn into by a pass, storage: read and written as storage (and kept in GENERAL)
    bool MakeTex(Tex& t, VkFormat format, uint32_t tw, uint32_t th, bool target, bool storage, uint32_t levels = 1) {
        t.format = format;
        t.w = std::max(tw, 1u);
        t.h = std::max(th, 1u);
        t.levels = levels;
        t.storage = storage;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {t.w, t.h, 1};
        ici.mipLevels = levels;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(vma, &ici, &aci, &t.image, &t.alloc, nullptr) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = t.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
        if (vkCreateImageView(dev, &vci, nullptr, &t.view) != VK_SUCCESS) return false;
        if (levels > 1) {
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, std::min(kShadingChangeLevel, levels - 1), 1, 0, 1};
            if (vkCreateImageView(dev, &vci, nullptr, &t.mip4) != VK_SUCCESS) return false;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, std::min(kShadingChangeLevel + 1, levels - 1), 1, 0, 1};
            if (vkCreateImageView(dev, &vci, nullptr, &t.mip5) != VK_SUCCESS) return false;
        }
        return true;
    }

    void FreeTex(Tex& t) {
        for (VkImageView v : {t.mip4, t.mip5, t.view})
            if (v) vkDestroyImageView(dev, v, nullptr);
        if (t.alloc) vmaDestroyImage(vma, t.image, t.alloc);
        t = {};
    }

    // the layout a pass wants an image in: GENERAL for what is storage, the render target's, or read only
    static VkImageLayout WantedLayout(const Tex& t, bool target) {
        return t.storage ? VK_IMAGE_LAYOUT_GENERAL
               : target  ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    // what the passes before wrote made visible to the next, the images it uses in the layouts it wants them in
    void Transit(VkCommandBuffer cmd, const std::vector<std::pair<Tex*, bool>>& uses) {
        constexpr VkPipelineStageFlags kStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        std::vector<VkImageMemoryBarrier> barriers;
        for (const auto& [t, target] : uses) {
            const VkImageLayout want = WantedLayout(*t, target);
            if (t->layout == want) continue;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            b.oldLayout = t->layout;
            b.newLayout = want;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = t->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1};
            barriers.push_back(b);
            t->layout = want;
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, kStages, kStages, 0, 1, &mb, 0, nullptr, uint32_t(barriers.size()), barriers.data());
    }

    // the pipelines made at the precision the device takes, else (the shaders didn't build) in full
    bool MakePipelines() {
        if (compiled) return true;
        if (failed) return false;
        if (TryPipelines()) return true;
        if (half) {
            LOGW("asr: the fp16 shaders didn't build, trying fp32");
            DropPipelines();
            half = false;
            failed = false;
            return TryPipelines();
        }
        return false;
    }

    void DropPipelines() {
        for (VkPipeline& p : pipes)
            if (p) vkDestroyPipeline(dev, p, nullptr), p = VK_NULL_HANDLE;
        for (VkPipelineLayout& l : layouts)
            if (l) vkDestroyPipelineLayout(dev, l, nullptr), l = VK_NULL_HANDLE;
        for (VkDescriptorSetLayout& l : set_layouts)
            if (l) vkDestroyDescriptorSetLayout(dev, l, nullptr), l = VK_NULL_HANDLE;
        for (VkSampler* sp : {&point, &linear})
            if (*sp) vkDestroySampler(dev, *sp, nullptr), *sp = VK_NULL_HANDLE;
        if (ring_alloc) vmaDestroyBuffer(vma, ring, ring_alloc);
        ring = VK_NULL_HANDLE;
        ring_alloc = nullptr;
    }

    // the shader quality mode to build for (Quality where the GPU can't draw into the others' formats); the pipelines made
    // again for it when it changes (the device idle)
    void SetPreset(int p) {
        if (p != kQuality && !reduced_ok) p = kQuality;
        if (p == preset) return;
        DropPipelines();
        compiled = false;
        failed = false;
        preset = p;
    }

    bool TryPipelines() {
        failed = true;  // until it has them all
        const auto t0 = std::chrono::steady_clock::now();
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        if (vkCreateSampler(dev, &sci, nullptr, &point) != VK_SUCCESS) return false;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        if (vkCreateSampler(dev, &sci, nullptr, &linear) != VK_SUCCESS) return false;
        // the full screen triangle
        std::vector<uint32_t> vs_spv;
        std::string err;
        if (!Compile("asr/passes/ffxm_fsr2_vs.glsl", EShLangVertex, half, preset, vs_spv, err)) {
            LOGE("asr: vertex shader: %s", err.c_str());
            return false;
        }
        VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mci.codeSize = vs_spv.size() * 4;
        mci.pCode = vs_spv.data();
        VkShaderModule vs = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev, &mci, nullptr, &vs) != VK_SUCCESS) return false;
        bool ok = true;
        for (int p = 0; ok && p < kPassCount; p++) {
            const PassDesc& d = Desc(p, preset);
            std::vector<uint32_t> spv;
            if (!Compile(std::string("asr/passes/ffxm_fsr2_") + d.name + ".glsl", d.compute ? EShLangCompute : EShLangFragment,
                         half, preset, spv, err)) {
                LOGE("asr: %s: %s", d.name, err.c_str());
                ok = false;
                break;
            }
            const VkShaderStageFlags stage = d.compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
            std::vector<VkDescriptorSetLayoutBinding> b;
            for (const Bind& bind : d.binds) {
                const VkDescriptorType type = bind.kind == kSrv   ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                              : bind.kind == kUav ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                                  : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                b.push_back({(bind.kind == kCb ? kCbBase : kImageBase) + bind.binding, type, 1, stage, nullptr});
            }
            b.push_back({kBindPoint, VK_DESCRIPTOR_TYPE_SAMPLER, 1, stage, nullptr});
            b.push_back({kBindLinear, VK_DESCRIPTOR_TYPE_SAMPLER, 1, stage, nullptr});
            VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            dci.bindingCount = uint32_t(b.size());
            dci.pBindings = b.data();
            VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            lci.setLayoutCount = 1;
            lci.pSetLayouts = &set_layouts[p];
            if (vkCreateDescriptorSetLayout(dev, &dci, nullptr, &set_layouts[p]) != VK_SUCCESS ||
                vkCreatePipelineLayout(dev, &lci, nullptr, &layouts[p]) != VK_SUCCESS) {
                ok = false;
                break;
            }
            mci.codeSize = spv.size() * 4;
            mci.pCode = spv.data();
            VkShaderModule mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &mci, nullptr, &mod) != VK_SUCCESS) {
                ok = false;
                break;
            }
            VkResult r;
            if (d.compute) {
                VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                cpi.stage.module = mod;
                cpi.stage.pName = "main";
                cpi.layout = layouts[p];
                r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipes[p]);
            } else {
                VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                          {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
                stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
                stages[0].module = vs;
                stages[0].pName = "main";
                stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                stages[1].module = mod;
                stages[1].pName = "main";
                VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
                VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
                vp.viewportCount = vp.scissorCount = 1;
                VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
                std::array<VkPipelineColorBlendAttachmentState, 4> blend_att{};
                std::array<VkFormat, 4> formats{};
                for (size_t i = 0; i < d.targets.size(); i++) {
                    blend_att[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                  VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                    formats[i] = TargetFormat(d.targets[i]);
                }
                VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
                cb.attachmentCount = uint32_t(d.targets.size());
                cb.pAttachments = blend_att.data();
                const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dys{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
                dys.dynamicStateCount = 2;
                dys.pDynamicStates = dyn;
                VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
                ri.colorAttachmentCount = uint32_t(d.targets.size());
                ri.pColorAttachmentFormats = formats.data();
                VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
                gpi.stageCount = 2;
                gpi.pStages = stages;
                gpi.pVertexInputState = &vi;
                gpi.pInputAssemblyState = &ia;
                gpi.pViewportState = &vp;
                gpi.pRasterizationState = &rs;
                gpi.pMultisampleState = &ms;
                gpi.pDepthStencilState = &ds;
                gpi.pColorBlendState = &cb;
                gpi.pDynamicState = &dys;
                gpi.layout = layouts[p];
                r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipes[p]);
            }
            vkDestroyShaderModule(dev, mod, nullptr);
            if (r != VK_SUCCESS) {
                LOGE("asr: %s: pipeline not made (%d)", d.name, int(r));
                ok = false;
            }
        }
        vkDestroyShaderModule(dev, vs, nullptr);
        if (!ok) return false;
        // the constant buffers' ring
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpu, &props);
        slot_bytes = std::max<VkDeviceSize>(256, props.limits.minUniformBufferOffsetAlignment);
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = slot_bytes * kRingSlots;
        bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(vma, &bci, &aci, &ring, &ring_alloc, &info) != VK_SUCCESS) return false;
        ring_map = static_cast<uint8_t*>(info.pMappedData);
        failed = false;
        compiled = true;
        LOGI("asr: %s shaders compiled in %.0f ms (%s)", PresetName(preset),
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
             half ? "fp16" : "fp32");
        return true;
    }

    // the format a pass's render target is made in
    VkFormat UpscaledFormat() const { return preset == kQuality ? kFmtColor : VK_FORMAT_B10G11R11_UFLOAT_PACK32; }
    VkFormat PreparedFormat() const { return preset == kPerformance ? VK_FORMAT_R8G8B8A8_UNORM : kFmtColor; }
    VkFormat TargetFormat(Res r) const {
        switch (r) {
            case kDilatedDepth: return kFmtDepthLike;
            case kDilatedMvCur: return kFmtMv;
            case kLockInputLuma: return VK_FORMAT_R16_SFLOAT;
            case kDilatedReactive: return VK_FORMAT_R8G8_UNORM;
            case kPreparedColor: return PreparedFormat();
            case kUpscaledCur: return UpscaledFormat();
            case kReactiveCur: return VK_FORMAT_R8_SNORM;
            case kLockCur: return kFmtLock;
            case kHistoryCur: return kFmtHistory;
            default: return kFmtOut;  // kOutput
        }
    }

    // the two samplers' writes after a pass's n others (infos beside them)
    uint32_t AddSamplers(VkWriteDescriptorSet* writes, VkDescriptorImageInfo* infos, uint32_t n) {
        const VkSampler samplers[2] = {point, linear};
        for (int i = 0; i < 2; i++) {
            infos[n] = {samplers[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            writes[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[n].dstBinding = i ? kBindLinear : kBindPoint;
            writes[n].descriptorCount = 1;
            writes[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            writes[n].pImageInfo = &infos[n];
            n++;
        }
        return n;
    }

    // a slot of the ring with these bytes in it
    VkDescriptorBufferInfo Stage(const void* data, size_t bytes) {
        const VkDeviceSize at = slot_bytes * ring_next;
        ring_next = (ring_next + 1) % kRingSlots;
        std::memcpy(ring_map + at, data, bytes);
        vmaFlushAllocation(vma, ring_alloc, at, slot_bytes);
        return {ring, at, VkDeviceSize(bytes)};
    }

    void Release() {
        for (Tex* t : AllTex()) FreeTex(*t);
        if (lut_upload_alloc) vmaDestroyBuffer(vma, lut_upload, lut_upload_alloc);
        lut_upload = VK_NULL_HANDLE;
        lut_upload_alloc = nullptr;
        w = h = out_w = out_h = 0;
    }

    ~State() {
        Release();
        for (VkQueryPool q : pools)
            if (q) vkDestroyQueryPool(dev, q, nullptr);
        for (VkPipeline p : pipes)
            if (p) vkDestroyPipeline(dev, p, nullptr);
        for (VkPipelineLayout l : layouts)
            if (l) vkDestroyPipelineLayout(dev, l, nullptr);
        for (VkDescriptorSetLayout l : set_layouts)
            if (l) vkDestroyDescriptorSetLayout(dev, l, nullptr);
        for (VkSampler s : {point, linear})
            if (s) vkDestroySampler(dev, s, nullptr);
        if (ring_alloc) vmaDestroyBuffer(vma, ring, ring_alloc);
    }
};

std::unique_ptr<Upscaler> Upscaler::Make(VkPhysicalDevice gpu, VkDevice dev, VmaAllocator_T* vma, bool half) {
    if (!vkCmdPushDescriptorSetKHR) {
        LOGW("asr: the device has no push descriptors");
        return nullptr;
    }
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(gpu, &features);
    if (!features.fragmentStoresAndAtomics || !features.shaderStorageImageExtendedFormats) {
        LOGW("asr: the GPU's fragment shaders can't store to images");
        return nullptr;
    }
    // what each image is used as
    struct Need {
        VkFormat format;
        VkFormatFeatureFlags features;
    };
    constexpr VkFormatFeatureFlags kSampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    constexpr VkFormatFeatureFlags kTarget = kSampled | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    constexpr VkFormatFeatureFlags kStore = kSampled | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    const Need needs[] = {{VK_FORMAT_R32_SFLOAT, kTarget},        {VK_FORMAT_R16G16_SFLOAT, kTarget},
                          {VK_FORMAT_R16_SFLOAT, kTarget | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT},
                          {VK_FORMAT_R8G8_UNORM, kTarget},        {VK_FORMAT_R16G16B16A16_SFLOAT, kTarget},
                          {VK_FORMAT_R8G8B8A8_UNORM, kTarget},    {VK_FORMAT_R8_UNORM, kStore},
                          {VK_FORMAT_R32G32B32A32_SFLOAT, kStore},
                          {VK_FORMAT_R32_UINT, kStore | VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT},
                          {VK_FORMAT_R16_SNORM, kSampled},        {VK_FORMAT_R32G32_SFLOAT, kSampled}};
    for (const Need& n : needs) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(gpu, n.format, &fp);
        if ((fp.optimalTilingFeatures & n.features) != n.features) {
            LOGW("asr: the GPU can't use format %d as it needs", int(n.format));
            return nullptr;
        }
    }
    auto s = std::make_unique<State>();
    // what Balanced and Performance draw into besides (R8_SNORM isn't one every GPU can)
    s->reduced_ok = true;
    for (VkFormat f : {VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R8_SNORM}) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
        constexpr VkFormatFeatureFlags kNeed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                               VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        if ((fp.optimalTilingFeatures & kNeed) != kNeed) s->reduced_ok = false;
    }
    s->gpu = gpu;
    s->dev = dev;
    s->vma = vma;
    s->half = half;
    return std::unique_ptr<Upscaler>(new Upscaler(std::move(s)));
}

Upscaler::Upscaler(std::unique_ptr<State> s) : s_(std::move(s)) {}
Upscaler::~Upscaler() = default;

void Upscaler::Release() { s_->Release(); }
void Upscaler::Want(float ratio) { s_->SetPreset(PresetFor(ratio)); }
bool Upscaler::Prepare() { return s_->MakePipelines(); }

// fsr2Create: its images (FfxmInternalResourceDescription's, by the preset), and their first contents
bool Upscaler::Create(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h) {
    State& s = *s_;
    s.SetPreset(PresetFor(float(out_w) / float(std::max(w, 1u))));
    if (!s.MakePipelines()) return false;
    s.Release();
    const uint32_t w2 = std::max(w / 2, 1u), h2 = std::max(h / 2, 1u);
    const uint32_t levels = std::min(kShadingChangeLevel + 2, uint32_t(std::floor(std::log2(float(std::max(w2, h2))))) + 1);
    bool ok = true;
    for (int i = 0; i < 2; i++) {
        ok = ok && s.MakeTex(s.upscaled[i], s.UpscaledFormat(), out_w, out_h, true, false) &&
             s.MakeTex(s.lock[i], kFmtLock, out_w, out_h, true, false) &&
             s.MakeTex(s.dilated_mv[i], kFmtMv, w, h, true, false);
        // the luma history of Quality, or the reactive factor Balanced and Performance keep apart
        ok = ok && (s.preset == kQuality ? s.MakeTex(s.history[i], kFmtHistory, out_w, out_h, true, false)
                                         : s.MakeTex(s.reactive[i], VK_FORMAT_R8_SNORM, out_w, out_h, true, false));
    }
    ok = ok && s.MakeTex(s.prepared, s.PreparedFormat(), w, h, true, false) &&
         s.MakeTex(s.recon_depth, VK_FORMAT_R32_UINT, w, h, false, true) &&
         s.MakeTex(s.dilated_depth, kFmtDepthLike, w, h, true, false) &&
         s.MakeTex(s.lock_input_luma, VK_FORMAT_R16_SFLOAT, w, h, true, false) &&
         s.MakeTex(s.dilated_reactive, VK_FORMAT_R8G8_UNORM, w, h, true, false) &&
         s.MakeTex(s.new_locks, VK_FORMAT_R8_UNORM, out_w, out_h, false, true) &&
         s.MakeTex(s.mips, VK_FORMAT_R16_SFLOAT, w2, h2, false, true, levels) &&
         s.MakeTex(s.spd_atomic, VK_FORMAT_R32_UINT, 1, 1, false, true) &&
         s.MakeTex(s.auto_exposure, VK_FORMAT_R32G32B32A32_SFLOAT, 1, 1, false, true) &&
         s.MakeTex(s.lanczos, VK_FORMAT_R16_SNORM, 128, 1, false, false) &&
         s.MakeTex(s.max_bias, VK_FORMAT_R16_SNORM, FFXM_FSR2_MAXIMUM_BIAS_TEXTURE_WIDTH,
                   FFXM_FSR2_MAXIMUM_BIAS_TEXTURE_HEIGHT, false, false) &&
         s.MakeTex(s.default_reactive, VK_FORMAT_R8_UNORM, 1, 1, false, false) &&
         s.MakeTex(s.exposure, VK_FORMAT_R32G32_SFLOAT, 1, 1, false, false);
    // the Lanczos table's 128 weights and the maximum bias table, through a buffer
    constexpr uint32_t kBiasTexels = FFXM_FSR2_MAXIMUM_BIAS_TEXTURE_WIDTH * FFXM_FSR2_MAXIMUM_BIAS_TEXTURE_HEIGHT;
    std::array<int16_t, 128 + kBiasTexels> lut{};
    for (uint32_t i = 0; i < 128; i++)
        lut[i] = int16_t(std::lround(Lanczos2(2.0f * float(i) / 127.0f) * 32767.0f));
    for (uint32_t i = 0; i < kBiasTexels; i++)
        lut[128 + i] = int16_t(std::lround(ffxmFsr2MaximumBias[i] / 2.0f * 32767.0f));
    if (ok) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sizeof lut;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        ok = vmaCreateBuffer(s.vma, &bci, &aci, &s.lut_upload, &s.lut_upload_alloc, &info) == VK_SUCCESS;
        if (ok) {
            std::memcpy(info.pMappedData, lut.data(), sizeof lut);
            vmaFlushAllocation(s.vma, s.lut_upload_alloc, 0, VK_WHOLE_SIZE);
        }
    }
    if (!ok) {
        LOGE("asr: its images couldn't be made for %ux%u to %ux%u", w, h, out_w, out_h);
        s.Release();
        return false;
    }
    s.w = w;
    s.h = h;
    s.out_w = out_w;
    s.out_h = out_h;
    // every image GENERAL to begin with, then each moved to where its first pass wants it
    std::vector<VkImageMemoryBarrier> to_general;
    for (Tex* t : s.AllTex()) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t->image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1};
        to_general.push_back(b);
        t->layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, uint32_t(to_general.size()), to_general.data());
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {128, 1, 1};
    vkCmdCopyBufferToImage(cmd, s.lut_upload, s.lanczos.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    copy.bufferOffset = 128 * sizeof(int16_t);
    copy.imageExtent = {uint32_t(FFXM_FSR2_MAXIMUM_BIAS_TEXTURE_WIDTH), uint32_t(FFXM_FSR2_MAXIMUM_BIAS_TEXTURE_HEIGHT), 1};
    vkCmdCopyBufferToImage(cmd, s.lut_upload, s.max_bias.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    const VkClearColorValue zero{};
    for (Tex* t : s.AllTex()) {
        if (t == &s.lanczos || t == &s.max_bias) continue;
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1};
        vkCmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    }
    // the reconstructed depth starts at the far plane (the lock pass puts it back after each picture)
    VkClearColorValue far_depth{};
    far_depth.uint32[0] = 0x3F800000u;
    const VkImageSubresourceRange one{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, s.recon_depth.image, VK_IMAGE_LAYOUT_GENERAL, &far_depth, 1, &one);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    // defaults (fsr2Create)
    s.c = {};
    s.c.display_size[0] = int32_t(out_w);
    s.c.display_size[1] = int32_t(out_h);
    s.first = true;
    s.frame_index = 0;
    LOGR("asr: upscaling %ux%u to %ux%u", w, h, out_w, out_h);
    return true;
}

// fsr2Dispatch
bool Upscaler::Run(VkCommandBuffer cmd, const fsr3::Evaluate& e) {
    State& s = *s_;
    if (!s.compiled || !s.w || e.color.width != s.w || e.color.height != s.h || e.output.width != s.out_w ||
        e.output.height != s.out_h)
        return false;
    const bool odd = s.frame_index & 1;
    // the frame's pairs: lock status, upscaled color and luma history are read from the image the frame before wrote
    // (index odd) and drawn into the other; the dilated motion vectors the other way round
    Tex& upscaled_prev = s.upscaled[odd], &upscaled_cur = s.upscaled[!odd];
    Tex& lock_prev = s.lock[odd], &lock_cur = s.lock[!odd];
    Tex& history_prev = s.history[odd], &history_cur = s.history[!odd];
    Tex& reactive_prev = s.reactive[odd], &reactive_cur = s.reactive[!odd];
    Tex& mv_cur = s.dilated_mv[odd], &mv_prev = s.dilated_mv[!odd];
    const bool reset = e.reset || s.first;

    // what wrote the inputs and read this upscaler's images last, done before the clears and passes
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    s.first = false;

    // constants
    Constants& c = s.c;
    const float rw = float(e.color.width), rh = float(e.color.height);
    c.render_size[0] = int32_t(e.color.width);
    c.render_size[1] = int32_t(e.color.height);
    c.max_render_size[0] = int32_t(s.w);
    c.max_render_size[1] = int32_t(s.h);
    c.display_size[0] = int32_t(e.output.width);
    c.display_size[1] = int32_t(e.output.height);
    c.input_color_dimensions[0] = int32_t(e.color.width);
    c.input_color_dimensions[1] = int32_t(e.color.height);
    c.jitter[0] = e.jitter[0];
    c.jitter[1] = e.jitter[1];
    std::copy_n(e.depth_to_view, 4, c.device_to_view_depth);
    c.tan_half_fov = e.depth_to_view[2];  // the horizontal's: ndc x 1 across the distance
    c.view_space_to_meters = e.meters_per_unit > 0 ? e.meters_per_unit : 1.0f;
    c.downscale_factor[0] = rw / float(e.output.width);
    c.downscale_factor[1] = rh / float(e.output.height);
    c.previous_pre_exposure = c.pre_exposure;
    c.pre_exposure = 1.0f;
    c.motion_vector_scale[0] = e.motion_scale[0] / rw;
    c.motion_vector_scale[1] = e.motion_scale[1] / rh;
    c.motion_vector_jitter_cancellation[0] = c.motion_vector_jitter_cancellation[1] = 0;
    // ffxmFsr2GetJitterPhaseCount, stepped toward
    const float ratio = float(e.output.width) / rw;
    const int32_t phases = int32_t(8.0f * ratio * ratio);
    if (reset || c.jitter_sequence_length == 0) c.jitter_sequence_length = float(phases);
    else if (phases > int32_t(c.jitter_sequence_length)) c.jitter_sequence_length += 1;
    else if (phases < int32_t(c.jitter_sequence_length)) c.jitter_sequence_length -= 1;
    c.delta_time = std::clamp(e.frame_ms / 1000.0f, 0.0f, 1.0f);
    c.frame_index = reset ? 0 : c.frame_index + 1;
    c.luma_mip_level = int32_t(kShadingChangeLevel);
    const float mip_div = float(2u << kShadingChangeLevel);
    c.luma_mip_dimensions[0] = int32_t(float(c.max_render_size[0]) / mip_div);
    c.luma_mip_dimensions[1] = int32_t(float(c.max_render_size[1]) / mip_div);

    // ffxSpdSetup over the render size
    const uint32_t spd_x = (e.color.width - 1) / 64 + 1, spd_y = (e.color.height - 1) / 64 + 1;
    SpdConstants spd{};
    spd.num_work_groups = spd_x * spd_y;
    spd.mips = uint32_t(std::min(std::floor(std::log2(float(std::max(e.color.width, e.color.height)))), 12.0f));
    spd.render_size[0] = e.color.width;
    spd.render_size[1] = e.color.height;

    // the clears of a restart: the lock status and upscaled color the frame reads, the luminance mips, the auto exposure
    if (reset) {
        // the clears are transfers, which want GENERAL: the two render targets move there (the others are storage)
        std::vector<VkImageMemoryBarrier> general;
        std::vector<Tex*> cleared{&lock_prev, &upscaled_prev};
        if (s.preset != kQuality) cleared.push_back(&reactive_prev);
        for (Tex* t : cleared) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = t->layout;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = t->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            general.push_back(b);
            t->layout = VK_IMAGE_LAYOUT_GENERAL;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, uint32_t(general.size()), general.data());
        const VkClearColorValue zero{};
        cleared.push_back(&s.mips);
        for (Tex* t : cleared) {
            const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1};
            vkCmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        }
        VkClearColorValue exposure{};
        exposure.float32[0] = -1.0f;
        exposure.float32[1] = 1e8f;
        const VkImageSubresourceRange one{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, s.auto_exposure.image, VK_IMAGE_LAYOUT_GENERAL, &exposure, 1, &one);
    }

    const VkDescriptorBufferInfo cb_main = s.Stage(&c, sizeof c);
    const VkDescriptorBufferInfo cb_spd = s.Stage(&spd, sizeof spd);

    // a binding's image: ours, or the caller's (null here)
    auto tex = [&](Res r) -> Tex* {
        switch (r) {
            case kReconDepth: return &s.recon_depth;
            case kDilatedDepth: return &s.dilated_depth;
            case kDilatedMvCur: return &mv_cur;
            case kDilatedMvPrev: return &mv_prev;
            case kLockInputLuma: return &s.lock_input_luma;
            case kDilatedReactive: return &s.dilated_reactive;
            case kPreparedColor: return &s.prepared;
            case kNewLocks: return &s.new_locks;
            case kUpscaledPrev: return &upscaled_prev;
            case kUpscaledCur: return &upscaled_cur;
            case kLockPrev: return &lock_prev;
            case kLockCur: return &lock_cur;
            case kHistoryPrev: return &history_prev;
            case kHistoryCur: return &history_cur;
            case kReactivePrev: return &reactive_prev;
            case kReactiveCur: return &reactive_cur;
            case kLanczos: return &s.lanczos;
            case kMaxBias: return &s.max_bias;
            case kDefaultReactive: return &s.default_reactive;
            case kExposure: return &s.exposure;
            case kAutoExposure: return &s.auto_exposure;
            case kMips:
            case kMip4:
            case kMip5: return &s.mips;
            case kSpdAtomic: return &s.spd_atomic;
            default: return nullptr;
        }
    };
    auto view = [&](Res r) -> VkImageView {
        switch (r) {
            case kMip4: return s.mips.mip4;
            case kMip5: return s.mips.mip5;
            default: return tex(r)->view;
        }
    };
    // a binding's image as the pass reads or writes it
    auto image = [&](const Bind& b, VkDescriptorImageInfo& info) {
        switch (b.res) {
            case kInColor: info = {VK_NULL_HANDLE, e.color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; return;
            case kInDepth: info = {VK_NULL_HANDLE, e.depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; return;
            case kInMotion: info = {VK_NULL_HANDLE, e.motion.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; return;
            case kInReactive:
                info = e.reactive.view ? VkDescriptorImageInfo{VK_NULL_HANDLE, e.reactive.view, VK_IMAGE_LAYOUT_GENERAL}
                                       : VkDescriptorImageInfo{VK_NULL_HANDLE, s.default_reactive.view,
                                                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                return;
            default: {
                const Tex* t = tex(b.res);
                info = {VK_NULL_HANDLE, view(b.res),
                        t->storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                return;
            }
        }
    };
    auto run = [&](int pass, uint32_t x, uint32_t y) {
        const PassDesc& d = Desc(pass, s.preset);
        // the images in the layouts it wants them in
        std::vector<std::pair<Tex*, bool>> uses;
        for (const Bind& b : d.binds)
            if (b.kind != kCb)
                if (Tex* t = tex(b.res)) uses.push_back({t, false});
        for (Res r : d.targets)
            if (Tex* t = tex(r)) uses.push_back({t, true});
        s.Transit(cmd, uses);
        std::array<VkDescriptorImageInfo, 20> images{};
        std::array<VkWriteDescriptorSet, 20> writes{};
        uint32_t n = 0;
        for (const Bind& b : d.binds) {
            VkWriteDescriptorSet& w = writes[n];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.descriptorCount = 1;
            if (b.kind == kCb) {
                w.dstBinding = kCbBase + b.binding;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = b.res == kCbSpd ? &cb_spd : &cb_main;
            } else {
                w.dstBinding = kImageBase + b.binding;
                w.descriptorType = b.kind == kSrv ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                image(b, images[n]);
                w.pImageInfo = &images[n];
            }
            n++;
        }
        n = s.AddSamplers(writes.data(), images.data(), n);
        e.timer(d.name);
        if (d.compute) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipes[pass]);
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.layouts[pass], 0, n, writes.data());
            vkCmdDispatch(cmd, std::max(x, 1u), std::max(y, 1u), 1);
        } else {
            std::array<VkRenderingAttachmentInfo, 4> atts{};
            for (size_t i = 0; i < d.targets.size(); i++) {
                const Res r = d.targets[i];
                atts[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                atts[i].imageView = r == kOutput ? e.output.view : view(r);
                atts[i].imageLayout = r == kOutput ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                atts[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {x, y}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = uint32_t(d.targets.size());
            ri.pColorAttachments = atts.data();
            vkCmdBeginRendering(cmd, &ri);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipes[pass]);
            const VkViewport vp{0, 0, float(x), float(y), 0.0f, 1.0f};
            const VkRect2D sc{{0, 0}, {x, y}};
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &sc);
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layouts[pass], 0, n, writes.data());
            vkCmdDraw(cmd, 3, 1, 0, 0);
            vkCmdEndRendering(cmd);
        }
        e.timer(nullptr);
        s.StampEnd(cmd, pass);
    };
    s.StampsBegin(cmd);
    const uint32_t src_x = (e.color.width + 7) / 8, src_y = (e.color.height + 7) / 8;
    run(kLumaPyramid, spd_x, spd_y);
    run(kReconstruct, e.color.width, e.color.height);
    run(kDepthClip, e.color.width, e.color.height);
    run(kLock, src_x, src_y);
    run(kAccumulate, e.output.width, e.output.height);
    // the output for whatever reads it next (the renderer's own barrier moves its layout)
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    s.frame_index = (s.frame_index + 1) % 16;
    return true;
}

}  // namespace gpu::asr
