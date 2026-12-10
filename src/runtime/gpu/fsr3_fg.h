#pragma once
// AMD FSR 3's frame generation (its frame interpolation and optical flow, FidelityFX SDK 1.1.4, MIT) on the
// renderer's device: from the picture before and the one just drawn, with the one just drawn's depth and motion, the
// picture half way between. Like the upscaler (gpu/fsr3.h) its shaders are AMD's own (src/runtime/gpu/ffx), embedded
// and compiled with glslang the first time, their passes run the way ffx_frameinterpolation.cpp and
// ffx_opticalflow.cpp dispatch them.
#include <memory>
#include <stdint.h>

#include "gpu/dlss.h"
#include "gpu/fsr3.h"

struct VmaAllocator_T;

namespace gpu::fsr3 {

// the most pictures made between two frames (FSR 3 and DLSS at 4 pictures a frame)
constexpr uint32_t kMaxBetween = 3;

// the pictures to make: previous and current, the pictures shown (display size, read only: SHADER_READ_ONLY_OPTIMAL),
// the current one's depth and motion at the render size (read only, as the upscaler's Evaluate), and count outputs at
// the display size (GENERAL, storage images, RGBA8), the first of them the picture nearest the previous, at 1/(count+1)
// of the way from it to the current, the next at 2/(count+1)... jitter, motion_scale, depth_to_view,
// meters_per_unit, as Evaluate's. reset: no picture before this one (the outputs are the current picture's)
struct Generate {
    XbeDlssImage previous, current, depth, motion;
    XbeDlssImage output[kMaxBetween];
    uint32_t count = 1;
    float jitter[2] = {};
    float motion_scale[2] = {};
    float depth_to_view[4] = {};
    float near_plane = 0.1f, far_plane = 1000.0f, fov_y = 1.0f;
    float meters_per_unit = 1;
    float frame_ms = 16.7f;
    bool reset = false;
    Timer timer;
};

class FrameGenerator {
public:
    // null when the device can't run it (the log says why)
    static std::unique_ptr<FrameGenerator> Make(VkPhysicalDevice gpu, VkDevice dev, VmaAllocator_T* vma);
    ~FrameGenerator();
    // its shaders compiled and pipelines made, the first time; false when they can't be (the log says why)
    bool Prepare();
    // its images for these sizes (any made before released first: the device must be idle), cleared in cmd. False: it
    // can't run (the log says why)
    bool Create(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t display_w, uint32_t display_h);
    // the pictures between made, recorded into cmd outside a render pass; cmd's compute bindings are its own after
    bool Run(VkCommandBuffer cmd, const Generate& g);
    // its images released: the device idle
    void Release();
#ifdef XBE_FSR3_DEBUG
    // an internal image copied into dst, for the headless test: 0 optical flow vector, 1 disocclusion mask, 2 dilated
    // motion vectors; its format
    VkFormat DebugImage(VkCommandBuffer cmd, int which, VkBuffer dst, uint32_t& w, uint32_t& h);
#endif

    struct State;

private:
    explicit FrameGenerator(std::unique_ptr<State> s);
    std::unique_ptr<State> s_;
};

}  // namespace gpu::fsr3
