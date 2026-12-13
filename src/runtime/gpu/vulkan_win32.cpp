#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "gpu/vulkan_win32.h"

#include <vulkan/vulkan_win32.h>

#include <new>

#include "core/log.h"

namespace gpu::win32 {

const std::vector<const char*>& SharingExtensions() {
    static const std::vector<const char*> names = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                                                   VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME};
    return names;
}

bool ImportTexture(VkPhysicalDevice phys, VkDevice dev, void* handle, uint32_t w, uint32_t h, VkImage& image,
                   VkDeviceMemory& memory) {
    constexpr VkExternalMemoryHandleTypeFlagBits kType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    image = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = kType;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = vkCreateImage(dev, &ci, nullptr, &image);
    if (r == VK_SUCCESS) {
        VkMemoryRequirements need{};
        vkGetImageMemoryRequirements(dev, image, &need);
        uint32_t types = need.memoryTypeBits;
        if (auto ask = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
                vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR"))) {
            VkMemoryWin32HandlePropertiesKHR hp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
            if (ask(dev, kType, handle, &hp) == VK_SUCCESS && (types & hp.memoryTypeBits)) types &= hp.memoryTypeBits;
        }
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(phys, &mp);
        uint32_t type = 0;
        while (type < mp.memoryTypeCount &&
               !((types >> type & 1) && (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
            type++;
        if (type == mp.memoryTypeCount)
            for (type = 0; type < mp.memoryTypeCount && !(types >> type & 1);) type++;
        VkMemoryDedicatedAllocateInfo own{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        own.image = image;
        VkImportMemoryWin32HandleInfoKHR in{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &own};
        in.handleType = kType;
        in.handle = handle;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &in};
        ai.allocationSize = need.size;
        ai.memoryTypeIndex = type;
        r = type < mp.memoryTypeCount ? vkAllocateMemory(dev, &ai, nullptr, &memory) : VK_ERROR_FEATURE_NOT_PRESENT;
        if (r == VK_SUCCESS) r = vkBindImageMemory(dev, image, memory, 0);
    }
    if (r == VK_SUCCESS) return true;
    LOGR("vulkan: a Direct3D 11 texture of %ux%u can't be drawn into (%d)", w, h, int(r));
    if (image) vkDestroyImage(dev, image, nullptr);
    if (memory) vkFreeMemory(dev, memory, nullptr);
    image = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    return false;
}

const void* TextureTurn::Chain(const void* next) {
    static_assert(sizeof(VkWin32KeyedMutexAcquireReleaseInfoKHR) <= sizeof(info));
    auto* i = new (info) VkWin32KeyedMutexAcquireReleaseInfoKHR{VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR};
    i->pNext = next;
    i->acquireCount = i->releaseCount = 1;
    i->pAcquireSyncs = i->pReleaseSyncs = &memory;
    i->pAcquireKeys = &acquire;
    i->pAcquireTimeouts = &timeout;
    i->pReleaseKeys = &release;
    return i;
}

}  // namespace gpu::win32
#endif
