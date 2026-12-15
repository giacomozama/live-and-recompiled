#pragma once
// Frame generation on an RTX 30 card (Linux). NVIDIA's runtime refuses Ampere on policy: it asks NVML for the GPU's
// architecture (the NVML shim answers Ada, nvml_shim.c), and its CUDA kernels are built for sm_89 (here: the sm_86
// versions the same library carries stand in for them, and the PTX of the fatbins is retargeted). NGX hands its kernels
// to the driver with vkCreateCuModuleNVX, through the Vulkan functions it was given, so those are the ones wrapped.
// The method is dlssg-open's (MIT, JR Lanteigne); nothing of NVIDIA's is changed on disk.
#include <vulkan/vulkan_core.h>

// the functions NGX is given in place of the driver's, rewriting the kernels uploaded to sm_<sm>
void RetargetStart(int sm, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa);
PFN_vkVoidFunction VKAPI_CALL RetargetGetInstanceProcAddr(VkInstance instance, const char* name);
PFN_vkVoidFunction VKAPI_CALL RetargetGetDeviceProcAddr(VkDevice device, const char* name);

// printf into the module's log (ngx.cpp)
void DlssLogf(const char* fmt, ...);
