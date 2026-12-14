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

void Stop();

}  // namespace gpu::xr
