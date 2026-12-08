# One change to glslang's HLSL front end (idempotent; run as cmake -P patch_glslang.cmake <glslang source dir>): the
# semantics XBE_POINTSIZE and XBE_POINTCOORD name the PointSize and PointCoord built-ins, which the Vulkan renderer's
# shaders use on a GPU without geometry shaders (MoltenVK on macOS: gpu/vulkan.cpp's g_point_size)
set(file "${CMAKE_ARGV3}/glslang/HLSL/hlslScanContext.cpp")
file(READ "${file}" text)
if(NOT text MATCHES "XBE_POINTCOORD")
    string(REPLACE "    {\"SV_POSITION\",glslang::EbvPosition},\n"
                   "    {\"SV_POSITION\",glslang::EbvPosition},\n    {\"XBE_POINTSIZE\",glslang::EbvPointSize},\n    {\"XBE_POINTCOORD\",glslang::EbvPointCoord},\n"
                   patched "${text}")
    if(patched STREQUAL text)
        message(WARNING "patch_glslang: the semantic map not found: points without geometry shaders won't compile")
    else()
        file(WRITE "${file}" "${patched}")
    endif()
endif()
