#pragma once
#include <cstdint>
#include <vector>

// VR theater mode through OpenXR (openxr.cpp): the game's two eye pictures are drawn onto a virtual screen in front of
// the player as a projection layer, with a depth image, so the runtime can reproject and motion smooth it. Nothing
// reaches the monitor but the window.
//
// The XR instance is made before the Vulkan one (XR_KHR_vulkan_enable2 makes the instance and device with the
// extensions and features it needs), the runtime's physical device is the one the backend takes, and the session is
// made once the backend's device and queue are there. The backend renders each eye's view of the screen into one image
// of the color swapchain (two layers, an eye each) and its depth into the matching depth image, then the frame is
// submitted as one XrCompositionLayerProjection with XR_KHR_composition_layer_depth.
//
// Without the OpenXR headers or the loader (openxr.cpp's stubs) nothing here is wanted and the game runs on the monitor.
namespace gpu::xr {

// the projection layer's depth range: the screen pass's projection and the runtime's depth image agree on these
inline constexpr float kNear = 0.05f;
inline constexpr float kFar = 100.0f;

// an eye's pose in the reference space and the frustum it sees, as the runtime gave them for the frame
struct EyeView {
    float position[3];
    float orientation[4];  // x, y, z, w
    float angleLeft, angleRight, angleUp, angleDown;  // radians
};

// --vr: VR theater mode from here on. Call before the backend starts.
void Enable();
// While held the mode is not wanted and a Stop leaves it enabled: the renderer's probe of the GPU runs without the
// session the title's renderer makes after it
void Hold(bool on);
// the setting's answer, and whether the loader and headers are there
bool Wanted();
// a session and its screen swapchains are there: the backend draws into the XR images, not the window's
bool Active();
// the screen is a projection layer with depth (always true with Active; the quad path is gone)
bool Projection();

// The XR instance and system, before the Vulkan instance. False when the runtime can't (the mode is then off).
bool StartInstance();
// The Vulkan instance and device through the runtime (XR_KHR_vulkan_enable2): it adds the extensions and features it
// needs to the backend's own. getInstanceProcAddr is the Vulkan loader's, as the runtime calls it to make them.
// createInfo is a VkInstanceCreateInfo or VkDeviceCreateInfo; *instance/*device takes the handle made.
bool CreateVulkanInstance(void* getInstanceProcAddr, const void* createInfo, void** instance);
bool CreateVulkanDevice(void* getInstanceProcAddr, void* physicalDevice, const void* createInfo, void** device);
// after the Vulkan instance: the GPU the runtime wants (null when not wanted)
void* RuntimeDevice(void* vkInstance);
// after the Vulkan device: the session and its local reference space
bool StartSession(void* vkInstance, void* vkPhysicalDevice, void* vkDevice, uint32_t queueFamily, uint32_t queueIndex);

// the runtime's recommended eye image size (the projection layer's), false when it can't be read
bool RecommendedEyeSize(uint32_t& width, uint32_t& height);
// The screen's swapchains: color (two layers, an eye each) and depth, at the runtime's recommended eye size. The eye
// pictures the game draws are contentWidth x contentHeight; that is what EyeWidth/EyeHeight return, for the overlay.
bool CreateSwapchain(uint32_t contentWidth, uint32_t contentHeight, uint32_t& madeWidth, uint32_t& madeHeight,
                     int& colorFormat, int& depthFormat, uint32_t& imageCount);
void* SwapchainImage(uint32_t index);       // the color image's VkImage (both layers)
void* DepthSwapchainImage(uint32_t index);  // the depth image's VkImage
uint32_t ImageCount();

// one XR frame: wait for its time, begin it and locate the eyes; then take an image; release it and end the frame
bool BeginFrame();
// the eyes' poses and frusta for the frame just begun (two: left, right)
bool EyeViews(EyeView* views, uint32_t count);
bool AcquireImage(uint32_t& index);
uint32_t DepthImageIndex();  // the depth swapchain's image taken with the color one
void EndFrame(uint32_t index);
// the display's frame the runtime last predicted, in ms (0 when it hasn't said)
double FramePeriodMs();

// the picture the frame is composed/laid out at (the game's rendered size, which follows render_percent)
uint32_t EyeWidth();
uint32_t EyeHeight();
void SetEyeSize(uint32_t width, uint32_t height);
// the output the render scale is asked for (the setting's height at 16:9), not the composed picture's
uint32_t ContentWidth();
uint32_t ContentHeight();

// how many pixels across an eye's image a flat screen of this width (m), straight ahead at this distance (m), covers
// where it is nearest the viewer's gaze (the frusta of the frame last located); 0 when not known
float ScreenPixelsAcross(float width, float distance);

// The F1 menu as a floating panel (a quad layer over the screen) and the controllers that point at it. The menu is laid
// out kPanelWidth x kPanelHeight, drawn by the backend into its own image and copied by the presenter into the quad's
// swapchain image each XR frame; the screen then shows the game alone. The panel is placed in front of the gaze as it
// is asked for, and stays there until it is let go.
inline constexpr uint32_t kPanelWidth = 1920;
inline constexpr uint32_t kPanelHeight = 1080;

// any thread: the menu (or its prompt) is up and wants the panel (the game's, from where it holds the game)
void SetPanelWanted(bool wanted);
bool PanelWanted();
// the quad's swapchain is made (false without a session, or a runtime that gave none)
bool PanelReady();
// the render thread: this frame's overlay is laid out on the panel and drawn into the backend's image for it, not onto
// the screen's pictures
void SetPanelOn(bool on);
bool PanelOn();
// where the menu's window is on the panel, in its pixels (zero size: none, the whole panel); the grab handle hangs
// under it. Any thread
void SetPanelWindow(float x, float y, float w, float h);
// the panel's distance from the viewer and its width, metres; the height is 9/16 of it
void SetPanelSize(float distance, float width);
// the quad swapchain's images (VkImage), the size of the panel; null past the count
uint32_t PanelImageCount();
void* PanelImage(uint32_t index);
// the presenter, after BeginFrame: take the quad's next image to copy the panel into (false: the panel isn't shown this
// frame, no layer). PanelFilled once the copy is submitted; EndFrame releases the image and adds the layer
bool AcquirePanel(uint32_t& index);
void PanelFilled();
// the controller's ray, a thin quad over the panel: its swapchain's images (cleared white by the presenter), taken the
// same way after AcquirePanel (false: no ray this frame)
uint32_t RayImageCount();
void* RayImage(uint32_t index);
bool AcquireRay(uint32_t& index);
void RayFilled();
// the grab handle's picture (with the ray's: AcquireRay takes both): its image, and its pixels to put in it
void* HandleImage();
const uint8_t* HandleFill(uint32_t& bytes);
uint32_t HandleWidth();
uint32_t HandleHeight();
// the menu's accent colour, ABGR as ImGui packs it: the handle's dot takes it while the trigger is held
void SetAccent(uint32_t abgr);

// where a controller points on the panel, in its pixels; any thread
struct PanelPointer {
    bool tracked = false;  // a controller is pointing at all
    bool on = false;       // its ray is on the panel
    float x = 0.0f, y = 0.0f;
    bool down = false;     // the trigger is held
    uint32_t presses = 0;  // triggers pulled on the panel, counted: a tap shorter than a frame still shows
    float scroll = 0.0f;   // the thumbsticks' push up (+) or down, -1 to 1
};
PanelPointer GetPanelPointer();
// the menu button of a controller was pressed since the last call (each press once)
bool TakeMenuPress();

// The controllers as the game's pad (port 1): the thumbsticks, triggers, X/Y on the left hand, A/B on the right and the
// thumbsticks' clicks. A held left grip makes the left thumbstick the d-pad and A / B Start / Back, a held right grip is the controller's aim (GripHeld),
// both grips open the menu; Y is Start too where the query below says single player. Reads zero while the menu is up. False when no session or controllers are bound. Any thread.
struct GamePad {
    bool connected = false;
    uint16_t buttons = 0;    // input::Pad's layout: d-pad up/down/left/right, start, back, left thumb, right thumb
    uint8_t analog[8] = {};  // A B X Y black white left trigger right trigger
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
bool GetGamePad(GamePad& out);
bool GripHeld(int hand);  // a grip (0 left, 1 right) is held; not read while both open the menu. Any thread
void SetSinglePlayerQuery(bool (*query)());  // the game says whether it is in single player (Y is Start there)
// The right controller's pointing direction as angles in degrees (right and up positive; the yaw keeps counting past a
// turn round, so take differences). False while it isn't tracked or the menu is up. Any thread.
bool GetAimAngles(float& yaw, float& pitch);
// the game's rumble motors (0 to 65535), the left one in the left hand and the right one in the right
void SetHaptics(uint16_t left, uint16_t right);

void Stop();

}  // namespace gpu::xr
