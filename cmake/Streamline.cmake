# NVIDIA's Streamline SDK (MIT headers, NVIDIA's own binaries), for DLSS frame generation (src/runtime/gpu/streamline.cpp).
# Windows builds only: the game loads sl.interposer.dll beside it as its Vulkan loader (the Streamline plugins it then
# loads, and DLSS-G's model, are files beside the game too). Nothing links NVIDIA's code: the renderer finds the
# interposer's entry points by name, so only the headers are used here. The SDK's release zip is downloaded once, pinned
# by hash, and the files taken from it. XBE_STREAMLINE_FILES is what goes beside the game (the dev scripts, the player kit).
include_guard(GLOBAL)

option(XBE_STREAMLINE "Windows builds: download NVIDIA's Streamline SDK for DLSS frame generation" ON)
if(NOT XBE_STREAMLINE OR NOT WIN32)
    return()
endif()

set(XBE_STREAMLINE_VERSION 2.14.16)
set(XBE_STREAMLINE_DIR ${CMAKE_BINARY_DIR}/_deps/streamline_sdk)
set(XBE_STREAMLINE_ZIP_SHA256 32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b)
set(zip ${CMAKE_BINARY_DIR}/_deps/streamline-sdk-v${XBE_STREAMLINE_VERSION}.zip)

set(XBE_STREAMLINE_FILES
    bin/x64/sl.interposer.dll bin/x64/sl.common.dll bin/x64/sl.dlss_g.dll bin/x64/sl.reflex.dll bin/x64/sl.pcl.dll
    bin/x64/nvngx_dlssg.dll bin/x64/NvLowLatencyVk.dll)
set(XBE_STREAMLINE_LICENSES bin/x64/nvngx_dlss.license.txt bin/x64/reflex.license.txt license.txt)

set(have_all TRUE)
foreach(f ${XBE_STREAMLINE_FILES} ${XBE_STREAMLINE_LICENSES} include/sl.h)
    if(NOT EXISTS ${XBE_STREAMLINE_DIR}/${f})
        set(have_all FALSE)
    endif()
endforeach()
if(NOT have_all)
    message(STATUS "Streamline SDK ${XBE_STREAMLINE_VERSION}: downloading (276 MB, once)")
    file(DOWNLOAD
        https://github.com/NVIDIA-RTX/Streamline/releases/download/v${XBE_STREAMLINE_VERSION}/streamline-sdk-v${XBE_STREAMLINE_VERSION}.zip
        ${zip} EXPECTED_HASH SHA256=${XBE_STREAMLINE_ZIP_SHA256} STATUS status)
    list(GET status 0 code)
    if(code)
        list(GET status 1 why)
        file(REMOVE ${zip})
        message(FATAL_ERROR "Streamline SDK could not be downloaded (${why}); configure with -DXBE_STREAMLINE=OFF to "
            "build without DLSS frame generation")
    endif()
    file(ARCHIVE_EXTRACT INPUT ${zip} DESTINATION ${XBE_STREAMLINE_DIR}
        PATTERNS include/* ${XBE_STREAMLINE_FILES} ${XBE_STREAMLINE_LICENSES})
    file(REMOVE ${zip})
endif()

# beside the game's executable while developing, as the DLSS module's runtime is (Dlss.cmake)
add_custom_target(xbe_streamline ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}
    VERBATIM)
foreach(f ${XBE_STREAMLINE_FILES})
    add_custom_command(TARGET xbe_streamline POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XBE_STREAMLINE_DIR}/${f} ${CMAKE_BINARY_DIR}/ VERBATIM)
endforeach()
