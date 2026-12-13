#pragma once
#ifdef _WIN32
#include <volk.h>

#include <cstdint>
#include <vector>

// The Vulkan renderer's side of the textures it shares with a Direct3D 11 device (gpu/sr_present.h)
namespace gpu::win32 {

// the device extensions ImportTexture and TextureTurn need
const std::vector<const char*>& SharingExtensions();
// a Direct3D 11 texture (its NT handle, R8G8B8A8, w x h) as an image to draw into, on memory of its own; the caller
// destroys both. False when the device can't
bool ImportTexture(VkPhysicalDevice phys, VkDevice dev, void* handle, uint32_t w, uint32_t h, VkImage& image,
                   VkDeviceMemory& memory);
// for a submission's pNext: the texture's keyed mutex taken at acquire before it and given back at release after
struct TextureTurn {
    alignas(8) unsigned char info[128];
    VkDeviceMemory memory;
    uint64_t acquire, release;
    uint32_t timeout;
    const void* Chain(const void* next);
};

}  // namespace gpu::win32
#endif
