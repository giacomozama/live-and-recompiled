// The DLSS module (gpu/dlss.h): NVIDIA's NGX SDK behind the table the renderer loads. A library of its own, since NGX's
// static library is built for another C++ runtime than the game's (libstdc++ on Linux, Microsoft's on Windows: see
// msvc_runtime.cpp) and is NVIDIA's code under NVIDIA's licence. No C++ library in here either: only C.
#include "gpu/dlss.h"

#ifdef __linux__
#include <dlfcn.h>
#include <stdlib.h>
#include <wchar.h>

#include "retarget.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <initializer_list>

#include "nvsdk_ngx_helpers_dlssg_vk.h"
#include "nvsdk_ngx_helpers_vk.h"

#ifdef _WIN32
#define XBE_DLSS_EXPORT __declspec(dllexport)
#else
#define XBE_DLSS_EXPORT __attribute__((visibility("default")))
#endif

void DlssLogf(const char* fmt, ...);

namespace {

// NGX knows the game by a project id, any GUID for an engine of its own
constexpr const char* kProjectId = "4f6c2a1e-9b3d-4e57-a8c0-6d1f2b7e9a35";
constexpr const char* kEngineVersion = "1";

XbeDlssLog g_log = nullptr;
NVSDK_NGX_FeatureCommonInfo g_common{};
const wchar_t* g_library_dirs[1] = {};
const wchar_t* g_data_dir = L".";
VkDevice g_device = VK_NULL_HANDLE;
bool g_init = false;
NVSDK_NGX_Parameter* g_caps = nullptr;    // what NGX can do on this GPU
// the upscaler's, made and evaluated with: one of each for an eye (stereoscopic 3D keeps a history per eye), the one
// Select chose the one the calls act on
NVSDK_NGX_Parameter* g_params_eye[2] = {};
NVSDK_NGX_Handle* g_feature_eye[2] = {};
int g_eye = 0;
#define g_params g_params_eye[g_eye]
#define g_feature g_feature_eye[g_eye]
bool g_fg_available = false;
unsigned g_fg_multi = 1;  // DLSSG.MultiFrameCountMax
NVSDK_NGX_Parameter* g_fg_params = nullptr;  // frame generation's
NVSDK_NGX_Handle* g_fg_feature = nullptr;

void Log(const char* fmt, ...) {
    if (!g_log) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    g_log(line);
}

// NGX's own lines (hundreds at every start, mostly about config files it doesn't need): only when XBE_DLSS_LOG asks
void NVSDK_CONV NgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    // read each time, not kept in a function static: the MinGW build has no C++ static-init guard here
    if (!g_log || !getenv("XBE_DLSS_LOG")) return;
    char line[512];
    snprintf(line, sizeof(line), "dlss: ngx: %s", message);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    g_log(line);
}

const NVSDK_NGX_FeatureCommonInfo* Common() {
    g_common.PathListInfo.Path = g_library_dirs[0] ? g_library_dirs : nullptr;
    g_common.PathListInfo.Length = g_library_dirs[0] ? 1 : 0;
    g_common.LoggingInfo.LoggingCallback = NgxLog;
    g_common.LoggingInfo.MinimumLoggingLevel =
        getenv("XBE_DLSS_LOG") ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_ON;
    g_common.LoggingInfo.DisableOtherLoggingSinks = true;
    return &g_common;
}

NVSDK_NGX_FeatureDiscoveryInfo Discovery(NVSDK_NGX_Feature feature = NVSDK_NGX_Feature_SuperSampling) {
    NVSDK_NGX_FeatureDiscoveryInfo d{};
    d.SDKVersion = NVSDK_NGX_Version_API;
    d.FeatureID = feature;
    d.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    d.Identifier.v.ProjectDesc.ProjectId = kProjectId;
    d.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
    d.Identifier.v.ProjectDesc.EngineVersion = kEngineVersion;
    d.ApplicationDataPath = g_data_dir;
    d.FeatureInfo = Common();
    return d;
}

// extension names copied out of what NGX hands back
struct Names {
    char text[32][VK_MAX_EXTENSION_NAME_SIZE];
    const char* list[32];
    uint32_t count = 0;
    // the names added, each once
    void Add(uint32_t n, const VkExtensionProperties* p) {
        for (uint32_t i = 0; i < n && count < 32; i++) {
            bool have = false;
            for (uint32_t j = 0; j < count; j++) have = have || strcmp(list[j], p[i].extensionName) == 0;
            if (have) continue;
            snprintf(text[count], sizeof(text[count]), "%s", p[i].extensionName);
            list[count] = text[count];
            count++;
        }
    }
};
Names g_instance_names, g_device_names;

void Setup(XbeDlssLog log, const wchar_t* library_dir, const wchar_t* data_dir) {
    g_log = log;
    g_library_dirs[0] = library_dir;
    g_data_dir = data_dir;
}

int InstanceExtensions(uint32_t* count, const char* const** names) {
    NVSDK_NGX_FeatureDiscoveryInfo d = Discovery();
    uint32_t n = 0;
    VkExtensionProperties* p = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&d, &n, &p);
    if (NVSDK_NGX_FAILED(r)) {
        Log("dlss: no NGX on this system (instance extensions: %08X)", unsigned(r));
        return 0;
    }
    g_instance_names.count = 0;
    g_instance_names.Add(n, p);
    // frame generation's too (no word of it when NGX has none)
    NVSDK_NGX_FeatureDiscoveryInfo dg = Discovery(NVSDK_NGX_Feature_FrameGeneration);
    n = 0;
    p = nullptr;
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&dg, &n, &p))) g_instance_names.Add(n, p);
    *count = g_instance_names.count;
    *names = g_instance_names.list;
    return 1;
}

int DeviceExtensions(VkInstance instance, VkPhysicalDevice gpu, uint32_t* count, const char* const** names) {
    NVSDK_NGX_FeatureDiscoveryInfo d = Discovery();
    uint32_t n = 0;
    VkExtensionProperties* p = nullptr;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, gpu, &d, &n, &p);
    if (NVSDK_NGX_FAILED(r)) {
        Log("dlss: no NGX for this GPU (device extensions: %08X)", unsigned(r));
        return 0;
    }
    g_device_names.count = 0;
    g_device_names.Add(n, p);
    NVSDK_NGX_FeatureDiscoveryInfo dg = Discovery(NVSDK_NGX_Feature_FrameGeneration);
    n = 0;
    p = nullptr;
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, gpu, &dg, &n, &p)))
        g_device_names.Add(n, p);
    *count = g_device_names.count;
    *names = g_device_names.list;
    return 1;
}

void Shutdown();

#ifdef __linux__
// An RTX 30 card (GA10x) is turned away from frame generation by policy, not by what it can do: NGX asks NVML for the
// architecture and its kernels are built for Ada. Answered here as Ada by the NVML shim beside the module, with the
// kernels' sm_86 versions in their place (retarget.cpp); true when that is in place
bool FoolAmpere(VkInstance instance, VkPhysicalDevice gpu, PFN_vkGetInstanceProcAddr gipa) {
    auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
    if (!props) return false;
    VkPhysicalDeviceProperties p{};
    props(gpu, &p);
    if (p.vendorID != 0x10DE || p.deviceID < 0x2200 || p.deviceID >= 0x2600) return false;  // GA102 to GA107
    if (getenv("XBE_NO_AMPERE_FG")) return false;
    char dir[1024] = {};
    if (!g_library_dirs[0] || wcstombs(dir, g_library_dirs[0], sizeof(dir) - 32) == size_t(-1)) return false;
    strcat(dir, "/xbe_nvml_shim.so");
    setenv("XBE_NVML_ARCH", "8", 1);  // NVML_DEVICE_ARCH_ADA
    if (!dlopen(dir, RTLD_NOW | RTLD_GLOBAL)) {
        Log("dlss: no NVML shim beside the game for frame generation on this GPU (%s)", dlerror());
        return false;
    }
    Log("dlss: frame generation asked for as an Ada GPU (GPU %04X)", unsigned(p.deviceID));
    return true;
}
#endif

int Init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
         PFN_vkGetDeviceProcAddr gdpa) {
#ifdef __linux__
    if (FoolAmpere(instance, gpu, gipa)) {
        RetargetStart(86, gipa, gdpa);
        gipa = RetargetGetInstanceProcAddr;
        gdpa = RetargetGetDeviceProcAddr;
    }
#endif
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion,
                                                              g_data_dir, instance, gpu, device, gipa, gdpa, Common(),
                                                              NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) {
        Log("dlss: NGX failed to start (%08X)", unsigned(r));
        return 0;
    }
    g_init = true;
    g_device = device;
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&g_caps);
    if (NVSDK_NGX_FAILED(r)) {
        Log("dlss: NGX has no capabilities to give (%08X)", unsigned(r));
        Shutdown();
        return 0;
    }
    int available = 0, driver = 0;
    unsigned major = 0, minor = 0;
    NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &driver)) &&
        driver) {
        NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
        NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
        Log("dlss: the driver is too old for DLSS, %u.%u or newer needed", major, minor);
    }
    if (!available) {
        int result = 0;
        NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &result);
        Log("dlss: DLSS isn't available on this GPU (%08X)", unsigned(result));
        Shutdown();
        return 0;
    }
    // frame generation: its own answer, the upscaler's not depending on it
    int fg = 0, fg_driver = 0;
    NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_FrameGeneration_Available, &fg);
    if (NVSDK_NGX_SUCCEED(NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &fg_driver)) &&
        fg_driver) {
        NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMajor, &major);
        NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMinor, &minor);
        Log("dlss: the driver is too old for frame generation, %u.%u or newer needed", major, minor);
    }
    if (!fg) {
        int result = 0;
        NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &result);
        Log("dlss: frame generation isn't available on this GPU (%08X)", unsigned(result));
    }
    g_fg_available = fg != 0;
    g_fg_multi = 1;
    if (g_fg_available) {
        unsigned multi = 1;
        if (NVSDK_NGX_SUCCEED(NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &multi)) && multi > 1)
            g_fg_multi = multi;
        Log("dlss: frame generation makes up to %u pictures between two", g_fg_multi);
    }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_AllocateParameters(&g_params_eye[0])) ||
        NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_AllocateParameters(&g_params_eye[1]))) {
        Log("dlss: NGX has no parameters to give");
        Shutdown();
        return 0;
    }
    return 1;
}

NVSDK_NGX_PerfQuality_Value Perf(int quality) {
    switch (quality) {
        case XBE_DLSS_DLAA: return NVSDK_NGX_PerfQuality_Value_DLAA;
        case XBE_DLSS_QUALITY: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        case XBE_DLSS_BALANCED: return NVSDK_NGX_PerfQuality_Value_Balanced;
        case XBE_DLSS_PERFORMANCE: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        default: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    }
}

int RenderSize(uint32_t out_w, uint32_t out_h, int quality, uint32_t* w, uint32_t* h) {
    if (!g_caps) return 0;
    if (quality == XBE_DLSS_DLAA) {
        *w = out_w;
        *h = out_h;
        return 1;
    }
    void* callback = nullptr;
    NVSDK_NGX_Parameter_GetVoidPointer(g_caps, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback);
    if (!callback) return 0;
    NVSDK_NGX_Parameter_SetUI(g_caps, NVSDK_NGX_Parameter_Width, out_w);
    NVSDK_NGX_Parameter_SetUI(g_caps, NVSDK_NGX_Parameter_Height, out_h);
    NVSDK_NGX_Parameter_SetI(g_caps, NVSDK_NGX_Parameter_PerfQualityValue, Perf(quality));
    NVSDK_NGX_Parameter_SetI(g_caps, NVSDK_NGX_Parameter_RTXValue, 0);
    if (NVSDK_NGX_FAILED(reinterpret_cast<PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback>(callback)(g_caps))) return 0;
    unsigned ow = 0, oh = 0;
    NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_OutWidth, &ow);
    NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_OutHeight, &oh);
    if (!ow || !oh) return 0;
    *w = ow;
    *h = oh;
    return 1;
}

void Select(int eye) { g_eye = eye == 1 ? 1 : 0; }

// the selected upscaler released
void Release() {
    if (g_feature) NVSDK_NGX_VULKAN_ReleaseFeature(g_feature);
    g_feature = nullptr;
}

// The preset a mode runs for the network (XbeDlssModel): NVIDIA's pick for the transformer; for the CNN, F (made for
// the ends: the fewest pixels and the most) at DLAA and Ultra Performance, E at the rest
unsigned Preset(int model, int quality) {
    if (model != XBE_DLSS_MODEL_CNN) return NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
    return quality == XBE_DLSS_DLAA || quality == XBE_DLSS_ULTRA_PERFORMANCE ? NVSDK_NGX_DLSS_Hint_Render_Preset_F
                                                                             : NVSDK_NGX_DLSS_Hint_Render_Preset_E;
}

int Create(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h, int quality, int model) {
    if (!g_params) return 0;
    Release();
    const unsigned preset = Preset(model, quality);
    const struct {
        const char* name;
        int quality;
    } modes[] = {{NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, XBE_DLSS_DLAA},
                 {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, XBE_DLSS_QUALITY},
                 {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, XBE_DLSS_BALANCED},
                 {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, XBE_DLSS_PERFORMANCE},
                 {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, XBE_DLSS_ULTRA_PERFORMANCE},
                 {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, XBE_DLSS_QUALITY}};
    for (const auto& m : modes) NVSDK_NGX_Parameter_SetUI(g_params, m.name, Preset(model, m.quality));
    NVSDK_NGX_DLSS_Create_Params p{};
    p.Feature.InWidth = w;
    p.Feature.InHeight = h;
    p.Feature.InTargetWidth = out_w;
    p.Feature.InTargetHeight = out_h;
    p.Feature.InPerfQualityValue = Perf(quality);
    // the picture as the game shows it (no HDR), motion at the render size and without the jitter, exposure DLSS's own
    p.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    NVSDK_NGX_Result r = NGX_VULKAN_CREATE_DLSS_EXT1(g_device, cmd, 1, 1, &g_feature, g_params, &p);
    if (NVSDK_NGX_FAILED(r)) {
        Log("dlss: the upscaler for %ux%u to %ux%u failed (%08X)", w, h, out_w, out_h, unsigned(r));
        g_feature = nullptr;
        return 0;
    }
    Log("dlss: upscaling %ux%u to %ux%u (preset %c)", w, h, out_w, out_h,
        preset ? char('A' + preset - 1) : model == XBE_DLSS_MODEL_CNN ? '?' : 'T');
    return 1;
}

NVSDK_NGX_Resource_VK Resource(const XbeDlssImage& im, bool write) {
    VkImageSubresourceRange range{im.aspect, 0, 1, 0, 1};
    return NVSDK_NGX_Create_ImageView_Resource_VK(im.view, im.image, range, im.format, im.width, im.height, write);
}

int Evaluate(VkCommandBuffer cmd, const XbeDlssEvaluate* e) {
    if (!g_feature) return 0;
    NVSDK_NGX_Resource_VK color = Resource(e->color, false), depth = Resource(e->depth, false),
                          motion = Resource(e->motion, false), output = Resource(e->output, true);
    NVSDK_NGX_VK_DLSS_Eval_Params p{};
    p.Feature.pInColor = &color;
    p.Feature.pInOutput = &output;
    p.pInDepth = &depth;
    p.pInMotionVectors = &motion;
    p.InJitterOffsetX = e->jitter[0];
    p.InJitterOffsetY = e->jitter[1];
    p.InRenderSubrectDimensions.Width = e->color.width;
    p.InRenderSubrectDimensions.Height = e->color.height;
    p.InReset = e->reset;
    p.InMVScaleX = e->motion_scale[0];
    p.InMVScaleY = e->motion_scale[1];
    NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT(cmd, g_feature, g_params, &p);
    if (NVSDK_NGX_FAILED(r)) {
        static int logged = 0;
        if (logged++ < 8) Log("dlss: upscaling failed (%08X)", unsigned(r));
        return 0;
    }
    return 1;
}

int FgAvailable() { return g_fg_available; }
int FgMaxBetween() { return int(g_fg_multi); }

void FgRelease() {
    if (g_fg_feature) NVSDK_NGX_VULKAN_ReleaseFeature(g_fg_feature);
    g_fg_feature = nullptr;
}

int FgCreate(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t w, uint32_t h, VkFormat format) {
    FgRelease();
    if (!g_fg_available) return 0;
    if (!g_fg_params && NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_AllocateParameters(&g_fg_params))) {
        Log("dlss: NGX has no parameters to give for frame generation");
        return 0;
    }
    NVSDK_NGX_DLSSG_Create_Params p{};
    p.Width = w;
    p.Height = h;
    p.NativeBackbufferFormat = unsigned(format);
    p.RenderWidth = render_w;
    p.RenderHeight = render_h;
    p.DynamicResolutionScaling = false;
    // (the HUD kept off the generator is the renderer's own work: no recomposition from NGX's side)
    NVSDK_NGX_Parameter_SetUI(g_fg_params, NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled, 0);
    NVSDK_NGX_Result r = NGX_VK_CREATE_DLSSG(cmd, 1, 1, &g_fg_feature, g_fg_params, &p);
    if (NVSDK_NGX_FAILED(r)) {
        static unsigned told[5];
        const unsigned now[5] = {w, h, render_w, render_h, unsigned(r)};
        if (memcmp(told, now, sizeof(now)) != 0) {
            memcpy(told, now, sizeof(now));
            Log("dlss: frame generation for %ux%u (render %ux%u, format %d) failed (%08X)", w, h, render_w, render_h, int(format),
                unsigned(r));
        }
        g_fg_feature = nullptr;
        return 0;
    }
    Log("dlss: frame generation for %ux%u (render %ux%u, format %d)", w, h, render_w, render_h, int(format));
    return 1;
}

void Matrix(float (&to)[4][4], const float* from) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) to[i][j] = from[i * 4 + j];
}

int FgEvaluate(VkCommandBuffer cmd, const XbeDlssGenerate* g) {
    if (!g_fg_feature) return 0;
    NVSDK_NGX_Resource_VK color = Resource(g->color, false), depth = Resource(g->depth, false),
                          motion = Resource(g->motion, false), output = Resource(g->output, true);
    NVSDK_NGX_VK_DLSSG_Eval_Params p{};
    p.pBackbuffer = &color;
    p.pDepth = &depth;
    p.pMVecs = &motion;
    p.pOutputInterpFrame = &output;
    NVSDK_NGX_DLSSG_Opt_Eval_Params o{};
    o.multiFrameCount = g->count ? g->count : 1;
    o.multiFrameIndex = g->index ? g->index : 1;
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    Matrix(o.cameraViewToClip, g->view_to_clip);
    Matrix(o.clipToCameraView, g->clip_to_view);
    Matrix(o.clipToLensClip, identity);
    // the game gives no world matrices: its motion is dense and has the camera's in it (cameraMotionIncluded), and the
    // picture's own units (a whole picture is 1) are what the scale normalises by
    Matrix(o.clipToPrevClip, identity);
    Matrix(o.prevClipToClip, identity);
    o.jitterOffset[0] = g->jitter[0];
    o.jitterOffset[1] = g->jitter[1];
    o.mvecScale[0] = o.mvecScale[1] = 1.0f;
    o.cameraUp[1] = 1.0f;
    o.cameraRight[0] = 1.0f;
    o.cameraFwd[2] = 1.0f;
    o.cameraNear = g->near_plane;
    o.cameraFar = g->far_plane;
    o.cameraFOV = g->fov_y;
    o.cameraAspectRatio = g->aspect;
    o.colorBuffersHDR = false;
    o.depthInverted = false;
    o.cameraMotionIncluded = true;
    o.reset = g->reset != 0;
    o.notRenderingGameFrames = false;
    o.orthoProjection = false;
    o.motionVectorsInvalidValue = 0.0f;
    o.motionVectorsDilated = false;
    o.menuDetectionEnabled = false;
    NVSDK_NGX_Result r = NGX_VK_EVALUATE_DLSSG(cmd, g_fg_feature, g_fg_params, &p, &o);
    if (NVSDK_NGX_FAILED(r)) {
        static int logged = 0;
        if (logged++ < 8) Log("dlss: frame generation failed (%08X)", unsigned(r));
        return 0;
    }
    return 1;
}

void Shutdown() {
    FgRelease();
    if (g_fg_params) NVSDK_NGX_VULKAN_DestroyParameters(g_fg_params);
    g_fg_params = nullptr;
    g_fg_available = false;
    for (int eye = 0; eye < 2; eye++) {
        g_eye = eye;
        Release();
        if (g_params) NVSDK_NGX_VULKAN_DestroyParameters(g_params);
        g_params = nullptr;
    }
    g_eye = 0;
    if (g_caps) NVSDK_NGX_VULKAN_DestroyParameters(g_caps);
    g_caps = nullptr;
    if (g_init) NVSDK_NGX_VULKAN_Shutdown1(g_device);
    g_init = false;
    g_device = VK_NULL_HANDLE;
}

const XbeDlssApi kApi = {XBE_DLSS_API_VERSION, Setup, InstanceExtensions, DeviceExtensions, Init, RenderSize,
                         Create, Evaluate, Release, Shutdown, FgAvailable, FgCreate, FgEvaluate, FgRelease, FgMaxBetween, Select};

}  // namespace

extern "C" XBE_DLSS_EXPORT const XbeDlssApi* xbe_dlss_api(uint32_t version) {
    return version == XBE_DLSS_API_VERSION ? &kApi : nullptr;
}

void DlssLogf(const char* fmt, ...) {
    if (!g_log) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    g_log(line);
}
