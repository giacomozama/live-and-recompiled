#pragma once
#include <cstdint>
#include <vector>

// VR theater mode through OpenXR (openxr.cpp): the game's two eye pictures are put on a virtual screen in front of the
// player and submitted to the runtime as quad layers, so the runtime draws them in the headset with its own
// reprojection and motion smoothing, and nothing reaches the monitor but the window.
//
// The XR instance is made before the Vulkan one (its instance extensions are added to the backend's), the runtime's
// physical device is the one the backend takes, and the session is made once the backend's device and queue are there
// (XR_KHR_vulkan_enable). The backend then draws the SBS picture into the XR swapchain's images instead of the window's
// and shows it as two cropped quads, one per eye.
//
// Without the OpenXR headers or the loader (openxr.cpp's stubs) nothing here is wanted and the game runs on the monitor.
namespace gpu::xr {

// --vr: VR theater mode from here on. Call before the backend starts.
void Enable();
// the setting's answer, and whether the loader and headers are there
bool Wanted();
// a session and its screen swapchain are there: the backend draws into the XR swapchain, not the window's
bool Active();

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

// The screen swapchain, its images the backend draws the SBS picture into. madeWidth/Height and format are what the
// runtime made (format is a VkFormat); false when it can't be made.
bool CreateSwapchain(uint32_t width, uint32_t height, uint32_t& madeWidth, uint32_t& madeHeight, int& format,
                     uint32_t& imageCount);
void* SwapchainImage(uint32_t index);  // a VkImage

// one XR frame: wait for its time, begin it, take an image; then release it and end the frame
bool BeginFrame();
bool AcquireImage(uint32_t& index);
void EndFrame(uint32_t index);

// the eye picture the runtime's screen is made for: the swapchain's half across and its height
uint32_t EyeWidth();
uint32_t EyeHeight();

void Stop();

}  // namespace gpu::xr
