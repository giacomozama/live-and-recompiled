# moltenvk.cmake: MoltenVK, the Vulkan layer over Metal the macOS game draws with when the player picks Vulkan (Apache 2.0, its
# notice in THIRD_PARTY.txt). Khronos's release for macOS, pinned by hash and downloaded into toolchain/archives/ when
# it is not there; the one file the game needs, libMoltenVK.dylib (a universal binary), is taken out of it into
# toolchain/moltenvk-<version>/. Included by package.cmake, which puts the dylib in the macOS kit.
include(${CMAKE_CURRENT_LIST_DIR}/toolchains.cmake)
set(MOLTENVK_VERSION 1.4.2)
set(MOLTENVK_SHA256 f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e)
set(MOLTENVK_DIR ${TOOLCHAIN_ROOT}/moltenvk-${MOLTENVK_VERSION})
set(MOLTENVK_DYLIB ${MOLTENVK_DIR}/libMoltenVK.dylib)
if(NOT EXISTS ${MOLTENVK_DYLIB})
    set(archive ${TOOLCHAIN_ROOT}/archives/MoltenVK-${MOLTENVK_VERSION}-macos.tar)
    message(STATUS "downloading MoltenVK ${MOLTENVK_VERSION}")
    file(DOWNLOAD https://github.com/KhronosGroup/MoltenVK/releases/download/v${MOLTENVK_VERSION}/MoltenVK-macos.tar
        ${archive} EXPECTED_HASH SHA256=${MOLTENVK_SHA256} SHOW_PROGRESS STATUS status)
    list(GET status 0 code)
    if(code)
        file(REMOVE ${archive})
        message(FATAL_ERROR "could not download MoltenVK ${MOLTENVK_VERSION}: ${status}")
    endif()
    set(unpacked ${TOOLCHAIN_ROOT}/.moltenvk-unpack)
    file(REMOVE_RECURSE ${unpacked})
    file(ARCHIVE_EXTRACT INPUT ${archive} DESTINATION ${unpacked}
        PATTERNS MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib)
    file(MAKE_DIRECTORY ${MOLTENVK_DIR})
    file(COPY ${unpacked}/MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib DESTINATION ${MOLTENVK_DIR})
    file(REMOVE_RECURSE ${unpacked})
endif()
