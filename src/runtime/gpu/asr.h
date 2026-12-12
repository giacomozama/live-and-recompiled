#pragma once
// Arm Accuracy Super Resolution, a temporal upscaler: FSR 2.2.2 reworked for mobile GPUs (Arm, MIT; the shaders are
// src/runtime/gpu/ffx/asr, copied from github.com/arm/accuracy-super-resolution-generic-library). Where FSR 3.1's passes
// are all compute, ASR's are fragment shaders drawing into render targets (tile memory on a tiler's GPU), with the
// luminance pyramid and the lock pass in compute. gpu/asr.cpp compiles them with glslang the first time it is made and
// runs the passes the way the library's own dispatch and Vulkan backend do (ffxm_fsr2.cpp, ffxm_vk.cpp). It takes
// what FSR 3.1's gpu/fsr3.h takes (the same Evaluate: color, depth and motion at the render size, the jitter, an
// output), so the renderer hands both the same picture.
#include <memory>
#include <stdint.h>

#include "gpu/fsr3.h"

struct VmaAllocator_T;

namespace gpu::asr {

class Upscaler {
public:
    // null when the device can't run it (the log says why). half: the device has shaderFloat16 on, which the shaders
    // use for most of their arithmetic (as the library's backend does where it can); not made if they won't build
    static std::unique_ptr<Upscaler> Make(VkPhysicalDevice gpu, VkDevice dev, VmaAllocator_T* vma, bool half);
    ~Upscaler();
    // the render scale to come (output over render size): it picks the library's shader quality mode, Quality up to 1.5x,
    // Balanced at 1.7x, Performance from 2x (cheaper passes for the phone), which Prepare and Create then build for
    void Want(float ratio);
    // its shaders compiled and pipelines made, the first time; false when they can't be (the log says why)
    bool Prepare();
    // its images for these sizes (any made before released first: the device must be idle), cleared in cmd. False: it
    // can't run (the log says why)
    bool Create(VkCommandBuffer cmd, uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h);
    // a picture upscaled, recorded into cmd outside a render pass; cmd's bindings are its own after. The output is
    // written as a render target in GENERAL layout (RGBA8, color attachment usage); color, depth and motion are read
    // only (SHADER_READ_ONLY_OPTIMAL); reactive (R8 or R32_SFLOAT, GENERAL), when given, is read as the library reads
    // its reactive mask
    bool Run(VkCommandBuffer cmd, const fsr3::Evaluate& e);
    // its images released: the device idle
    void Release();

    struct State;

private:
    explicit Upscaler(std::unique_ptr<State> s);
    std::unique_ptr<State> s_;
};

}  // namespace gpu::asr
