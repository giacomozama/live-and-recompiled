// NVIDIA Streamline for DLSS frame generation (gpu/streamline.h). The interposer's entry points are found by name, so
// nothing here links NVIDIA's code: only its MIT headers are used, for the structures it takes.
#include "gpu/streamline.h"

#if defined(_WIN32) && defined(XBE_STREAMLINE)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>

namespace gpu::streamline {
namespace {

struct Api {
    HMODULE module = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFun_slInit* init = nullptr;
    PFun_slShutdown* shutdown = nullptr;
    PFun_slIsFeatureSupported* supported = nullptr;
    PFun_slGetFeatureRequirements* requirements = nullptr;
    PFun_slGetFeatureFunction* feature_function = nullptr;
    PFun_slGetNewFrameToken* new_token = nullptr;
    PFun_slSetConstants* set_constants = nullptr;
    PFun_slSetTagForFrame* set_tag = nullptr;
    // the features', after the device
    PFun_slDLSSGSetOptions* dlssg_options = nullptr;
    PFun_slDLSSGGetState* dlssg_state = nullptr;
    PFun_slReflexSetOptions* reflex_options = nullptr;
    PFun_slReflexSleep* reflex_sleep = nullptr;
    PFun_slPCLSetMarker* marker = nullptr;
};

Api g_api;
void (*g_log)(const char*) = nullptr;
bool g_started = false, g_ready = false;
Info g_info;
std::string g_driver;
sl::FrameToken* g_token = nullptr;  // the frame being built, and whether a present has used it
bool g_frame_open = false;
bool g_interpolating = false;
uint64_t g_frame_index = 0;
uint32_t g_render_w = 0, g_render_h = 0;
std::wstring g_dir, g_data;

void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* fmt, ...) {
    if (!g_log) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    g_log(b);
}

void SlLog(sl::LogType type, const char* msg) {
    // Streamline's own lines, trimmed of their newline
    std::string s(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    Log("streamline %s: %s", type == sl::LogType::eError ? "error" : type == sl::LogType::eWarn ? "warning" : "info", s.c_str());
}

const char* Why(sl::Result r) {
    switch (r) {
        case sl::Result::eOk: return "ok";
        case sl::Result::eErrorIO: return "IO error";
        case sl::Result::eErrorDriverOutOfDate: return "the NVIDIA driver is too old";
        case sl::Result::eErrorOSOutOfDate: return "Windows is too old";
        case sl::Result::eErrorOSDisabledHWS: return "hardware accelerated GPU scheduling is off";
        case sl::Result::eErrorDeviceNotCreated: return "no device";
        case sl::Result::eErrorNoSupportedAdapterFound: return "no supported GPU";
        case sl::Result::eErrorAdapterNotSupported: return "this GPU isn't supported";
        case sl::Result::eErrorNoPlugins: return "no plugins found beside the game";
        case sl::Result::eErrorVulkanAPI: return "a Vulkan call failed";
        case sl::Result::eErrorFeatureMissing: return "the feature isn't loaded";
        case sl::Result::eErrorFeatureNotSupported: return "the feature isn't supported here";
        case sl::Result::eErrorFeatureFailedToLoad: return "the feature's plugin failed to load";
        case sl::Result::eErrorMissingConstants:
        case sl::Result::eErrorCommonConstantsMissing: return "constants missing";
        case sl::Result::eErrorInvalidParameter: return "invalid parameter";
        case sl::Result::eErrorInvalidIntegration: return "invalid integration";
        case sl::Result::eErrorNotInitialized: return "not initialised";
        case sl::Result::eErrorInitNotCalled: return "init not called";
        default: return "error";
    }
}

template <class T>
bool Find(T*& out, const char* name) {
    out = reinterpret_cast<T*>(reinterpret_cast<void*>(GetProcAddress(g_api.module, name)));
    if (!out) Log("streamline: sl.interposer.dll lacks %s", name);
    return out != nullptr;
}

template <class T>
bool Function(sl::Feature feature, const char* name, T*& out) {
    void* f = nullptr;
    if (g_api.feature_function(feature, name, f) != sl::Result::eOk || !f) {
        Log("streamline: no %s", name);
        return false;
    }
    out = reinterpret_cast<T*>(f);
    return true;
}

sl::float4x4 Matrix(const float* m) {
    sl::float4x4 r;
    for (uint32_t i = 0; i < 4; i++) r.row[i] = sl::float4(m[i * 4], m[i * 4 + 1], m[i * 4 + 2], m[i * 4 + 3]);
    return r;
}

void Mark(sl::PCLMarker m) {
    if (g_api.marker && g_token) g_api.marker(m, *g_token);
}

void Options(bool on) {
    if (!g_api.dlssg_options) return;
    // they stay as set: only a change is passed on (a repeated call in a frame is a warning, and costs a lock)
    static int last = -1;
    static uint32_t last_w = 0, last_h = 0;
    if (last == int(on) && last_w == g_render_w && last_h == g_render_h) return;
    last = int(on);
    last_w = g_render_w;
    last_h = g_render_h;
    sl::DLSSGOptions o{};
    o.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    o.numFramesToGenerate = 1;
    // off keeps its memory: turned on and off by menus and loads, a stutter each time otherwise
    o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    o.mvecDepthWidth = g_render_w;
    o.mvecDepthHeight = g_render_h;
    o.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
    o.enableUserInterfaceRecomposition = sl::Boolean::eFalse;
    const sl::Result r = g_api.dlssg_options(sl::ViewportHandle(0), o);
    static sl::Result told = sl::Result::eOk;
    if (r != sl::Result::eOk && r != told) Log("streamline: DLSS-G options refused: %s", Why(r));
    told = r;
}

}  // namespace

bool Available() { return true; }

bool Start(const std::filesystem::path& dir, const std::filesystem::path& data_dir, void (*log)(const char* line)) {
    g_log = log;
    if (g_started) return true;
    g_dir = dir.wstring();
    g_data = data_dir.wstring();
    g_api.module = LoadLibraryW((dir / L"sl.interposer.dll").c_str());
    if (!g_api.module) {
        Log("streamline: no sl.interposer.dll beside the game (error %lu)", GetLastError());
        return false;
    }
    // every one looked for, so the log names all that are missing
    int missing = 0;
    missing += !Find(g_api.gipa, "vkGetInstanceProcAddr");
    missing += !Find(g_api.init, "slInit");
    missing += !Find(g_api.shutdown, "slShutdown");
    missing += !Find(g_api.supported, "slIsFeatureSupported");
    missing += !Find(g_api.requirements, "slGetFeatureRequirements");
    missing += !Find(g_api.feature_function, "slGetFeatureFunction");
    missing += !Find(g_api.new_token, "slGetNewFrameToken");
    missing += !Find(g_api.set_constants, "slSetConstants");
    missing += !Find(g_api.set_tag, "slSetTagForFrame");
    const bool ok = missing == 0;
    if (!ok) {
        FreeLibrary(g_api.module);
        g_api = {};
        return false;
    }
    static const wchar_t* paths[1];
    paths[0] = g_dir.c_str();
    static const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
    sl::Preferences p{};
    p.showConsole = false;
    p.logLevel = sl::LogLevel::eDefault;
    p.pathsToPlugins = paths;
    p.numPathsToPlugins = 1;
    p.pathToLogsAndData = g_data.c_str();
    p.logMessageCallback = SlLog;
    // frame-based tags (the renderer tags each frame's own); no plugins fetched from NVIDIA's servers
    p.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    p.featuresToLoad = features;
    p.numFeaturesToLoad = uint32_t(std::size(features));
    p.engine = sl::EngineType::eCustom;
    p.engineVersion = "1";
    p.projectId = "6f1d8c52-3b7a-4e0b-9a54-2c8d17e0b4a9";
    p.renderAPI = sl::RenderAPI::eVulkan;
    const sl::Result r = g_api.init(p, sl::kSDKVersion);
    if (r != sl::Result::eOk) {
        Log("streamline: slInit failed: %s (%d)", Why(r), int(r));
        FreeLibrary(g_api.module);
        g_api = {};
        return false;
    }
    g_started = true;
    Log("streamline: started");
    return true;
}

PFN_vkGetInstanceProcAddr InstanceProcAddr() { return g_api.gipa; }
bool Started() { return g_started; }

bool Attach(VkInstance, VkPhysicalDevice gpu, VkDevice) {
    if (!g_started) return false;
    sl::AdapterInfo a{};
    a.vkPhysicalDevice = gpu;
    sl::Result r = g_api.supported(sl::kFeatureDLSS_G, a);
    if (r != sl::Result::eOk) {
        Log("streamline: DLSS frame generation isn't available on this GPU: %s (%d)", Why(r), int(r));
        return false;
    }
    sl::FeatureRequirements req{};
    if (g_api.requirements(sl::kFeatureDLSS_G, req) == sl::Result::eOk) {
        g_info.vsync_off_required = bool(req.flags & sl::FeatureRequirementFlags::eVSyncOffRequired);
        Log("streamline: DLSS-G needs Windows %u.%u.%u (has %u.%u.%u), driver %u.%u.%u (has %u.%u.%u)%s%s",
            req.osVersionRequired.major, req.osVersionRequired.minor, req.osVersionRequired.build,
            req.osVersionDetected.major, req.osVersionDetected.minor, req.osVersionDetected.build,
            req.driverVersionRequired.major, req.driverVersionRequired.minor, req.driverVersionRequired.build,
            req.driverVersionDetected.major, req.driverVersionDetected.minor, req.driverVersionDetected.build,
            g_info.vsync_off_required ? ", V-Sync off" : "",
            bool(req.flags & sl::FeatureRequirementFlags::eHardwareSchedulingRequired) ? ", GPU scheduling on" : "");
        char d[48];
        snprintf(d, sizeof(d), "%u.%u.%u", req.driverVersionDetected.major, req.driverVersionDetected.minor,
                 req.driverVersionDetected.build);
        g_driver = d;
        g_info.driver = g_driver.c_str();
    }
    int missing = 0;
    missing += !Function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_api.dlssg_options);
    missing += !Function(sl::kFeatureDLSS_G, "slDLSSGGetState", g_api.dlssg_state);
    missing += !Function(sl::kFeatureReflex, "slReflexSetOptions", g_api.reflex_options);
    missing += !Function(sl::kFeatureReflex, "slReflexSleep", g_api.reflex_sleep);
    missing += !Function(sl::kFeaturePCL, "slPCLSetMarker", g_api.marker);
    if (missing) return false;
    // Reflex on is required while DLSS-G runs
    sl::ReflexOptions ro{};
    ro.mode = sl::ReflexMode::eLowLatency;
    r = g_api.reflex_options(ro);
    if (r != sl::Result::eOk) {
        Log("streamline: Reflex refused: %s", Why(r));
        return false;
    }
    sl::DLSSGState st{};
    if (g_api.dlssg_state(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) {
        g_info.max_generated = std::max(st.numFramesToGenerateMax, 1u);
        g_info.min_size = st.minWidthOrHeight;
    }
    g_ready = true;
    Log("streamline: DLSS frame generation ready (up to %u picture(s) between frames)", g_info.max_generated);
    return true;
}

bool Ready() { return g_ready; }
Info Describe() { return g_info; }

void BeginFrame(uint64_t index) {
    if (!g_ready) return;
    g_frame_index = index;
    const uint32_t i = uint32_t(index);
    if (g_api.new_token(g_token, &i) != sl::Result::eOk || !g_token) {
        g_token = nullptr;
        return;
    }
    g_frame_open = true;
    g_interpolating = false;
    g_api.reflex_sleep(*g_token);
    Mark(sl::PCLMarker::eSimulationStart);
    Mark(sl::PCLMarker::eSimulationEnd);
    Mark(sl::PCLMarker::eRenderSubmitStart);
}

bool Frame(VkCommandBuffer cmd, bool interpolate, const Image& depth, const Image& motion, const Constants& c) {
    if (!g_ready || !g_token) return false;
    g_render_w = depth.width;
    g_render_h = depth.height;
    g_interpolating = false;
    if (!interpolate) {
        Options(false);
        return true;
    }
    sl::Constants k{};
    k.cameraViewToClip = Matrix(c.view_to_clip);
    k.clipToCameraView = Matrix(c.clip_to_view);
    // no lens distortion, and the frame before's camera taken as this one's: the motion vectors carry the movement
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    k.clipToLensClip = Matrix(identity);
    k.clipToPrevClip = Matrix(identity);
    k.prevClipToClip = Matrix(identity);
    k.jitterOffset = sl::float2(c.jitter[0], c.jitter[1]);
    k.mvecScale = sl::float2(1.0f, 1.0f);  // the picture's own units: a whole picture is 1
    k.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    k.cameraPos = sl::float3(0.0f, 0.0f, 0.0f);
    k.cameraUp = sl::float3(0.0f, 1.0f, 0.0f);
    k.cameraRight = sl::float3(1.0f, 0.0f, 0.0f);
    k.cameraFwd = sl::float3(0.0f, 0.0f, 1.0f);
    k.cameraNear = c.near_plane;
    k.cameraFar = c.far_plane;
    k.cameraFOV = c.fov_y;
    k.cameraAspectRatio = c.aspect;
    k.motionVectorsInvalidValue = 0.0f;
    k.depthInverted = sl::Boolean::eFalse;
    k.cameraMotionIncluded = sl::Boolean::eTrue;
    k.motionVectors3D = sl::Boolean::eFalse;
    k.reset = c.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    k.orthographicProjection = sl::Boolean::eFalse;
    k.motionVectorsDilated = sl::Boolean::eFalse;
    k.motionVectorsJittered = sl::Boolean::eFalse;
    sl::Result r = g_api.set_constants(k, *g_token, sl::ViewportHandle(0));
    if (r != sl::Result::eOk) {
        Log("streamline: constants refused: %s", Why(r));
        Options(false);
        return false;
    }
    auto resource = [](const Image& im) {
        sl::Resource res(sl::ResourceType::eTex2d, reinterpret_cast<void*>(im.image), reinterpret_cast<void*>(im.memory),
                         reinterpret_cast<void*>(im.view), uint32_t(im.layout));
        res.width = im.width;
        res.height = im.height;
        res.nativeFormat = uint32_t(im.format);
        res.mipLevels = 1;
        res.arrayLayers = 1;
        res.flags = 0;
        res.usage = uint32_t(im.usage);
        return res;
    };
    sl::Resource depth_res = resource(depth), motion_res = resource(motion);
    const sl::Extent depth_ext{0, 0, depth.width, depth.height}, motion_ext{0, 0, motion.width, motion.height};
    // valid now only: Streamline copies them, the game's frames after this one drawing into the same images
    const sl::ResourceTag tags[] = {
        sl::ResourceTag(&depth_res, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &depth_ext),
        sl::ResourceTag(&motion_res, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &motion_ext),
    };
    r = g_api.set_tag(*g_token, sl::ViewportHandle(0), tags, uint32_t(std::size(tags)), cmd);
    if (r != sl::Result::eOk) {
        Log("streamline: tags refused: %s", Why(r));
        Options(false);
        return false;
    }
    Options(true);
    g_interpolating = true;
    return true;
}

void Disable() {
    if (g_ready) Options(false);
}

void RenderSubmitted() { Mark(sl::PCLMarker::eRenderSubmitEnd); }

void PresentStart() {
    if (!g_ready) return;
    if (!g_frame_open) {
        // a present with no frame of its own (the held picture again, a fade): a frame token of its own and DLSS-G off
        BeginFrame(g_frame_index + 1);
        Options(false);
    }
    Mark(sl::PCLMarker::ePresentStart);
}

void PresentEnd() {
    if (!g_ready) return;
    Mark(sl::PCLMarker::ePresentEnd);
    g_frame_open = false;
}

State Poll() {
    State s;
    if (!g_ready) return s;
    sl::DLSSGState st{};
    if (g_api.dlssg_state(sl::ViewportHandle(0), st, nullptr) != sl::Result::eOk) return s;
    s.ok = true;
    s.status = uint32_t(st.status);
    s.presented = st.numFramesActuallyPresented;
    return s;
}

void Shutdown() {
    if (!g_started) return;
    g_api.shutdown();
    g_started = g_ready = false;
    g_token = nullptr;
    // the interposer stays loaded: the Vulkan functions the renderer holds point into it until the process ends
}

}  // namespace gpu::streamline

#else

namespace gpu::streamline {
bool Available() { return false; }
bool Start(const std::filesystem::path&, const std::filesystem::path&, void (*)(const char*)) { return false; }
PFN_vkGetInstanceProcAddr InstanceProcAddr() { return nullptr; }
bool Started() { return false; }
bool Attach(VkInstance, VkPhysicalDevice, VkDevice) { return false; }
bool Ready() { return false; }
Info Describe() { return {}; }
void BeginFrame(uint64_t) {}
void Disable() {}
bool Frame(VkCommandBuffer, bool, const Image&, const Image&, const Constants&) { return false; }
void RenderSubmitted() {}
void PresentStart() {}
void PresentEnd() {}
State Poll() { return {}; }
void Shutdown() {}
}  // namespace gpu::streamline

#endif
