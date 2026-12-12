FSR 3.1's upscaler shaders from AMD's FidelityFX SDK v1.1.4 (tag `v1.1.4`, MIT, LICENSE.txt), copied as they are:
`sdk/include/FidelityFX/gpu` (the files the passes include) and the eight passes run here from
`sdk/src/backends/vk/shaders/fsr3upscaler` (in `passes/`). CMake embeds them in the executable (XbeRecomp.cmake) and
gpu/fsr3.cpp compiles and runs them, with three declarations of the callbacks header changed as it compiles (Patched).

FSR 3's frame generation shaders likewise: the files its passes include in `frameinterpolation/` and `opticalflow/`
(`sdk/include/FidelityFX/gpu/frameinterpolation`, `.../opticalflow`, without their HLSL callbacks) and the eleven frame
interpolation and seven optical flow passes from `sdk/src/backends/vk/shaders/frameinterpolation` and `.../opticalflow`
(in `passes/`). gpu/fsr3_fg.cpp compiles and runs them, with two declarations of the frame interpolation callbacks header
changed as it compiles (PatchedFi).

The frame interpolation files are changed for more than one picture between two frames (the SDK makes the one half way):
the callbacks header's `_pad1` is `fInterpolationFactor` (`InterpolationFactor()`, 0.5 for the SDK's), and where the
shaders took half a vector or `0.5` for the time they use it: the game and optical flow vector fields and the
reconstructed depth place a pixel at `1 - factor` of its vector from the current picture, the interpolation and
disocclusion mask sample the previous picture at `2 * factor` and the current at `2 * (1 - factor)` of the stored half
vector, and the blend starts at `factor`. Bit 31 of the dispatch flags (set for the second picture and later made from
the same two) keeps the setup pass from counting the frame again.

`asr/` is Arm Accuracy Super Resolution's (github.com/arm/accuracy-super-resolution-generic-library, release 25.06, MIT, see
`asr/LICENSE.txt`): its shared GPU headers (`include/gpu`, without the HLSL and CPU ones, and without FSR 1's), and its
GLSL passes from `src/backends/vk/shaders/fsr2/glsl` (in `passes/`, the RCAS pass and the reactive mask's unused so far).
gpu/asr.cpp compiles and runs them, with the callbacks header's second descriptor set moved into the first (a pipeline
layout has one push descriptor set) and the accumulate pass's output a whole texel as it compiles (Patched). The maximum
upsample bias table the library keeps in C is gpu/asr_maximum_bias.h.
