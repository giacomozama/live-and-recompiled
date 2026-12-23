#include "gpu/vulkan_polyfill.h"

#include <volk.h>

#include <algorithm>

namespace gpu::vkpoly {

void QueryRing::Init(uint32_t size) {
    size_ = size;
    use_.assign(size, 0);
    taken_ = ready_ = read_ = 0;
}

bool QueryRing::Take(uint64_t fence, uint32_t* query) {
    if (taken_ >= ready_) return false;
    const uint32_t slot = uint32_t(taken_ % size_);
    use_[slot] = fence;
    taken_++;
    *query = slot;
    return true;
}

void QueryRing::Record(VkCommandBuffer cmd, VkQueryPool pool, uint64_t done) {
    if (!size_) return;
    const uint64_t from = ready_;
    // the first lap has nothing to wait for; after it, the slot is the one of the query a lap back
    while (ready_ < taken_ + size_) {
        if (ready_ >= size_) {
            const uint64_t before = ready_ - size_;
            if (before >= read_ || use_[before % size_] > done) break;
        }
        ready_++;
    }
    uint64_t left = ready_ - from;
    uint32_t slot = uint32_t(from % size_);
    while (left) {
        const uint32_t n = uint32_t(std::min<uint64_t>(left, size_ - slot));
        vkCmdResetQueryPool(cmd, pool, slot, n);
        left -= n;
        slot = 0;
    }
}

}  // namespace gpu::vkpoly
