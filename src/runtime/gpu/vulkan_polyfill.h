// What the Vulkan renderer does for a device that lacks something it would otherwise ask for. Each polyfill has an
// environment variable that turns it on for a device that has the feature (the README's Vulkan line lists them):
//   XBE_NO_PUSH          push descriptors (vulkan.cpp)
//   XBE_NO_QUERY_RESET   host query reset: queries reset by a command, see QueryRing
#pragma once

#include <cstdint>
#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace gpu::vkpoly {

// A ring of queries for a device without host query reset (VK_EXT_host_query_reset): a query is reset by a command in
// a command buffer, outside a render pass, and a draw takes only queries whose reset is already recorded. The renderer
// begins an occlusion query inside the draw's pass, where no reset can be recorded, so the resets are made ahead: at the
// start of each of the frame's command buffers, for every query whose result has been read.
//
// A query is a number that only grows (taken, ready, read), its slot is that number modulo the ring's size.
//   ready: the queries below it have been reset (by a recorded command) since their last use
//   taken: the queries below it have been handed out
//   read:  the queries below it have had their results read, or were never going to be
class QueryRing {
public:
    // every query unready: Record makes them ready
    void Init(uint32_t size);
    bool Ready() const { return size_ != 0; }
    // the next query that is ready, used by the submission with this fence value
    bool Take(uint64_t fence, uint32_t* query);
    // the count of queries taken so far: a report that holds them all has read them once it is delivered
    uint64_t Taken() const { return taken_; }
    void Read(uint64_t upto) { if (upto > read_) read_ = upto; }
    // records the resets of the queries that can have one again: results read and the GPU done with them (done is the
    // last fence value the GPU has passed). Outside a render pass.
    void Record(VkCommandBuffer cmd, VkQueryPool pool, uint64_t done);

private:
    uint32_t size_ = 0;
    std::vector<uint64_t> use_;  // per slot, the fence value of the submission that last used it
    uint64_t taken_ = 0, ready_ = 0, read_ = 0;
};

}  // namespace gpu::vkpoly
