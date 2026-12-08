FSR 3.1's upscaler shaders from AMD's FidelityFX SDK v1.1.4 (tag `v1.1.4`, MIT, LICENSE.txt), copied as they are:
`sdk/include/FidelityFX/gpu` (the files the passes include) and the eight passes run here from
`sdk/src/backends/vk/shaders/fsr3upscaler` (in `passes/`). CMake embeds them in the executable (XbeRecomp.cmake) and
gpu/fsr3.cpp compiles and runs them, with three declarations of the callbacks header changed as it compiles (Patched).

FSR 3's frame generation shaders likewise: the files its passes include in `frameinterpolation/` and `opticalflow/`
(`sdk/include/FidelityFX/gpu/frameinterpolation`, `.../opticalflow`, without their HLSL callbacks) and the eleven frame
interpolation and seven optical flow passes from `sdk/src/backends/vk/shaders/frameinterpolation` and `.../opticalflow`
(in `passes/`). gpu/fsr3_fg.cpp compiles and runs them, with two declarations of the frame interpolation callbacks header
changed as it compiles (PatchedFi).
