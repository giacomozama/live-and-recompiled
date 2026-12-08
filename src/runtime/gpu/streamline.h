#pragma once
// NVIDIA Streamline (DLSS frame generation, "DLSS-G") for the Vulkan renderer. Windows builds only, where it works
// through sl.interposer.dll beside the game: the renderer loads Vulkan through it (Start, before any Vulkan call), so
// Streamline sees the instance, device and swap chain, and presents a frame twice for each one the game presents. The
// game's frames carry what DLSS-G reads, its depth and motion (Frame, Tag), and Reflex's markers around the present.
// Plain Vulkan types across this header: Streamline's own headers are only in streamline.cpp. Elsewhere (and in a
// build without the SDK) every call does nothing and Available is false.
#include <stdint.h>

#include <filesystem>

#include <vulkan/vulkan_core.h>

namespace gpu::streamline {

// the build has Streamline (a Windows build made with the SDK, cmake/Streamline.cmake)
bool Available();

// before any Vulkan call: sl.interposer.dll loaded from dir and Streamline started for DLSS-G and Reflex, its own
// logs in data_dir. False when it is not there or won't start (the log says why); the renderer then loads Vulkan as it
// always did. log gets lines
bool Start(const std::filesystem::path& dir, const std::filesystem::path& data_dir, void (*log)(const char* line));
// the interposer's vkGetInstanceProcAddr, for volkInitializeCustom, once Start succeeded
PFN_vkGetInstanceProcAddr InstanceProcAddr();
// Streamline started and not shut down
bool Started();

// the device made (through the interposer's vkCreateInstance and vkCreateDevice): whether DLSS-G can run on this GPU, and
// its entry points found. The log says why not
bool Attach(VkInstance instance, VkPhysicalDevice gpu, VkDevice device);
// DLSS-G runs on this device (Attach succeeded)
bool Ready();
// what DLSS-G asks of the swap chain's present mode and the frames it makes at most; for the log and the menu
struct Info {
    bool vsync_off_required = false;
    uint32_t max_generated = 1;  // pictures between two of the game's
    uint32_t min_size = 0;       // the swap chain's smaller side must be at least this
    const char* driver = "";
};
Info Describe();

// an image as Streamline takes it: whole, one level and layer
struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;  // as it is where cmd records the tag
    uint32_t width = 0, height = 0;
};

// the camera and what it saw this frame. The matrices are row major, as Streamline wants, without the jitter. The
// game gives no world matrices: view space is the stand-in's (position at the origin, looking down +z), which
// DLSS-G's use of the dense motion vectors doesn't read
struct Constants {
    float view_to_clip[16] = {};
    float clip_to_view[16] = {};
    float near_plane = 0.1f, far_plane = 1000.0f, fov_y = 1.0f, aspect = 1.0f;
    float jitter[2] = {};
    bool reset = false;  // no connection to the frame before: its motion is not to be trusted
};

// a frame begins: its token, Reflex's sleep (pacing the game's thread to the GPU's) and its simulation and render
// markers; index counts the frames the game presents. Call once per game frame, before its constants and tags
void BeginFrame(uint64_t index);
// this frame's depth and motion (both at the render size, motion in units of the picture: where a pixel was less
// where it is) and constants, with the tags recorded into cmd (outside a render pass); interpolate: false hands
// DLSS-G nothing to work from this frame (menus, loads) and has it show the frame alone. False when it can't be done
bool Frame(VkCommandBuffer cmd, bool interpolate, const Image& depth, const Image& motion, const Constants& c);
// DLSS-G off from the next present on (the setting changed, or the swap chain is about to be made again)
void Disable();
// the frame's render submit finished (after the last submit before its present)
void RenderSubmitted();
// around each vkQueuePresentKHR (a present with no frame of its own before it has DLSS-G off for it)
void PresentStart();
void PresentEnd();
// what DLSS-G is doing: its status (0 fine) and the pictures it showed since the last call, for the log
struct State {
    uint32_t status = 0;
    uint32_t presented = 0;
    bool ok = false;
};
State Poll();

// Streamline shut down (before the instance and device go), the device idle
void Shutdown();

}  // namespace gpu::streamline
