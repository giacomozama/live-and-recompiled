# downloads.cmake - what the builds download, pinned by hash, into toolchain/ ($XBE_TOOLCHAIN_ROOT) when needed:
#
#   zig         the compiler of every Windows build and of the release's Linux half: `zig c++` for x86_64-windows-gnu
#               builds Game.exe (tools/build.bat, tools/build.sh), setup-windows.exe and the player kit's Windows half;
#               against glibc 2.31 the release's native Linux port, setup-linux and the kit's Linux half; `zig ar` and
#               `zig ranlib` archive their static libraries. Setup carries the same Zig (the archives below) and unpacks it on the player's
#               machine to build the game with it, so the prebuilt half and the player's own build of the game code come from one
#               compiler and one libc++. A new Zig needs a new player release too.
#
# Included by cmake/zig-windows.cmake, cmake/zig-glibc.cmake, cmake/zig-macos.cmake, cmake/zig-android.cmake and
# configure.cmake (package.cmake through it). To update Zig: change the version and its SHA-256s (ziglang.org's download
# index lists them), then delete the build folders that use it. MoltenVK for the Mac and the Trebuchet MS installer are
# pinned here too (below).
#
# Run by itself, on Linux or Windows, it downloads:
#
#   cmake -P tools/downloads.cmake                          Zig for this host
#   cmake -DHOSTS="linux;windows" -P tools/downloads.cmake  for the hosts named (Setup carries its own; this is for
#                                                           trying a kit by hand)
#   cmake -DMOLTENVK=ON -P tools/downloads.cmake            and MoltenVK, for a macOS build (tools/build.sh)
#   cmake -DTREBUC=ON -P tools/downloads.cmake              and the Trebuchet MS installer (tools/build.sh, tools/run.sh)

set(ZIG_VERSION 0.17.0)
set(ZIG_URL https://ziglang.org/download/${ZIG_VERSION})
set(ZIG_linux_ARCHIVE zig-x86_64-linux-${ZIG_VERSION}.tar.xz)
set(ZIG_linux_SHA256 1cbe9df9f27e6b78d14ccbca43b6703a404ef79ef1c463de901d7f088d4e2026)
set(ZIG_windows_ARCHIVE zig-x86_64-windows-${ZIG_VERSION}.zip)
set(ZIG_windows_SHA256 b5663f69581dcf391293fbf16c06cb80d81d806545ce618b4d0bab7f0eb8c428)
# the compiler Setup on macOS (Apple Silicon) carries; nothing here runs it, a macOS Setup unpacks it on the player's Mac
set(ZIG_macos_ARCHIVE zig-aarch64-macos-${ZIG_VERSION}.tar.xz)
set(ZIG_macos_SHA256 b607e9b9234790a008116ae5bdb71c6243b84b9fb42a53a9e70fde41c06c536a)

# this host, and where the toolchain goes: $XBE_TOOLCHAIN_ROOT, default toolchain/ at the repository root
if(CMAKE_HOST_WIN32)
    set(TOOLCHAIN_HOST windows)
    set(HOST_EXE .exe)
else()
    set(TOOLCHAIN_HOST linux)
    set(HOST_EXE "")
endif()
if(DEFINED ENV{XBE_TOOLCHAIN_ROOT})
    file(TO_CMAKE_PATH "$ENV{XBE_TOOLCHAIN_ROOT}" TOOLCHAIN_ROOT)
else()
    get_filename_component(TOOLCHAIN_ROOT ${CMAKE_CURRENT_LIST_DIR}/../toolchain ABSOLUTE)
endif()
foreach(host linux windows)
    set(ZIG_${host}_DIR ${TOOLCHAIN_ROOT}/zig-${ZIG_VERSION}-${host})
endforeach()
set(ZIG_HOST_DIR ${ZIG_${TOOLCHAIN_HOST}_DIR})

# toolchain_fetch(ZIG <linux|windows>): downloads that toolchain's archive for that host, checks its
# SHA-256 and unpacks it into its folder above, unless it is there already
function(toolchain_fetch tool host)
    set(out ${${tool}_${host}_DIR})
    if(EXISTS ${out})
        message(STATUS "have ${out}")
        return()
    endif()
    set(archive ${${tool}_${host}_ARCHIVE})
    set(expected ${${tool}_${host}_SHA256})
    set(dl ${TOOLCHAIN_ROOT}/.download-${archive})
    file(REMOVE_RECURSE ${dl})
    message(STATUS "downloading ${archive}")
    file(DOWNLOAD ${${tool}_URL}/${archive} ${dl}/${archive} SHOW_PROGRESS STATUS status)
    list(GET status 0 code)
    if(code)
        list(GET status 1 why)
        file(REMOVE_RECURSE ${dl})
        message(FATAL_ERROR "downloading ${archive} failed: ${why}")
    endif()
    file(SHA256 ${dl}/${archive} sha)
    if(NOT sha STREQUAL "${expected}")
        file(REMOVE_RECURSE ${dl})
        message(FATAL_ERROR "${archive} is not the pinned file (sha256 ${sha}, expected ${expected})")
    endif()
    message(STATUS "unpacking ${archive}")
    file(ARCHIVE_EXTRACT INPUT ${dl}/${archive} DESTINATION ${dl}/unpacked)
    string(REGEX REPLACE "\\.(tar\\.xz|zip)$" "" top ${archive})
    file(RENAME ${dl}/unpacked/${top} ${out})
    file(REMOVE_RECURSE ${dl})
    message(STATUS "installed ${out}")
endfunction()

# toolchain_archive(ZIG <linux|windows|macos> <var>): the pinned archive itself, downloaded and checked into
# toolchain/archives/ unless it is there already; var gets its path. The release carries it inside each Setup.
function(toolchain_archive tool host var)
    set(archive ${${tool}_${host}_ARCHIVE})
    set(expected ${${tool}_${host}_SHA256})
    set(file ${TOOLCHAIN_ROOT}/archives/${archive})
    if(EXISTS ${file})
        file(SHA256 ${file} sha)
        if(sha STREQUAL "${expected}")
            set(${var} ${file} PARENT_SCOPE)
            return()
        endif()
        file(REMOVE ${file})
    endif()
    message(STATUS "downloading ${archive}")
    file(DOWNLOAD ${${tool}_URL}/${archive} ${file}.part SHOW_PROGRESS STATUS status)
    list(GET status 0 code)
    if(code)
        list(GET status 1 why)
        file(REMOVE ${file}.part)
        message(FATAL_ERROR "downloading ${archive} failed: ${why}")
    endif()
    file(SHA256 ${file}.part sha)
    if(NOT sha STREQUAL "${expected}")
        file(REMOVE ${file}.part)
        message(FATAL_ERROR "${archive} is not the pinned file (sha256 ${sha}, expected ${expected})")
    endif()
    file(RENAME ${file}.part ${file})
    set(${var} ${file} PARENT_SCOPE)
endfunction()

# MoltenVK, the Vulkan layer over Metal the macOS game draws with when the player picks Vulkan (Apache 2.0, its notice in
# THIRD_PARTY.txt): Khronos's release for macOS. moltenvk_fetch(<var>): the archive is downloaded and checked into
# toolchain/archives/, and the one file the game needs, libMoltenVK.dylib (a universal binary), taken out of it into
# toolchain/moltenvk-<version>/, unless it is there already; var gets its path
set(MOLTENVK_VERSION 1.4.2)
set(MOLTENVK_SHA256 f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e)
set(MOLTENVK_DIR ${TOOLCHAIN_ROOT}/moltenvk-${MOLTENVK_VERSION})
set(MOLTENVK_DYLIB ${MOLTENVK_DIR}/libMoltenVK.dylib)
function(moltenvk_fetch var)
    set(${var} ${MOLTENVK_DYLIB} PARENT_SCOPE)
    if(EXISTS ${MOLTENVK_DYLIB})
        return()
    endif()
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
endfunction()

# OpenXR's headers for the Android build (VR theater mode on a headset, gpu/openxr.cpp): Khronos's loader package for
# Android (Apache 2.0 or MIT), whose Maven artifact the app depends on for libopenxr_loader.so (src/android). The headers
# are taken out of the same archive. openxr_fetch(<var>): downloaded and checked into toolchain/archives/ and the headers
# unpacked into toolchain/openxr-<version>/include unless they are there; var gets the include folder
set(OPENXR_VERSION 1.1.65)
set(OPENXR_SHA256 a298c326085b09181c85235fb04d37510939bd30938ed4322c093c09780e8643)
set(OPENXR_DIR ${TOOLCHAIN_ROOT}/openxr-${OPENXR_VERSION})
function(openxr_fetch var)
    set(${var} ${OPENXR_DIR}/include PARENT_SCOPE)
    if(EXISTS ${OPENXR_DIR}/include/openxr/openxr.h)
        return()
    endif()
    set(archive ${TOOLCHAIN_ROOT}/archives/openxr_loader_for_android-${OPENXR_VERSION}.aar)
    message(STATUS "downloading OpenXR ${OPENXR_VERSION}")
    file(DOWNLOAD https://repo1.maven.org/maven2/org/khronos/openxr/openxr_loader_for_android/${OPENXR_VERSION}/openxr_loader_for_android-${OPENXR_VERSION}.aar
        ${archive} EXPECTED_HASH SHA256=${OPENXR_SHA256} SHOW_PROGRESS STATUS status)
    list(GET status 0 code)
    if(code)
        file(REMOVE ${archive})
        message(FATAL_ERROR "could not download OpenXR ${OPENXR_VERSION}: ${status}")
    endif()
    set(unpacked ${TOOLCHAIN_ROOT}/.openxr-unpack)
    file(REMOVE_RECURSE ${unpacked})
    file(ARCHIVE_EXTRACT INPUT ${archive} DESTINATION ${unpacked} PATTERNS prefab/modules/headers/include/openxr/*)
    file(MAKE_DIRECTORY ${OPENXR_DIR}/include)
    file(COPY ${unpacked}/prefab/modules/headers/include/openxr DESTINATION ${OPENXR_DIR}/include)
    file(REMOVE_RECURSE ${unpacked})
endfunction()

# Microsoft's trebuc32.exe, the Trebuchet MS installer (its licence in THIRD_PARTY.txt). trebuc_fetch(<var>): downloaded
# into toolchain/archives/ unless it is there already, and checked; var gets its path
function(trebuc_fetch var)
    set(exe ${TOOLCHAIN_ROOT}/archives/trebuc32.exe)
    set(${var} ${exe} PARENT_SCOPE)
    file(DOWNLOAD https://github.com/pushcx/corefonts/raw/refs/heads/master/trebuc32.exe ${exe}
        EXPECTED_HASH SHA256=5a690d9bb8510be1b8b4fe49f1f2319651fe51bbe54775ddddd8ef0bd07fdac9 STATUS status)
    list(GET status 0 code)
    if(code)
        message(FATAL_ERROR "could not download trebuc32.exe: ${status}")
    endif()
endfunction()

# run by itself (cmake -P tools/downloads.cmake), not included
if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    if(NOT HOSTS)
        set(HOSTS ${TOOLCHAIN_HOST})
    endif()
    foreach(host ${HOSTS})
        toolchain_fetch(ZIG ${host})
    endforeach()
    if(TREBUC)
        trebuc_fetch(exe)
    endif()
    if(MOLTENVK)
        moltenvk_fetch(dylib)
        message(STATUS "have ${dylib}")
    endif()
endif()
