// AMD FSR 3.1's upscaler run on the renderer's device (gpu/fsr3.h). What AMD's SDK does on the CPU for it
// (ffx_fsr3upscaler.cpp: its images, constants, clears and the order of its passes) is redone here in its terms, with
// its names in the comments; the shaders are AMD's GLSL unchanged but for three declarations (Patched).
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <volk.h>
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include "gpu/fsr3.h"
#include "gpu/fsr3_passes.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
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

// the permutation AMD's backend would pick here: SDR color, motion vectors at the render size and without the jitter,
// depth 0 near, no sharpening (the renderer's RCAS runs after), reference Lanczos (the LUT is AMD's on wave64 GPUs)
constexpr const char* kPreamble =
    "#define FFX_GPU 1\n"
    "#define FFX_GLSL 1\n"
    "#define FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF 1\n"
    "#define FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE 2\n"
    "#define FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1\n"
    "#define FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH 0\n"
    "#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 0\n";

const SourceFile* FindSource(const std::string& path) {
    for (size_t i = 0; i < kSourceCount; i++)
        if (path == kSources[i].path) return &kSources[i];
    return nullptr;
}

// the callbacks header with three declarations changed: the luma history's storage format as the image's (AMD's
// says rgba8 of an RGBA16F image, which their backend's typed stores pass over), the output's format given (AMD's
// leaves it to shaderStorageImageWriteWithoutFormat), and the samplers' bindings within a push descriptor set's reach.
// gl: the OpenGL renderer's: the SPD counter a buffer (an image of its own is a ninth of the luma pyramid's, past the
// eight image units GL promises), counted with atomicAdd
std::string PatchedText(bool gl) {
    const SourceFile* f = FindSource("fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h");
    if (!f) return std::string();
    std::string s(f->text, f->size);
    std::vector<std::pair<std::string, std::string>> edits = {
        {"FSR3UPSCALER_BIND_UAV_LUMA_HISTORY, rgba8)", "FSR3UPSCALER_BIND_UAV_LUMA_HISTORY, rgba16f)"},
        {"FSR3UPSCALER_BIND_UAV_UPSCALED_OUTPUT /* app controlled format */)",
         "FSR3UPSCALER_BIND_UAV_UPSCALED_OUTPUT, rgba8)"},
        {"binding = 1000)", "binding = 30)"},
        {"binding = 1001)", "binding = 31)"},
    };
    if (gl) {
        edits.push_back({"layout (set = 0, binding = FSR3UPSCALER_BIND_UAV_SPD_GLOBAL_ATOMIC, r32ui) coherent uniform "
                         "uimage2D  rw_spd_global_atomic;",
                         "layout (std430, set = 0, binding = FSR3UPSCALER_BIND_UAV_SPD_GLOBAL_ATOMIC) coherent buffer "
                         "SpdCounter { uint spd_counter; };"});
        edits.push_back({"spdCounter = imageAtomicAdd(rw_spd_global_atomic, ivec2(0, 0), 1);",
                         "spdCounter = atomicAdd(spd_counter, 1u);"});
        edits.push_back({"imageStore(rw_spd_global_atomic, ivec2(0, 0), uvec4(0));", "spd_counter = 0u;"});
    }
    for (const auto& [from, to] : edits) {
        const size_t at = s.find(from);
        if (at == std::string::npos) {
            LOGE("fsr3: the callbacks header has no '%s'", from.c_str());
            return std::string();
        }
        s.replace(at, from.size(), to);
    }
    return s;
}

const std::string* Patched(bool gl) {
    static const std::string text[2] = {PatchedText(false), PatchedText(true)};
    return text[gl].empty() ? nullptr : &text[gl];
}

// #include "..." from the embedded files: beside the includer, then from ffx/ and ffx/fsr3upscaler/ (the SDK's -I)
class Includer : public glslang::TShader::Includer {
public:
    explicit Includer(bool gl) : gl_(gl) {}
    IncludeResult* includeSystem(const char* name, const char* from, size_t) override { return Find(name, from); }
    IncludeResult* includeLocal(const char* name, const char* from, size_t) override { return Find(name, from); }
    void releaseInclude(IncludeResult* r) override { delete r; }

private:
    bool gl_;
    IncludeResult* Find(const char* name, const char* from) {
        std::string dir = from ? from : "";
        const size_t slash = dir.rfind('/');
        dir = slash == std::string::npos ? "" : dir.substr(0, slash + 1);
        for (const std::string& path : {dir + name, std::string(name), "fsr3upscaler/" + std::string(name)}) {
            const SourceFile* f = FindSource(path);
            if (!f) continue;
            if (path == "fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h") {
                const std::string* p = Patched(gl_);
                if (!p) return nullptr;
                return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            }
            if (const std::string* p = PatchedShared(path)) return new IncludeResult(f->path, p->data(), p->size(), nullptr);
            return new IncludeResult(f->path, f->text, f->size, nullptr);
        }
        return nullptr;
    }
};

bool Compile(const char* pass, bool gl, std::vector<uint32_t>& spv, std::string& err) {
    const std::string path = std::string("passes/ffx_fsr3upscaler_") + pass + "_pass.glsl";
    const SourceFile* f = FindSource(path);
    if (!f) {
        err = path + " isn't in the executable";
        return false;
    }
    glslang::TShader sh(EShLangCompute);
    const char* text = f->text;
    const int len = int(f->size);
    const char* name = f->path;
    sh.setStringsWithLengthsAndNames(&text, &len, &name, 1);
    // the OpenGL renderer has no subgroup operations to count on: SPD's quad exchanges go through shared memory
    const std::string preamble = std::string(kPreamble) + (gl ? "#define FFX_SPD_NO_WAVE_OPERATIONS 1\n" : "");
    sh.setPreamble(preamble.c_str());
    sh.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    const auto msgs = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    Includer inc(gl);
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
    VkImageView view = VK_NULL_HANDLE;           // every level
    std::array<VkImageView, 6> mips{};          // SPD's: one level each, the last again past the image's
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, levels = 1;
};

// the formats FSR's images are stored as, each needing storage use (the atomic one atomics)
constexpr VkFormat kStorageFormats[] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT,
                                        VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT,
                                        VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32_UINT};

constexpr uint32_t kRingSlots = 512;  // constant buffer slots, two a picture: far more than are ever in flight


}  // namespace

bool CompilePass(int pass, bool gl, std::vector<uint32_t>& spv, std::string& err) {
    return pass >= 0 && pass < kPassCount && Compile(Desc(pass).name, gl, spv, err);
}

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
    // the group's mip stores out before its count, and the last group's reads after it
    static const std::string spd =
        patch("spd/ffx_spd.h", {{"    if (localInvocationIndex == 0)\n    {\n        SpdIncreaseAtomicCounter(slice);\n    }\n\n"
                                 "    ffxSpdWorkgroupShuffleBarrier();",
                                 "    groupMemoryBarrier();\n    barrier();\n"
                                 "    if (localInvocationIndex == 0)\n    {\n        SpdIncreaseAtomicCounter(slice);\n    }\n\n"
                                 "    groupMemoryBarrier();\n    barrier();"}});
    const std::string* p = path == "ffx_core_glsl.h" ? &core : path == "spd/ffx_spd.h" ? &spd : nullptr;
    return p && !p->empty() ? p : nullptr;
}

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
    // constant buffers: a host-visible ring of slots
    VkBuffer ring = VK_NULL_HANDLE;
    VmaAllocation ring_alloc = nullptr;
    uint8_t* ring_map = nullptr;
    VkDeviceSize slot_bytes = 256;
    uint32_t ring_next = 0;
    // the sizes' images
    std::array<Tex, 2> accum, luma, upscaled, history;
    Tex intermediate, shading_change, new_locks, spd_mips, farthest_mip1, spd_atomic, dilated_reactive, lanczos,
        default_reactive, exposure, frame_info, dilated_depth, dilated_motion, recon_depth;
    VkBuffer lut_upload = VK_NULL_HANDLE;
    VmaAllocation lut_upload_alloc = nullptr;
    uint32_t w = 0, h = 0, out_w = 0, out_h = 0;
    // the dispatch's own (FfxFsr3UpscalerContext_Private's)
    Constants c{};
    bool first = true;
    uint32_t frame_index = 0;  // resourceFrameIndex

    std::vector<Tex*> AllTex() {
        std::vector<Tex*> all{&intermediate, &shading_change,   &new_locks, &spd_mips,      &farthest_mip1,
                              &spd_atomic,   &dilated_reactive, &lanczos,   &default_reactive, &exposure,
                              &frame_info,   &dilated_depth,    &dilated_motion, &recon_depth};
        for (auto* pair : {&accum, &luma, &upscaled, &history})
            for (Tex& t : *pair) all.push_back(&t);
        return all;
    }

    bool MakeTex(Tex& t, VkFormat format, uint32_t tw, uint32_t th, bool storage, uint32_t levels = 1) {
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
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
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
        if (levels > 1) {
            for (uint32_t m = 0; m < 6; m++) {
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
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        if (vkCreateSampler(dev, &sci, nullptr, &point) != VK_SUCCESS) return false;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        if (vkCreateSampler(dev, &sci, nullptr, &linear) != VK_SUCCESS) return false;
        for (int p = 0; p < kPassCount; p++) {
            const PassDesc& d = Desc(p);
            std::vector<uint32_t> spv;
            std::string err;
            if (!Compile(d.name, false, spv, err)) {
                LOGE("fsr3: %s: %s", d.name, err.c_str());
                return false;
            }
            std::vector<VkDescriptorSetLayoutBinding> b;
            for (const Bind& bind : d.binds) {
                const VkDescriptorType type = bind.kind == kSrv   ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                              : bind.kind == kUav ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                                  : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                b.push_back({bind.binding, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            }
            b.push_back({kBindPoint, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            b.push_back({kBindLinear, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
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
                LOGE("fsr3: %s: pipeline not made (%d)", d.name, int(r));
                return false;
            }
        }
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
        LOGI("fsr3: shaders compiled in %.0f ms",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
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

void DepthToView(float near_plane, float far_plane, float fov_y, float aspect, float out[4]) {
    const float n = std::min(near_plane, far_plane), f = std::max(near_plane, far_plane);
    const float q = f / (n - f);
    out[0] = -q;
    out[1] = q * n;
    const float b = 1.0f / std::tan(0.5f * fov_y), a = b / aspect;
    out[2] = 1.0f / a;
    out[3] = 1.0f / b;
}

float Ratio(uint32_t quality) {
    constexpr float kRatios[] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
    return kRatios[std::min<uint32_t>(quality, 4)];
}

// ffxFsr3UpscalerGetRenderResolutionFromQualityMode
void RenderSize(uint32_t out_w, uint32_t out_h, uint32_t quality, uint32_t& w, uint32_t& h) {
    const float ratio = Ratio(quality);
    w = std::max(uint32_t(float(out_w) / ratio), 1u);
    h = std::max(uint32_t(float(out_h) / ratio), 1u);
}

std::unique_ptr<Upscaler> Upscaler::Make(VkPhysicalDevice gpu, VkDevice dev, VmaAllocator_T* vma) {
    if (!vkCmdPushDescriptorSetKHR) {
        LOGW("fsr3: the device has no push descriptors");
        return nullptr;
    }
    for (VkFormat f : kStorageFormats) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if (f == VK_FORMAT_R32_UINT) need |= VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
        if ((fp.optimalTilingFeatures & need) != need) {
            LOGW("fsr3: the GPU can't store format %d in a shader", int(f));
            return nullptr;
        }
    }
    auto s = std::make_unique<State>();
    s->gpu = gpu;
    s->dev = dev;
    s->vma = vma;
    return std::unique_ptr<Upscaler>(new Upscaler(std::move(s)));
}

Upscaler::Upscaler(std::unique_ptr<State> s) : s_(std::move(s)) {}
Upscaler::~Upscaler() = default;

void Upscaler::Release() { s_->Release(); }
bool Upscaler::Prepare() { return s_->MakePipelines(); }

#ifdef XBE_FSR3_DEBUG
VkFormat Upscaler::DebugImage(VkCommandBuffer cmd, int which, VkBuffer dst, uint32_t& w, uint32_t& h) {
    State& s = *s_;
    Tex* all[] = {&s.dilated_reactive, &s.accum[0], &s.accum[1], &s.dilated_depth, &s.recon_depth,
                  &s.luma[0],          &s.luma[1],  &s.shading_change};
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

// ffxFsr3UpscalerContextGenerateReactiveMask with the parameters AMD's samples give it: tonemapped, the largest
// channel's change, 0.9 past 0.2 and 0 under
bool Upscaler::Reactive(VkCommandBuffer cmd, const XbeDlssImage& opaque, const XbeDlssImage& color,
                        const XbeDlssImage& out, const Timer& timer) {
    State& s = *s_;
    if (!s.compiled || opaque.width != color.width || opaque.height != color.height || out.width != color.width ||
        out.height != color.height)
        return false;
    struct {
        float scale, threshold, binary;
        uint32_t flags;
    } k{1.0f, 0.2f, 0.9f, 1u | 4u | 8u};  // APPLY_TONEMAP | APPLY_THRESHOLD | USE_COMPONENTS_MAX
    const VkDescriptorBufferInfo cb_main = s.Stage(&s.c, sizeof s.c);
    const VkDescriptorBufferInfo cb_reactive = s.Stage(&k, sizeof k);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    const PassDesc& d = Desc(kAutogenReactive);
    std::array<VkDescriptorImageInfo, 10> images{};
    std::array<VkWriteDescriptorSet, 10> writes{};
    uint32_t n = 0;
    for (const Bind& b : d.binds) {
        VkWriteDescriptorSet& w = writes[n];
        w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstBinding = b.binding;
        w.descriptorCount = 1;
        if (b.kind == kCb) {
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w.pBufferInfo = b.res == kCbReactive ? &cb_reactive : &cb_main;
        } else {
            w.descriptorType = b.kind == kSrv ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            images[n] = b.res == kInOpaque       ? VkDescriptorImageInfo{VK_NULL_HANDLE, opaque.view,
                                                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                        : b.res == kReactiveColor ? VkDescriptorImageInfo{VK_NULL_HANDLE, color.view,
                                                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                                                  : VkDescriptorImageInfo{VK_NULL_HANDLE, out.view,
                                                                          VK_IMAGE_LAYOUT_GENERAL};
            w.pImageInfo = &images[n];
        }
        n++;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipes[kAutogenReactive]);
    n = s.AddSamplers(writes.data(), images.data(), n);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.layouts[kAutogenReactive], 0, n, writes.data());
    timer(d.name);
    vkCmdDispatch(cmd, (color.width + 7) / 8, (color.height + 7) / 8, 1);
    timer(nullptr);
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    return true;
}

// fsr3upscalerCreate: its images (FfxInternalResourceDescription's and the shared ones), and their first contents
bool Upscaler::Create(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h) {
    State& s = *s_;
    if (!s.MakePipelines()) return false;
    s.Release();
    const uint32_t w2 = std::max(w / 2, 1u), h2 = std::max(h / 2, 1u);
    const uint32_t spd_levels = uint32_t(std::floor(std::log2(float(std::max(w2, h2))))) + 1;
    bool ok = true;
    for (int i = 0; i < 2; i++) {
        ok = ok && s.MakeTex(s.accum[i], VK_FORMAT_R8_UNORM, w, h, true);
        ok = ok && s.MakeTex(s.luma[i], VK_FORMAT_R16_SFLOAT, w, h, true);
        ok = ok && s.MakeTex(s.upscaled[i], VK_FORMAT_R16G16B16A16_SFLOAT, out_w, out_h, true);
        ok = ok && s.MakeTex(s.history[i], VK_FORMAT_R16G16B16A16_SFLOAT, w, h, true);
    }
    ok = ok && s.MakeTex(s.intermediate, VK_FORMAT_R16_SFLOAT, w, h, true) &&
         s.MakeTex(s.shading_change, VK_FORMAT_R8_UNORM, w2, h2, true) &&
         s.MakeTex(s.new_locks, VK_FORMAT_R8_UNORM, out_w, out_h, true) &&
         s.MakeTex(s.spd_mips, VK_FORMAT_R16G16_SFLOAT, w2, h2, true, spd_levels) &&
         s.MakeTex(s.farthest_mip1, VK_FORMAT_R16_SFLOAT, w2, h2, true) &&
         s.MakeTex(s.spd_atomic, VK_FORMAT_R32_UINT, 1, 1, true) &&
         s.MakeTex(s.dilated_reactive, VK_FORMAT_R8G8B8A8_UNORM, w, h, true) &&
         s.MakeTex(s.lanczos, VK_FORMAT_R16_SNORM, 128, 1, false) &&
         s.MakeTex(s.default_reactive, VK_FORMAT_R8_UNORM, 1, 1, false) &&
         s.MakeTex(s.exposure, VK_FORMAT_R32G32_SFLOAT, 1, 1, false) &&
         s.MakeTex(s.frame_info, VK_FORMAT_R32G32B32A32_SFLOAT, 1, 1, true) &&
         s.MakeTex(s.dilated_depth, VK_FORMAT_R32_SFLOAT, w, h, true) &&
         s.MakeTex(s.dilated_motion, VK_FORMAT_R16G16_SFLOAT, w, h, true) &&
         s.MakeTex(s.recon_depth, VK_FORMAT_R32_UINT, w, h, true);
    // the Lanczos table's 128 weights, through a buffer
    std::array<int16_t, 128> lut{};
    for (uint32_t i = 0; i < 128; i++)
        lut[i] = int16_t(std::lround(Lanczos2(2.0f * float(i) / 127.0f) * 32767.0f));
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
        LOGE("fsr3: its images couldn't be made for %ux%u to %ux%u", w, h, out_w, out_h);
        s.Release();
        return false;
    }
    s.w = w;
    s.h = h;
    s.out_w = out_w;
    s.out_h = out_h;
    // every image GENERAL from here on, where each stays; the read-only ones filled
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
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {128, 1, 1};
    vkCmdCopyBufferToImage(cmd, s.lut_upload, s.lanczos.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    const VkClearColorValue zero{};
    for (Tex* t : s.AllTex()) {
        if (t == &s.lanczos) continue;
        const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1};
        vkCmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    // defaults (fsr3upscalerCreate)
    s.c = {};
    s.c.max_upscale_size[0] = int32_t(out_w);
    s.c.max_upscale_size[1] = int32_t(out_h);
    s.c.velocity_factor = 1.0f;
    s.c.reactiveness_scale = 1.0f;
    s.c.shading_change_scale = 1.0f;
    s.c.accumulation_added_per_frame = 1.0f / 3.0f;
    s.c.min_disocclusion_accumulation = -1.0f / 3.0f;
    s.first = true;
    s.frame_index = 0;
    LOGI("fsr3: upscaling %ux%u to %ux%u", w, h, out_w, out_h);
    return true;
}

// fsr3upscalerDispatch
bool Upscaler::Run(VkCommandBuffer cmd, const Evaluate& e) {
    State& s = *s_;
    if (!s.compiled || !s.w || e.color.width != s.w || e.color.height != s.h || e.output.width != s.out_w ||
        e.output.height != s.out_h)
        return false;
    const bool odd = s.frame_index & 1;
    Tex& accum_read = s.accum[odd ? 1 : 0];
    Tex& accum_write = s.accum[odd ? 0 : 1];
    Tex& upscaled_read = s.upscaled[odd ? 1 : 0];
    Tex& upscaled_write = s.upscaled[odd ? 0 : 1];
    Tex& history_read = s.history[odd ? 1 : 0];
    Tex& history_write = s.history[odd ? 0 : 1];
    Tex& luma_current = s.luma[odd ? 1 : 0];
    Tex& luma_previous = s.luma[odd ? 0 : 1];
    const bool reset = e.reset || s.first;

    // what wrote the inputs and read this upscaler's images last, done before the clears and passes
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
    const VkClearColorValue zero{};
    if (s.first) {
        for (Tex* t : {&s.accum[0], &s.accum[1], &s.luma[0], &s.luma[1]}) clear(*t, zero);
    }
    s.first = false;

    // constants
    Constants& c = s.c;
    const float rw = float(e.color.width), rh = float(e.color.height);
    c.previous_jitter[0] = c.jitter[0];
    c.previous_jitter[1] = c.jitter[1];
    c.jitter[0] = e.jitter[0];
    c.jitter[1] = e.jitter[1];
    c.previous_render_size[0] = c.render_size[0];
    c.previous_render_size[1] = c.render_size[1];
    c.render_size[0] = int32_t(e.color.width);
    c.render_size[1] = int32_t(e.color.height);
    c.max_render_size[0] = int32_t(s.w);
    c.max_render_size[1] = int32_t(s.h);
    std::copy_n(e.depth_to_view, 4, c.device_to_view_depth);
    c.tan_half_fov = e.depth_to_view[2];  // the horizontal's: ndc x 1 across the distance
    c.view_space_to_meters = e.meters_per_unit > 0 ? e.meters_per_unit : 1.0f;
    c.previous_upscale_size[0] = c.upscale_size[0];
    c.previous_upscale_size[1] = c.upscale_size[1];
    c.upscale_size[0] = int32_t(e.output.width);
    c.upscale_size[1] = int32_t(e.output.height);
    c.downscale_factor[0] = rw / float(e.output.width);
    c.downscale_factor[1] = rh / float(e.output.height);
    c.delta_pre_exposure = 1.0f;
    c.motion_vector_scale[0] = e.motion_scale[0] / rw;
    c.motion_vector_scale[1] = e.motion_scale[1] / rh;
    c.motion_vector_jitter_cancellation[0] = c.motion_vector_jitter_cancellation[1] = 0;
    // ffxFsr3UpscalerGetJitterPhaseCount, stepped toward
    const float ratio = float(e.output.width) / rw;
    const int32_t phases = int32_t(8.0f * ratio * ratio);
    if (reset || c.jitter_phase_count == 0) c.jitter_phase_count = float(phases);
    else if (phases > int32_t(c.jitter_phase_count)) c.jitter_phase_count += 1;
    else if (phases < int32_t(c.jitter_phase_count)) c.jitter_phase_count -= 1;
    c.delta_time = std::clamp(e.frame_ms / 1000.0f, 0.0f, 1.0f);
    c.frame_index = reset ? 0.0f : c.frame_index + 1.0f;

    // ffxSpdSetup over the render size
    const uint32_t spd_x = (e.color.width - 1) / 64 + 1, spd_y = (e.color.height - 1) / 64 + 1;
    SpdConstants spd{};
    spd.num_work_groups = spd_x * spd_y;
    spd.mips = uint32_t(std::min(std::floor(std::log2(float(std::max(e.color.width, e.color.height)))), 12.0f));
    spd.render_size[0] = e.color.width;
    spd.render_size[1] = e.color.height;

    // the clears each picture
    if (reset) {
        clear(accum_read, zero);
        clear(s.spd_mips, zero);
        VkClearColorValue info{};
        info.float32[0] = -1.0f;
        info.float32[1] = 1.0f;
        clear(s.frame_info, info);
    }
    VkClearColorValue far_depth{};
    far_depth.uint32[0] = 0x3F800000u;  // 1.0f's bits: the depth kept as a uint, nearest by atomics
    clear(s.recon_depth, far_depth);
    clear(s.spd_atomic, zero);
    clear(s.spd_mips, zero);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);

    const VkDescriptorBufferInfo cb_main = s.Stage(&c, sizeof c);
    const VkDescriptorBufferInfo cb_spd = s.Stage(&spd, sizeof spd);

    // a binding's image as the pass reads or writes it
    auto image = [&](Res r, VkDescriptorImageInfo& info) {
        info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        switch (r) {
            case kInColor: info = {VK_NULL_HANDLE, e.color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; return;
            case kInDepth: info = {VK_NULL_HANDLE, e.depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; return;
            case kInMotion: info = {VK_NULL_HANDLE, e.motion.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; return;
            case kOutput: info.imageView = e.output.view; return;
            case kAccumRead: info.imageView = accum_read.view; return;
            case kAccumWrite: info.imageView = accum_write.view; return;
            case kLumaCurrent: info.imageView = luma_current.view; return;
            case kLumaPrevious: info.imageView = luma_previous.view; return;
            case kUpscaledRead: info.imageView = upscaled_read.view; return;
            case kUpscaledWrite: info.imageView = upscaled_write.view; return;
            case kHistoryRead: info.imageView = history_read.view; return;
            case kHistoryWrite: info.imageView = history_write.view; return;
            case kIntermediate: info.imageView = s.intermediate.view; return;
            case kShadingChange: info.imageView = s.shading_change.view; return;
            case kNewLocks: info.imageView = s.new_locks.view; return;
            case kSpdMips: info.imageView = s.spd_mips.view; return;
            case kFarthestMip1: info.imageView = s.farthest_mip1.view; return;
            case kSpdAtomic: info.imageView = s.spd_atomic.view; return;
            case kDilatedReactive: info.imageView = s.dilated_reactive.view; return;
            case kLanczos: info.imageView = s.lanczos.view; return;
            case kDefaultReactive: info.imageView = s.default_reactive.view; return;
            case kExposure: info.imageView = s.exposure.view; return;
            case kFrameInfo: info.imageView = s.frame_info.view; return;
            case kDilatedDepth: info.imageView = s.dilated_depth.view; return;
            case kDilatedMotion: info.imageView = s.dilated_motion.view; return;
            case kReconDepth: info.imageView = s.recon_depth.view; return;
            case kInReactive: info.imageView = e.reactive.view ? e.reactive.view : s.default_reactive.view; return;
            default:
                if (r >= kSpdMip0 && r <= kSpdMip5) info.imageView = s.spd_mips.mips[r - kSpdMip0];
                return;
        }
    };
    auto dispatch = [&](int pass, uint32_t x, uint32_t y) {
        const PassDesc& d = Desc(pass);
        std::array<VkDescriptorImageInfo, 18> images{};
        std::array<VkWriteDescriptorSet, 18> writes{};
        uint32_t n = 0;
        for (const Bind& b : d.binds) {
            VkWriteDescriptorSet& w = writes[n];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstBinding = b.binding;
            w.descriptorCount = 1;
            if (b.kind == kCb) {
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = b.res == kCbSpd ? &cb_spd : &cb_main;
            } else {
                w.descriptorType = b.kind == kSrv ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                image(b.res, images[n]);
                w.pImageInfo = &images[n];
            }
            n++;
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipes[pass]);
        n = s.AddSamplers(writes.data(), images.data(), n);
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.layouts[pass], 0, n, writes.data());
        e.timer(d.name);
        vkCmdDispatch(cmd, std::max(x, 1u), std::max(y, 1u), 1);
        e.timer(nullptr);
        // the next pass reads what this one wrote
        VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &after, 0, nullptr, 0, nullptr);
    };
    const uint32_t src_x = (e.color.width + 7) / 8, src_y = (e.color.height + 7) / 8;
    const uint32_t dst_x = (e.output.width + 7) / 8, dst_y = (e.output.height + 7) / 8;
    const uint32_t sc_x = (uint32_t(rw * 0.5f) + 7) / 8, sc_y = (uint32_t(rh * 0.5f) + 7) / 8;
    dispatch(kPrepareInputs, src_x, src_y);
    dispatch(kLumaPyramid, spd_x, spd_y);
    dispatch(kShadingChangePyramid, spd_x, spd_y);
    dispatch(kShadingChangePass, sc_x, sc_y);
    dispatch(kPrepareReactivity, src_x, src_y);
    dispatch(kLumaInstability, src_x, src_y);
    dispatch(kAccumulate, dst_x, dst_y);
    // the output for whatever reads it next (the renderer's own barrier moves its layout)
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
    s.frame_index = (s.frame_index + 1) % 16;
    return true;
}

}  // namespace gpu::fsr3
