#pragma once
// FSR 3's frame generation passes (AMD's frame interpolation and optical flow shaders, FidelityFX SDK 1.1.4) for the
// OpenGL renderer: the passes' names, what each binds (as its FFX_*_BIND_* defines number them), and their shaders as
// SPIR-V, compiled by glslang the way gpu/fsr3_fg.cpp does for Vulkan. The dispatch itself is the OpenGL renderer's
// (opengl_fsr3_fg.inc), in the order the SDK's ffx_frameinterpolation.cpp and ffx_opticalflow.cpp run them.
#include <cstdint>
#include <string>
#include <vector>

namespace gpu::fsr3 {

// the most pictures made between two frames (FSR 3 at 4 pictures a frame)
constexpr uint32_t kFgMaxBetween = 3;

// FfxFrameInterpolation's and FfxOpticalflow's passes, in the order of fsr3_fg.cpp's. The inpainting pyramids bind
// thirteen storage images, and OpenGL promises eight image units: each is two dispatches there, the first the levels 0
// to 5 of every group, the second the one group that goes on to the levels 6 and up (reading level 5), the SDK's
// shader cut at the global atomic counter (kFgGamePyramidUpper, kFgInpaintingPyramidUpper)
enum FgPass : int {
    kFgReconstructAndDilate,
    kFgSetup,
    kFgReconstructPreviousDepth,
    kFgGameMotionVectorField,
    kFgGameVectorFieldPyramid,
    kFgOpticalFlowVectorField,
    kFgDisocclusionMask,
    kFgInterpolate,
    kFgInpaintingPyramid,
    kFgInpainting,
    kFgOfPrepareLuma,
    kFgOfLumaPyramid,
    kFgOfScdHistogram,
    kFgOfScdDivergence,
    kFgOfCompute,
    kFgOfFilter,
    kFgOfScale,
    kFgGamePyramidUpper,
    kFgInpaintingPyramidUpper,
    kFgPassCount
};

// one thing a pass binds: 'S' a sampled image, 'U' a storage image, 'C' a constant buffer; buffer: a storage buffer
// (the counters). name as the shader's define has it (INPUT_DEPTH, OUTPUT, INPAINTING_PYRAMID_MIPMAP_3, ...)
struct FgBinding {
    uint32_t binding;
    char kind;
    std::string name;
    bool buffer;
};

// the constant buffers' layouts and sizes the passes take (the SDK's), shared by both renderers
// cbFI (FrameInterpolationConstants), std140 as the C struct packs
struct FiConstants {
    int32_t render_size[2];
    int32_t display_size[2];
    float display_size_rcp[2];
    float camera_near;
    float camera_far;
    int32_t upscaler_target_size[2];
    int32_t mode;
    int32_t reset;
    float device_to_view_depth[4];
    float delta_time;
    int32_t hud_less_attached_factor;
    int32_t distortion_field_size[2];
    float optical_flow_scale[2];
    int32_t optical_flow_block_size;
    uint32_t dispatch_flags;
    int32_t max_render_size[2];
    int32_t optical_flow_half_res_mode;
    int32_t num_instances;
    int32_t interpolation_rect_base[2];
    int32_t interpolation_rect_size[2];
    float debug_bar_color[3];
    uint32_t back_buffer_transfer_function;
    float min_max_luminance[2];
    float tan_half_fov;
    float interpolation_factor;  // the picture's place between the two, 0.5 the SDK's (patched into its shaders)
    float jitter[2];
    float motion_vector_scale[2];
};
static_assert(sizeof(FiConstants) == 176);

// cbInpaintingPyramid
struct PyramidConstants {
    uint32_t mips;
    uint32_t num_work_groups;
    uint32_t work_group_offset[2];
};

// cbOF (OpticalflowConstants) and cbOF_SPD (OpticalFlowSpdConstants)
struct OfConstants {
    int32_t input_luma_resolution[2];
    uint32_t pyramid_level;
    uint32_t pyramid_level_count;
    int32_t frame_index;
    uint32_t back_buffer_transfer_function;
    float min_max_luminance[2];
};
struct OfSpdConstants {
    uint32_t mips;
    uint32_t num_work_groups;
    uint32_t work_group_offset[2];
    uint32_t num_work_group_optical_flow_input_pyramid;
    uint32_t pad[3];
};

constexpr uint32_t kOfLevels = 7;     // OpticalFlowMaxPyramidLevels (the passes run all of them)
constexpr uint32_t kHistogramBins = 256, kHistogramsPerDim = 3, kHistogramShifts = 3;
constexpr uint32_t kPyramidMips = 13;  // the inpainting pyramid's UAV declarations

const char* FgPassName(int pass);
const std::vector<FgBinding>& FgBindings(int pass);
// the pass's shader as SPIR-V. gl: the OpenGL renderer's (no subgroup operations, the images within eight units, any pass
// up to kFgPassCount), through opengl_glsl.h's ComputeToDriverGlsl; else the Vulkan renderer's (the passes before
// kFgGamePyramidUpper). False with err when it can't be
// es: for OpenGL ES, where there are no subgroup operations at all (the optical flow search reduces in shared memory)
bool CompileFgPass(int pass, bool gl, std::vector<uint32_t>& spv, std::string& err, bool es = false);

// the SDK's shared headers as the upscaler and frame generation compile them (null: as they are): fsr3.h's, defined here
// with the frame generation's shaders (fsr3_fg_shaders.cpp), which the OpenGL renderer builds without the Vulkan code
const std::string* PatchedShared(const std::string& path);

}  // namespace gpu::fsr3
