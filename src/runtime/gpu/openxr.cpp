// VR theater mode through OpenXR, described in gpu/openxr.h.
//
// The loader is opened at run time and its entry points looked up by name (XR_NO_PROTOTYPES), so a build without the
// OpenXR headers, or a machine without the loader, still starts the game on the monitor.
//
// The runtime is XR_KHR_vulkan_enable (not enable2): its instance and device extensions are known from the instance
// and system alone, before the backend's Vulkan instance is made, which is the order the backend's creation has.
#include "gpu/openxr.h"

#if defined(__linux__) && defined(XBE_OPENXR)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <unistd.h>

#include <vulkan/vulkan.h>  // the handles only: VK_NO_PROTOTYPES comes from the build

#define XR_NO_PROTOTYPES
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "core/log.h"

namespace gpu::xr {
namespace {

// a virtual cinema screen about three metres ahead: 3.2 m across, its height the eye's shape
constexpr float kScreenDistance = 3.0f;
constexpr float kScreenWidth = 3.2f;

void* g_lib = nullptr;

// the loader's entry point, then everything loaded through it
PFN_xrGetInstanceProcAddr g_getInstanceProcAddr = nullptr;
PFN_xrCreateInstance g_createInstance = nullptr;
PFN_xrEnumerateInstanceExtensionProperties g_enumerateInstanceExtensionProperties = nullptr;
PFN_xrGetSystem g_getSystem = nullptr;
PFN_xrGetVulkanGraphicsRequirementsKHR g_getVulkanGraphicsRequirementsKHR = nullptr;
PFN_xrGetVulkanInstanceExtensionsKHR g_getVulkanInstanceExtensionsKHR = nullptr;
PFN_xrGetVulkanDeviceExtensionsKHR g_getVulkanDeviceExtensionsKHR = nullptr;
PFN_xrGetVulkanGraphicsDeviceKHR g_getVulkanGraphicsDeviceKHR = nullptr;
PFN_xrCreateSession g_createSession = nullptr;
PFN_xrDestroySession g_destroySession = nullptr;
PFN_xrCreateReferenceSpace g_createReferenceSpace = nullptr;
PFN_xrDestroySpace g_destroySpace = nullptr;
PFN_xrCreateSwapchain g_createSwapchain = nullptr;
PFN_xrDestroySwapchain g_destroySwapchain = nullptr;
PFN_xrEnumerateSwapchainFormats g_enumerateSwapchainFormats = nullptr;
PFN_xrEnumerateSwapchainImages g_enumerateSwapchainImages = nullptr;
PFN_xrAcquireSwapchainImage g_acquireSwapchainImage = nullptr;
PFN_xrWaitSwapchainImage g_waitSwapchainImage = nullptr;
PFN_xrReleaseSwapchainImage g_releaseSwapchainImage = nullptr;
PFN_xrPollEvent g_pollEvent = nullptr;
PFN_xrBeginSession g_beginSession = nullptr;
PFN_xrEndSession g_endSession = nullptr;
PFN_xrWaitFrame g_waitFrame = nullptr;
PFN_xrBeginFrame g_beginFrame = nullptr;
PFN_xrEndFrame g_endFrame = nullptr;
PFN_xrDestroyInstance g_destroyInstance = nullptr;

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
XrSession g_session = XR_NULL_HANDLE;
XrSpace g_space = XR_NULL_HANDLE;
XrSwapchain g_swapchain = XR_NULL_HANDLE;
uint32_t g_swap_w = 0, g_swap_h = 0;
std::vector<XrSwapchainImageVulkanKHR> g_images;

std::vector<std::string> g_instance_ext_storage, g_device_ext_storage;
std::vector<const char*> g_instance_exts, g_device_exts;

bool g_enabled = false;       // --vr, until the runtime says it can't
bool g_instance_ready = false;
bool g_active = false;        // a session is there
bool g_running = false;       // the session is running (READY's xrBeginSession)
bool g_frame_begun = false;
bool g_image_acquired = false;
bool g_should_exit = false;
XrFrameState g_frame = {XR_TYPE_FRAME_STATE};
XrSessionState g_state = XR_SESSION_STATE_UNKNOWN;

template <typename T>
bool Load(XrInstance instance, const char* name, T& fn) {
    return g_getInstanceProcAddr(instance, name, reinterpret_cast<PFN_xrVoidFunction*>(&fn)) == XR_SUCCESS && fn;
}

bool LoadLoader() {
    if (g_getInstanceProcAddr) return true;
    for (const char* name : {"libopenxr_loader.so.1", "libopenxr_loader.so"}) {
        g_lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
        if (g_lib) break;
    }
    if (!g_lib) {
        LOGE("openxr: no loader (libopenxr_loader.so): VR theater mode is off");
        return false;
    }
    g_getInstanceProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(g_lib, "xrGetInstanceProcAddr"));
    if (!g_getInstanceProcAddr) {
        LOGE("openxr: the loader has no xrGetInstanceProcAddr: VR theater mode is off");
        dlclose(g_lib);
        g_lib = nullptr;
        return false;
    }
    return Load(XR_NULL_HANDLE, "xrCreateInstance", g_createInstance) &&
           Load(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", g_enumerateInstanceExtensionProperties);
}

bool LoadInstanceFns() {
    return Load(g_instance, "xrGetSystem", g_getSystem) &&
           Load(g_instance, "xrGetVulkanGraphicsRequirementsKHR", g_getVulkanGraphicsRequirementsKHR) &&
           Load(g_instance, "xrGetVulkanInstanceExtensionsKHR", g_getVulkanInstanceExtensionsKHR) &&
           Load(g_instance, "xrGetVulkanDeviceExtensionsKHR", g_getVulkanDeviceExtensionsKHR) &&
           Load(g_instance, "xrGetVulkanGraphicsDeviceKHR", g_getVulkanGraphicsDeviceKHR) &&
           Load(g_instance, "xrCreateSession", g_createSession) &&
           Load(g_instance, "xrDestroySession", g_destroySession) &&
           Load(g_instance, "xrCreateReferenceSpace", g_createReferenceSpace) &&
           Load(g_instance, "xrDestroySpace", g_destroySpace) &&
           Load(g_instance, "xrCreateSwapchain", g_createSwapchain) &&
           Load(g_instance, "xrDestroySwapchain", g_destroySwapchain) &&
           Load(g_instance, "xrEnumerateSwapchainFormats", g_enumerateSwapchainFormats) &&
           Load(g_instance, "xrEnumerateSwapchainImages", g_enumerateSwapchainImages) &&
           Load(g_instance, "xrAcquireSwapchainImage", g_acquireSwapchainImage) &&
           Load(g_instance, "xrWaitSwapchainImage", g_waitSwapchainImage) &&
           Load(g_instance, "xrReleaseSwapchainImage", g_releaseSwapchainImage) &&
           Load(g_instance, "xrPollEvent", g_pollEvent) && Load(g_instance, "xrBeginSession", g_beginSession) &&
           Load(g_instance, "xrEndSession", g_endSession) && Load(g_instance, "xrWaitFrame", g_waitFrame) &&
           Load(g_instance, "xrBeginFrame", g_beginFrame) && Load(g_instance, "xrEndFrame", g_endFrame) &&
           Load(g_instance, "xrDestroyInstance", g_destroyInstance);
}

// a space separated extension list the runtime asks the Vulkan instance or device for
bool VulkanExtensionList(PFN_xrGetVulkanInstanceExtensionsKHR fn, std::vector<std::string>& storage,
                         std::vector<const char*>& list) {
    uint32_t n = 0;
    if (fn(g_instance, g_system, 0, &n, nullptr) != XR_SUCCESS || !n) return true;  // none
    std::string text(n, '\0');
    if (fn(g_instance, g_system, n, &n, text.data()) != XR_SUCCESS) return false;
    storage.clear();
    size_t at = 0;
    while (at < text.size()) {
        while (at < text.size() && text[at] == ' ') at++;
        size_t end = at;
        while (end < text.size() && text[end] != ' ' && text[end] != '\0') end++;
        if (end > at) storage.emplace_back(text.substr(at, end - at));
        at = end;
    }
    list.clear();
    for (const std::string& s : storage) list.push_back(s.c_str());
    return true;
}

void PollEvents() {
    if (!g_pollEvent || g_instance == XR_NULL_HANDLE) return;
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (g_pollEvent(g_instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto* changed = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
            g_state = changed->state;
            switch (g_state) {
                case XR_SESSION_STATE_READY:
                    if (!g_running) {
                        XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                        begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        if (g_beginSession(g_session, &begin) == XR_SUCCESS) {
                            g_running = true;
                            LOGR("openxr: session running");
                        }
                    }
                    break;
                case XR_SESSION_STATE_STOPPING:
                    if (g_running) {
                        g_endSession(g_session);
                        g_running = false;
                        LOGR("openxr: session stopped");
                    }
                    break;
                case XR_SESSION_STATE_EXITING:
                case XR_SESSION_STATE_LOSS_PENDING:
                    g_should_exit = true;
                    g_running = false;
                    break;
                default: break;
            }
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

void EndFrameWithNoImage() {
    if (!g_frame_begun) return;
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = g_frame.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    end.layerCount = 0;
    end.layers = nullptr;
    g_endFrame(g_session, &end);
    g_frame_begun = false;
}

}  // namespace

void Enable() { g_enabled = true; }
bool Wanted() { return g_enabled; }
bool Active() { return g_active && g_swapchain != XR_NULL_HANDLE; }
uint32_t EyeWidth() { return g_swap_w / 2; }
uint32_t EyeHeight() { return g_swap_h; }

void AppendInstanceExtensions(std::vector<const char*>& exts) {
    if (!g_instance_ready) return;
    exts.insert(exts.end(), g_instance_exts.begin(), g_instance_exts.end());
}

void AppendDeviceExtensions(std::vector<const char*>& exts) {
    if (!g_instance_ready) return;
    exts.insert(exts.end(), g_device_exts.begin(), g_device_exts.end());
}

void* RuntimeDevice(void* vkInstance) {
    if (!g_instance_ready || !g_getVulkanGraphicsDeviceKHR) return nullptr;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    XrResult r = g_getVulkanGraphicsDeviceKHR(g_instance, g_system, static_cast<VkInstance>(vkInstance), &physical);
    if (r != XR_SUCCESS || physical == VK_NULL_HANDLE) {
        LOGE("openxr: no Vulkan device for the runtime (%d): VR theater mode is off", int(r));
        return nullptr;
    }
    return physical;
}

// Launched from a terminal the game has no XR_RUNTIME_JSON (the Steam client sets it for the games it starts) and the
// loader's system runtime list may be empty: fall back to SteamVR's manifest, where it is installed. A system runtime
// that is configured is left alone.
void DiscoverRuntime() {
    if (std::getenv("XR_RUNTIME_JSON")) return;
    if (access("/usr/share/openxr/1/active_runtime.json", F_OK) == 0) return;
    const char* home = std::getenv("HOME");
    if (!home) return;
    for (const char* rel : {"/.local/share/Steam/steamapps/common/SteamVR/steamxr_linux64.json",
                            "/.steam/steam/steamapps/common/SteamVR/steamxr_linux64.json",
                            "/.steam/root/steamapps/common/SteamVR/steamxr_linux64.json"}) {
        const std::string path = std::string(home) + rel;
        if (access(path.c_str(), R_OK) != 0) continue;
        setenv("XR_RUNTIME_JSON", path.c_str(), 0);
        LOGR("openxr: runtime manifest %s", path.c_str());
        return;
    }
}

bool StartInstance() {
    if (!g_enabled) return false;
    if (!LoadLoader()) {
        g_enabled = false;
        return false;
    }
    DiscoverRuntime();
    uint32_t n = 0;
    XrResult r = g_enumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no runtime answers (%d): is SteamVR running? VR theater mode is off", int(r));
        g_enabled = false;
        return false;
    }
    std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
    if (n && g_enumerateInstanceExtensionProperties(nullptr, n, &n, props.data()) != XR_SUCCESS) {
        g_enabled = false;
        return false;
    }
    bool vulkan = false;
    for (uint32_t i = 0; i < n; i++)
        if (!std::strcmp(props[i].extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME)) vulkan = true;
    if (!vulkan) {
        LOGE("openxr: the runtime has no %s: VR theater mode is off", XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
        g_enabled = false;
        return false;
    }
    XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(create.applicationInfo.applicationName, "Conker", XR_MAX_APPLICATION_NAME_SIZE - 1);
    create.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    const char* extensions[] = {XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
    create.enabledExtensionCount = 1;
    create.enabledExtensionNames = extensions;
    r = g_createInstance(&create, &g_instance);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no instance (%d): is SteamVR running? VR theater mode is off", int(r));
        g_instance = XR_NULL_HANDLE;
        g_enabled = false;
        return false;
    }
    if (!LoadInstanceFns()) {
        LOGE("openxr: the runtime lacks a function the mode needs: off");
        Stop();
        g_enabled = false;
        return false;
    }
    XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
    system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    r = g_getSystem(g_instance, &system, &g_system);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no head mounted display (%d): is the headset connected? VR theater mode is off", int(r));
        Stop();
        g_enabled = false;
        return false;
    }
    XrGraphicsRequirementsVulkanKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    r = g_getVulkanGraphicsRequirementsKHR(g_instance, g_system, &requirements);
    if (r != XR_SUCCESS) {
        LOGE("openxr: the runtime has no Vulkan requirements (%d): off", int(r));
        Stop();
        g_enabled = false;
        return false;
    }
    if (!VulkanExtensionList(g_getVulkanInstanceExtensionsKHR, g_instance_ext_storage, g_instance_exts) ||
        !VulkanExtensionList(g_getVulkanDeviceExtensionsKHR, g_device_ext_storage, g_device_exts)) {
        LOGE("openxr: the runtime's Vulkan extensions can't be read: off");
        Stop();
        g_enabled = false;
        return false;
    }
    g_instance_ready = true;
    LOGR("openxr: runtime %s, %zu instance and %zu device Vulkan extensions", "", g_instance_exts.size(),
         g_device_exts.size());
    return true;
}

bool StartSession(void* vkInstance, void* vkPhysicalDevice, void* vkDevice, uint32_t queueFamily, uint32_t queueIndex) {
    if (!g_instance_ready) return false;
    XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    binding.instance = static_cast<VkInstance>(vkInstance);
    binding.physicalDevice = static_cast<VkPhysicalDevice>(vkPhysicalDevice);
    binding.device = static_cast<VkDevice>(vkDevice);
    binding.queueFamilyIndex = queueFamily;
    binding.queueIndex = queueIndex;
    XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
    create.next = &binding;
    create.systemId = g_system;
    XrResult r = g_createSession(g_instance, &create, &g_session);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no session (%d): VR theater mode is off", int(r));
        Stop();
        return false;
    }
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space.poseInReferenceSpace.orientation.w = 1.0f;
    r = g_createReferenceSpace(g_session, &space, &g_space);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no local reference space (%d): off", int(r));
        Stop();
        return false;
    }
    g_active = true;
    LOGR("openxr: session made (queue family %u)", queueFamily);
    return true;
}

bool CreateSwapchain(uint32_t width, uint32_t height, uint32_t& madeWidth, uint32_t& madeHeight, int& format,
                     uint32_t& imageCount) {
    if (!g_active) return false;
    uint32_t n = 0;
    if (g_enumerateSwapchainFormats(g_session, 0, &n, nullptr) != XR_SUCCESS || !n) {
        LOGE("openxr: the runtime lists no swapchain formats");
        return false;
    }
    std::vector<int64_t> formats(n);
    if (g_enumerateSwapchainFormats(g_session, n, &n, formats.data()) != XR_SUCCESS) return false;
    int64_t want = 0;
    for (int64_t candidate : {int64_t(VK_FORMAT_B8G8R8A8_UNORM), int64_t(VK_FORMAT_R8G8B8A8_UNORM),
                              int64_t(VK_FORMAT_B8G8R8A8_SRGB), int64_t(VK_FORMAT_R8G8B8A8_SRGB)}) {
        if (std::find(formats.begin(), formats.end(), candidate) != formats.end()) {
            want = candidate;
            break;
        }
    }
    if (!want) {
        LOGE("openxr: no 8 bit RGBA swapchain format the renderer can draw");
        return false;
    }
    XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    create.format = want;
    create.sampleCount = 1;
    create.width = width;
    create.height = height;
    create.faceCount = 1;
    create.arraySize = 1;
    create.mipCount = 1;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    XrResult r = g_createSwapchain(g_session, &create, &swapchain);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no screen swapchain %ux%u (%d)", width, height, int(r));
        return false;
    }
    uint32_t count = 0;
    if (g_enumerateSwapchainImages(swapchain, 0, &count, nullptr) != XR_SUCCESS || !count) {
        LOGE("openxr: the screen swapchain has no images");
        g_destroySwapchain(swapchain);
        return false;
    }
    g_images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (g_enumerateSwapchainImages(swapchain, count, &count,
                                   reinterpret_cast<XrSwapchainImageBaseHeader*>(g_images.data())) != XR_SUCCESS) {
        g_destroySwapchain(swapchain);
        return false;
    }
    g_swapchain = swapchain;
    g_swap_w = width;
    g_swap_h = height;
    madeWidth = width;
    madeHeight = height;
    format = int(want);
    imageCount = count;
    LOGR("openxr: screen swapchain %ux%u, %u images, format %d", width, height, count, int(want));
    return true;
}

void* SwapchainImage(uint32_t index) {
    if (index >= g_images.size()) return nullptr;
    return g_images[index].image;
}

bool BeginFrame() {
    if (!g_active) return false;
    if (g_should_exit) return false;
    PollEvents();
    if (!g_running) return false;
    if (g_frame_begun) return false;
    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    XrResult r = g_waitFrame(g_session, &wait, &g_frame);
    if (r != XR_SUCCESS) {
        LOG_FIRST(8, "openxr: xrWaitFrame failed (%d)", int(r));
        return false;
    }
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    r = g_beginFrame(g_session, &begin);
    if (r != XR_SUCCESS) {
        LOG_FIRST(8, "openxr: xrBeginFrame failed (%d)", int(r));
        return false;
    }
    g_frame_begun = true;
    return true;
}

bool AcquireImage(uint32_t& index) {
    if (!g_frame_begun) return false;
    if (g_frame.shouldRender == XR_FALSE) {
        EndFrameWithNoImage();
        return false;
    }
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t image = 0;
    XrResult r = g_acquireSwapchainImage(g_swapchain, &acquire, &image);
    if (r != XR_SUCCESS) {
        LOG_FIRST(8, "openxr: xrAcquireSwapchainImage failed (%d)", int(r));
        EndFrameWithNoImage();
        return false;
    }
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    r = g_waitSwapchainImage(g_swapchain, &wait);
    if (r != XR_SUCCESS) {
        LOG_FIRST(8, "openxr: xrWaitSwapchainImage failed (%d)", int(r));
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g_releaseSwapchainImage(g_swapchain, &release);
        EndFrameWithNoImage();
        return false;
    }
    g_image_acquired = true;
    index = image;
    return true;
}

void EndFrame(uint32_t) {
    if (!g_frame_begun) return;
    if (g_image_acquired) {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        XrResult r = g_releaseSwapchainImage(g_swapchain, &release);
        if (r != XR_SUCCESS) LOG_FIRST(8, "openxr: xrReleaseSwapchainImage failed (%d)", int(r));
        g_image_acquired = false;
    }
    // the screen's shape: each eye's half of the SBS image
    const float eye_aspect = g_swap_h ? float(g_swap_w / 2) / float(g_swap_h) : 16.0f / 9.0f;
    XrPosef pose{};
    pose.orientation.w = 1.0f;
    pose.position.x = 0.0f;
    pose.position.y = 0.0f;
    pose.position.z = -kScreenDistance;
    XrCompositionLayerQuad quads[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    for (int eye = 0; eye < 2; eye++) {
        XrCompositionLayerQuad& quad = quads[eye];
        quad.space = g_space;
        quad.eyeVisibility = eye ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
        quad.subImage.swapchain = g_swapchain;
        quad.subImage.imageRect.offset.x = eye ? int32_t(g_swap_w / 2) : 0;
        quad.subImage.imageRect.offset.y = 0;
        quad.subImage.imageRect.extent.width = int32_t(g_swap_w / 2);
        quad.subImage.imageRect.extent.height = int32_t(g_swap_h);
        quad.subImage.imageArrayIndex = 0;
        quad.pose = pose;
        quad.size.width = kScreenWidth;
        quad.size.height = kScreenWidth / eye_aspect;
    }
    const XrCompositionLayerBaseHeader* layers[2] = {
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[0]),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[1]),
    };
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = g_frame.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    end.layerCount = 2;
    end.layers = layers;
    XrResult r = g_endFrame(g_session, &end);
    if (r != XR_SUCCESS) LOG_FIRST(8, "openxr: xrEndFrame failed (%d)", int(r));
    g_frame_begun = false;
}

void Stop() {
    g_frame_begun = false;
    g_image_acquired = false;
    if (g_swapchain != XR_NULL_HANDLE && g_destroySwapchain) g_destroySwapchain(g_swapchain);
    g_swapchain = XR_NULL_HANDLE;
    if (g_space != XR_NULL_HANDLE && g_destroySpace) g_destroySpace(g_space);
    g_space = XR_NULL_HANDLE;
    if (g_session != XR_NULL_HANDLE && g_destroySession) g_destroySession(g_session);
    g_session = XR_NULL_HANDLE;
    if (g_instance != XR_NULL_HANDLE && g_destroyInstance) g_destroyInstance(g_instance);
    g_instance = XR_NULL_HANDLE;
    g_images.clear();
    g_active = g_running = g_instance_ready = false;
    g_enabled = false;
    g_swap_w = g_swap_h = 0;
    if (g_lib) dlclose(g_lib);
    g_lib = nullptr;
    g_getInstanceProcAddr = nullptr;
}

}  // namespace gpu::xr

#else  // no OpenXR headers here: the mode is never wanted

namespace gpu::xr {

void Enable() {}
bool Wanted() { return false; }
bool Active() { return false; }
uint32_t EyeWidth() { return 0; }
uint32_t EyeHeight() { return 0; }
void AppendInstanceExtensions(std::vector<const char*>&) {}
void AppendDeviceExtensions(std::vector<const char*>&) {}
void* RuntimeDevice(void*) { return nullptr; }
bool StartInstance() { return false; }
bool StartSession(void*, void*, void*, uint32_t, uint32_t) { return false; }
bool CreateSwapchain(uint32_t, uint32_t, uint32_t&, uint32_t&, int&, uint32_t&) { return false; }
void* SwapchainImage(uint32_t) { return nullptr; }
bool BeginFrame() { return false; }
bool AcquireImage(uint32_t&) { return false; }
void EndFrame(uint32_t) {}
void Stop() {}

}  // namespace gpu::xr

#endif
