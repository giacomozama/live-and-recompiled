// AMD FSR 3's frame generation run on the renderer's device (gpu/fsr3_fg.h). What AMD's SDK does on the CPU for it
// (ffx_frameinterpolation.cpp, ffx_opticalflow.cpp: their images, constants and the order and sizes of their passes) is
// redone here in its terms, with its names in the comments; the shaders are AMD's GLSL unchanged but for the
// callbacks header's declarations (Patched). Which images a pass binds comes from the pass's own FFX_*_BIND_* defines,
// by their names as the SDK's resource binding tables give them.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <volk.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include "gpu/fsr3_fg.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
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

// FfxFrameInterpolation's and FfxOpticalflow's passes, in the order of their files
enum Pass {
    kFiReconstructAndDilate,
    kFiSetup,
    kFiReconstructPreviousDepth,
    kFiGameMotionVectorField,
    kFiGameVectorFieldPyramid,
    kFiOpticalFlowVectorField,
    kFiDisocclusionMask,
    kFiInterpolate,  // pipelineFiScfi
    kFiInpaintingPyramid,
    kFiInpainting,
    kOfPrepareLuma,
    kOfLumaPyramid,
    kOfScdHistogram,
    kOfScdDivergence,
    kOfCompute,
    kOfFilter,
    kOfScale,
    kPassCount
};

struct PassInfo {
    const char* label;
    const char* file;
    Module module;
};

constexpr PassInfo kPasses[kPassCount] = {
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

// the samplers' binding, past every pass's own (AMD's is 1000, Patched): pushed with each pass's other descriptors
constexpr uint32_t kBindSampler = 30;

// the frame interpolation callbacks header with two declarations changed: the output's format given (AMD's leaves it
// to shaderStorageImageWriteWithoutFormat) and the sampler's binding within a push descriptor set's reach. And the
// inpainting pyramid's levels write-only but mip 5, the one SPD reads back: the loader's switch over all 13 (kept, the
// optimizer being off) made each a read_write texture in Metal, and MoltenVK's pipeline of the game vector field
// pyramid failed (-3) on macOS
const std::string* PatchedFi() {
    static const std::string text = [] {
        const SourceFile* f = FindSource("frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h");
        if (!f) return std::string();
        std::string s(f->text, f->size);
        const std::pair<const char*, const char*> edits[] = {
            {"FFX_FRAMEINTERPOLATION_BIND_UAV_OUTPUT /* app controlled format */)",
             "FFX_FRAMEINTERPOLATION_BIND_UAV_OUTPUT, rgba8)"},
            {"binding = 1000)", "binding = 30)"},
        };
        for (const auto& [from, to] : edits) {
            const size_t at = s.find(from);
            if (at == std::string::npos) {
                LOGE("fsr3 frame generation: the callbacks header has no '%s'", from);
                return std::string();
            }
            s.replace(at, std::strlen(from), to);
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
    }();
    return text.empty() ? nullptr : &text;
}

// #include "..." from the embedded files: beside the includer, then from ffx/ (the SDK's -I)
class Includer : public glslang::TShader::Includer {
public:
    IncludeResult* includeSystem(const char* name, const char* from, size_t) override { return Find(name, from); }
    IncludeResult* includeLocal(const char* name, const char* from, size_t) override { return Find(name, from); }
    void releaseInclude(IncludeResult* r) override { delete r; }

private:
    IncludeResult* Find(const char* name, const char* from) {
        std::string dir = from ? from : "";
        const size_t slash = dir.rfind('/');
        dir = slash == std::string::npos ? "" : dir.substr(0, slash + 1);
        for (const std::string& path : {dir + name, std::string(name)}) {
            const SourceFile* f = FindSource(path);
            if (!f) continue;
            if (path == "frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h") {
                const std::string* p = PatchedFi();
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
struct Binding {
    uint32_t binding;
    char kind;
    std::string name;
    bool buffer;  // a storage buffer (the counters)
};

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

bool Compile(const SourceFile& f, Module m, std::vector<uint32_t>& spv, std::string& err) {
    glslang::TShader sh(EShLangCompute);
    const char* text = f.text;
    const int len = int(f.size);
    const char* name = f.path;
    sh.setStringsWithLengthsAndNames(&text, &len, &name, 1);
    sh.setPreamble(kPreamble);
    (void)m;
    sh.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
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
    glslang::GlslangToSpv(*prog.getIntermediate(EShLangCompute), spv, &opt);
    if (spv.empty()) err = "no SPIR-V";
    return !spv.empty();
}

struct Tex {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VkImageView view = VK_NULL_HANDLE;  // every level
    std::vector<VkImageView> mips;      // one level each, when asked for
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, levels = 1;
};

// the formats the images are stored as, each needing storage use (the 32-bit unsigned one atomics)
constexpr VkFormat kStorageFormats[] = {VK_FORMAT_R8_UINT,         VK_FORMAT_R8_UNORM,       VK_FORMAT_R8G8_UNORM,
                                        VK_FORMAT_R16G16_SINT,     VK_FORMAT_R16G16_SFLOAT,  VK_FORMAT_R16G16B16A16_SFLOAT,
                                        VK_FORMAT_R32_SFLOAT,      VK_FORMAT_R32_UINT,       VK_FORMAT_R8G8B8A8_UNORM};

// cbFI (FrameInterpolationConstants), std140 as the C struct packs
struct FiConstants {
    int32_t render_size[2];
    int32_t display_size[2];
    float display_size_rcp[2];
    float camera_near;
    float camera_far;
    int32_t upscaler_target_size[2];
    int32_t mode;
    int32_t reset;
    float device_to_view_depth[4];
    float delta_time;
    int32_t hud_less_attached_factor;
    int32_t distortion_field_size[2];
    float optical_flow_scale[2];
    int32_t optical_flow_block_size;
    uint32_t dispatch_flags;
    int32_t max_render_size[2];
    int32_t optical_flow_half_res_mode;
    int32_t num_instances;
    int32_t interpolation_rect_base[2];
    int32_t interpolation_rect_size[2];
    float debug_bar_color[3];
    uint32_t back_buffer_transfer_function;
    float min_max_luminance[2];
    float tan_half_fov;
    float interpolation_factor;  // the picture's place between the two, 0.5 the SDK's (patched into its shaders)
    float jitter[2];
    float motion_vector_scale[2];
};
static_assert(sizeof(FiConstants) == 176);

// cbInpaintingPyramid
struct PyramidConstants {
    uint32_t mips;
    uint32_t num_work_groups;
    uint32_t work_group_offset[2];
};

// cbOF (OpticalflowConstants) and cbOF_SPD (OpticalFlowSpdConstants)
struct OfConstants {
    int32_t input_luma_resolution[2];
    uint32_t pyramid_level;
    uint32_t pyramid_level_count;
    int32_t frame_index;
    uint32_t back_buffer_transfer_function;
    float min_max_luminance[2];
};
struct OfSpdConstants {
    uint32_t mips;
    uint32_t num_work_groups;
    uint32_t work_group_offset[2];
    uint32_t num_work_group_optical_flow_input_pyramid;
    uint32_t pad[3];
};

constexpr uint32_t kRingSlots = 512;  // constant buffer slots: far more than are ever in flight
constexpr uint32_t kOfLevels = 7;     // OpticalFlowMaxPyramidLevels (the passes run all of them)
constexpr uint32_t kHistogramBins = 256, kHistogramsPerDim = 3, kHistogramShifts = 3;
constexpr uint32_t kPyramidMips = 13;  // the inpainting pyramid's UAV declarations

// one thing a pass binds: a view in a layout, a constant buffer's slot, or a storage buffer
struct Slot {
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorBufferInfo buffer{};
};
using Slots = std::map<std::string, Slot>;  // "S:NAME", "U:NAME", "C:NAME"

}  // namespace

struct FrameGenerator::State {
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VmaAllocator vma = nullptr;
    VkSampler linear = VK_NULL_HANDLE;
    std::array<std::vector<Binding>, kPassCount> binds;
    std::array<VkDescriptorSetLayout, kPassCount> set_layouts{};
    std::array<VkPipelineLayout, kPassCount> layouts{};
    std::array<VkPipeline, kPassCount> pipes{};
    bool compiled = false, failed = false;
    // constant buffers: a host-visible ring of slots
    VkBuffer ring = VK_NULL_HANDLE;
    VmaAllocation ring_alloc = nullptr;
    uint8_t* ring_map = nullptr;
    VkDeviceSize slot_bytes = 256;
    uint32_t ring_next = 0;
    // the sizes' images
    Tex recon_prev, recon_interp, game_x, game_y, flow_x, flow_y, pyramid, disocclusion, dilated_depth,
        dilated_motion, dummy;
    Tex scd_histogram, scd_previous, scd_temp, scd_output, flow_vector;
    std::array<std::array<Tex, kOfLevels>, 2> of_input, of_flow;
    VkBuffer counters = VK_NULL_HANDLE;
    VmaAllocation counters_alloc = nullptr;
    uint32_t rw = 0, rh = 0, dw = 0, dh = 0;
    // the dispatch's own (FfxFrameInterpolationContext_Private's, FfxOpticalflowContext_Private's)
    FiConstants fi{};
    OfConstants of{};
    bool first = true;
    uint32_t frame_index = 0;  // resourceFrameIndex
    uint64_t dispatch_count = 0;

    std::vector<Tex*> AllTex() {
        std::vector<Tex*> all{&recon_prev,    &recon_interp,  &game_x,      &game_y,       &flow_x,
                              &flow_y,        &pyramid,       &disocclusion, &dilated_depth, &dilated_motion,
                              &dummy,         &scd_histogram, &scd_previous, &scd_temp,     &scd_output,
                              &flow_vector};
        for (auto* set : {&of_input, &of_flow})
            for (auto& chain : *set)
                for (Tex& t : chain) all.push_back(&t);
        return all;
    }

    bool MakeTex(Tex& t, VkFormat format, uint32_t tw, uint32_t th, uint32_t levels = 1, bool mip_views = false) {
        t.format = format;
        t.w = std::max(tw, 1u);
        t.h = std::max(th, 1u);
        t.levels = levels;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {t.w, t.h, 1};
        ici.mipLevels = levels;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
#ifdef XBE_FSR3_DEBUG
        ici.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // DebugImage
#endif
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
        if (mip_views) {
            t.mips.assign(kPyramidMips, VK_NULL_HANDLE);
            for (uint32_t m = 0; m < kPyramidMips; m++) {  // the last again past the image's
                vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, std::min(m, levels - 1), 1, 0, 1};
                if (vkCreateImageView(dev, &vci, nullptr, &t.mips[m]) != VK_SUCCESS) return false;
            }
        }
        return true;
    }

    void FreeTex(Tex& t) {
        for (VkImageView v : t.mips)
            if (v) vkDestroyImageView(dev, v, nullptr);
        if (t.view) vkDestroyImageView(dev, t.view, nullptr);
        if (t.alloc) vmaDestroyImage(vma, t.image, t.alloc);
        t = {};
    }

    bool MakePipelines() {
        if (compiled) return true;
        if (failed) return false;
        failed = true;  // until it has them all
        const auto t0 = std::chrono::steady_clock::now();
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        if (vkCreateSampler(dev, &sci, nullptr, &linear) != VK_SUCCESS) return false;
        for (int p = 0; p < kPassCount; p++) {
            const PassInfo& info = kPasses[p];
            const SourceFile* f = FindSource(info.file);
            if (!f) {
                LOGE("fsr3 frame generation: %s isn't in the executable", info.file);
                return false;
            }
            binds[p] = ParseBindings(*f, info.module);
            std::vector<uint32_t> spv;
            std::string err;
            if (!Compile(*f, info.module, spv, err)) {
                LOGE("fsr3 frame generation: %s: %s", info.label, err.c_str());
                return false;
            }
            std::vector<VkDescriptorSetLayoutBinding> b;
            for (const Binding& bind : binds[p]) {
                const VkDescriptorType type = bind.kind == 'C'  ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                              : bind.buffer     ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                              : bind.kind == 'S' ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                                 : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                b.push_back({bind.binding, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            }
            b.push_back({kBindSampler, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            dci.bindingCount = uint32_t(b.size());
            dci.pBindings = b.data();
            if (vkCreateDescriptorSetLayout(dev, &dci, nullptr, &set_layouts[p]) != VK_SUCCESS) return false;
            VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            lci.setLayoutCount = 1;
            lci.pSetLayouts = &set_layouts[p];
            if (vkCreatePipelineLayout(dev, &lci, nullptr, &layouts[p]) != VK_SUCCESS) return false;
            VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mci.codeSize = spv.size() * 4;
            mci.pCode = spv.data();
            VkShaderModule mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &mci, nullptr, &mod) != VK_SUCCESS) return false;
            VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpi.stage.module = mod;
            cpi.stage.pName = "main";
            cpi.layout = layouts[p];
            const VkResult r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipes[p]);
            vkDestroyShaderModule(dev, mod, nullptr);
            if (r != VK_SUCCESS) {
                LOGE("fsr3 frame generation: %s: pipeline not made (%d)", info.label, int(r));
                return false;
            }
        }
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
        LOGI("fsr3 frame generation: shaders compiled in %.0f ms",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }

    // a slot of the ring with these bytes in it
    Slot Stage(const void* data, size_t bytes) {
        const VkDeviceSize at = slot_bytes * ring_next;
        ring_next = (ring_next + 1) % kRingSlots;
        std::memcpy(ring_map + at, data, bytes);
        vmaFlushAllocation(vma, ring_alloc, at, slot_bytes);
        Slot s;
        s.buffer = {ring, at, VkDeviceSize(bytes)};
        return s;
    }

    void Release() {
        for (Tex* t : AllTex()) FreeTex(*t);
        if (counters_alloc) vmaDestroyBuffer(vma, counters, counters_alloc);
        counters = VK_NULL_HANDLE;
        counters_alloc = nullptr;
        rw = rh = dw = dh = 0;
    }

    ~State() {
        Release();
        for (VkPipeline p : pipes)
            if (p) vkDestroyPipeline(dev, p, nullptr);
        for (VkPipelineLayout l : layouts)
            if (l) vkDestroyPipelineLayout(dev, l, nullptr);
        for (VkDescriptorSetLayout l : set_layouts)
            if (l) vkDestroyDescriptorSetLayout(dev, l, nullptr);
        if (linear) vkDestroySampler(dev, linear, nullptr);
        if (ring_alloc) vmaDestroyBuffer(vma, ring, ring_alloc);
    }

    // a pass recorded with these bindings (a name it declares and slots lack is left to the validation layer: the
    // dummy image stands in for a sampled one)
    Timer timer;  // Run's Generate's, for the passes it dispatches

    bool Dispatch(VkCommandBuffer cmd, Pass pass, const Slots& slots, uint32_t x, uint32_t y, uint32_t z = 1) {
        const std::vector<Binding>& bs = binds[pass];
        std::array<VkDescriptorImageInfo, 40> images{};
        std::array<VkDescriptorBufferInfo, 8> buffers{};
        std::array<VkWriteDescriptorSet, 40> writes{};
        uint32_t n = 0, nb = 0;
        for (const Binding& b : bs) {
            const std::string key = std::string(1, b.kind) + ":" + b.name;
            const auto it = slots.find(key);
            VkWriteDescriptorSet& w = writes[n];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstBinding = b.binding;
            w.descriptorCount = 1;
            if (b.kind == 'C' || b.buffer) {
                if (it == slots.end()) {
                    LOGE("fsr3 frame generation: %s has nothing for %s", kPasses[pass].label, key.c_str());
                    return false;
                }
                w.descriptorType =
                    b.kind == 'C' ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                buffers[nb] = it->second.buffer;
                w.pBufferInfo = &buffers[nb++];
            } else {
                Slot s;
                if (it != slots.end()) {
                    s = it->second;
                } else if (b.kind == 'S') {
                    s.view = dummy.view;
                } else {
                    LOGE("fsr3 frame generation: %s has nothing for %s", kPasses[pass].label, key.c_str());
                    return false;
                }
                w.descriptorType = b.kind == 'S' ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                images[n] = {VK_NULL_HANDLE, s.view, s.layout};
                w.pImageInfo = &images[n];
            }
            n++;
        }
        images[n] = {linear, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        writes[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[n].dstBinding = kBindSampler;
        writes[n].descriptorCount = 1;
        writes[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[n].pImageInfo = &images[n];
        n++;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[pass]);
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layouts[pass], 0, n, writes.data());
        timer(kPasses[pass].label);
        vkCmdDispatch(cmd, std::max(x, 1u), std::max(y, 1u), std::max(z, 1u));
        timer(nullptr);
        // the next pass reads what this one wrote
        VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &after, 0, nullptr, 0, nullptr);
        return true;
    }
};

namespace {

Slot Image(VkImageView view, VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL) {
    Slot s;
    s.view = view;
    s.layout = layout;
    return s;
}

// ffxSpdSetup over a rectangle from 0,0: the groups across and down, then their count and the mips
struct SpdSetup {
    uint32_t groups_x, groups_y, groups, mips;
};
SpdSetup Spd(uint32_t w, uint32_t h, int mips = -1) {
    SpdSetup s;
    s.groups_x = (w - 1) / 64 + 1;
    s.groups_y = (h - 1) / 64 + 1;
    s.groups = s.groups_x * s.groups_y;
    s.mips = mips >= 0 ? uint32_t(mips) : uint32_t(std::min(std::floor(std::log2(float(std::max(w, h)))), 12.0f));
    return s;
}

}  // namespace

std::unique_ptr<FrameGenerator> FrameGenerator::Make(VkPhysicalDevice gpu, VkDevice dev, VmaAllocator_T* vma) {
    if (!vkCmdPushDescriptorSetKHR) {
        LOGW("fsr3 frame generation: the device has no push descriptors");
        return nullptr;
    }
    for (VkFormat f : kStorageFormats) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if (f == VK_FORMAT_R32_UINT) need |= VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
        if ((fp.optimalTilingFeatures & need) != need) {
            LOGW("fsr3 frame generation: the GPU can't store format %d in a shader", int(f));
            return nullptr;
        }
    }
    auto s = std::make_unique<State>();
    s->gpu = gpu;
    s->dev = dev;
    s->vma = vma;
    return std::unique_ptr<FrameGenerator>(new FrameGenerator(std::move(s)));
}

FrameGenerator::FrameGenerator(std::unique_ptr<State> s) : s_(std::move(s)) {}
FrameGenerator::~FrameGenerator() = default;

void FrameGenerator::Release() { s_->Release(); }
bool FrameGenerator::Prepare() { return s_->MakePipelines(); }

#ifdef XBE_FSR3_DEBUG
VkFormat FrameGenerator::DebugImage(VkCommandBuffer cmd, int which, VkBuffer dst, uint32_t& w, uint32_t& h) {
    State& s = *s_;
    Tex* all[] = {&s.flow_vector, &s.disocclusion, &s.dilated_motion};
    Tex& t = *all[which];
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {t.w, t.h, 1};
    vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, dst, 1, &c);
    w = t.w;
    h = t.h;
    return t.format;
}
#endif

// frameinterpolationCreate and opticalflowCreate: their images, and their first contents
bool FrameGenerator::Create(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t display_w,
                            uint32_t display_h) {
    State& s = *s_;
    if (!s.MakePipelines()) return false;
    s.Release();
    if (render_w > display_w || render_h > display_h) {
        LOGW("fsr3 frame generation: a render size %ux%u past the display's %ux%u", render_w, render_h, display_w,
             display_h);
        return false;
    }
    // the inpainting pyramid: half the display, its whole chain
    const uint32_t py_w = std::max(display_w / 2, 1u), py_h = std::max(display_h / 2, 1u);
    const uint32_t py_levels = std::min(std::max<uint32_t>(uint32_t(std::floor(std::log2(float(std::max(py_w, py_h))))) + 1, 1u),
                                        kPyramidMips);
    // the optical flow's sizes: a vector for each 8x8 pixels of the display, its levels half each
    std::array<std::pair<uint32_t, uint32_t>, kOfLevels> flow_size;
    flow_size[0] = {(display_w + 7) / 8, (display_h + 7) / 8};
    for (uint32_t l = 1; l < kOfLevels; l++)
        flow_size[l] = {(flow_size[l - 1].first + 1) / 2, (flow_size[l - 1].second + 1) / 2};
    const uint32_t hist_width = kHistogramBins * kHistogramsPerDim * kHistogramsPerDim;
    bool ok = s.MakeTex(s.recon_prev, VK_FORMAT_R32_UINT, render_w, render_h) &&
              s.MakeTex(s.recon_interp, VK_FORMAT_R32_UINT, render_w, render_h) &&
              s.MakeTex(s.game_x, VK_FORMAT_R32_UINT, render_w, render_h) &&
              s.MakeTex(s.game_y, VK_FORMAT_R32_UINT, render_w, render_h) &&
              s.MakeTex(s.flow_x, VK_FORMAT_R32_UINT, render_w, render_h) &&
              s.MakeTex(s.flow_y, VK_FORMAT_R32_UINT, render_w, render_h) &&
              s.MakeTex(s.pyramid, VK_FORMAT_R16G16B16A16_SFLOAT, py_w, py_h, py_levels, true) &&
              s.MakeTex(s.disocclusion, VK_FORMAT_R8G8_UNORM, render_w, render_h) &&
              s.MakeTex(s.dilated_depth, VK_FORMAT_R32_SFLOAT, render_w, render_h) &&
              s.MakeTex(s.dilated_motion, VK_FORMAT_R16G16_SFLOAT, render_w, render_h) &&
              s.MakeTex(s.dummy, VK_FORMAT_R8G8_UNORM, 1, 1) &&
              s.MakeTex(s.scd_histogram, VK_FORMAT_R32_UINT, hist_width, 1) &&
              s.MakeTex(s.scd_previous, VK_FORMAT_R32_SFLOAT, hist_width, 1) &&
              s.MakeTex(s.scd_temp, VK_FORMAT_R32_UINT, 3, 1) && s.MakeTex(s.scd_output, VK_FORMAT_R32_UINT, 3, 1) &&
              s.MakeTex(s.flow_vector, VK_FORMAT_R16G16_SINT, flow_size[0].first, flow_size[0].second);
    for (uint32_t i = 0; i < 2 && ok; i++)
        for (uint32_t l = 0; l < kOfLevels && ok; l++) {
            ok = s.MakeTex(s.of_input[i][l], VK_FORMAT_R8_UINT, std::max(display_w >> l, 1u),
                           std::max(display_h >> l, 1u)) &&
                 s.MakeTex(s.of_flow[i][l], VK_FORMAT_R16G16_SINT, flow_size[l].first, flow_size[l].second);
        }
    if (ok) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = 8;  // FI_Counters: two uints
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        ok = vmaCreateBuffer(s.vma, &bci, &aci, &s.counters, &s.counters_alloc, nullptr) == VK_SUCCESS;
    }
    if (!ok) {
        LOGE("fsr3 frame generation: its images couldn't be made for %ux%u to %ux%u", render_w, render_h, display_w,
             display_h);
        s.Release();
        return false;
    }
    s.rw = render_w;
    s.rh = render_h;
    s.dw = display_w;
    s.dh = display_h;
    // every image GENERAL from here on, where each stays, and cleared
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
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, uint32_t(to_general.size()), to_general.data());
    const VkClearColorValue zero{};
    for (Tex* t : s.AllTex()) {
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1};
        vkCmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    }
    vkCmdFillBuffer(cmd, s.counters, 0, VK_WHOLE_SIZE, 0);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    // defaults (frameinterpolationCreate)
    s.fi = {};
    s.fi.max_render_size[0] = int32_t(render_w);
    s.fi.max_render_size[1] = int32_t(render_h);
    s.fi.interpolation_rect_size[0] = int32_t(display_w);
    s.fi.interpolation_rect_size[1] = int32_t(display_h);
    s.of = {};
    s.of.input_luma_resolution[0] = int32_t(display_w);
    s.of.input_luma_resolution[1] = int32_t(display_h);
    s.first = true;
    s.frame_index = 0;
    s.dispatch_count = 0;
    LOGI("fsr3 frame generation: %ux%u render, %ux%u display", render_w, render_h, display_w, display_h);
    return true;
}

// ffxFrameInterpolationPrepare, ffxOpticalflowContextDispatch and ffxFrameInterpolationDispatch, in the order
// ffxFsr3DispatchFrameGeneration runs them
bool FrameGenerator::Run(VkCommandBuffer cmd, const Generate& g) {
    State& s = *s_;
    if (!s.compiled || !s.rw || g.depth.width != s.rw || g.depth.height != s.rh || g.current.width != s.dw ||
        g.current.height != s.dh || g.previous.width != s.dw || g.previous.height != s.dh ||
        g.count < 1 || g.count > kMaxBetween)
        return false;
    s.timer = g.timer;
    for (uint32_t k = 0; k < g.count; k++)
        if (g.output[k].width != s.dw || g.output[k].height != s.dh) return false;
    const uint32_t rw = s.rw, rh = s.rh, dw = s.dw, dh = s.dh;
    const bool reset = g.reset || s.dispatch_count == 0;
    s.dispatch_count++;

    // what wrote the inputs and read this generator's images last, done before the clears and passes
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    auto clear = [&](Tex& t, VkClearColorValue v) {
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, t.levels, 0, 1};
        vkCmdClearColorImage(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &all);
    };
    auto after_clears = [&] {
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    };
    const VkClearColorValue zero{};
    VkClearColorValue far_depth{};
    far_depth.uint32[0] = 0x3F800000u;  // 1.0f's bits: the depth kept as a uint, nearest by atomics

    // constants (ffxFrameInterpolationPrepare's, then Dispatch's)
    FiConstants& fi = s.fi;
    fi.render_size[0] = int32_t(rw);
    fi.render_size[1] = int32_t(rh);
    fi.jitter[0] = g.jitter[0];
    fi.jitter[1] = g.jitter[1];
    fi.motion_vector_scale[0] = g.motion_scale[0] / float(rw);
    fi.motion_vector_scale[1] = g.motion_scale[1] / float(rh);
    fi.display_size[0] = int32_t(dw);
    fi.display_size[1] = int32_t(dh);
    fi.display_size_rcp[0] = 1.0f / float(dw);
    fi.display_size_rcp[1] = 1.0f / float(dh);
    fi.upscaler_target_size[0] = int32_t(dw);
    fi.upscaler_target_size[1] = int32_t(dh);
    fi.mode = 0;
    fi.reset = reset ? 1 : 0;
    fi.delta_time = g.frame_ms;
    fi.hud_less_attached_factor = 0;
    fi.optical_flow_scale[0] = 1.0f / float(dw);
    fi.optical_flow_scale[1] = 1.0f / float(dh);
    fi.optical_flow_block_size = 8;
    fi.dispatch_flags = 0;
    fi.interpolation_factor = 0.5f;
    fi.camera_near = g.near_plane;
    fi.camera_far = g.far_plane;
    fi.interpolation_rect_base[0] = fi.interpolation_rect_base[1] = 0;
    fi.interpolation_rect_size[0] = int32_t(dw);
    fi.interpolation_rect_size[1] = int32_t(dh);
    fi.back_buffer_transfer_function = 0;  // sRGB: SDR
    fi.min_max_luminance[0] = fi.min_max_luminance[1] = 0;
    fi.tan_half_fov = g.depth_to_view[2];  // the horizontal's: ndc x 1 across the distance
    std::copy_n(g.depth_to_view, 4, fi.device_to_view_depth);
    fi.device_to_view_depth[1] *= g.meters_per_unit > 0 ? g.meters_per_unit : 1.0f;
    fi.distortion_field_size[0] = fi.distortion_field_size[1] = 1;
    const Slot cb_fi = s.Stage(&fi, sizeof fi);

    // the images every pass of the frame interpolation shares
    Slots fi_slots;
    fi_slots["C:FRAMEINTERPOLATION"] = cb_fi;
    fi_slots["S:INPUT_DEPTH"] = Image(g.depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fi_slots["S:INPUT_MOTION_VECTORS"] = Image(g.motion.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fi_slots["S:DISTORTION_FIELD"] = Image(s.dummy.view);
    fi_slots["S:DILATED_DEPTH"] = fi_slots["U:DILATED_DEPTH"] = Image(s.dilated_depth.view);
    fi_slots["S:DILATED_MOTION_VECTORS"] = fi_slots["U:DILATED_MOTION_VECTORS"] = Image(s.dilated_motion.view);
    fi_slots["S:RECONSTRUCTED_DEPTH_PREVIOUS_FRAME"] = fi_slots["U:RECONSTRUCTED_DEPTH_PREVIOUS_FRAME"] =
        Image(s.recon_prev.view);
    fi_slots["S:RECONSTRUCTED_DEPTH_INTERPOLATED_FRAME"] = fi_slots["U:RECONSTRUCTED_DEPTH_INTERPOLATED_FRAME"] =
        Image(s.recon_interp.view);
    fi_slots["S:PREVIOUS_INTERPOLATION_SOURCE"] =
        Image(g.previous.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fi_slots["S:CURRENT_INTERPOLATION_SOURCE"] = fi_slots["S:PRESENT_BACKBUFFER"] =
        Image(g.current.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fi_slots["S:DISOCCLUSION_MASK"] = fi_slots["U:DISOCCLUSION_MASK"] = Image(s.disocclusion.view);
    fi_slots["S:GAME_MOTION_VECTOR_FIELD_X"] = fi_slots["U:GAME_MOTION_VECTOR_FIELD_X"] = Image(s.game_x.view);
    fi_slots["S:GAME_MOTION_VECTOR_FIELD_Y"] = fi_slots["U:GAME_MOTION_VECTOR_FIELD_Y"] = Image(s.game_y.view);
    fi_slots["S:OPTICAL_FLOW_MOTION_VECTOR_FIELD_X"] = fi_slots["U:OPTICAL_FLOW_MOTION_VECTOR_FIELD_X"] =
        Image(s.flow_x.view);
    fi_slots["S:OPTICAL_FLOW_MOTION_VECTOR_FIELD_Y"] = fi_slots["U:OPTICAL_FLOW_MOTION_VECTOR_FIELD_Y"] =
        Image(s.flow_y.view);
    fi_slots["S:OPTICAL_FLOW"] = Image(s.flow_vector.view);
    fi_slots["S:OPTICAL_FLOW_SCENE_CHANGE_DETECTION"] = Image(s.scd_output.view);
    fi_slots["S:INPAINTING_PYRAMID"] = Image(s.pyramid.view);
    for (uint32_t m = 0; m < kPyramidMips; m++)
        fi_slots["U:INPAINTING_PYRAMID_MIPMAP_" + std::to_string(m)] = Image(s.pyramid.mips[m]);
    Slot counters;
    counters.buffer = {s.counters, 0, VK_WHOLE_SIZE};
    fi_slots["S:COUNTERS"] = fi_slots["U:COUNTERS"] = counters;

    const uint32_t render_x = (rw + 7) / 8, render_y = (rh + 7) / 8;
    const uint32_t display_x = (dw + 7) / 8, display_y = (dh + 7) / 8;
    const uint32_t flow_x = uint32_t(float(dw) / 8.0f + 7) / 8, flow_y = uint32_t(float(dh) / 8.0f + 7) / 8;
    bool ok = true;

    // ffxFrameInterpolationPrepare: the depth and motion dilated, the depth carried to the frame before
    clear(s.recon_prev, far_depth);
    after_clears();
    ok = ok && s.Dispatch(cmd, kFiReconstructAndDilate, fi_slots, render_x, render_y);

    // ffxOpticalflowContextDispatch over the current picture
    const bool of_reset = reset;
    s.of.back_buffer_transfer_function = 0;
    s.of.min_max_luminance[0] = s.of.min_max_luminance[1] = 0;
    s.of.frame_index = of_reset ? 0 : s.of.frame_index + 1;
    if (of_reset) {
        clear(s.scd_temp, zero);
        clear(s.scd_output, zero);
        clear(s.scd_histogram, zero);
        clear(s.scd_previous, zero);
        for (auto& chain : s.of_input)
            for (Tex& t : chain) clear(t, zero);
        after_clears();
    }
    const bool odd_frame = s.frame_index & 1;
    auto& input_a = s.of_input[odd_frame ? 1 : 0];  // OPTICAL_FLOW_INPUT_1 or _2 and their levels
    auto& input_b = s.of_input[odd_frame ? 0 : 1];
    const SpdSetup luma_spd = Spd(dw, dh, 4);
    OfSpdConstants of_spd{};
    of_spd.num_work_groups = luma_spd.groups;
    of_spd.mips = luma_spd.mips;
    of_spd.num_work_group_optical_flow_input_pyramid = luma_spd.groups;
    const Slot cb_of_spd = s.Stage(&of_spd, sizeof of_spd);
    Slots of_slots;
    of_slots["C:SPD"] = cb_of_spd;
    of_slots["S:INPUT_COLOR"] = Image(g.current.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    of_slots["U:OPTICAL_FLOW_SCD_HISTOGRAM"] = Image(s.scd_histogram.view);
    of_slots["U:OPTICAL_FLOW_SCD_PREVIOUS_HISTOGRAM"] = Image(s.scd_previous.view);
    of_slots["U:OPTICAL_FLOW_SCD_TEMP"] = Image(s.scd_temp.view);
    of_slots["U:OPTICAL_FLOW_SCD_OUTPUT"] = Image(s.scd_output.view);
    {
        OfConstants c = s.of;
        c.pyramid_level = 0;
        c.pyramid_level_count = 0;
        of_slots["C:COMMON"] = s.Stage(&c, sizeof c);
    }
    of_slots["U:OPTICAL_FLOW_INPUT"] = of_slots["S:OPTICAL_FLOW_INPUT"] = Image(input_a[0].view);
    for (uint32_t l = 1; l < kOfLevels; l++)
        of_slots["U:OPTICAL_FLOW_INPUT_LEVEL_" + std::to_string(l)] = Image(input_a[l].view);
    of_slots["S:OPTICAL_FLOW_PREVIOUS_INPUT"] = Image(input_b[0].view);
    // OF PrepareLuma, over two pixels a thread in 16x16 groups
    {
        const uint32_t x = (((dw + 1) / 2) + 15) / 16, y = (((dh + 1) / 2) + 15) / 16;
        ok = ok && s.Dispatch(cmd, kOfPrepareLuma, of_slots, x, y);
    }
    ok = ok && s.Dispatch(cmd, kOfLumaPyramid, of_slots, luma_spd.groups_x, luma_spd.groups_y);
    {  // the scene change detection: a histogram of the luma, then how far it is from the one before
        const uint32_t strata_w = (dw / 4) / kHistogramsPerDim;
        ok = ok && s.Dispatch(cmd, kOfScdHistogram, of_slots, (strata_w + 31) / 32, 16,
                              kHistogramsPerDim * kHistogramsPerDim);
        ok = ok && s.Dispatch(cmd, kOfScdDivergence, of_slots, kHistogramsPerDim * kHistogramsPerDim, kHistogramShifts);
    }
    {  // the search from the coarsest level down
        std::array<std::pair<uint32_t, uint32_t>, kOfLevels> sizes;
        sizes[0] = {(dw + 7) / 8, (dh + 7) / 8};
        for (uint32_t l = 1; l < kOfLevels; l++) sizes[l] = {(sizes[l - 1].first + 1) / 2, (sizes[l - 1].second + 1) / 2};
        for (int level = int(kOfLevels) - 1; level >= 0; level--) {
            const bool odd_level = level & 1;
            auto& flow_a = s.of_flow[(odd_frame != odd_level) ? 1 : 0];  // OPTICAL_FLOW_2 or _1 and their levels
            auto& flow_b = s.of_flow[(odd_frame != odd_level) ? 0 : 1];
            OfConstants c = s.of;
            c.pyramid_level = uint32_t(level);
            c.pyramid_level_count = kOfLevels;
            Slots level_slots = of_slots;
            level_slots["C:COMMON"] = s.Stage(&c, sizeof c);
            level_slots["S:OPTICAL_FLOW_INPUT"] = Image(input_a[level].view);
            level_slots["S:OPTICAL_FLOW_PREVIOUS_INPUT"] = Image(input_b[level].view);
            level_slots["U:OPTICAL_FLOW"] = Image(flow_a[level].view);
            level_slots["S:OPTICAL_FLOW_PREVIOUS"] = Image(flow_b[level].view);
            {  // the search
                const uint32_t lw = std::max(dw >> level, 1u), lh = std::max(dh >> level, 1u);
                const uint32_t x = (((lw + 3) / 4) * 16 + 63) / 64, y = (lh + 15) / 16;
                ok = ok && s.Dispatch(cmd, kOfCompute, level_slots, x, y);
            }
            {  // the filter: its result at the last level the one the interpolation reads
                level_slots["S:OPTICAL_FLOW_PREVIOUS"] = Image(flow_a[level].view);
                level_slots["U:OPTICAL_FLOW"] = Image(level == 0 ? s.flow_vector.view : flow_b[level].view);
                ok = ok && s.Dispatch(cmd, kOfFilter, level_slots, (sizes[level].first + 15) / 16,
                                      (sizes[level].second + 3) / 4);
            }
            if (level > 0) {  // scaled up into the next level
                level_slots["S:OPTICAL_FLOW"] = Image(flow_b[level].view);
                level_slots["U:OPTICAL_FLOW_NEXT_LEVEL"] = Image(flow_b[level - 1].view);
                ok = ok && s.Dispatch(cmd, kOfScale, level_slots, (sizes[level - 1].first + 3) / 4,
                                      (sizes[level - 1].second + 3) / 4);
            }
        }
    }
    s.frame_index = (s.frame_index + 1) % 16;

    // ffxFrameInterpolationDispatch, once for each picture between: the same two pictures, their flow and the
    // dilated depth and motion, the interpolation at k/(count+1) of the way from the previous to the current
    auto pyramid = [&](const Slots& base, uint32_t w, uint32_t h, Pass pass) {
        const SpdSetup spd = Spd(w, h);
        PyramidConstants pc{};
        pc.mips = spd.mips;
        pc.num_work_groups = spd.groups;
        Slots slots = base;
        slots["C:INPAINTING_PYRAMID"] = s.Stage(&pc, sizeof pc);
        return s.Dispatch(cmd, pass, slots, spd.groups_x, spd.groups_y);
    };
    for (uint32_t k = 0; k < g.count; k++) {
        fi.interpolation_factor = float(k + 1) / float(g.count + 1);
        fi.dispatch_flags = k ? 0x80000000u : 0;
        Slots pic_slots = fi_slots;
        pic_slots["C:FRAMEINTERPOLATION"] = s.Stage(&fi, sizeof fi);
        pic_slots["S:OUTPUT"] = pic_slots["U:OUTPUT"] = Image(g.output[k].view);
        if (!reset) {
            clear(s.recon_interp, far_depth);
            after_clears();
        }
        ok = ok && s.Dispatch(cmd, kFiSetup, pic_slots, render_x, render_y);
        if (!reset) {
            ok = ok && s.Dispatch(cmd, kFiReconstructPreviousDepth, pic_slots, render_x, render_y);
            ok = ok && s.Dispatch(cmd, kFiGameMotionVectorField, pic_slots, render_x, render_y);
            ok = ok && pyramid(pic_slots, rw, rh, kFiGameVectorFieldPyramid);
            ok = ok && s.Dispatch(cmd, kFiOpticalFlowVectorField, pic_slots, flow_x, flow_y);
            ok = ok && s.Dispatch(cmd, kFiDisocclusionMask, pic_slots, render_x, render_y);
        }
        ok = ok && s.Dispatch(cmd, kFiInterpolate, pic_slots, display_x, display_y);
        ok = ok && pyramid(pic_slots, dw, dh, kFiInpaintingPyramid);
        ok = ok && s.Dispatch(cmd, kFiInpainting, pic_slots, display_x, display_y);
    }

    // the output for whatever reads it next (the renderer's own barrier moves its layout)
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    return ok;
}

}  // namespace gpu::fsr3
