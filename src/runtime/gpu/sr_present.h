#pragma once
#ifdef _WIN32
#include <cstdint>
#include <memory>

// The way to a LeiaSR display (Acer SpatialLabs, Samsung Odyssey 3D): its runtime weaves the two eyes' pictures into
// the lens's pattern for where the viewer's eyes are, tracked by the display's cameras. The runtime has no SDK in this
// repository and needs none to build: its modules are found where it is installed and called by their exported names,
// so a PC without it runs the same executable.
//
// The weaver draws with Direct3D 11. The renderer draws each picture, left eye in the left half and right in the right,
// into one of a ring of textures shared with a Direct3D 11 device here, and Present weaves it into a swap chain on the
// game's window. A keyed mutex on each texture keeps the two devices apart: 0 the renderer's turn, 1 the weaver's.
namespace gpu {

class SrPresenter {
public:
    static constexpr uint64_t kRenderKey = 0, kWeaveKey = 1;

    // for the window, eyes of w x h pixels, images of them in turn, on the adapter with this LUID (8 bytes, the one the
    // renderer draws with). Null when the runtime isn't installed or any of it fails, and why is in the log
    static std::unique_ptr<SrPresenter> Make(void* hwnd, const uint8_t* luid, uint32_t w, uint32_t h, uint32_t images);
    virtual ~SrPresenter() = default;

    // the NT handle of image i's texture, R8G8B8A8, 2w x h: the renderer imports it, the handle stays this object's
    virtual void* Image(uint32_t i) = 0;
    // image i, drawn and released to kWeaveKey, woven onto the window; the left eye alone while no 3D display answers
    // the runtime. Queued for the presenter's own thread, which waits for the GPU and the display: it returns at once
    // unless a frame's worth of pictures already wait. False when the device or the runtime is gone: make another
    virtual bool Present(uint32_t i, bool vsync) = 0;
    // returns once image i is no longer waiting to be woven: before the renderer draws into it again
    virtual void WaitFree(uint32_t i) = 0;
};

}  // namespace gpu
#elif defined(__linux__) && !defined(__ANDROID__)
#include <cstdint>
#include <memory>

// Linux: LeiaSR's runtime (Leia's leiasr-runtime package) has a Vulkan weaver, called through Leia's v2 C SDK, whose
// loader is built in (cmake/LeiaSR.cmake) and finds the runtime at run time, so a PC without it runs the same
// executable. The renderer keeps its own swap chain: each picture's two eyes are drawn side by side into one image,
// which the weaver weaves into the swap chain image in the renderer's own command buffer, before the image is shown.
// Vulkan's handles go as pointers and 64 bit numbers, as Leia's header has them, so this header needs none of Vulkan's.
namespace gpu {

class LeiaWeaver {
public:
    // on the renderer's device, its graphics queue and a command pool of that queue's family, for the window (an X11
    // window's id, or a Wayland surface as a key). Waits for the queue to go idle: made while the device is. Null when
    // the runtime isn't installed or any of it fails, and why is in the log
    static std::unique_ptr<LeiaWeaver> Make(void* device, void* phys, void* queue, void* pool, uint64_t window, bool wayland);
    virtual ~LeiaWeaver() = default;

    // a 3D display answers the runtime: weave. Otherwise the renderer shows the left eye flat. Asked every picture,
    // answered from a check every two seconds
    virtual bool Display() = 0;
    // records the weave of input (a VkImageView, both eyes side by side, w x h, in layout SHADER_READ_ONLY_OPTIMAL)
    // into framebuffer (out_w x out_h, its one color attachment in COLOR_ATTACHMENT_OPTIMAL, left so) in cmd. The
    // formats are VkFormat values. False when the weaver refused: nothing recorded
    virtual bool Weave(void* cmd, uint64_t input, int32_t w, int32_t h, int32_t format, uint64_t framebuffer,
                       int32_t out_w, int32_t out_h, int32_t out_format) = 0;
};

}  // namespace gpu
#endif
