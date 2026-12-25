// VR theater mode through OpenXR, described in gpu/openxr.h.
//
// The loader is opened at run time and its entry points looked up by name (XR_NO_PROTOTYPES), so a build without the
// OpenXR headers, or a machine without the loader, still starts the game on the monitor.
//
// The runtime is XR_KHR_vulkan_enable2: it makes the Vulkan instance and device itself, adding the extensions and
// features it needs, and picks the GPU. The screen is one XrCompositionLayerProjection with two views (an eye each),
// a color image and, with XR_KHR_composition_layer_depth, a depth image; the runtime reprojects and motion smooths it.
#include "gpu/openxr.h"

#include "app/app.h"
#include "core/diag.h"

#if defined(__linux__) && defined(XBE_OPENXR)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <unistd.h>

#include <vulkan/vulkan.h>  // the handles only: VK_NO_PROTOTYPES comes from the build

#define XR_NO_PROTOTYPES
#define XR_USE_GRAPHICS_API_VULKAN
#ifdef __ANDROID__
#include <jni.h>
#define XR_USE_PLATFORM_ANDROID  // the loader and the instance are told of the app's VM and activity
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "core/log.h"

namespace gpu::xr {
namespace {

void* g_lib = nullptr;

// the loader's entry point, then everything loaded through it
PFN_xrGetInstanceProcAddr g_getInstanceProcAddr = nullptr;
PFN_xrCreateInstance g_createInstance = nullptr;
PFN_xrEnumerateInstanceExtensionProperties g_enumerateInstanceExtensionProperties = nullptr;
PFN_xrGetSystem g_getSystem = nullptr;
PFN_xrGetVulkanGraphicsRequirements2KHR g_getVulkanGraphicsRequirements2KHR = nullptr;
PFN_xrCreateVulkanInstanceKHR g_createVulkanInstanceKHR = nullptr;
PFN_xrGetVulkanGraphicsDevice2KHR g_getVulkanGraphicsDevice2KHR = nullptr;
PFN_xrCreateVulkanDeviceKHR g_createVulkanDeviceKHR = nullptr;
PFN_xrCreateSession g_createSession = nullptr;
PFN_xrDestroySession g_destroySession = nullptr;
PFN_xrCreateReferenceSpace g_createReferenceSpace = nullptr;
PFN_xrDestroySpace g_destroySpace = nullptr;
PFN_xrEnumerateViewConfigurationViews g_enumerateViewConfigurationViews = nullptr;
PFN_xrLocateViews g_locateViews = nullptr;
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
// the controllers (loaded apart: a runtime without them leaves the screen as it was, the panel unpointed)
PFN_xrStringToPath g_stringToPath = nullptr;
PFN_xrCreateActionSet g_createActionSet = nullptr;
PFN_xrDestroyActionSet g_destroyActionSet = nullptr;
PFN_xrCreateAction g_createAction = nullptr;
PFN_xrSuggestInteractionProfileBindings g_suggestBindings = nullptr;
PFN_xrAttachSessionActionSets g_attachActionSets = nullptr;
PFN_xrCreateActionSpace g_createActionSpace = nullptr;
PFN_xrSyncActions g_syncActions = nullptr;
PFN_xrGetActionStateBoolean g_getBoolean = nullptr;
PFN_xrGetActionStateFloat g_getFloat = nullptr;
PFN_xrGetActionStateVector2f g_getVector2f = nullptr;
PFN_xrGetActionStatePose g_getPose = nullptr;
PFN_xrLocateSpace g_locateSpace = nullptr;
PFN_xrApplyHapticFeedback g_applyHaptic = nullptr;
PFN_xrStopHapticFeedback g_stopHaptic = nullptr;
PFN_xrGetCurrentInteractionProfile g_getProfile = nullptr;
PFN_xrPathToString g_pathToString = nullptr;
void ReportProfiles();

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
XrSession g_session = XR_NULL_HANDLE;
XrSpace g_space = XR_NULL_HANDLE;

// the screen: a color image and a depth image, two layers an eye each
XrSwapchain g_color = XR_NULL_HANDLE;
XrSwapchain g_depth = XR_NULL_HANDLE;
std::vector<XrSwapchainImageVulkanKHR> g_color_images, g_depth_images;
uint32_t g_render_w = 0, g_render_h = 0;  // the projection layer's eye image
// read from the window and game threads (the overlay, the aspect) while the render and presenter threads write them
std::atomic<uint32_t> g_eye_w{0}, g_eye_h{0};          // the picture the frame is composed/laid out at
std::atomic<uint32_t> g_content_w{0}, g_content_h{0};  // the output the render scale is asked for
std::atomic<bool> g_screen{false};                     // the screen's swapchain is made
int g_color_format = 0, g_depth_format = 0;
bool g_have_depth = false;

// the eyes' views for the frame being drawn
XrView g_views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
uint32_t g_view_count = 0;

uint32_t g_acquired_color = 0, g_acquired_depth = 0;

// the menu panel: a quad layer of its own, one array layer, kPanelWidth x kPanelHeight
XrSwapchain g_panel = XR_NULL_HANDLE;
std::vector<XrSwapchainImageVulkanKHR> g_panel_images;
std::atomic<bool> g_panel_wanted{false}, g_panel_on{false};
std::atomic<float> g_panel_distance{1.2f}, g_panel_width{1.5f};
// the menu window's place on the panel (pixels): its left, right and bottom edges; the grab handle hangs under it
// (one lock for the four: the menu thread writes them while the presenter reads, and a frame's bar takes them whole)
std::mutex g_win_lock;
float g_win_x0 = 0.0f, g_win_x1 = 0.0f, g_win_y1 = 0.0f;
bool g_win_set = false;
bool g_panel_placed = false;     // presenter thread: the pose below is where the panel hangs
XrPosef g_panel_pose = {{0, 0, 0, 1}, {0, 0, 0}};
float g_panel_w = 1.5f;          // the placed panel's width, metres
bool g_panel_acquired = false, g_panel_filled = false;
// the controller's ray: a thin quad layer from the hand to where it meets the panel, its own tiny swapchain (cleared
// white by the presenter)
constexpr uint32_t kRaySize = 8;
XrSwapchain g_ray = XR_NULL_HANDLE;
std::vector<XrSwapchainImageVulkanKHR> g_ray_images;
bool g_ray_valid = false;  // presenter thread: the hand points somewhere the ray can be drawn
float g_ray_origin[3] = {}, g_ray_dir[3] = {};
float g_ray_len = 1.5f;
bool g_ray_acquired = false, g_ray_filled = false;
// the grab handle's picture: a pill with the pointer's dot on it, drawn by the CPU into a small image each frame (1 px
// is 1 mm on the quad, which is the handle's whole hit box)
constexpr uint32_t kHandleTexW = 340, kHandleTexH = 90;
XrSwapchain g_handle = XR_NULL_HANDLE;
std::vector<XrSwapchainImageVulkanKHR> g_handle_images;
bool g_handle_acquired = false, g_handle_filled = false;
uint32_t g_handle_cur = 0;
bool (*g_single_player)() = nullptr;
std::atomic<bool> g_grip[2] = {};  // the grips held, for GripHeld
bool g_handle_hot = false, g_handle_down = false;  // the ray is on the handle (or has hold of it), the trigger held
float g_handle_x = 0.0f, g_handle_y = 0.0f;        // where, in its picture's pixels
std::atomic<uint32_t> g_accent{0xFFFFFFFFu};       // the menu's accent, ABGR as ImGui packs it

// the controllers' actions: pointing (aim pose), the trigger and select (the click), a thumbstick or trackpad (scroll),
// and the menu button. Each has a subaction path per hand
struct Input {
    XrActionSet set = XR_NULL_HANDLE;
    XrAction aim = XR_NULL_HANDLE, trigger = XR_NULL_HANDLE, select = XR_NULL_HANDLE, stick = XR_NULL_HANDLE,
             menu = XR_NULL_HANDLE;
    // the game's controller: the face buttons (primary: X / A, secondary: Y / B), the grip, the thumbstick's click and
    // the hand's motor
    XrAction primary = XR_NULL_HANDLE, secondary = XR_NULL_HANDLE, squeeze = XR_NULL_HANDLE, click = XR_NULL_HANDLE,
             haptic = XR_NULL_HANDLE;
    XrPath hand[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrSpace aim_space[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    bool ready = false;
} g_in;
std::mutex g_pointer_lock;
PanelPointer g_pointer;
GamePad g_gamepad;  // under g_pointer_lock
// the right controller's pointing direction as angles, under g_pointer_lock: the yaw is unwrapped (it keeps counting
// past a turn round), so a reader takes differences
struct AimAngles {
    bool tracked = false;
    float yaw = 0.0f, pitch = 0.0f;  // degrees, right and up positive
} g_aim_angles;
float g_aim_wrapped = 0.0f;  // the last yaw as measured, in -180..180
std::atomic<uint16_t> g_haptic[2] = {};  // the game's motors: the left hand's and the right's
std::atomic<uint32_t> g_menu_presses{0};
uint32_t g_menu_seen = 0;

bool g_enabled = false;       // --vr, until the runtime says it can't
bool g_instance_ready = false;
std::atomic<bool> g_active{false};  // a session is there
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
#ifdef __ANDROID__
    // the loader is told of the app before any call but this one: its VM and the activity (as the context), to find the
    // runtime's broker
    PFN_xrInitializeLoaderKHR init = nullptr;
    if (!Load(XR_NULL_HANDLE, "xrInitializeLoaderKHR", init)) {
        LOGE("openxr: the loader has no xrInitializeLoaderKHR: VR theater mode is off");
        return false;
    }
    XrLoaderInitInfoAndroidKHR info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    info.applicationVM = app::AndroidJavaVm();
    info.applicationContext = app::AndroidActivity();
    if (!info.applicationVM || !info.applicationContext) {
        LOGE("openxr: no Java VM or activity to give the loader: VR theater mode is off");
        return false;
    }
    if (XrResult r = init(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&info)); r != XR_SUCCESS) {
        LOGE("openxr: the loader would not start (%d): VR theater mode is off", int(r));
        return false;
    }
#endif
    return Load(XR_NULL_HANDLE, "xrCreateInstance", g_createInstance) &&
           Load(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", g_enumerateInstanceExtensionProperties);
}

bool LoadInstanceFns() {
    return Load(g_instance, "xrGetSystem", g_getSystem) &&
           Load(g_instance, "xrGetVulkanGraphicsRequirements2KHR", g_getVulkanGraphicsRequirements2KHR) &&
           Load(g_instance, "xrCreateVulkanInstanceKHR", g_createVulkanInstanceKHR) &&
           Load(g_instance, "xrGetVulkanGraphicsDevice2KHR", g_getVulkanGraphicsDevice2KHR) &&
           Load(g_instance, "xrCreateVulkanDeviceKHR", g_createVulkanDeviceKHR) &&
           Load(g_instance, "xrCreateSession", g_createSession) &&
           Load(g_instance, "xrDestroySession", g_destroySession) &&
           Load(g_instance, "xrCreateReferenceSpace", g_createReferenceSpace) &&
           Load(g_instance, "xrDestroySpace", g_destroySpace) &&
           Load(g_instance, "xrEnumerateViewConfigurationViews", g_enumerateViewConfigurationViews) &&
           Load(g_instance, "xrLocateViews", g_locateViews) &&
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

void PollEvents() {
    if (!g_pollEvent || g_instance == XR_NULL_HANDLE) return;
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (g_pollEvent(g_instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto* changed = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
            g_state = changed->state;
            LOGR("openxr: session state %d", int(g_state));
            switch (g_state) {
                case XR_SESSION_STATE_READY:
                    if (!g_running) {
                        XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                        begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        if (g_beginSession(g_session, &begin) == XR_SUCCESS) {
                            g_running = true;
                            LOGI("openxr: session running");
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
        else if (event.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) ReportProfiles();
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

// the color and depth swapchains' formats, from the runtime's list
bool PickFormats(int& color, int& depth, bool& haveDepth) {
    uint32_t n = 0;
    if (g_enumerateSwapchainFormats(g_session, 0, &n, nullptr) != XR_SUCCESS || !n) return false;
    std::vector<int64_t> formats(n);
    if (g_enumerateSwapchainFormats(g_session, n, &n, formats.data()) != XR_SUCCESS) return false;
    auto listed = [&](int64_t f) { return std::find(formats.begin(), formats.end(), f) != formats.end(); };
    color = 0;
    // An sRGB format says the image holds sRGB encoded colour, which is what the game's picture is: the compositor then
    // decodes it as it should. A UNORM one is taken as linear by some runtimes and encoded again (washed out, too
    // bright, and past what the gamma setting reaches). XBE_XR_UNORM=1 asks for UNORM first, to compare
    static const bool unorm_first = diag::Env("XBE_XR_UNORM") && *diag::Env("XBE_XR_UNORM") == '1';
    const int64_t srgb[] = {int64_t(VK_FORMAT_B8G8R8A8_SRGB), int64_t(VK_FORMAT_R8G8B8A8_SRGB)};
    const int64_t unorm[] = {int64_t(VK_FORMAT_B8G8R8A8_UNORM), int64_t(VK_FORMAT_R8G8B8A8_UNORM)};
    std::vector<int64_t> order;
    for (int64_t f : unorm_first ? unorm : srgb) order.push_back(f);
    for (int64_t f : unorm_first ? srgb : unorm) order.push_back(f);
    for (int64_t candidate : order) {
        if (listed(candidate)) {
            color = int(candidate);
            break;
        }
    }
    depth = 0;
    for (int64_t candidate : {int64_t(VK_FORMAT_D24_UNORM_S8_UINT), int64_t(VK_FORMAT_D32_SFLOAT),
                              int64_t(VK_FORMAT_D32_SFLOAT_S8_UINT), int64_t(VK_FORMAT_D16_UNORM)}) {
        if (listed(candidate)) {
            depth = int(candidate);
            break;
        }
    }
    haveDepth = depth != 0;
    return color != 0;
}

bool MakeSwapchain(XrSwapchain& out, int64_t format, uint32_t w, uint32_t h, XrSwapchainUsageFlags usage,
                   std::vector<XrSwapchainImageVulkanKHR>& images, uint32_t layers = 2) {
    XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    create.usageFlags = usage;
    create.format = format;
    create.sampleCount = 1;
    create.width = w;
    create.height = h;
    create.faceCount = 1;
    create.arraySize = layers;  // an eye each for the screen
    create.mipCount = 1;
    XrResult r = g_createSwapchain(g_session, &create, &out);
    if (r != XR_SUCCESS && usage != XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) {
        // some runtimes take a color image only as drawn into
        create.usageFlags = usage & ~XrSwapchainUsageFlags(XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
        r = g_createSwapchain(g_session, &create, &out);
    }
    if (r != XR_SUCCESS) {
        LOGE("openxr: no %ux%u swapchain, format %d, usage %llu (%d)", w, h, int(format),
             (unsigned long long)usage, int(r));
        out = XR_NULL_HANDLE;
        return false;
    }
    uint32_t count = 0;
    if (g_enumerateSwapchainImages(out, 0, &count, nullptr) != XR_SUCCESS || !count) {
        g_destroySwapchain(out);
        out = XR_NULL_HANDLE;
        return false;
    }
    images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (g_enumerateSwapchainImages(out, count, &count,
                                   reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())) != XR_SUCCESS) {
        g_destroySwapchain(out);
        out = XR_NULL_HANDLE;
        return false;
    }
    return true;
}

// ---- the panel and the controllers

struct Vec3 {
    float x, y, z;
};
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 Of(const XrVector3f& v) { return {v.x, v.y, v.z}; }
// q rotates v
Vec3 Rotate(const XrQuaternionf& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = Cross(u, v) * 2.0f;
    return v + t * q.w + Cross(u, t);
}
// q's inverse (a unit quaternion's conjugate) rotates v
Vec3 RotateBack(const XrQuaternionf& q, Vec3 v) { return Rotate({-q.x, -q.y, -q.z, q.w}, v); }

// the panel hung in front of the gaze, upright: at the head's height a little lower, turned to face it
void PlacePanel() {
    const Vec3 a = Of(g_views[0].pose.position), b = Of(g_views[1].pose.position);
    const Vec3 head = (a + b) * 0.5f;
    const Vec3 forward = Rotate(g_views[0].pose.orientation, {0, 0, -1});
    float len = std::sqrt(forward.x * forward.x + forward.z * forward.z);
    // looking straight up or down: the way the head's top points says where the gaze would be level
    Vec3 flat = len > 0.2f ? Vec3{forward.x / len, 0, forward.z / len} : Vec3{0, 0, -1};
    if (len <= 0.2f) {
        const Vec3 up = Rotate(g_views[0].pose.orientation, {0, 1, 0});
        const float ul = std::sqrt(up.x * up.x + up.z * up.z);
        if (ul > 0.05f) flat = forward.y < 0 ? Vec3{up.x / ul, 0, up.z / ul} : Vec3{-up.x / ul, 0, -up.z / ul};
    }
    const float distance = g_panel_distance.load();
    g_panel_w = g_panel_width.load();
    const float yaw = std::atan2(-flat.x, -flat.z);  // R_y(yaw) takes (0, 0, -1) to flat
    g_panel_pose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
    g_panel_pose.position = {head.x + flat.x * distance, head.y - 0.08f, head.z + flat.z * distance};
    g_panel_placed = true;
    LOGI("openxr: the menu panel hung %.2f m ahead, %.2f m wide", double(distance), double(g_panel_w));
}

XrPath PathOf(const char* s) {
    XrPath p = XR_NULL_PATH;
    if (g_stringToPath(g_instance, s, &p) != XR_SUCCESS) return XR_NULL_PATH;
    return p;
}

// which input device the runtime gave each hand: a controller's profile, or a hand tracking one
void ReportProfiles() {
    if (!g_getProfile || !g_pathToString || !g_in.ready) return;
    for (int i = 0; i < 2; i++) {
        XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
        char text[XR_MAX_PATH_LENGTH] = "none";
        if (g_getProfile(g_session, g_in.hand[i], &state) == XR_SUCCESS && state.interactionProfile != XR_NULL_PATH) {
            uint32_t n = 0;
            g_pathToString(g_instance, state.interactionProfile, sizeof text, &n, text);
        }
        LOGR("openxr: %s hand input profile: %s", i ? "right" : "left", text);
    }
}

bool LoadInputFns() {
    return Load(g_instance, "xrStringToPath", g_stringToPath) &&
           Load(g_instance, "xrCreateActionSet", g_createActionSet) &&
           Load(g_instance, "xrDestroyActionSet", g_destroyActionSet) &&
           Load(g_instance, "xrCreateAction", g_createAction) &&
           Load(g_instance, "xrSuggestInteractionProfileBindings", g_suggestBindings) &&
           Load(g_instance, "xrAttachSessionActionSets", g_attachActionSets) &&
           Load(g_instance, "xrCreateActionSpace", g_createActionSpace) &&
           Load(g_instance, "xrSyncActions", g_syncActions) &&
           Load(g_instance, "xrGetActionStateBoolean", g_getBoolean) &&
           Load(g_instance, "xrGetActionStateFloat", g_getFloat) &&
           Load(g_instance, "xrGetActionStateVector2f", g_getVector2f) &&
           Load(g_instance, "xrGetActionStatePose", g_getPose) && Load(g_instance, "xrLocateSpace", g_locateSpace) &&
           Load(g_instance, "xrApplyHapticFeedback", g_applyHaptic) &&
           Load(g_instance, "xrStopHapticFeedback", g_stopHaptic) &&
           Load(g_instance, "xrGetCurrentInteractionProfile", g_getProfile) &&
           Load(g_instance, "xrPathToString", g_pathToString);
}

void DestroyInput() {
    for (XrSpace& space : g_in.aim_space) {
        if (space != XR_NULL_HANDLE && g_destroySpace) g_destroySpace(space);
        space = XR_NULL_HANDLE;
    }
    if (g_in.set != XR_NULL_HANDLE && g_destroyActionSet) g_destroyActionSet(g_in.set);
    g_in = {};
}

// The actions and what a controller's controls are bound to them, for the profiles a headset's runtime may know: each
// that it doesn't is just left out. Called once the session is made, before it runs.
void SetUpInput() {
    if (!LoadInputFns()) {
        LOGR("openxr: no input calls: the menu stays on the screen");
        return;
    }
    XrActionSetCreateInfo set{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strcpy(set.actionSetName, "menu");
    std::strcpy(set.localizedActionSetName, "Menu");
    if (g_createActionSet(g_instance, &set, &g_in.set) != XR_SUCCESS) {
        LOGR("openxr: no action set: the menu stays on the screen");
        g_in.set = XR_NULL_HANDLE;
        return;
    }
    g_in.hand[0] = PathOf("/user/hand/left");
    g_in.hand[1] = PathOf("/user/hand/right");
    auto make = [&](XrAction& out, const char* name, const char* localized, XrActionType type) {
        XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
        info.actionType = type;
        std::strcpy(info.actionName, name);
        std::strcpy(info.localizedActionName, localized);
        info.countSubactionPaths = 2;
        info.subactionPaths = g_in.hand;
        return g_createAction(g_in.set, &info, &out) == XR_SUCCESS;
    };
    if (!make(g_in.aim, "aim", "Aim", XR_ACTION_TYPE_POSE_INPUT) ||
        !make(g_in.trigger, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT) ||
        !make(g_in.select, "select", "Select", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(g_in.stick, "scroll", "Scroll", XR_ACTION_TYPE_VECTOR2F_INPUT) ||
        !make(g_in.menu, "menu", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(g_in.primary, "primary", "Lower face button", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(g_in.secondary, "secondary", "Upper face button", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(g_in.squeeze, "squeeze", "Grip", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(g_in.click, "click", "Thumbstick click", XR_ACTION_TYPE_BOOLEAN_INPUT) ||
        !make(g_in.haptic, "haptic", "Vibration", XR_ACTION_TYPE_VIBRATION_OUTPUT)) {
        LOGR("openxr: the actions could not be made: the menu stays on the screen");
        DestroyInput();
        return;
    }
    struct Bind {
        XrAction action;
        std::string path;
    };
    auto suggest = [&](const char* profile, const std::vector<Bind>& binds) {
        std::vector<XrActionSuggestedBinding> list;
        for (const Bind& b : binds) {
            const XrPath path = PathOf(b.path.c_str());
            if (path != XR_NULL_PATH) list.push_back({b.action, path});
        }
        XrInteractionProfileSuggestedBinding info{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        info.interactionProfile = PathOf(profile);
        info.countSuggestedBindings = uint32_t(list.size());
        info.suggestedBindings = list.data();
        const XrResult r = info.interactionProfile == XR_NULL_PATH ? XR_ERROR_PATH_INVALID
                                                                    : g_suggestBindings(g_instance, &info);
        if (r != XR_SUCCESS) LOGR("openxr: no bindings for %s (%d)", profile, int(r));
    };
    // the same aim and trigger on every profile; what scrolls, what opens the menu and where the game's buttons are differs.
    // The game's pad: sticks, trigger and grip as LT/RT and the shoulders, X/Y on the left hand, A/B on the right.
    // The menu is both grips (the left menu button is the system's)
    auto hands = [&](std::vector<Bind>& v, XrAction action, const char* tail) {
        for (const char* hand : {"/user/hand/left/input/", "/user/hand/right/input/"})
            v.push_back({action, std::string(hand) + tail});
    };
    auto motors = [&](std::vector<Bind>& v) {
        v.push_back({g_in.haptic, "/user/hand/left/output/haptic"});
        v.push_back({g_in.haptic, "/user/hand/right/output/haptic"});
    };
    {
        std::vector<Bind> b;
        hands(b, g_in.aim, "aim/pose");
        hands(b, g_in.select, "select/click");
        b.push_back({g_in.secondary, "/user/hand/right/input/menu/click"});
        motors(b);
        suggest("/interaction_profiles/khr/simple_controller", b);
    }
    {
        std::vector<Bind> b;
        hands(b, g_in.aim, "aim/pose");
        hands(b, g_in.trigger, "trigger/value");
        hands(b, g_in.stick, "thumbstick");
        hands(b, g_in.squeeze, "squeeze/value");
        hands(b, g_in.click, "thumbstick/click");
        b.push_back({g_in.primary, "/user/hand/left/input/x/click"});
        b.push_back({g_in.primary, "/user/hand/right/input/a/click"});
        b.push_back({g_in.secondary, "/user/hand/left/input/y/click"});
        b.push_back({g_in.secondary, "/user/hand/right/input/b/click"});
#ifdef __ANDROID__
        // the left menu button (the right one is the system's) opens the menu; only on the headset itself: a PC runtime
        // and its other software use that button
        b.push_back({g_in.menu, "/user/hand/left/input/menu/click"});
#endif
        motors(b);
        suggest("/interaction_profiles/oculus/touch_controller", b);
    }
    {
        std::vector<Bind> b;
        hands(b, g_in.aim, "aim/pose");
        hands(b, g_in.trigger, "trigger/value");
        hands(b, g_in.stick, "thumbstick");
        hands(b, g_in.squeeze, "squeeze/value");
        hands(b, g_in.click, "thumbstick/click");
        hands(b, g_in.primary, "a/click");
        hands(b, g_in.secondary, "b/click");
        motors(b);
        suggest("/interaction_profiles/valve/index_controller", b);
    }
    {
        std::vector<Bind> b;
        hands(b, g_in.aim, "aim/pose");
        hands(b, g_in.trigger, "trigger/value");
        hands(b, g_in.stick, "trackpad");
        hands(b, g_in.squeeze, "squeeze/click");
        hands(b, g_in.primary, "trackpad/click");
        b.push_back({g_in.secondary, "/user/hand/right/input/menu/click"});
        motors(b);
        suggest("/interaction_profiles/htc/vive_controller", b);
    }
    {
        std::vector<Bind> b;
        hands(b, g_in.aim, "aim/pose");
        hands(b, g_in.trigger, "trigger/value");
        hands(b, g_in.stick, "thumbstick");
        hands(b, g_in.squeeze, "squeeze/click");
        hands(b, g_in.click, "thumbstick/click");
        hands(b, g_in.primary, "trackpad/click");
        b.push_back({g_in.secondary, "/user/hand/right/input/menu/click"});
        motors(b);
        suggest("/interaction_profiles/microsoft/motion_controller", b);
    }
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &g_in.set;
    if (g_attachActionSets(g_session, &attach) != XR_SUCCESS) {
        LOGR("openxr: the actions could not be attached: the menu stays on the screen");
        DestroyInput();
        return;
    }
    for (int i = 0; i < 2; i++) {
        XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        info.action = g_in.aim;
        info.subactionPath = g_in.hand[i];
        info.poseInActionSpace.orientation.w = 1.0f;
        if (g_createActionSpace(g_session, &info, &g_in.aim_space[i]) != XR_SUCCESS) {
            LOGR("openxr: no aim space for a hand: the menu stays on the screen");
            DestroyInput();
            return;
        }
    }
    g_in.ready = true;
    ReportProfiles();
    LOGI("openxr: controllers bound (aim, trigger, thumbstick, grip, face buttons, vibration)");
}

// The grab handle hangs under the panel, in its plane: a bar the trigger takes hold of to carry the panel about
// (hit box: 34 cm x 9 cm straight under the panel; the pill drawn in it is smaller)
constexpr float kHandleBoxW = 0.34f, kHandleBoxH = 0.09f;
// the handle's box under the window: its centre's x and its top edge's y, in the panel's plane (metres from its centre).
// Clear of the window's edge (its grips size it, its shadow and frame fall there)
void HandleSpot(float& cx, float& top) {
    float x0 = 0.0f, x1 = float(kPanelWidth), y1 = float(kPanelHeight);
    {
        std::lock_guard lock(g_win_lock);
        if (g_win_set) {
            x0 = std::clamp(g_win_x0, 0.0f, float(kPanelWidth));
            x1 = std::clamp(g_win_x1, x0, float(kPanelWidth));
            y1 = std::clamp(g_win_y1, 0.0f, float(kPanelHeight));
        }
    }
    const float mm = g_panel_w / float(kPanelWidth);  // metres a pixel is
    cx = ((x0 + x1) * 0.5f - float(kPanelWidth) * 0.5f) * mm;
    top = (float(kPanelHeight) * 0.5f - y1) * mm - 0.03f;
}
// the grab: the panel follows the hand's yaw and position while the trigger is held on the handle
bool g_grab = false;
int g_grab_hand = 0;
float g_grab_off[3] = {}, g_grab_len = 1.0f, g_grab_x = 0.0f, g_grab_y = 0.0f;

Vec3 RotY(float a, Vec3 v) {
    const float c = std::cos(a), s = std::sin(a);
    return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
}
// the way an aim pose points, as a yaw about up (the last one kept when it points straight up or down)
float AimYaw(const XrPosef& aim, float previous) {
    const Vec3 f = Rotate(aim.orientation, {0, 0, -1});
    return f.x * f.x + f.z * f.z > 0.04f ? std::atan2(-f.x, -f.z) : previous;
}

// Where a ray from the controller meets the panel, in the panel's pixels; false if it points away from it or off it.
// `handle` says the ray is on the grab handle instead (then false is returned, and distance is the handle's)
bool HitPanel(const XrPosef& aim, float& px, float& py, float* distance = nullptr, bool* handle = nullptr) {
    const Vec3 origin = Of(aim.position), dir = Rotate(aim.orientation, {0, 0, -1});
    const Vec3 center = Of(g_panel_pose.position), normal = Rotate(g_panel_pose.orientation, {0, 0, 1});
    const float denom = Dot(dir, normal);
    if (std::fabs(denom) < 1e-4f) return false;
    const float t = Dot(center - origin, normal) / denom;
    if (t <= 0.0f) return false;
    const Vec3 local = RotateBack(g_panel_pose.orientation, origin + dir * t - center);
    const float height = g_panel_w * 9.0f / 16.0f;
    const float u = local.x / g_panel_w + 0.5f, v = 0.5f - local.y / height;
    if (handle) {
        float cx, top;
        HandleSpot(cx, top);
        if (std::fabs(local.x - cx) <= kHandleBoxW * 0.5f && local.y <= top && local.y >= top - kHandleBoxH) {
            *handle = true;
            g_handle_x = (local.x - cx + kHandleBoxW * 0.5f) * 1000.0f;
            g_handle_y = (top - local.y) * 1000.0f;
            if (distance) *distance = t;
            return false;
        }
    }
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
    px = u * float(kPanelWidth);
    py = v * float(kPanelHeight);
    if (distance) *distance = t;
    return true;
}

XrQuaternionf FromBasis(Vec3 x, Vec3 y, Vec3 z);

// After xrWaitFrame, once a frame: the controllers' state at the frame's display time
void PollInput() {
    g_ray_valid = false;
    g_handle_hot = g_handle_down = false;
    if (!g_in.ready) return;
    PanelPointer now;
    static bool down_before[2] = {}, menu_before = false;
    static int hand = 1;  // the right until the left's trigger is the one pulled
    if (g_state == XR_SESSION_STATE_FOCUSED) {
        XrActiveActionSet active{g_in.set, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        if (g_syncActions(g_session, &sync) == XR_SUCCESS) {
            bool tracked[2] = {}, down[2] = {};
            XrPosef aim[2] = {};
            bool menu = false;
            float scroll = 0.0f;
            float trig[2] = {}, sticks[2][2] = {};
            bool prim[2] = {}, sec[2] = {}, grip[2] = {}, click[2] = {}, live[2] = {};
            for (int i = 0; i < 2; i++) {
                XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
                get.subactionPath = g_in.hand[i];
                get.action = g_in.trigger;
                XrActionStateFloat trigger{XR_TYPE_ACTION_STATE_FLOAT};
                if (g_getFloat(g_session, &get, &trigger) == XR_SUCCESS && trigger.isActive)
                    down[i] = trigger.currentState > (down_before[i] ? 0.4f : 0.6f), trig[i] = trigger.currentState;
                get.action = g_in.select;
                XrActionStateBoolean select{XR_TYPE_ACTION_STATE_BOOLEAN};
                if (g_getBoolean(g_session, &get, &select) == XR_SUCCESS && select.isActive && select.currentState)
                    down[i] = true, trig[i] = 1.0f;
                auto flag = [&](XrAction action, bool& out) {
                    get.action = action;
                    XrActionStateBoolean b{XR_TYPE_ACTION_STATE_BOOLEAN};
                    out = g_getBoolean(g_session, &get, &b) == XR_SUCCESS && b.isActive && b.currentState;
                };
                flag(g_in.primary, prim[i]);
                flag(g_in.secondary, sec[i]);
                flag(g_in.squeeze, grip[i]);
                flag(g_in.click, click[i]);
                get.action = g_in.menu;
                XrActionStateBoolean button{XR_TYPE_ACTION_STATE_BOOLEAN};
                if (g_getBoolean(g_session, &get, &button) == XR_SUCCESS && button.isActive && button.currentState)
                    menu = true;
                get.action = g_in.stick;
                XrActionStateVector2f stick{XR_TYPE_ACTION_STATE_VECTOR2F};
                if (g_getVector2f(g_session, &get, &stick) == XR_SUCCESS && stick.isActive) {
                    sticks[i][0] = stick.currentState.x;
                    sticks[i][1] = stick.currentState.y;
                    if (std::fabs(stick.currentState.y) > 0.2f) scroll += stick.currentState.y;
                }
                get.action = g_in.aim;
                XrActionStatePose pose{XR_TYPE_ACTION_STATE_POSE};
                if (g_getPose(g_session, &get, &pose) == XR_SUCCESS && pose.isActive) {
                    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                    if (g_locateSpace(g_in.aim_space[i], g_space, g_frame.predictedDisplayTime, &loc) == XR_SUCCESS &&
                        (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                        (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                        tracked[i] = true;
                        aim[i] = loc.pose;
                        // tracked, not just valid: a lost hand keeps its last pose valid while it is guessed
                        live[i] = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) &&
                                  (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT);
                    }
                }
            }
            g_grip[0] = grip[0], g_grip[1] = grip[1];
            // both grips open the menu, held a third of a second with both hands tracked: hands that left the view
            // (hand tracking shown as controllers) read as closed fists
            {
                static std::chrono::steady_clock::time_point both_since{};
                static bool counting = false, fired = false;
                // and both in front of the face: a hand out of the headset's view is only guessed at
                bool seen = live[0] && live[1];
                if (seen) {
                    const Vec3 head = (Of(g_views[0].pose.position) + Of(g_views[1].pose.position)) * 0.5f;
                    const Vec3 forward = Rotate(g_views[0].pose.orientation, {0, 0, -1});
                    for (int i = 0; i < 2; i++) {
                        const Vec3 to = Of(aim[i].position) - head;
                        const float len = std::sqrt(Dot(to, to));
                        if (len < 0.05f || Dot(to, forward) < len * 0.766f) seen = false;  // 40 degrees
                    }
                }
                if (grip[0] && grip[1] && seen) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!counting) counting = true, fired = false, both_since = now;
                    if (!fired && now - both_since >= std::chrono::milliseconds(350)) fired = true, menu = true;
                } else {
                    counting = false;
                }
            }
            // the game's controller (not while the menu is up: the controllers point then). The game has no use for black
            // and white, so the grips are the extras: a held left grip turns the left thumbstick into the d-pad and makes
            // the right A / B Start / Back, the right grip is the controller's aim (GripHeld), and both together open the menu
            {
                // left-handed: the hands swap roles, the main hand (right) aims, shoots and has A / B
                const int main = app::Get().vr_left_handed ? 0 : 1, off = 1 - main;
                GamePad pad;
                pad.connected = true;
                if (!g_panel_wanted.load() && !(grip[0] && grip[1])) {
                    auto axis = [](float v) { return int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)); };
                    auto byte = [](float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
                    pad.buttons = uint16_t((click[off] << 6) | (click[main] << 7));
                    pad.rx = axis(sticks[main][0]);
                    pad.ry = axis(sticks[main][1]);
                    pad.analog[6] = byte(trig[off]);
                    pad.analog[7] = byte(trig[main]);
                    if (grip[off]) {
                        const float x = sticks[off][0], y = sticks[off][1];
                        pad.buttons |= uint16_t((y > 0.5f) | ((y < -0.5f) << 1) | ((x < -0.5f) << 2) | ((x > 0.5f) << 3));
                    } else {
                        pad.lx = axis(sticks[off][0]);
                        pad.ly = axis(sticks[off][1]);
                    }
                    if (grip[off]) {
                        pad.buttons |= uint16_t((prim[main] << 4) | (sec[main] << 5));
                    } else {
                        pad.analog[0] = prim[main] ? 0xFF : 0;
                        pad.analog[1] = sec[main] ? 0xFF : 0;
                    }
                    pad.analog[2] = prim[off] ? 0xFF : 0;
                    if (sec[off] && g_single_player && g_single_player()) pad.buttons |= 1 << 4;  // single player: Y is Start
                    else pad.analog[3] = sec[off] ? 0xFF : 0;
                }
                std::lock_guard lock(g_pointer_lock);
                g_gamepad = pad;
            }
            // the right controller's pointing direction, for aiming with it (not while the menu is up)
            {
                std::lock_guard lock(g_pointer_lock);
                const int main = app::Get().vr_left_handed ? 0 : 1;
                if (tracked[main] && !g_panel_wanted.load()) {
                    const Vec3 d = Rotate(aim[main].orientation, {0, 0, -1});
                    constexpr float kDegrees = 57.29578f;
                    const float yaw = std::atan2(d.x, -d.z) * kDegrees;
                    const float pitch = std::asin(std::clamp(d.y, -1.0f, 1.0f)) * kDegrees;
                    float step = yaw - g_aim_wrapped;
                    while (step > 180.0f) step -= 360.0f;
                    while (step < -180.0f) step += 360.0f;
                    g_aim_angles.yaw = g_aim_angles.tracked ? g_aim_angles.yaw + step : yaw;
                    g_aim_angles.pitch = pitch;
                    g_aim_angles.tracked = true;
                    g_aim_wrapped = yaw;
                } else {
                    g_aim_angles.tracked = false;
                }
            }
            // the game's motors, one a hand (a pulse a frame, longer than one, so a stalled frame doesn't cut it short)
            if (g_in.haptic != XR_NULL_HANDLE) {
                static uint16_t last[2] = {};
                for (int i = 0; i < 2; i++) {
                    const uint16_t v = g_panel_wanted.load() ? 0 : g_haptic[i].load();
                    XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
                    info.action = g_in.haptic;
                    info.subactionPath = g_in.hand[i];
                    if (v) {
                        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
                        vib.amplitude = float(v) / 65535.0f;
                        vib.duration = 60000000;  // ns
                        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
                        g_applyHaptic(g_session, &info, reinterpret_cast<XrHapticBaseHeader*>(&vib));
                    } else if (last[i]) {
                        g_stopHaptic(g_session, &info);
                    }
                    last[i] = v;
                }
            }
            if (menu && !menu_before) g_menu_presses.fetch_add(1);
            menu_before = menu;
            // both hands lifted above the head for three seconds seat the viewer where the head is now (the cosy room's
            // seat: the head's place, becomes the armchair's; the height setting biases its height)
            {
                static std::chrono::steady_clock::time_point since;
                static bool lifted = false, spent = false;
                bool both = !g_panel_wanted.load() && app::Get().vr_room && g_view_count == 2 && tracked[0] && tracked[1];
                const Vec3 head = both ? (Of(g_views[0].pose.position) + Of(g_views[1].pose.position)) * 0.5f : Vec3{};
                both = both && aim[0].position.y > head.y + 0.1f && aim[1].position.y > head.y + 0.1f;
                const auto now_t = std::chrono::steady_clock::now();
                if (!both) {
                    lifted = spent = false;
                } else if (!lifted) {
                    lifted = true;
                    since = now_t;
                } else if (!spent && now_t - since >= std::chrono::seconds(3)) {
                    spent = true;  // once for each time the hands go up
                    app::Settings& set = app::Get();
                    set.vr_seat_x = int32_t(std::lround(-head.x * 100.0f));
                    set.vr_seat_base_y = int32_t(std::lround(-head.y * 100.0f));
                    set.vr_seat_z = int32_t(std::lround(head.z * 100.0f));
                    LOGR("openxr: seated at %d, %d, %d cm", set.vr_seat_x, set.vr_seat_base_y, set.vr_seat_z);
                }
            }
            for (int i = 0; i < 2; i++)
                if (down[i] && !down_before[i]) hand = i;
            if (!tracked[hand] && tracked[1 - hand]) hand = 1 - hand;
            if (g_grab) {
                if (!down[g_grab_hand] || !tracked[g_grab_hand] || !g_panel_placed)
                    g_grab = false;
                else
                    hand = g_grab_hand;
            }
            now.tracked = tracked[hand];
            now.scroll = std::clamp(scroll, -1.0f, 1.0f);
            if (now.tracked && g_panel_placed) {
                float t = 0.0f;
                bool on_handle = false;
                now.on = HitPanel(aim[hand], now.x, now.y, &t, &on_handle);
                now.down = down[hand];
                if (!g_grab && on_handle && down[hand] && !down_before[hand]) {
                    g_grab = true;
                    g_grab_hand = hand;
                    // the ray's end on the handle carries the panel: it keeps its place from that point and turns to face the head
                    const Vec3 tip = Of(aim[hand].position) + Rotate(aim[hand].orientation, {0, 0, -1}) * t;
                    const Vec3 off = Of(g_panel_pose.position) - tip;
                    g_grab_x = g_handle_x;
                    g_grab_y = g_handle_y;
                    g_grab_off[0] = off.x;
                    g_grab_off[1] = off.y;
                    g_grab_off[2] = off.z;
                    g_grab_len = t;
                }
                if (g_grab) {
                    const Vec3 tip = Of(aim[hand].position) + Rotate(aim[hand].orientation, {0, 0, -1}) * g_grab_len;
                    const Vec3 pos = tip + Vec3{g_grab_off[0], g_grab_off[1], g_grab_off[2]};
                    g_handle_x = g_grab_x;
                    g_handle_y = g_grab_y;
                    if (g_view_count == 2) {  // turned to face the head, upright
                        const Vec3 head = (Of(g_views[0].pose.position) + Of(g_views[1].pose.position)) * 0.5f;
                        const float yaw = std::atan2(head.x - pos.x, head.z - pos.z);  // R_y(yaw) takes +z to there
                        g_panel_pose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
                    }
                    g_panel_pose.position = {pos.x, pos.y, pos.z};
                    now.on = false;  // the click is the handle's, not the menu's
                    now.down = false;
                    on_handle = true;
                    t = g_grab_len;
                }
                g_handle_hot = on_handle;
                g_handle_down = on_handle && down[hand];
                const Vec3 o = Of(aim[hand].position), d = Rotate(aim[hand].orientation, {0, 0, -1});
                g_ray_origin[0] = o.x + d.x * 0.03f;  // from just in front of the hand
                g_ray_origin[1] = o.y + d.y * 0.03f;
                g_ray_origin[2] = o.z + d.z * 0.03f;
                g_ray_dir[0] = d.x;
                g_ray_dir[1] = d.y;
                g_ray_dir[2] = d.z;
                g_ray_len = std::max(now.on || on_handle ? t - 0.03f : 1.5f, 0.05f);
                g_ray_valid = true;
            }
            std::lock_guard lock(g_pointer_lock);
            now.presses = g_pointer.presses;
            if (now.on && down[hand] && !down_before[hand]) now.presses++;
            g_pointer = now;
            down_before[0] = down[0];
            down_before[1] = down[1];
            return;
        }
    }
    std::lock_guard lock(g_pointer_lock);
    now.presses = g_pointer.presses;
    g_pointer = now;
    down_before[0] = down_before[1] = false;
}

void ReleasePanel() {
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (g_panel_acquired) g_releaseSwapchainImage(g_panel, &release);
    g_panel_acquired = false;
    if (g_ray_acquired) g_releaseSwapchainImage(g_ray, &release);
    g_ray_acquired = false;
    if (g_handle_acquired) g_releaseSwapchainImage(g_handle, &release);
    g_handle_acquired = false;
}

// The handle's picture, premultiplied 8 bit RGBA/BGRA: a pill, faint until the ray is on it, with the pointer's dot
const uint8_t* HandlePixels(uint32_t& bytes) {
    static std::vector<uint8_t> px(size_t(kHandleTexW) * kHandleTexH * 4);
    bytes = uint32_t(px.size());
    const bool bgr = g_color_format == 44 || g_color_format == 50;  // B8G8R8A8
    const float alpha = g_handle_hot ? 0.95f : 0.40f, grey = 0.90f;
    const uint32_t accent = g_accent.load();
    const float ar = float(accent & 255) / 255.0f, ag = float((accent >> 8) & 255) / 255.0f,
                ab = float((accent >> 16) & 255) / 255.0f;
    const float dot_r = g_handle_down ? 5.5f : 7.5f;
    for (uint32_t y = 0; y < kHandleTexH; y++)
        for (uint32_t x = 0; x < kHandleTexW; x++) {
            const float fx = float(x) + 0.5f, fy = float(y) + 0.5f;
            // the pill: 220 x 22 mm, 12 mm under the panel's edge, a segment thickened by its radius
            const float cx = std::clamp(fx, 71.0f, 269.0f);
            const float dx = fx - cx, dy = fy - 23.0f;
            const float cover = std::clamp(0.5f - (std::sqrt(dx * dx + dy * dy) - 11.0f), 0.0f, 1.0f);
            float a = alpha * cover, r = grey * a, g = r, b = r;
            if (g_handle_hot) {
                const float ddx = fx - g_handle_x, ddy = fy - g_handle_y, d = std::sqrt(ddx * ddx + ddy * ddy);
                const float halo = std::clamp(0.5f - (d - (dot_r + 2.0f)), 0.0f, 1.0f) * 0.67f;
                r *= 1.0f - halo, g *= 1.0f - halo, b *= 1.0f - halo;
                a = halo + a * (1.0f - halo);
                const float in = std::clamp(0.5f - (d - dot_r), 0.0f, 1.0f);
                const float cr = g_handle_down ? ar : 1.0f, cg = g_handle_down ? ag : 1.0f,
                            cb = g_handle_down ? ab : 1.0f;
                r = cr * in + r * (1.0f - in);
                g = cg * in + g * (1.0f - in);
                b = cb * in + b * (1.0f - in);
                a = in + a * (1.0f - in);
            }
            uint8_t* o = &px[(size_t(y) * kHandleTexW + x) * 4];
            o[bgr ? 2 : 0] = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[1] = uint8_t(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[bgr ? 0 : 2] = uint8_t(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[3] = uint8_t(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    return px.data();
}

// The ray's quad: from the hand along the pointing direction, as wide as a finger's edge, turned to face the head
// about its own length
// the rotation whose columns are x, y, z
XrQuaternionf FromBasis(Vec3 x, Vec3 y, Vec3 z) {
    const float m00 = x.x, m10 = x.y, m20 = x.z, m01 = y.x, m11 = y.y, m21 = y.z, m02 = z.x, m12 = z.y, m22 = z.z;
    const float trace = m00 + m11 + m22;
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        return {(m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        return {0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s};
    } else if (m11 > m22) {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        return {(m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s};
    }
    const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
    return {(m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s};
}

bool PlaceRay(XrPosef& pose, XrExtent2Df& size) {
    const Vec3 o{g_ray_origin[0], g_ray_origin[1], g_ray_origin[2]}, d{g_ray_dir[0], g_ray_dir[1], g_ray_dir[2]};
    const Vec3 mid = o + d * (g_ray_len * 0.5f);
    const Vec3 head = (Of(g_views[0].pose.position) + Of(g_views[1].pose.position)) * 0.5f;
    const Vec3 h = head - mid;
    Vec3 n = h - d * Dot(h, d);
    const float nl = std::sqrt(Dot(n, n));
    if (nl < 1e-3f) return false;  // looking along the ray
    n = n * (1.0f / nl);
    const Vec3 y = Cross(n, d);  // the columns d, y, n: a rotation
    const XrQuaternionf q = FromBasis(d, y, n);
    pose.orientation = q;
    pose.position = {mid.x, mid.y, mid.z};
    size = {g_ray_len, 0.003f};
    return true;
}

}  // namespace

bool g_held = false;
void Enable() { g_enabled = true; }
void Hold(bool on) { g_held = on; }
bool Wanted() { return g_enabled && !g_held; }
bool Active() { return g_active.load() && g_screen.load(); }
bool Projection() { return g_have_depth; }
uint32_t EyeWidth() { return g_eye_w; }
uint32_t EyeHeight() { return g_eye_h; }
void SetEyeSize(uint32_t width, uint32_t height) { g_eye_w = width; g_eye_h = height; }
uint32_t ContentWidth() { return g_content_w; }
uint32_t ContentHeight() { return g_content_h; }
uint32_t ImageCount() { return uint32_t(g_color_images.size()); }
double FramePeriodMs() { return double(g_frame.predictedDisplayPeriod) / 1e6; }

bool CreateVulkanInstance(void* getInstanceProcAddr, const void* createInfo, void** instance) {
    if (!g_instance_ready || !g_createVulkanInstanceKHR) return false;
    XrVulkanInstanceCreateInfoKHR xci{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xci.systemId = g_system;
    xci.pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
    xci.vulkanCreateInfo = static_cast<const VkInstanceCreateInfo*>(createInfo);
    VkInstance vkInstance = VK_NULL_HANDLE;
    VkResult vkResult = VK_SUCCESS;
    LOGI("openxr: making the Vulkan instance through the runtime");
    XrResult r = g_createVulkanInstanceKHR(g_instance, &xci, &vkInstance, &vkResult);
    LOGI("openxr: Vulkan instance %p (%d, %d)", reinterpret_cast<void*>(vkInstance), int(r), int(vkResult));
    if (r != XR_SUCCESS || vkResult != VK_SUCCESS) {
        LOGE("openxr: no Vulkan instance (%d, %d)", int(r), int(vkResult));
        return false;
    }
    *instance = vkInstance;
    return true;
}

bool CreateVulkanDevice(void* getInstanceProcAddr, void* physicalDevice, const void* createInfo, void** device) {
    if (!g_instance_ready || !g_createVulkanDeviceKHR) return false;
    XrVulkanDeviceCreateInfoKHR xci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xci.systemId = g_system;
    xci.pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
    xci.vulkanPhysicalDevice = static_cast<VkPhysicalDevice>(physicalDevice);
    xci.vulkanCreateInfo = static_cast<const VkDeviceCreateInfo*>(createInfo);
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkResult vkResult = VK_SUCCESS;
    LOGI("openxr: making the Vulkan device through the runtime");
    XrResult r = g_createVulkanDeviceKHR(g_instance, &xci, &vkDevice, &vkResult);
    LOGI("openxr: Vulkan device %p (%d, %d)", reinterpret_cast<void*>(vkDevice), int(r), int(vkResult));
    if (r != XR_SUCCESS || vkResult != VK_SUCCESS) {
        LOGE("openxr: no Vulkan device (%d, %d)", int(r), int(vkResult));
        return false;
    }
    *device = vkDevice;
    return true;
}

void* RuntimeDevice(void* vkInstance) {
    if (!g_instance_ready || !g_getVulkanGraphicsDevice2KHR) return nullptr;
    XrVulkanGraphicsDeviceGetInfoKHR info{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    info.systemId = g_system;
    info.vulkanInstance = static_cast<VkInstance>(vkInstance);
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    LOGI("openxr: asking for the runtime's GPU");
    XrResult r = g_getVulkanGraphicsDevice2KHR(g_instance, &info, &physical);
    LOGI("openxr: GPU %p (%d)", reinterpret_cast<void*>(physical), int(r));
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
#ifdef __ANDROID__
    return;  // the loader asks the system's runtime broker
#endif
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
        LOGI("openxr: runtime manifest %s", path.c_str());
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
    bool vulkan = false, depth = false, android = false;
    for (uint32_t i = 0; i < n; i++) {
#ifdef __ANDROID__
        if (!std::strcmp(props[i].extensionName, XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME)) android = true;
#endif
        if (!std::strcmp(props[i].extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME)) vulkan = true;
        if (!std::strcmp(props[i].extensionName, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME)) depth = true;
    }
    if (!vulkan) {
        LOGE("openxr: the runtime has no %s: VR theater mode is off", XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
        g_enabled = false;
        return false;
    }
    std::vector<const char*> extensions = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    if (depth) extensions.push_back(XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
    XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
#ifdef __ANDROID__
    // the instance of an app is made with its VM and activity
    XrInstanceCreateInfoAndroidKHR android_info{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    if (android) {
        extensions.push_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
        android_info.applicationVM = app::AndroidJavaVm();
        android_info.applicationActivity = app::AndroidActivity();
        create.next = &android_info;
    } else {
        LOGE("openxr: the runtime has no %s: VR theater mode is off", XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
        g_enabled = false;
        return false;
    }
#else
    (void)android;
#endif
    std::strncpy(create.applicationInfo.applicationName, "Live & Recompiled", XR_MAX_APPLICATION_NAME_SIZE - 1);
    create.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    create.enabledExtensionCount = uint32_t(extensions.size());
    create.enabledExtensionNames = extensions.data();
    r = g_createInstance(&create, &g_instance);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no instance (%d): is SteamVR running? VR theater mode is off", int(r));
        g_instance = XR_NULL_HANDLE;
        g_enabled = false;
        return false;
    }
    LOGI("openxr: instance made");
    if (!LoadInstanceFns()) {
        LOGE("openxr: the runtime lacks a function the mode needs: off");
        Stop();
        g_enabled = false;
        return false;
    }
    LOGI("openxr: instance functions loaded");
    XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
    system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    r = g_getSystem(g_instance, &system, &g_system);
    if (r != XR_SUCCESS) {
        LOGE("openxr: no head mounted display (%d): is the headset connected? VR theater mode is off", int(r));
        Stop();
        g_enabled = false;
        return false;
    }
    LOGI("openxr: system %llu", (unsigned long long)g_system);
    XrGraphicsRequirementsVulkanKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    r = g_getVulkanGraphicsRequirements2KHR(g_instance, g_system, &requirements);
    if (r != XR_SUCCESS) {
        LOGE("openxr: the runtime has no Vulkan requirements (%d): off", int(r));
        Stop();
        g_enabled = false;
        return false;
    }
    LOGI("openxr: Vulkan %u.%u to %u.%u wanted", XR_VERSION_MAJOR(requirements.minApiVersionSupported),
         XR_VERSION_MINOR(requirements.minApiVersionSupported), XR_VERSION_MAJOR(requirements.maxApiVersionSupported),
         XR_VERSION_MINOR(requirements.maxApiVersionSupported));
    g_instance_ready = true;
    g_have_depth = depth;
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
    LOGI("openxr: making the session");
    XrResult r = g_createSession(g_instance, &create, &g_session);
    LOGI("openxr: session made (%d)", int(r));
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
    SetUpInput();
    g_active = true;
    LOGI("openxr: session made (queue family %u)", queueFamily);
    return true;
}

bool RecommendedEyeSize(uint32_t& width, uint32_t& height) {
    if (!g_instance_ready || !g_enumerateViewConfigurationViews) return false;
    uint32_t count = 0;
    if (g_enumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count,
                                          nullptr) != XR_SUCCESS ||
        !count)
        return false;
    std::vector<XrViewConfigurationView> views(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if (g_enumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count,
                                          &count, views.data()) != XR_SUCCESS)
        return false;
    width = views[0].recommendedImageRectWidth;
    height = views[0].recommendedImageRectHeight;
    return width && height;
}

bool CreateSwapchain(uint32_t contentWidth, uint32_t contentHeight, uint32_t& madeWidth, uint32_t& madeHeight,
                     int& colorFormat, int& depthFormat, uint32_t& imageCount) {
    if (!g_active) return false;
    g_content_w = contentWidth ? contentWidth : 1920;
    g_content_h = contentHeight ? contentHeight : 1080;
    g_eye_w = g_content_w.load();
    g_eye_h = g_content_h.load();
    uint32_t w = 0, h = 0;
    if (!RecommendedEyeSize(w, h)) w = g_eye_w.load(), h = g_eye_h.load();
    g_render_w = std::clamp<uint32_t>(w, 256, 4096);
    g_render_h = std::clamp<uint32_t>(h, 256, 4096);
    int color = 0, depth = 0;
    bool haveDepth = false;
    if (!PickFormats(color, depth, haveDepth)) {
        LOGE("openxr: no 8 bit RGBA swapchain format the renderer can draw");
        return false;
    }
    g_have_depth = haveDepth;
    if (!MakeSwapchain(g_color, int64_t(color), g_render_w, g_render_h,
                       XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT, g_color_images))
        return false;
    if (g_have_depth) {
        if (!MakeSwapchain(g_depth, int64_t(depth), g_render_w, g_render_h,
                           XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
                           g_depth_images)) {
            LOGE("openxr: no depth swapchain: the screen is drawn without one");
            g_have_depth = false;
            g_depth_images.clear();
        }
    }
    // the menu's panel in the screen's own format (its image is copied into this, a bitwise copy of the same channels)
    if (g_in.ready) {
        if (!MakeSwapchain(g_panel, int64_t(color), kPanelWidth, kPanelHeight,
                           XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                               XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
                           g_panel_images, 1)) {
            LOGR("openxr: no swapchain for the menu panel: the menu stays on the screen");
            g_panel_images.clear();
        } else {
            LOGI("openxr: menu panel swapchain %ux%u, %zu images", kPanelWidth, kPanelHeight, g_panel_images.size());
        }
    }
    if (!g_panel_images.empty() &&
        !MakeSwapchain(g_ray, int64_t(color), kRaySize, kRaySize,
                       XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT, g_ray_images, 1)) {
        LOGR("openxr: no swapchain for the controller's ray: the pointer is a dot on the panel alone");
        g_ray_images.clear();
    }
    if (!g_ray_images.empty() &&
        !MakeSwapchain(g_handle, int64_t(color), kHandleTexW, kHandleTexH,
                       XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
                       g_handle_images, 1)) {
        LOGR("openxr: no swapchain for the menu panel's handle: the panel stays where it hangs");
        g_handle_images.clear();
    }
    g_color_format = color;
    g_depth_format = g_have_depth ? depth : 0;
    madeWidth = g_render_w;
    madeHeight = g_render_h;
    colorFormat = g_color_format;
    depthFormat = g_depth_format;
    imageCount = uint32_t(g_color_images.size());
    LOGI("openxr: screen swapchain %ux%u, %u images, color %d, depth %d%s", g_render_w, g_render_h, imageCount,
         g_color_format, g_depth_format, g_have_depth ? "" : " (none)");
    g_screen = true;
    return true;
}

void SetPanelWanted(bool wanted) { g_panel_wanted = wanted; }
bool PanelWanted() { return g_panel_wanted.load(); }
bool PanelReady() { return g_panel != XR_NULL_HANDLE && g_in.ready && !g_panel_images.empty(); }
void SetPanelOn(bool on) { g_panel_on = on; }
bool PanelOn() { return g_panel_on.load(); }
void SetPanelWindow(float x, float y, float w, float h) {
    std::lock_guard lock(g_win_lock);
    g_win_x0 = x;
    g_win_x1 = x + w;
    g_win_y1 = y + h;
    g_win_set = w > 0.0f && h > 0.0f;
}

void SetPanelSize(float distance, float width) {
    g_panel_distance = distance;
    g_panel_width = width;
}
uint32_t PanelImageCount() { return uint32_t(g_panel_images.size()); }
void* PanelImage(uint32_t index) { return index < g_panel_images.size() ? g_panel_images[index].image : nullptr; }

bool AcquirePanel(uint32_t& index) {
    if (!PanelReady() || !g_frame_begun || !g_image_acquired || !g_panel_placed || !g_panel_wanted.load() ||
        g_panel_acquired)
        return false;
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    uint32_t taken = 0;
    if (g_acquireSwapchainImage(g_panel, &acquire, &taken) != XR_SUCCESS) return false;
    if (g_waitSwapchainImage(g_panel, &wait) != XR_SUCCESS) {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g_releaseSwapchainImage(g_panel, &release);
        return false;
    }
    g_panel_acquired = true;
    g_panel_filled = false;
    index = taken;
    return true;
}

void PanelFilled() { g_panel_filled = true; }

uint32_t RayImageCount() { return uint32_t(g_ray_images.size()); }
void* RayImage(uint32_t index) { return index < g_ray_images.size() ? g_ray_images[index].image : nullptr; }

bool AcquireRay(uint32_t& index) {
    if (g_ray == XR_NULL_HANDLE || g_ray_images.empty() || !g_ray_valid || !g_panel_acquired || g_ray_acquired)
        return false;
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    uint32_t taken = 0;
    if (g_acquireSwapchainImage(g_ray, &acquire, &taken) != XR_SUCCESS) return false;
    if (g_waitSwapchainImage(g_ray, &wait) != XR_SUCCESS) {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g_releaseSwapchainImage(g_ray, &release);
        return false;
    }
    g_ray_acquired = true;
    g_ray_filled = false;
    index = taken;
    // the handle's picture goes with the ray's: no ray, no handle
    if (g_handle != XR_NULL_HANDLE && !g_handle_images.empty() && g_acquireSwapchainImage(g_handle, &acquire, &taken) == XR_SUCCESS) {
        if (g_waitSwapchainImage(g_handle, &wait) == XR_SUCCESS) {
            g_handle_acquired = true;
            g_handle_filled = false;
            g_handle_cur = taken;
        } else {
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            g_releaseSwapchainImage(g_handle, &release);
        }
    }
    return true;
}

void RayFilled() {
    g_ray_filled = true;
    if (g_handle_acquired) g_handle_filled = true;
}
void* HandleImage() { return g_handle_acquired && g_handle_cur < g_handle_images.size() ? g_handle_images[g_handle_cur].image : nullptr; }
const uint8_t* HandleFill(uint32_t& bytes) { return HandlePixels(bytes); }
void SetAccent(uint32_t abgr) { g_accent = abgr; }
uint32_t HandleWidth() { return kHandleTexW; }
uint32_t HandleHeight() { return kHandleTexH; }

PanelPointer GetPanelPointer() {
    std::lock_guard lock(g_pointer_lock);
    return g_pointer;
}

bool GetAimAngles(float& yaw, float& pitch) {
    std::lock_guard lock(g_pointer_lock);
    yaw = g_aim_angles.yaw;
    pitch = g_aim_angles.pitch;
    return g_aim_angles.tracked;
}

void SetSinglePlayerQuery(bool (*query)()) { g_single_player = query; }

bool GripHeld(int hand) { return hand >= 0 && hand < 2 && g_grip[hand].load(); }

bool GetGamePad(GamePad& out) {
    std::lock_guard lock(g_pointer_lock);
    out = g_gamepad;
    return g_gamepad.connected;
}
void SetHaptics(uint16_t left, uint16_t right) {
    g_haptic[0] = left;
    g_haptic[1] = right;
}

bool TakeMenuPress() {
    const uint32_t now = g_menu_presses.load();
    if (now == g_menu_seen) return false;
    g_menu_seen = now;
    return true;
}

void* SwapchainImage(uint32_t index) {
    return index < g_color_images.size() ? g_color_images[index].image : nullptr;
}

void* DepthSwapchainImage(uint32_t index) {
    return index < g_depth_images.size() ? g_depth_images[index].image : nullptr;
}

uint32_t DepthImageIndex() { return g_acquired_depth; }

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
    // XR_FRAME_DISCARDED (a success code) still begins this frame
    if (!XR_SUCCEEDED(r)) {
        LOG_FIRST(8, "openxr: xrBeginFrame failed (%d)", int(r));
        return false;
    }
    g_frame_begun = true;
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locate.displayTime = g_frame.predictedDisplayTime;
    locate.space = g_space;
    XrViewState state{XR_TYPE_VIEW_STATE};
    for (XrView& view : g_views) view = {XR_TYPE_VIEW};
    g_view_count = 2;
    r = g_locateViews(g_session, &locate, &state, 2, &g_view_count, g_views);
    if (r != XR_SUCCESS) {
        LOG_FIRST(8, "openxr: xrLocateViews failed (%d)", int(r));
        g_view_count = 0;
    } else if (!(state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        g_view_count = 0;  // no pose yet: a black frame, not a screen drawn from a zeroed pose
    } else {
        for (uint32_t i = 0; i < g_view_count && i < 2; i++) {
            const XrFovf& f = g_views[i].fov;
            if (!(f.angleRight > f.angleLeft && f.angleUp > f.angleDown)) g_view_count = 0;
        }
    }
    if (g_panel_wanted.load()) {
        if (!g_panel_placed && g_view_count == 2) PlacePanel();
    } else {
        g_panel_placed = false;
    }
    PollInput();
    static bool logged_period = false;
    if (!logged_period && g_frame.predictedDisplayPeriod > 0) {
        logged_period = true;
        LOGI("openxr: the headset's frame %.2f ms (%.1f Hz)", double(g_frame.predictedDisplayPeriod) / 1e6,
             1e9 / double(g_frame.predictedDisplayPeriod));
    }
    return true;
}

bool EyeViews(EyeView* out, uint32_t count) {
    if (!out || g_view_count < 2) return false;
    for (uint32_t i = 0; i < count && i < g_view_count; i++) {
        const XrView& v = g_views[i];
        out[i].position[0] = v.pose.position.x;
        out[i].position[1] = v.pose.position.y;
        out[i].position[2] = v.pose.position.z;
        out[i].orientation[0] = v.pose.orientation.x;
        out[i].orientation[1] = v.pose.orientation.y;
        out[i].orientation[2] = v.pose.orientation.z;
        out[i].orientation[3] = v.pose.orientation.w;
        out[i].angleLeft = v.fov.angleLeft;
        out[i].angleRight = v.fov.angleRight;
        out[i].angleUp = v.fov.angleUp;
        out[i].angleDown = v.fov.angleDown;
    }
    return true;
}

float ScreenPixelsAcross(float width, float distance) {
    if (g_view_count < 2 || !g_render_w || width <= 0 || distance <= 0) return 0.0f;
    // the projection layer is linear in the tangent of the angle: the screen's half width over its distance is the
    // tangent of its edge, the image's width the span of the two edge tangents of the frustum
    const XrFovf& f = g_views[0].fov;
    const float span = std::tan(f.angleRight) - std::tan(f.angleLeft);
    if (!(span > 0)) return 0.0f;
    return float(g_render_w) * (width / distance) / span;
}

bool AcquireImage(uint32_t& index) {
    if (!g_frame_begun || !g_view_count) {
        EndFrameWithNoImage();
        return false;
    }
    if (g_frame.shouldRender == XR_FALSE) {
        EndFrameWithNoImage();
        return false;
    }
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    uint32_t color = 0;
    XrResult r = g_acquireSwapchainImage(g_color, &acquire, &color);
    const bool taken = r == XR_SUCCESS;  // image 0 is an image too: whether it was taken, not its index
    if (taken) r = g_waitSwapchainImage(g_color, &wait);
    if (r != XR_SUCCESS) {
        LOG_FIRST(8, "openxr: the screen image failed (%d)", int(r));
        if (taken) {
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            g_releaseSwapchainImage(g_color, &release);
        }
        EndFrameWithNoImage();
        return false;
    }
    g_acquired_color = color;
    if (g_have_depth) {
        uint32_t depth = 0;
        r = g_acquireSwapchainImage(g_depth, &acquire, &depth);
        const bool depth_taken = r == XR_SUCCESS;
        if (depth_taken) r = g_waitSwapchainImage(g_depth, &wait);
        if (r != XR_SUCCESS) {
            LOG_FIRST(8, "openxr: the depth image failed (%d)", int(r));
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            g_releaseSwapchainImage(g_color, &release);
            if (depth_taken) g_releaseSwapchainImage(g_depth, &release);
            EndFrameWithNoImage();
            return false;
        }
        g_acquired_depth = depth;
    }
    g_image_acquired = true;
    index = color;
    return true;
}

void EndFrame(uint32_t) {
    if (!g_frame_begun) return;
    const bool panel = g_panel_acquired && g_panel_filled;
    const bool ray_drawn = panel && g_ray_acquired && g_ray_filled;
    const bool handle_drawn = ray_drawn && g_handle_acquired && g_handle_filled;
    ReleasePanel();
    if (g_image_acquired) {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g_releaseSwapchainImage(g_color, &release);
        if (g_have_depth) g_releaseSwapchainImage(g_depth, &release);
        g_image_acquired = false;
    }
    if (!g_view_count) {
        // no eyes: a black frame, the session kept alive
        EndFrameWithNoImage();
        return;
    }
    XrCompositionLayerDepthInfoKHR depth[2] = {{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR},
                                               {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR}};
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    for (int eye = 0; eye < 2; eye++) {
        const uint32_t i = std::min<uint32_t>(uint32_t(eye), g_view_count - 1);
        views[eye].pose = g_views[i].pose;
        views[eye].fov = g_views[i].fov;
        views[eye].subImage.swapchain = g_color;
        views[eye].subImage.imageRect.offset = {0, 0};
        views[eye].subImage.imageRect.extent = {int32_t(g_render_w), int32_t(g_render_h)};
        views[eye].subImage.imageArrayIndex = uint32_t(eye);
        // XBE_XR_NO_DEPTH=1: no depth layer, to tell a compositor's reprojection from the picture's own 3D
        static const bool want_depth = !(diag::Env("XBE_XR_NO_DEPTH") && *diag::Env("XBE_XR_NO_DEPTH") == '1');
        views[eye].next = g_have_depth && want_depth ? &depth[eye] : nullptr;
        if (g_have_depth) {
            depth[eye].subImage.swapchain = g_depth;
            depth[eye].subImage.imageRect = views[eye].subImage.imageRect;
            depth[eye].subImage.imageArrayIndex = uint32_t(eye);
            depth[eye].minDepth = 0.0f;
            depth[eye].maxDepth = 1.0f;
            depth[eye].nearZ = kNear;
            depth[eye].farZ = kFar;
        }
    }
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.space = g_space;
    projection.viewCount = 2;
    projection.views = views;
    // the menu's panel over the screen: premultiplied (the overlay is drawn over transparent), in front of both eyes
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = g_space;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = g_panel;
    quad.subImage.imageRect.offset = {0, 0};
    quad.subImage.imageRect.extent = {int32_t(kPanelWidth), int32_t(kPanelHeight)};
    quad.subImage.imageArrayIndex = 0;
    quad.pose = g_panel_pose;
    quad.size = {g_panel_w, g_panel_w * 9.0f / 16.0f};
    XrCompositionLayerQuad ray{XR_TYPE_COMPOSITION_LAYER_QUAD};
    ray.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    ray.space = g_space;
    ray.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    ray.subImage.swapchain = g_ray;
    ray.subImage.imageRect.offset = {0, 0};
    ray.subImage.imageRect.extent = {int32_t(kRaySize), int32_t(kRaySize)};
    ray.subImage.imageArrayIndex = 0;
    const bool with_ray = ray_drawn && PlaceRay(ray.pose, ray.size);
    // the grab handle: the ray's grey swapchain stretched into a bar under the panel
    XrCompositionLayerQuad handle = ray;
    handle.subImage.swapchain = g_handle;
    handle.subImage.imageRect.extent = {int32_t(kHandleTexW), int32_t(kHandleTexH)};
    handle.pose.orientation = g_panel_pose.orientation;
    {
        float cx, top;
        HandleSpot(cx, top);
        const Vec3 at = Of(g_panel_pose.position) +
                        Rotate(g_panel_pose.orientation, {cx, top - kHandleBoxH * 0.5f, 0});
        handle.pose.position = {at.x, at.y, at.z};
        handle.size = {kHandleBoxW, kHandleBoxH};
    }
    const XrCompositionLayerBaseHeader* layers[4] = {
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad),
    };
    uint32_t layer_count = 1;
    if (panel) {
        layer_count = 2;
        if (handle_drawn) layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&handle);
        if (with_ray) layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ray);
    }
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = g_frame.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    end.layerCount = layer_count;
    end.layers = layers;
    XrResult r = g_endFrame(g_session, &end);
    if (r != XR_SUCCESS) LOG_FIRST(8, "openxr: xrEndFrame failed (%d)", int(r));
    static bool logged = false;
    if (r == XR_SUCCESS && !logged) {
        logged = true;
        LOGI("openxr: first screen submitted, a projection layer %.0fx%.0f an eye", float(g_render_w),
             float(g_render_h));
    }
    g_frame_begun = false;
}

void Stop() {
    g_frame_begun = false;
    g_image_acquired = false;
    g_panel_acquired = g_panel_filled = g_panel_placed = false;
    g_ray_acquired = g_ray_filled = g_ray_valid = false;
    g_handle_acquired = g_handle_filled = g_grab = false;
    if (g_handle != XR_NULL_HANDLE && g_destroySwapchain) g_destroySwapchain(g_handle);
    g_handle = XR_NULL_HANDLE;
    g_handle_images.clear();
    g_panel_wanted = g_panel_on = false;
    DestroyInput();
    if (g_panel != XR_NULL_HANDLE && g_destroySwapchain) g_destroySwapchain(g_panel);
    g_panel = XR_NULL_HANDLE;
    g_panel_images.clear();
    if (g_ray != XR_NULL_HANDLE && g_destroySwapchain) g_destroySwapchain(g_ray);
    g_ray = XR_NULL_HANDLE;
    g_ray_images.clear();
    if (g_depth != XR_NULL_HANDLE && g_destroySwapchain) g_destroySwapchain(g_depth);
    g_depth = XR_NULL_HANDLE;
    if (g_color != XR_NULL_HANDLE && g_destroySwapchain) g_destroySwapchain(g_color);
    g_color = XR_NULL_HANDLE;
    g_depth_images.clear();
    g_color_images.clear();
    if (g_space != XR_NULL_HANDLE && g_destroySpace) g_destroySpace(g_space);
    g_space = XR_NULL_HANDLE;
    if (g_session != XR_NULL_HANDLE && g_destroySession) g_destroySession(g_session);
    g_session = XR_NULL_HANDLE;
    if (g_instance != XR_NULL_HANDLE && g_destroyInstance) g_destroyInstance(g_instance);
    g_instance = XR_NULL_HANDLE;
    g_screen = false;
    g_active = false;
    g_running = g_instance_ready = false;
    if (!g_held) g_enabled = false;
    g_view_count = 0;
    g_render_w = g_render_h = g_eye_w = g_eye_h = g_content_w = g_content_h = 0;
    g_color_format = g_depth_format = 0;
    g_have_depth = false;
    if (g_lib) dlclose(g_lib);
    g_lib = nullptr;
    g_getInstanceProcAddr = nullptr;
}

}  // namespace gpu::xr

#else  // no OpenXR headers here: the mode is never wanted

namespace gpu::xr {

void Enable() {}
void Hold(bool) {}
void SetSinglePlayerQuery(bool (*)()) {}
bool GripHeld(int) { return false; }
bool Wanted() { return false; }
bool Active() { return false; }
bool Projection() { return false; }
uint32_t EyeWidth() { return 0; }
uint32_t EyeHeight() { return 0; }
void SetEyeSize(uint32_t, uint32_t) {}
uint32_t ContentWidth() { return 0; }
uint32_t ContentHeight() { return 0; }
uint32_t ImageCount() { return 0; }
double FramePeriodMs() { return 0.0; }
bool CreateVulkanInstance(void*, const void*, void**) { return false; }
bool CreateVulkanDevice(void*, void*, const void*, void**) { return false; }
void* RuntimeDevice(void*) { return nullptr; }
bool StartInstance() { return false; }
bool StartSession(void*, void*, void*, uint32_t, uint32_t) { return false; }
bool RecommendedEyeSize(uint32_t&, uint32_t&) { return false; }
bool CreateSwapchain(uint32_t, uint32_t, uint32_t&, uint32_t&, int&, int&, uint32_t&) { return false; }
void* SwapchainImage(uint32_t) { return nullptr; }
void* DepthSwapchainImage(uint32_t) { return nullptr; }
bool BeginFrame() { return false; }
bool EyeViews(EyeView*, uint32_t) { return false; }
float ScreenPixelsAcross(float, float) { return 0.0f; }
bool AcquireImage(uint32_t&) { return false; }
uint32_t DepthImageIndex() { return 0; }
void EndFrame(uint32_t) {}
void SetPanelWanted(bool) {}
bool PanelWanted() { return false; }
bool PanelReady() { return false; }
void SetPanelOn(bool) {}
bool PanelOn() { return false; }
void SetPanelSize(float, float) {}
void SetPanelWindow(float, float, float, float) {}
uint32_t PanelImageCount() { return 0; }
void* PanelImage(uint32_t) { return nullptr; }
bool AcquirePanel(uint32_t&) { return false; }
void PanelFilled() {}
uint32_t RayImageCount() { return 0; }
void* RayImage(uint32_t) { return nullptr; }
bool AcquireRay(uint32_t&) { return false; }
void RayFilled() {}
void* HandleImage() { return nullptr; }
const uint8_t* HandleFill(uint32_t& bytes) { bytes = 0; return nullptr; }
void SetAccent(uint32_t) {}
uint32_t HandleWidth() { return 0; }
uint32_t HandleHeight() { return 0; }
PanelPointer GetPanelPointer() { return {}; }
bool TakeMenuPress() { return false; }
bool GetGamePad(GamePad&) { return false; }
bool GetAimAngles(float&, float&) { return false; }
void SetHaptics(uint16_t, uint16_t) {}
void Stop() {}

}  // namespace gpu::xr

#endif
