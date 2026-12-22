#pragma once
// FSR 3.1's upscaler as the SDK describes it, without a graphics API: the images its passes name, each pass's bindings
// (as the shaders' FSR3UPSCALER_BIND_* defines number them), its constant buffers' layouts, and its shaders compiled
// by glslang to SPIR-V. The Vulkan renderer's gpu/fsr3.cpp and the OpenGL renderer's (opengl_fsr3.inc) run them
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace gpu::fsr3 {

// the images AMD's dispatch names by FFX_FSR3UPSCALER_RESOURCE_IDENTIFIER_*, the history pairs as theirs (1, 2), and
// what a pass binds that is the frame's (the inputs, the output) or one of a pair by the frame's parity
enum Res : uint8_t {
    kInColor,
    kInDepth,
    kInMotion,
    kOutput,
    kAccumRead,       // ACCUMULATION as SRV: the pair's by parity
    kAccumWrite,      // as UAV: the other
    kLumaCurrent,     // CURRENT_LUMA (LUMA_1 / LUMA_2 by parity)
    kLumaPrevious,    // PREVIOUS_LUMA: the other
    kUpscaledRead,    // INTERNAL_UPSCALED_COLOR as SRV
    kUpscaledWrite,   // as UAV
    kHistoryRead,     // LUMA_HISTORY as SRV
    kHistoryWrite,    // as UAV
    kIntermediate,    // INTERMEDIATE_FP16x1: FARTHEST_DEPTH, later LUMA_INSTABILITY
    kShadingChange,   // SHADING_CHANGE
    kNewLocks,        // NEW_LOCKS
    kSpdMips,         // SPD_MIPS, every level
    kSpdMip0,         // SPD_MIPS_LEVEL_0..5, one level each
    kSpdMip5 = kSpdMip0 + 5,
    kFarthestMip1,    // FARTHEST_DEPTH_MIP1
    kSpdAtomic,       // SPD_ATOMIC_COUNT
    kDilatedReactive, // DILATED_REACTIVE_MASKS
    kLanczos,         // LANCZOS_LUT
    kDefaultReactive, // INTERNAL_DEFAULT_REACTIVITY: reactive and transparency masks, none given
    kExposure,        // INTERNAL_DEFAULT_EXPOSURE: none given, no auto exposure
    kFrameInfo,       // FRAME_INFO
    kDilatedDepth,    // the shared resources the app makes: DILATED_DEPTH,
    kDilatedMotion,   // DILATED_MOTION_VECTORS,
    kReconDepth,      // RECONSTRUCTED_PREVIOUS_NEAREST_DEPTH
    kCbMain,          // cbFSR3Upscaler
    kCbSpd,           // cbSPD
    kInReactive,      // INPUT_REACTIVE_MASK: the picture's (Evaluate::reactive), else the default
    kInOpaque,        // the reactive mask's pass (Reactive): INPUT_OPAQUE_ONLY,
    kReactiveColor,   // INPUT_COLOR (the picture with what blends over it),
    kReactiveOut,     // AUTOREACTIVE (and AUTOCOMPOSITION, which it doesn't write)
    kCbReactive,      // cbGenerateReactive
};

enum Kind : uint8_t { kSrv, kUav, kCb };

struct Bind {
    uint8_t binding;
    Res res;
    Kind kind;
};

// a pass: its shader (ffx/passes), its bindings as the shader's FSR3UPSCALER_BIND_* defines number them
struct PassDesc {
    const char* name;
    std::vector<Bind> binds;
};

enum Pass { kPrepareInputs, kLumaPyramid, kShadingChangePyramid, kShadingChangePass, kPrepareReactivity,
            kLumaInstability, kAccumulate, kAutogenReactive, kPassCount };

inline const PassDesc& Desc(int pass) {
    static const PassDesc kPasses[kPassCount] = {
        {"prepare_inputs",
         {{0, kInMotion, kSrv}, {1, kInDepth, kSrv}, {2, kInColor, kSrv}, {3, kDilatedMotion, kUav},
          {4, kDilatedDepth, kUav}, {5, kReconDepth, kUav}, {6, kIntermediate, kUav}, {7, kLumaCurrent, kUav},
          {8, kCbMain, kCb}}},
        {"luma_pyramid",
         {{0, kLumaCurrent, kSrv}, {1, kIntermediate, kSrv}, {2, kSpdAtomic, kUav}, {3, kFrameInfo, kUav},
          {4, Res(kSpdMip0 + 0), kUav}, {5, Res(kSpdMip0 + 1), kUav}, {6, Res(kSpdMip0 + 2), kUav},
          {7, Res(kSpdMip0 + 3), kUav}, {8, Res(kSpdMip0 + 4), kUav}, {9, Res(kSpdMip0 + 5), kUav},
          {10, kFarthestMip1, kUav}, {11, kCbMain, kCb}, {12, kCbSpd, kCb}}},
        {"shading_change_pyramid",
         {{0, kLumaCurrent, kSrv}, {1, kLumaPrevious, kSrv}, {2, kDilatedMotion, kSrv}, {3, kExposure, kSrv},
          {4, kSpdAtomic, kUav}, {5, Res(kSpdMip0 + 0), kUav}, {6, Res(kSpdMip0 + 1), kUav},
          {7, Res(kSpdMip0 + 2), kUav}, {8, Res(kSpdMip0 + 3), kUav}, {9, Res(kSpdMip0 + 4), kUav},
          {10, Res(kSpdMip0 + 5), kUav}, {11, kCbMain, kCb}, {12, kCbSpd, kCb}}},
        {"shading_change", {{0, kSpdMips, kSrv}, {1, kShadingChange, kUav}, {2, kCbMain, kCb}}},
        {"prepare_reactivity",
         {{0, kReconDepth, kSrv}, {1, kDilatedMotion, kSrv}, {2, kDilatedDepth, kSrv}, {3, kInReactive, kSrv},
          {4, kDefaultReactive, kSrv}, {5, kAccumRead, kSrv}, {6, kShadingChange, kSrv}, {7, kLumaCurrent, kSrv},
          {8, kExposure, kSrv}, {9, kDilatedReactive, kUav}, {10, kNewLocks, kUav}, {11, kAccumWrite, kUav},
          {12, kCbMain, kCb}}},
        {"luma_instability",
         {{0, kExposure, kSrv}, {1, kDilatedReactive, kSrv}, {2, kDilatedMotion, kSrv}, {3, kFrameInfo, kSrv},
          {4, kHistoryRead, kSrv}, {5, kFarthestMip1, kSrv}, {6, kLumaCurrent, kSrv}, {7, kHistoryWrite, kUav},
          {8, kIntermediate, kUav}, {9, kCbMain, kCb}}},
        {"accumulate",
         {{0, kExposure, kSrv}, {1, kDilatedReactive, kSrv}, {2, kDilatedMotion, kSrv}, {3, kUpscaledRead, kSrv},
          {4, kLanczos, kSrv}, {5, kFarthestMip1, kSrv}, {6, kLumaCurrent, kSrv}, {7, kIntermediate, kSrv},
          {8, kInColor, kSrv}, {9, kUpscaledWrite, kUav}, {10, kOutput, kUav}, {11, kNewLocks, kUav},
          {12, kCbMain, kCb}}},
        {"autogen_reactive",
         {{0, kInOpaque, kSrv}, {1, kReactiveColor, kSrv}, {2, kReactiveOut, kUav}, {3, kReactiveOut, kUav},
          {4, kCbMain, kCb}, {5, kCbReactive, kCb}}},
    };
    return kPasses[pass];
}

// the samplers' bindings, past every pass's own (AMD's are 1000 and 1001, Patched). Pushed with each pass's other
// descriptors (AddSamplers): as immutable samplers of the push descriptor layouts, left unpushed, every sampled read
// came back 0, history and accumulation alike, and FSR kept no history
constexpr uint32_t kBindPoint = 30, kBindLinear = 31;

// cbFSR3Upscaler (Fsr3UpscalerConstants), std140 as the C struct packs
struct Constants {
    int32_t render_size[2];
    int32_t previous_render_size[2];
    int32_t upscale_size[2];
    int32_t previous_upscale_size[2];
    int32_t max_render_size[2];
    int32_t max_upscale_size[2];
    float device_to_view_depth[4];
    float jitter[2];
    float previous_jitter[2];
    float motion_vector_scale[2];
    float downscale_factor[2];
    float motion_vector_jitter_cancellation[2];
    float tan_half_fov;
    float jitter_phase_count;
    float delta_time;
    float delta_pre_exposure;
    float view_space_to_meters;
    float frame_index;
    float velocity_factor;
    float reactiveness_scale;
    float shading_change_scale;
    float accumulation_added_per_frame;
    float min_disocclusion_accumulation;
};
static_assert(sizeof(Constants) == 148);

// cbSPD (Fsr3UpscalerSpdConstants)
struct SpdConstants {
    uint32_t mips;
    uint32_t num_work_groups;
    uint32_t work_group_offset[2];
    uint32_t render_size[2];
};

inline float Lanczos2(float x) {
    constexpr float kPi = 3.14159265358979f;
    if (std::fabs(x) < 1e-6f) return 1.0f;
    return (std::sin(kPi * x) / (kPi * x)) * (std::sin(0.5f * kPi * x) / (0.5f * kPi * x));
}


// pass's shader as SPIR-V (Vulkan 1.1 semantics, one descriptor set); gl: for the OpenGL renderer, which reads its
// shared memory where AMD's takes the subgroup's quad operations and keeps the SPD counter in a buffer, not an
// image (its image units are 8). False with err when it can't be
bool CompilePass(int pass, bool gl, std::vector<uint32_t>& spv, std::string& err);

}  // namespace gpu::fsr3
