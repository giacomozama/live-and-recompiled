# Build the macOS port (Apple Silicon) with the pinned Zig (tools/toolchains.cmake), from Linux: `zig c++` for
# aarch64-macos against a macOS SDK that is not in this repository, found in $SDKROOT (or -DXBE_MACOS_SDK=<path>). The SDK
# is Apple's, for use on Apple hardware under their licence: a private build input, never committed or shipped.
#
# Zig brings libc and libc++ for the target, the SDK the frameworks (Cocoa, Metal, IOKit...) and the headers they need:
#   -isysroot / -iframework / -L  the SDK's root, its frameworks (as system headers: their own deprecation and availability
#                            warnings are Apple's), and the .tbd stubs the frameworks depend on
#   -idirafter usr/include   libDER and a few more headers frameworks include; after Zig's own, or libc++ breaks
# The recompiler that does the codegen runs here: -DXBE_CODEGEN_TOOL=<a zig-glibc build's xbe_recomp>.
set(CMAKE_SYSTEM_NAME Darwin)
set(CMAKE_SYSTEM_PROCESSOR arm64)

include(${CMAKE_CURRENT_LIST_DIR}/../tools/toolchains.cmake)
if(NOT EXISTS ${ZIG_HOST_DIR}/zig${HOST_EXE})
    message(FATAL_ERROR "zig missing in ${TOOLCHAIN_ROOT}: run cmake -P tools/fetch-toolchain.cmake")
endif()

if(NOT XBE_MACOS_SDK AND DEFINED ENV{SDKROOT})
    set(XBE_MACOS_SDK "$ENV{SDKROOT}")
endif()
if(NOT XBE_MACOS_SDK OR NOT EXISTS ${XBE_MACOS_SDK}/System/Library/Frameworks)
    message(FATAL_ERROR "a macOS SDK is needed (MacOSX26.x.sdk, from Xcode: Xcode 27's has availability syntax Zig's clang "
        "does not parse): set SDKROOT or -DXBE_MACOS_SDK=<the .sdk folder>")
endif()
set(XBE_MACOS_SDK "${XBE_MACOS_SDK}" CACHE PATH "the macOS SDK" FORCE)

set(CMAKE_C_COMPILER ${ZIG_HOST_DIR}/zig${HOST_EXE} cc)
set(CMAKE_CXX_COMPILER ${ZIG_HOST_DIR}/zig${HOST_EXE} c++)
# SDL's Cocoa code is Objective-C, FLTK's (Setup's window) Objective-C++
set(CMAKE_OBJC_COMPILER ${ZIG_HOST_DIR}/zig${HOST_EXE} cc)
set(CMAKE_OBJCXX_COMPILER ${ZIG_HOST_DIR}/zig${HOST_EXE} c++)
set(CMAKE_USER_MAKE_RULES_OVERRIDE ${CMAKE_CURRENT_LIST_DIR}/zig-rules.cmake)  # `zig ar` for the static libraries
set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)

# the SDK for CMake's own searches (SDL looks for frameworks and probes with them)
set(CMAKE_FRAMEWORK_PATH ${XBE_MACOS_SDK}/System/Library/Frameworks)
set(CMAKE_FIND_ROOT_PATH ${XBE_MACOS_SDK})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_FRAMEWORK ONLY)
# and no pkg-config: this machine's libraries (libusb, X11...) are for Linux
set(ENV{PKG_CONFIG_PATH} "")
set(ENV{PKG_CONFIG_LIBDIR} "${CMAKE_BINARY_DIR}/no-pkg-config")

# macOS 13, the app's LSMinimumSystemVersion; -g0: Zig writes debug info by default
set(XBE_ZIG_TARGET aarch64-macos.13.0)
set(XBE_MACOS_FLAGS "-target ${XBE_ZIG_TARGET} -isysroot ${XBE_MACOS_SDK} -iframework ${XBE_MACOS_SDK}/System/Library/Frameworks")
set(CMAKE_C_FLAGS_INIT "${XBE_MACOS_FLAGS} -g0 ${XBE_ZIG_EXTRA_FLAGS} -idirafter ${XBE_MACOS_SDK}/usr/include")
set(CMAKE_OBJC_FLAGS_INIT "${CMAKE_C_FLAGS_INIT}")
# float.h first in C++: the SDK's math.h includes it for INFINITY and NAN alone, and Zig's libc++ wrapper (0.17) then
# counts it as included, so a later <float.h> leaves FLT_MAX undefined
set(CMAKE_OBJCXX_FLAGS_INIT "${CMAKE_C_FLAGS_INIT} -include float.h")
set(CMAKE_CXX_FLAGS_INIT "${XBE_MACOS_FLAGS} -g0 ${XBE_ZIG_EXTRA_FLAGS} -include float.h")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-L${XBE_MACOS_SDK}/usr/lib -F${XBE_MACOS_SDK}/System/Library/Frameworks")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-L${XBE_MACOS_SDK}/usr/lib -F${XBE_MACOS_SDK}/System/Library/Frameworks")

# DLSS is NVIDIA's, for Windows and Linux
set(XBE_DLSS OFF CACHE BOOL "no DLSS module on macOS" FORCE)
