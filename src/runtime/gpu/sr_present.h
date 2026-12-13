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
    // the runtime. False when the device or the runtime is gone: make another
    virtual bool Present(uint32_t i, bool vsync) = 0;
};

}  // namespace gpu
#endif
