# Original Xbox static recompilation: xbe_recomp, the host runtime and add_xbe_image()
include_guard(GLOBAL)

get_filename_component(XBE_ROOT_DIR ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
# the XDK tables: signatures for xbe_symbols, struct layouts for the recompiler and the runtime
set(XBE_XDK_DIR ${XBE_ROOT_DIR}/src/runtime/xdk)

include(FetchContent)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
# Zydis's Zycore looks for Doxygen regardless of that; we build no documentation, and a broken doxygen only warns
set(CMAKE_DISABLE_FIND_PACKAGE_Doxygen ON CACHE BOOL "" FORCE)
FetchContent_Declare(zydis GIT_REPOSITORY https://github.com/zyantific/zydis.git GIT_TAG v4.1.1 GIT_SHALLOW TRUE)
FetchContent_Declare(tomlplusplus GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git GIT_TAG v3.5.1 GIT_SHALLOW TRUE)
FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.93.0 GIT_SHALLOW TRUE)
# Roboto Regular for the overlay, from the static fonts' last release (ImGui ships only Medium)
FetchContent_Declare(roboto URL https://github.com/googlefonts/roboto-2/releases/download/v2.138/roboto-unhinted.zip
    URL_HASH SHA256=70f64c718510a601fbcf752aafe644314dacaeb85474dc689c89787c4a72a728 DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
# SDL3 for controllers, static so it links into the exe
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
# Android: the OpenGL renderer draws with OpenGL ES there
if(ANDROID)
    set(SDL_OPENGLES ON CACHE BOOL "" FORCE)
    set(SDL_OPENGL OFF CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.4.22 GIT_SHALLOW TRUE)
# FLTK for Setup's window. Windows: static, on the Win32 API; macOS the same, on Cocoa. Linux: built twice below (setup_gui_module), for X11 alone
# and for Wayland alone, each into a window module Setup carries and loads at run time (src/setup/gui_linux.cpp), so
# Setup links no desktop library. Its bundled image libraries and libdecor (cairo title bars), no GL, D-Bus, tools or
# tests, and none of X11's optional extensions, so the window asks a desktop for as few libraries as possible
set(XBE_FLTK_OFF FLTK_BUILD_TEST FLTK_BUILD_EXAMPLES FLTK_BUILD_FLUID FLTK_BUILD_FLTK_OPTIONS FLTK_BUILD_FORMS FLTK_BUILD_GL
    FLTK_BUILD_HTML_DOCS FLTK_BUILD_PDF_DOCS FLTK_OPTION_SVG FLTK_OPTION_PRINT_SUPPORT FLTK_BUILD_SHARED_LIBS
    FLTK_USE_SYSTEM_LIBJPEG FLTK_USE_SYSTEM_LIBPNG FLTK_USE_SYSTEM_ZLIB FLTK_USE_XINERAMA FLTK_USE_XFIXES
    FLTK_USE_XCURSOR FLTK_USE_DBUS FLTK_USE_SYSTEM_LIBDECOR FLTK_USE_LIBDECOR_GTK)
if(WIN32 OR APPLE)
    foreach(option ${XBE_FLTK_OFF})
        set(${option} OFF CACHE BOOL "" FORCE)
    endforeach()
    # (Pango would be looked for in the mingw sysroot and fail the configure)
    set(FLTK_BACKEND_WAYLAND OFF CACHE BOOL "" FORCE)
    set(FLTK_USE_PANGO OFF CACHE BOOL "" FORCE)
    if(APPLE)
        # FLTK links libdl if it finds one. macOS's is another name for libSystem, which Zig links anyway, and dyld
        # does not launch a program that lists a library twice
        set(LIB_dl "" CACHE FILEPATH "" FORCE)
    endif()
    FetchContent_Declare(fltk GIT_REPOSITORY https://github.com/fltk/fltk.git GIT_TAG release-1.4.5 GIT_SHALLOW TRUE)
else()
    # fetched only: the two builds are their own projects (a SOURCE_SUBDIR that isn't there)
    FetchContent_Declare(fltk GIT_REPOSITORY https://github.com/fltk/fltk.git GIT_TAG release-1.4.5 GIT_SHALLOW TRUE
        SOURCE_SUBDIR none)
endif()
# miniz for Setup, which unpacks the compiler it downloads
FetchContent_Declare(miniz GIT_REPOSITORY https://github.com/richgel999/miniz.git GIT_TAG 3.1.2 GIT_SHALLOW TRUE)
# XZ Embedded for Setup, which unpacks its kit with it (a few C files, compiled below)
FetchContent_Declare(xz_embedded GIT_REPOSITORY https://github.com/tukaani-project/xz-embedded.git GIT_TAG v20240322
    GIT_SHALLOW TRUE SOURCE_SUBDIR none)
# micro-ecc for Setup, which signs the Android APK with ECDSA P-256 (its one C file, compiled into Setup)
FetchContent_Declare(uecc GIT_REPOSITORY https://github.com/kmackay/micro-ecc.git GIT_TAG v2.1 GIT_SHALLOW TRUE
    SOURCE_SUBDIR none)
# The Vulkan renderer: the API's headers, volk (loads the Vulkan loader at run time, nothing to link), VMA for memory,
# all three headers only and fetched without their builds (a SOURCE_SUBDIR that isn't there); glslang compiles the GLSL
# the shaders are written in to SPIR-V
FetchContent_Declare(vulkan_headers GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git GIT_TAG v1.4.370
    GIT_SHALLOW TRUE SOURCE_SUBDIR none)
FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk.git GIT_TAG vulkan-sdk-1.4.370.0 GIT_SHALLOW TRUE
    SOURCE_SUBDIR none)
FetchContent_Declare(vma GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
    GIT_TAG v3.5.0 GIT_SHALLOW TRUE SOURCE_SUBDIR none)
foreach(option ENABLE_OPT ENABLE_GLSLANG_BINARIES ENABLE_SPVREMAPPER ENABLE_PCH GLSLANG_TESTS GLSLANG_ENABLE_INSTALL
        BUILD_EXTERNAL)
    set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(glslang GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git GIT_TAG vulkan-sdk-1.4.370.0 GIT_SHALLOW TRUE)
# The OpenGL renderer: SPIRV-Cross turns glslang's SPIR-V of the same GLSL into the driver's GLSL, its core and GLSL parts alone
foreach(option SPIRV_CROSS_CLI SPIRV_CROSS_ENABLE_TESTS SPIRV_CROSS_ENABLE_HLSL SPIRV_CROSS_ENABLE_MSL
        SPIRV_CROSS_ENABLE_CPP SPIRV_CROSS_ENABLE_REFLECT SPIRV_CROSS_ENABLE_C_API SPIRV_CROSS_ENABLE_UTIL
        SPIRV_CROSS_SHARED SPIRV_CROSS_SKIP_INSTALL)
    set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
set(SPIRV_CROSS_STATIC ON CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_GLSL ON CACHE BOOL "" FORCE)
if(APPLE)
    # ... and the Metal renderer's Metal Shading Language (src/runtime/gpu/metal_msl.cpp)
    set(SPIRV_CROSS_ENABLE_MSL ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(spirv_cross GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Cross.git
    GIT_TAG vulkan-sdk-1.4.370.0 GIT_SHALLOW TRUE)
# stb_dxt for texture packs (src/runtime/gpu/texture_pack.cpp): BC1/BC3 compression, a header built into the host
FetchContent_Declare(stb GIT_REPOSITORY https://github.com/nothings/stb.git GIT_TAG 003501f6d7a8668ce8b6d875e34dd97ad0d5d5b5
    SOURCE_SUBDIR none)
# Android builds only the game (a shared library, cmake/zig-android.cmake): the tools run on the PC, so their
# libraries are left out
# The fetched libraries' old cmake_minimum_required lines (miniz, SPIRV-Cross) warn on every configure; this reads
# them as 3.10, which they build the same under
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
if(ANDROID)
    FetchContent_MakeAvailable(tomlplusplus imgui roboto SDL3 vulkan_headers volk vma glslang spirv_cross stb)
else()
    FetchContent_MakeAvailable(zydis tomlplusplus imgui roboto SDL3 miniz uecc vulkan_headers volk vma glslang spirv_cross fltk stb xz_embedded)
endif()
unset(CMAKE_POLICY_VERSION_MINIMUM)
if(APPLE AND XBE_MACOS_SDK AND TARGET fltk)
    # cross built: Apple's CoreFoundation headers (FLTK's C++ includes them through ApplicationServices) declare enums
    # as Apple's clang reads them in plain C++ and Zig's does not, so FLTK is compiled as Objective-C++, in which both
    # do; and libDER, which Security.h includes, is in the SDK's usr/include
    target_compile_options(fltk PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-x objective-c++>"
        "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-idirafter ${XBE_MACOS_SDK}/usr/include>")
endif()
execute_process(COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_LIST_DIR}/patch_imgui.cmake ${imgui_SOURCE_DIR})
# where what is run or shipped goes: the game, Setup and what the game loads beside it. tools/configure.cmake gives out/build/<folder>/bin, the build folder
# being out/build/<folder>/obj; unset, it is the build folder
set(XBE_OUTPUT_DIR "" CACHE PATH "Folder for the built programs (default: the build folder)")
set(XBE_BIN_DIR ${CMAKE_BINARY_DIR})
if(XBE_OUTPUT_DIR)
    set(XBE_BIN_DIR ${XBE_OUTPUT_DIR})
endif()
# xbe_output(<target>)
function(xbe_output target)
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${XBE_BIN_DIR}
        LIBRARY_OUTPUT_DIRECTORY ${XBE_BIN_DIR})
endfunction()

# the DLSS module, a library of its own beside the game, and on Linux LeiaSR's SDK (Zig builds for the PC)
if(XBE_ZIG_TARGET AND NOT ANDROID)
    include(${CMAKE_CURRENT_LIST_DIR}/Dlss.cmake)
    include(${CMAKE_CURRENT_LIST_DIR}/LeiaSR.cmake)
endif()

# Codegen runs on the host. By default it is this build's own xbe_recomp, which works when the target runs here
# (a native build, or Windows on Windows); cross compiling for another OS, set XBE_CODEGEN_TOOL to a native one's path.
set(XBE_CODEGEN_TOOL "xbe_recomp" CACHE FILEPATH "xbe_recomp used for codegen (a host path when cross compiling)")
# Windows builds: CodeView debug info and <target>.pdb beside the exe, for Visual Studio or WinDbg. It is set on the
# targets, not the compile flags, so a player kit's compile line (XBE_KIT_CXX_FLAGS) stays without it.
option(XBE_PDB "Windows builds: write <target>.pdb (slower builds, bigger objects)" OFF)
# the debug features (src/runtime/core/diag.h): the XBE_* environment variables, the F3 to F8 keys and the settings
# menu's Debug tab. On, the game links <target>_host_debug instead of <target>_host; tools/run.sh turns
# it on. A player kit carries both hosts, and Setup links the debug one when asked (--debug-features)
option(XBE_HOST_CHECK "Without the game in assets/: compile the host anyway (<target>_host_check)" OFF)
option(XBE_DEBUG_FEATURES "Build the game with the debug features (XBE_* variables, F3-F8 keys, the Debug tab)" OFF)
set(XBE_KIT_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
# zig's -g0 wins over a -g after it: the toolchain's goes, for the targets from here on (the dependencies above keep it)
if(XBE_PDB)
    string(REPLACE "-g0" "" CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
    string(REPLACE "-g0" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

# the build's version (generated/version.h, cmake/version.cmake): the checkout's `git describe`, read again every build;
# the settings menu and Setup's window show it. Outside the tools' block below: the game's own host library takes it
# on Android too
set(VERSION_H ${CMAKE_BINARY_DIR}/generated/version.h)
add_custom_target(version_header
    COMMAND ${CMAKE_COMMAND} -DROOT=${XBE_ROOT_DIR} -DOUT=${VERSION_H} -P ${XBE_ROOT_DIR}/cmake/version.cmake
    BYPRODUCTS ${VERSION_H}
    VERBATIM)

if(NOT ANDROID)
# x86 to C++ recompiler
file(GLOB XBE_RECOMP_SOURCES CONFIGURE_DEPENDS ${XBE_ROOT_DIR}/src/recomp/*.cpp)
add_executable(xbe_recomp ${XBE_RECOMP_SOURCES})
target_include_directories(xbe_recomp PRIVATE ${XBE_ROOT_DIR}/src/runtime ${XBE_ROOT_DIR}/src/recomp)
target_compile_definitions(xbe_recomp PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(xbe_recomp PRIVATE Zydis tomlplusplus::tomlplusplus)

# XDK signature scanner that writes a new title's config
add_executable(xbe_symbols ${XBE_ROOT_DIR}/src/symbols/main.cpp)
target_include_directories(xbe_symbols PRIVATE ${XBE_ROOT_DIR}/src/runtime)
target_compile_definitions(xbe_symbols PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(xbe_symbols PRIVATE Zydis tomlplusplus::tomlplusplus)

# The executables' icon on Windows (src/runtime/app/icon, tools/art/icon.py): icon.rc compiled by `zig rc` into a .res that
# Game.exe's link line (and a player kit's, add_xbe_player_kit) and setup-windows.exe's take as an input. Linux
# executables carry none: the windows set it from app/icon.h. icon.rc includes no headers, so zig rc looks for no
# system include folders (/:auto-includes none): its search for the Windows SDK's crashed on some machines
if(WIN32)
    set(XBE_ICON_DIR ${XBE_ROOT_DIR}/src/runtime/app/icon)
    set(XBE_ICON_RES ${CMAKE_BINARY_DIR}/icon.res)
    add_custom_command(OUTPUT ${XBE_ICON_RES}
        COMMAND ${ZIG_HOST_DIR}/zig${HOST_EXE} rc /:auto-includes none /fo ${XBE_ICON_RES} -- ${XBE_ICON_DIR}/icon.rc
        DEPENDS ${XBE_ICON_DIR}/icon.rc ${XBE_ICON_DIR}/icon.ico
        WORKING_DIRECTORY ${XBE_ICON_DIR}
        COMMENT "Compiling the icon"
        VERBATIM)
    add_custom_target(xbe_icon DEPENDS ${XBE_ICON_RES})
    # xbe_link_icon(<target>): the icon linked into that executable
    function(xbe_link_icon target)
        add_dependencies(${target} xbe_icon)
        target_link_options(${target} PRIVATE ${XBE_ICON_RES})
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${XBE_ICON_RES})
    endfunction()
endif()

# macOS, built from a checkout (tools/build.sh): xbe_unpack puts the game's files in assets/ from a disc image or
# the digital release's package, as Setup's unpacker does. (Setup below is the other way, from the Zig build.)
if(APPLE)
    add_executable(xbe_unpack ${XBE_ROOT_DIR}/src/macos/unpack.cpp ${XBE_ROOT_DIR}/src/setup/store.cpp
        ${XBE_ROOT_DIR}/src/runtime/kernel/disc.cpp)
    target_include_directories(xbe_unpack PRIVATE ${XBE_ROOT_DIR}/src/runtime)
endif()

# Setup, the player-side build: finds the game, recompiles it and links it with a prebuilt host (add_xbe_player_kit),
# from a window or the command line
set(xz ${xz_embedded_SOURCE_DIR})
add_library(xzdec STATIC ${xz}/linux/lib/xz/xz_crc32.c ${xz}/linux/lib/xz/xz_crc64.c ${xz}/linux/lib/xz/xz_dec_stream.c
    ${xz}/linux/lib/xz/xz_dec_lzma2.c)
target_include_directories(xzdec PUBLIC ${xz}/linux/include/linux PRIVATE ${xz}/userspace ${xz}/linux/lib/xz)
target_compile_definitions(xzdec PRIVATE XZ_USE_CRC64)
# the game's folder as the disc image the headset's app reads (tools/build.sh --android --quest)
add_executable(xbe_obb ${XBE_ROOT_DIR}/src/setup/obb_tool.cpp ${XBE_ROOT_DIR}/src/setup/xiso.cpp)
target_include_directories(xbe_obb PRIVATE ${XBE_ROOT_DIR}/src/setup)
xbe_output(xbe_obb)
add_executable(setup ${XBE_ROOT_DIR}/src/setup/main.cpp
    ${XBE_ROOT_DIR}/src/setup/kit_archive.cpp
    ${XBE_ROOT_DIR}/src/setup/store.cpp
    ${XBE_ROOT_DIR}/src/setup/shortcut.cpp
    ${XBE_ROOT_DIR}/src/setup/apk.cpp
    ${XBE_ROOT_DIR}/src/setup/xiso.cpp
    ${XBE_ROOT_DIR}/src/runtime/kernel/disc.cpp
    ${XBE_ROOT_DIR}/src/runtime/gpu/disc_programs.cpp
    ${XBE_ROOT_DIR}/src/runtime/kernel/crypto.cpp
    ${uecc_SOURCE_DIR}/uECC.c)
# built under its final name: setup-windows.exe, setup-macos, setup-linux
if(WIN32)
    set_target_properties(setup PROPERTIES OUTPUT_NAME setup-windows)
elseif(APPLE)
    set_target_properties(setup PROPERTIES OUTPUT_NAME setup-macos)
else()
    set_target_properties(setup PROPERTIES OUTPUT_NAME setup-linux)
endif()
xbe_output(setup)
target_include_directories(setup PRIVATE ${XBE_ROOT_DIR}/src/runtime ${CMAKE_BINARY_DIR}/generated ${uecc_SOURCE_DIR}
    ${stb_SOURCE_DIR})
add_dependencies(setup version_header)
target_compile_definitions(setup PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(setup PRIVATE tomlplusplus::tomlplusplus miniz xzdec $<$<PLATFORM_ID:Windows>:bcrypt>)
if(WIN32)
    target_sources(setup PRIVATE ${XBE_ROOT_DIR}/src/setup/gui.cpp)
    target_link_libraries(setup PRIVATE fltk ole32 shell32 uuid)  # ole32 and on: shortcut.cpp
    xbe_link_icon(setup)
elseif(APPLE)
    # the window is FLTK on Cocoa, linked in; the kit is not appended to the executable (a signed Mach-O is left as it is
    # linked) but a file of its own beside it, kit.payload (tools/package.cmake)
    target_sources(setup PRIVATE ${XBE_ROOT_DIR}/src/setup/gui.cpp)
    target_include_directories(setup PRIVATE ${fltk_SOURCE_DIR} ${fltk_BINARY_DIR})
    target_link_libraries(setup PRIVATE fltk)
else()
    # setup_gui_module(<x11|wayland> <FLTK options>...): FLTK built for that backend alone (PIC, static), and gui.cpp
    # linked with it into setup-gui-<backend>.so, which exports setup_gui_run alone (gui.map) and must resolve against
    # the desktop libraries it names (-z defs). They were built against a newer glibc than Zig's target, which
    # --allow-shlib-undefined lets go; the player's system has theirs. Zig's own libc headers come first, the desktop's
    # after them (-idirafter, as for SDL: cmake/zig-glibc.cmake)
    include(ExternalProject)
    # FLTK is never installed (INSTALL_COMMAND is empty), so where its prefix points does not matter
    if(POLICY CMP0225)
        cmake_policy(SET CMP0225 NEW)
    endif()
    find_package(PkgConfig REQUIRED)
    set(gui_flags "${XBE_ZIG_EXTRA_FLAGS} -idirafter /usr/include")
    # xbe_fltk(<name> <FLTK options>...): FLTK built static and PIC into fltk-<name>/lib/libfltk.a (ExternalProject
    # fltk_<name>), with XBE_FLTK_OFF and the options given
    function(xbe_fltk name)
        set(dir ${CMAKE_BINARY_DIR}/fltk-${name})
        set(args)
        foreach(option ${XBE_FLTK_OFF})
            list(APPEND args -D${option}=OFF)
        endforeach()
        foreach(option ${ARGN})
            list(APPEND args -D${option})
        endforeach()
        if(CMAKE_TOOLCHAIN_FILE)
            list(APPEND args -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE} "-DXBE_ZIG_EXTRA_FLAGS=${gui_flags}")
        else()
            list(APPEND args -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER} -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER})
        endif()
        ExternalProject_Add(fltk_${name}
            SOURCE_DIR ${fltk_SOURCE_DIR}
            BINARY_DIR ${dir}
            DOWNLOAD_COMMAND ""
            CMAKE_GENERATOR ${CMAKE_GENERATOR}
            CMAKE_ARGS -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON ${args}
            BUILD_COMMAND ${CMAKE_COMMAND} --build ${dir} --target fltk
            INSTALL_COMMAND ""
            BUILD_BYPRODUCTS ${dir}/lib/libfltk.a)
    endfunction()
    function(setup_gui_module backend)
        set(dir ${CMAKE_BINARY_DIR}/fltk-${backend})
        xbe_fltk(${backend} ${ARGN})
        add_library(setup_gui_${backend} MODULE ${XBE_ROOT_DIR}/src/setup/gui.cpp ${XBE_ROOT_DIR}/src/setup/gui_module.cpp)
        add_dependencies(setup_gui_${backend} fltk_${backend})
        set_target_properties(setup_gui_${backend} PROPERTIES PREFIX "" OUTPUT_NAME setup-gui-${backend}
            LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/setup-gui CXX_VISIBILITY_PRESET hidden)
        target_include_directories(setup_gui_${backend} PRIVATE ${fltk_SOURCE_DIR} ${dir} ${XBE_ROOT_DIR}/src/runtime
            ${CMAKE_BINARY_DIR}/generated ${stb_SOURCE_DIR} ${dir}/src)  # src: Wayland's protocol headers
        add_dependencies(setup_gui_${backend} version_header)
        target_compile_options(setup_gui_${backend} PRIVATE -idirafter /usr/include)
        target_link_libraries(setup_gui_${backend} PRIVATE ${dir}/lib/libfltk.a ${gui_libs_${backend}} ${CMAKE_DL_LIBS} m pthread)
        target_link_options(setup_gui_${backend} PRIVATE -Wl,--version-script=${XBE_ROOT_DIR}/src/setup/gui.map
            -Wl,-z,defs -Wl,--allow-shlib-undefined -s)  # stripped: Setup carries it, a third of the size
        set_property(TARGET setup_gui_${backend} APPEND PROPERTY LINK_DEPENDS ${XBE_ROOT_DIR}/src/setup/gui.map)
    endfunction()
    # X11: Xlib with Xft for the text, no Cairo or Pango. Wayland: Cairo and Pango draw, libdecor (bundled) the title bar
    # (linked by full path alone: gui.cpp includes FLTK's headers, none of theirs)
    pkg_check_modules(SETUP_X11 REQUIRED x11 xext xft xrender fontconfig)
    pkg_check_modules(SETUP_WAYLAND REQUIRED wayland-client wayland-cursor xkbcommon cairo pangocairo pango gobject-2.0
        glib-2.0)
    set(gui_libs_x11 ${SETUP_X11_LINK_LIBRARIES})
    set(gui_libs_wayland ${SETUP_WAYLAND_LINK_LIBRARIES})
    setup_gui_module(x11 FLTK_BACKEND_WAYLAND=OFF FLTK_BACKEND_X11=ON FLTK_USE_XFT=ON FLTK_USE_PANGO=OFF
        FLTK_GRAPHICS_CAIRO=OFF)
    setup_gui_module(wayland FLTK_BACKEND_WAYLAND=ON FLTK_BACKEND_X11=OFF)

    # both carried inside Setup (gui_linux.cpp .incbin's them), which links nothing of a desktop's
    set(gui_x11 ${CMAKE_BINARY_DIR}/setup-gui/setup-gui-x11.so)
    set(gui_wayland ${CMAKE_BINARY_DIR}/setup-gui/setup-gui-wayland.so)
    target_sources(setup PRIVATE ${XBE_ROOT_DIR}/src/setup/gui_linux.cpp)
    # the part of libmspack that takes the font out of the kit's trebuc32.exe (src/setup/mspack/README.md)
    target_sources(setup PRIVATE ${XBE_ROOT_DIR}/src/setup/mspack/mspack.c)
    set_source_files_properties(${XBE_ROOT_DIR}/src/setup/gui_linux.cpp PROPERTIES
        COMPILE_DEFINITIONS "SETUP_GUI_X11=\"${gui_x11}\";SETUP_GUI_WAYLAND=\"${gui_wayland}\""
        OBJECT_DEPENDS "${gui_x11};${gui_wayland}")
    add_dependencies(setup setup_gui_x11 setup_gui_wayland)
    target_link_libraries(setup PRIVATE ${CMAKE_DL_LIBS})
endif()
endif()  # NOT ANDROID

set(XBE_IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
# the overlay's font, Roboto Regular, as bytes in the executable (src/runtime/app/ui_font.cpp)
set(XBE_UI_FONT ${CMAKE_BINARY_DIR}/xbe_ui_font.cpp)
file(READ ${roboto_SOURCE_DIR}/Roboto-Regular.ttf XBE_UI_FONT_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1," XBE_UI_FONT_HEX "${XBE_UI_FONT_HEX}")
file(CONFIGURE OUTPUT ${XBE_UI_FONT} @ONLY CONTENT "// generated from Roboto-Regular.ttf
#include <cstddef>
namespace app {
extern const unsigned char kUiFont[] = {${XBE_UI_FONT_HEX}};
extern const size_t kUiFontSize = sizeof(kUiFont);
}
")
list(APPEND XBE_IMGUI_SOURCES ${XBE_UI_FONT})
# ... and the Japanese characters of the overlay's text, merged into it (tools/graphics/ui_font_ja.sh makes the file)
set(XBE_UI_FONT_JA ${CMAKE_BINARY_DIR}/xbe_ui_font_ja.cpp)
file(READ ${XBE_ROOT_DIR}/src/runtime/app/ui_font_ja.otf XBE_UI_FONT_JA_HEX HEX)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${XBE_ROOT_DIR}/src/runtime/app/ui_font_ja.otf)
string(REGEX REPLACE "(..)" "0x\\1," XBE_UI_FONT_JA_HEX "${XBE_UI_FONT_JA_HEX}")
file(CONFIGURE OUTPUT ${XBE_UI_FONT_JA} @ONLY CONTENT "// generated from ui_font_ja.otf
#include <cstddef>
namespace app {
extern const unsigned char kUiFontJa[] = {${XBE_UI_FONT_JA_HEX}};
extern const size_t kUiFontJaSize = sizeof(kUiFontJa);
}
")
list(APPEND XBE_IMGUI_SOURCES ${XBE_UI_FONT_JA})

# The host's window, events, display modes and audio come from SDL3 everywhere (app/main_sdl.cpp, audio/sdl_audio.cpp,
# XBE_SDL). Vulkan and OpenGL draw on both. Windows keeps its own crash dumps, system info and relaunch
# handover; each side's own sources are left out of the other's build.
file(GLOB XBE_RUNTIME_SOURCES CONFIGURE_DEPENDS ${XBE_ROOT_DIR}/src/runtime/*/*.cpp)
list(APPEND XBE_IMGUI_SOURCES ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp)
# app/android.cpp, the JNI calls of the Android app's own activities, goes to Android alone.
if(ANDROID)
    # with the digital release's unpacker, Setup's, which it reads the player's package with
    list(APPEND XBE_RUNTIME_SOURCES ${XBE_ROOT_DIR}/src/setup/store.cpp)
    set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/app/android.cpp PROPERTIES INCLUDE_DIRECTORIES ${XBE_ROOT_DIR}/src)
else()
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX "/app/android\\.cpp$")
endif()
if(WIN32)
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX "/(app/crash_posix|app/system_info_posix)\\.cpp$")
    set(XBE_SDL_SOURCES ${XBE_ROOT_DIR}/src/runtime/core/input.cpp ${XBE_ROOT_DIR}/src/runtime/core/haptics.cpp
        ${XBE_ROOT_DIR}/src/runtime/app/main_sdl.cpp
        ${XBE_ROOT_DIR}/src/runtime/app/touch.cpp ${XBE_ROOT_DIR}/src/runtime/app/screenshot.cpp
        ${XBE_ROOT_DIR}/src/runtime/audio/sdl_audio.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp)
else()
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX
        "/(app/crash|app/handover|app/system_info)\\.cpp$")
    set(XBE_SDL_SOURCES ${XBE_ROOT_DIR}/src/runtime/core/input.cpp ${XBE_ROOT_DIR}/src/runtime/core/haptics.cpp
        ${XBE_ROOT_DIR}/src/runtime/app/main_sdl.cpp
        ${XBE_ROOT_DIR}/src/runtime/app/touch.cpp ${XBE_ROOT_DIR}/src/runtime/app/screenshot.cpp
        ${XBE_ROOT_DIR}/src/runtime/audio/sdl_audio.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp)
endif()
# FSR 3.1's upscaler and frame generation shaders (src/runtime/gpu/ffx, AMD's FidelityFX SDK, MIT) as text in the
# executable, each by its path under ffx/ and ending in a 0: the Vulkan renderer compiles them with glslang when FSR 3.1
# is first asked for (gpu/fsr3.cpp, gpu/fsr3_fg_shaders.cpp)
set(XBE_FFX_DIR ${XBE_ROOT_DIR}/src/runtime/gpu/ffx)
file(GLOB_RECURSE XBE_FFX_FILES CONFIGURE_DEPENDS ${XBE_FFX_DIR}/*.h ${XBE_FFX_DIR}/*.glsl)
list(SORT XBE_FFX_FILES)
set(XBE_FFX_ARRAYS "")
set(XBE_FFX_TABLE "")
set(i 0)
foreach(f ${XBE_FFX_FILES})
    file(RELATIVE_PATH rel ${XBE_FFX_DIR} ${f})
    file(READ ${f} hex HEX)
    string(REGEX REPLACE "(..)" "0x\\1," hex "${hex}")
    string(APPEND XBE_FFX_ARRAYS "const unsigned char k${i}[] = {${hex}0};\n")
    string(APPEND XBE_FFX_TABLE "    {\"${rel}\", reinterpret_cast<const char*>(k${i}), sizeof(k${i}) - 1},\n")
    math(EXPR i "${i} + 1")
endforeach()
set(XBE_FFX_SOURCES ${CMAKE_BINARY_DIR}/xbe_ffx_sources.cpp)
file(CONFIGURE OUTPUT ${XBE_FFX_SOURCES} @ONLY CONTENT "// generated from src/runtime/gpu/ffx
#include <cstddef>
namespace gpu::fsr3 {
struct SourceFile {
    const char* path;
    const char* text;
    size_t size;
};
namespace {
${XBE_FFX_ARRAYS}}
extern const SourceFile kSources[] = {
${XBE_FFX_TABLE}};
extern const size_t kSourceCount = sizeof(kSources) / sizeof(kSources[0]);
}
")
list(APPEND XBE_RUNTIME_SOURCES ${XBE_FFX_SOURCES})
# SDL's headers go to the code that uses it alone (it is linked LINK_ONLY), so the generated sources' compile line stays
# the same
set_source_files_properties(${XBE_SDL_SOURCES} PROPERTIES INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include")
# Vulkan's and glslang's the same way, to the renderer and ImGui's backend for it
set(XBE_VULKAN_INCLUDES ${vulkan_headers_SOURCE_DIR}/include ${volk_SOURCE_DIR})
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/vulkan.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${XBE_VULKAN_INCLUDES};${vma_SOURCE_DIR}/include;${glslang_SOURCE_DIR};${glslang_BINARY_DIR}/include"
    COMPILE_DEFINITIONS IMGUI_IMPL_VULKAN_USE_VOLK COMPILE_OPTIONS -Wno-nullability-completeness)
# the frame generation's shaders compiled (gpu/fsr3_fg_shaders.cpp), without any Vulkan: glslang's headers alone
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/fsr3_fg_shaders.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${glslang_SOURCE_DIR};${glslang_BINARY_DIR}/include")
# VR theater mode (gpu/openxr.cpp): OpenXR's headers, where the system has them, and its Vulkan binding's types from
# the same headers as the renderer's. Without them the file is a stub and the mode is off (XBE_OPENXR not defined).
if(ANDROID)
    # a headset (Quest): the headers of Khronos's loader package, whose library the app packs (tools/downloads.cmake)
    include(${XBE_ROOT_DIR}/tools/downloads.cmake)
    openxr_fetch(XBE_OPENXR_INCLUDE_DIR)
else()
    find_path(XBE_OPENXR_INCLUDE_DIR openxr/openxr.h)
endif()
if(XBE_OPENXR_INCLUDE_DIR)
    set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/openxr.cpp PROPERTIES
        INCLUDE_DIRECTORIES "${XBE_VULKAN_INCLUDES}" COMPILE_DEFINITIONS "VK_NO_PROTOTYPES;XBE_OPENXR"
        COMPILE_OPTIONS "-isystem;${XBE_OPENXR_INCLUDE_DIR};-Wno-nullability-completeness")
    message(STATUS "OpenXR headers: ${XBE_OPENXR_INCLUDE_DIR} (VR theater mode)")
else()
    message(STATUS "no OpenXR headers: VR theater mode is off")
endif()
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/fsr3.cpp ${XBE_ROOT_DIR}/src/runtime/gpu/fsr3_fg.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${XBE_VULKAN_INCLUDES};${vma_SOURCE_DIR}/include;${glslang_SOURCE_DIR};${glslang_BINARY_DIR}/include"
    COMPILE_OPTIONS -Wno-nullability-completeness)
# LeiaSR's shared textures, and its runtime called behind __try
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/vulkan_win32.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${XBE_VULKAN_INCLUDES}" COMPILE_OPTIONS -Wno-nullability-completeness)
# what the renderer does for a device that lacks something (vulkan_polyfill.h)
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/vulkan_polyfill.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${XBE_VULKAN_INCLUDES}" COMPILE_OPTIONS -Wno-nullability-completeness)
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/sr_present.cpp PROPERTIES COMPILE_OPTIONS -fms-extensions)
# LeiaSR's Vulkan weaver on Linux: Leia's headers to the one file that calls it, its loader's object in the host
# (cmake/LeiaSR.cmake); without them that file says so in the log and the setting shows the picture flat
if(XBE_LEIASR_OBJECT)
    set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/sr_present_linux.cpp PROPERTIES
        INCLUDE_DIRECTORIES "${XBE_LEIASR_INCLUDE}" COMPILE_DEFINITIONS XBE_LEIASR=1)
    set_source_files_properties(${XBE_LEIASR_OBJECT} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    list(APPEND XBE_RUNTIME_SOURCES ${XBE_LEIASR_OBJECT})
endif()
set_source_files_properties(${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${XBE_VULKAN_INCLUDES}" COMPILE_DEFINITIONS IMGUI_IMPL_VULKAN_USE_VOLK)
# texture packs: SDL's PNG loader and stb_dxt
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/texture_pack.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include;${stb_SOURCE_DIR}")
# VR theater mode's room (gpu/room.cpp): SDL's PNG loader for the textures of the pack it embeds
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/room.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include")
# the shaders' GLSL to SPIR-V (gpu/glsl.cpp): glslang's GLSL front end
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/glsl.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${glslang_SOURCE_DIR};${glslang_BINARY_DIR}/include")
# the OpenGL renderer: SDL's headers for its GL headers and context, its shaders glslang's and SPIRV-Cross's
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/opengl.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include")
set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/opengl_glsl.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${glslang_SOURCE_DIR};${glslang_BINARY_DIR}/include;${spirv_cross_SOURCE_DIR}")
# glslang's libraries in the order they link, SPIRV-Cross's after them (GLSL before its core): the
# static libraries the host links and a player kit carries
set(XBE_GLSLANG_LIBS glslang glslang-default-resource-limits spirv-cross-glsl spirv-cross-core)
if(APPLE)
    set(XBE_GLSLANG_LIBS glslang glslang-default-resource-limits spirv-cross-msl spirv-cross-glsl spirv-cross-core)
    # the Metal renderer: Objective-C++ (compiled as such, as FLTK is in the cross build), its shaders glslang's and
    # SPIRV-Cross's, ImGui's backend for it
    set(XBE_METAL_SOURCES ${XBE_ROOT_DIR}/src/runtime/gpu/metal.mm ${imgui_SOURCE_DIR}/backends/imgui_impl_metal.mm)
    set_source_files_properties(${XBE_METAL_SOURCES} PROPERTIES
        COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc;-idirafter;${XBE_MACOS_SDK}/usr/include"
        INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include;${imgui_SOURCE_DIR}")
    set_source_files_properties(${XBE_ROOT_DIR}/src/runtime/gpu/metal_msl.cpp PROPERTIES
        INCLUDE_DIRECTORIES "${glslang_SOURCE_DIR};${glslang_BINARY_DIR}/include;${spirv_cross_SOURCE_DIR}")
    list(APPEND XBE_RUNTIME_SOURCES ${XBE_METAL_SOURCES})
else()
    list(FILTER XBE_RUNTIME_SOURCES EXCLUDE REGEX "/gpu/metal_msl\\.cpp$")
endif()

# a whole archive as --whole-archive ... --no-whole-archive, the way a player kit's link line has it. CMake's own
# WHOLE_ARCHIVE wraps it in --push-state and --pop-state when lld takes them, which zig c++ rejects
if(APPLE)
    set(CMAKE_LINK_LIBRARY_USING_XBE_WHOLE_ARCHIVE "LINKER:-force_load,<LIB_ITEM>")
else()
    set(CMAKE_LINK_LIBRARY_USING_XBE_WHOLE_ARCHIVE "LINKER:--whole-archive" "<LINK_ITEM>" "LINKER:--no-whole-archive")
endif()
set(CMAKE_LINK_LIBRARY_USING_XBE_WHOLE_ARCHIVE_SUPPORTED TRUE)
set(CMAKE_LINK_LIBRARY_XBE_WHOLE_ARCHIVE_ATTRIBUTES LIBRARY_TYPE=STATIC DEDUPLICATION=YES OVERRIDE=DEFAULT)

# how the generated code is compiled, here and by a player kit's Setup
set(XBE_GEN_COMPILE_OPTIONS -O2 -fno-strict-aliasing -Wno-unused-label -Wno-parentheses-equality -Wno-unused-variable)
if(APPLE)
    # the recompiled functions stay inside the executable: exported weak symbols would each be bound by dyld at launch
    list(APPEND XBE_GEN_COMPILE_OPTIONS -fvisibility=hidden)
endif()
set(XBE_HOST_DEFINITIONS UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
# what the host links besides SDL
if(WIN32)
    # d3d11: LeiaSR's weaver draws with it (gpu/sr_present.cpp)
    set(XBE_HOST_SYSTEM_LIBS d3d11 dxgi dxguid ole32 shell32 dbghelp winmm dwmapi ws2_32)
elseif(ANDROID)
    set(XBE_HOST_SYSTEM_LIBS ${CMAKE_DL_LIBS})  # bionic's libc has the threads: there is no libpthread to link
else()
    set(XBE_HOST_SYSTEM_LIBS ${CMAKE_DL_LIBS} pthread)
endif()
# macOS: the frameworks SDL's build links the game with (the Game link line of a zig-macos build lists them), for the kit
# Setup builds the game with. They are in every Mac's system; Setup's SDK has the stubs to link against
set(XBE_MACOS_FRAMEWORKS CoreMedia CoreVideo Cocoa UniformTypeIdentifiers IOKit ForceFeedback Carbon CoreAudio AudioToolbox
    AVFoundation Foundation GameController Metal QuartzCore CoreHaptics)

# One executable per recompiled image: its code from <XBE_GAME_SRC>/<config> (partitions as that config sets them),
# the runtime, XBE_HOST_SOURCES shared by every image of the game, and <XBE_GAME_SRC>/<game_dir> hooks only this
# image has. XBE_GAME_SRC (set by the project) is the game's source folder, also its include root.
# Expects assets/<xbe> and the config's out = "generated/<game_dir>". At run time the game may be a disc image instead.
function(add_xbe_image target xbe config partitions game_dir)
    set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/generated/${game_dir})
    set(GEN_SOURCES ${GEN}/x86_func_mapping.cpp)
    math(EXPR last "${partitions} - 1")
    foreach(i RANGE ${last})
        list(APPEND GEN_SOURCES ${GEN}/x86_recomp.${i}.cpp)
    endforeach()
    file(GLOB configs CONFIGURE_DEPENDS ${XBE_GAME_SRC}/*.toml ${XBE_XDK_DIR}/*/*.toml)
    # the xbe's SHA-1, checked on every build and rewritten only when it changed: what follows depends on the game by
    # its content (xbe_sha1.cmake)
    set(xbe_file ${CMAKE_CURRENT_SOURCE_DIR}/assets/${xbe})
    # without the game only the tools are configured (tools/build.sh --store unpacks the package with setup-linux), and
    # assets/ changing configures again: the game's targets appear once the game is there
    # XBE_KIT_ONLY: a player kit without the game, for a build machine that has none (CI). The kit needs from the xbe
    # only its SHA-1 (XBE_KIT_SHA1, set by the project) and image_symbols.h (addresses and layouts of XDK functions,
    # committed in XBE_GAME_SRC); nothing else of the game's code is generated, so only the kit's targets build
    set(kit_only OFF)
    if(XBE_KIT_ONLY AND NOT EXISTS ${xbe_file})
        if(NOT EXISTS ${XBE_GAME_SRC}/image_symbols.h OR NOT XBE_KIT_SHA1)
            message(FATAL_ERROR "XBE_KIT_ONLY needs ${XBE_GAME_SRC}/image_symbols.h and XBE_KIT_SHA1")
        endif()
        set(kit_only ON)
    endif()
    if(kit_only)
        file(MAKE_DIRECTORY ${GEN})
        configure_file(${XBE_GAME_SRC}/image_symbols.h ${GEN}/image_symbols.h COPYONLY)
        set(XBE_SHA1_FILE ${CMAKE_CURRENT_BINARY_DIR}/${target}_xbe.sha1)
        file(WRITE ${XBE_SHA1_FILE} "${XBE_KIT_SHA1}")
        add_custom_target(recompile_${target})
        message(STATUS "XBE_KIT_ONLY: no ${xbe}; the kit is built from ${XBE_GAME_SRC}/image_symbols.h")
    elseif(NOT EXISTS ${xbe_file})
        message(WARNING "${xbe_file} is missing: only the tools are configured (xbe_recomp, xbe_symbols, setup). Put "
            "the game in assets/ (tools/build.sh --iso, --store or --game).")
        file(MAKE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/assets)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets)
        # XBE_HOST_CHECK: the host compiled all the same (<target>_host_check), against an image_symbols.h written from
        # the config alone (tools/image_symbols.py): a port to another system checked before the game is at hand
        if(XBE_HOST_CHECK)
            find_package(Python3 REQUIRED COMPONENTS Interpreter)
            set(check_gen ${CMAKE_CURRENT_BINARY_DIR}/host_check/${game_dir})
            execute_process(COMMAND ${Python3_EXECUTABLE} ${XBE_ROOT_DIR}/tools/image_symbols.py
                ${XBE_GAME_SRC}/${config} ${XBE_XDK_DIR} ${check_gen}/image_symbols.h RESULT_VARIABLE rc)
            if(rc)
                message(FATAL_ERROR "tools/image_symbols.py failed")
            endif()
            set(check_hash ${CMAKE_CURRENT_BINARY_DIR}/host_check/xbe.cpp)
            file(WRITE ${check_hash} "// XBE_HOST_CHECK: no game, no hash\n")
            file(GLOB GAME_SOURCES CONFIGURE_DEPENDS ${XBE_GAME_SRC}/${game_dir}/*.cpp)
            add_library(${target}_host_check STATIC ${XBE_RUNTIME_SOURCES} ${XBE_HOST_SOURCES} ${GAME_SOURCES}
                ${XBE_IMGUI_SOURCES})
            target_include_directories(${target}_host_check PUBLIC ${XBE_GAME_SRC} ${XBE_ROOT_DIR}/src/runtime ${check_gen})
            target_include_directories(${target}_host_check SYSTEM PRIVATE ${imgui_SOURCE_DIR})
            target_compile_options(${target}_host_check PUBLIC -fno-strict-aliasing)
            target_compile_definitions(${target}_host_check PUBLIC ${XBE_HOST_DEFINITIONS})
            target_compile_definitions(${target}_host_check PRIVATE XBE_SDL XBE_DEBUG_FEATURES=0)
            target_link_libraries(${target}_host_check PUBLIC tomlplusplus::tomlplusplus $<LINK_ONLY:SDL3::SDL3-static>)
            add_dependencies(${target}_host_check SDL3::SDL3-static ${XBE_GLSLANG_LIBS})
        endif()
        return()
    endif()
    if(NOT kit_only)
    set(XBE_SHA1_FILE ${CMAKE_CURRENT_BINARY_DIR}/${target}_xbe.sha1)
    # the build's own recompiler, by its target: CMake only puts a target's path in a command itself when not cross
    # compiling, and a toolchain file setting CMAKE_SYSTEM_NAME counts as cross compiling even on that system
    set(codegen ${XBE_CODEGEN_TOOL})
    if(TARGET ${XBE_CODEGEN_TOOL})
        set(codegen $<TARGET_FILE:${XBE_CODEGEN_TOOL}>)
    endif()
    add_custom_target(${target}_xbe_sha1
        COMMAND ${CMAKE_COMMAND} -DMODE=stamp -DXBE=${xbe_file} -DOUT=${XBE_SHA1_FILE}
            -P ${XBE_ROOT_DIR}/cmake/xbe_sha1.cmake
        BYPRODUCTS ${XBE_SHA1_FILE}
        COMMENT "Checking ${xbe}"
        VERBATIM)
    add_custom_command(
        OUTPUT ${GEN}/codegen.stamp
        BYPRODUCTS ${GEN_SOURCES} ${GEN}/x86_recomp_shared.h ${GEN}/image_symbols.h
        COMMAND ${codegen} ${XBE_GAME_SRC}/${config} --xdk ${XBE_XDK_DIR}
        COMMAND ${CMAKE_COMMAND} -E touch ${GEN}/codegen.stamp
        DEPENDS ${XBE_CODEGEN_TOOL} ${configs} ${XBE_SHA1_FILE}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Recompiling ${xbe}"
        VERBATIM)
    add_custom_target(recompile_${target} DEPENDS ${GEN}/codegen.stamp)
    add_dependencies(recompile_${target} ${target}_xbe_sha1)
    endif()
    set_source_files_properties(${GEN_SOURCES} PROPERTIES GENERATED TRUE COMPILE_OPTIONS "${XBE_GEN_COMPILE_OPTIONS}")
    file(GLOB GAME_SOURCES CONFIGURE_DEPENDS ${XBE_GAME_SRC}/${game_dir}/*.cpp)
    # the xbe's SHA-1 in the executable: it checks the game it finds is the release it was made from
    set(XBE_HASH ${CMAKE_CURRENT_BINARY_DIR}/${target}_xbe.cpp)
    # XBE_ALSO_SHA1 (set by the project): releases whose code and data are the same and only the header differs, as
    # the list separator is the shell's they travel comma-separated
    string(REPLACE ";" "," XBE_ALSO_SHA1_ARG "${XBE_ALSO_SHA1}")
    add_custom_command(
        OUTPUT ${XBE_HASH}
        COMMAND ${CMAKE_COMMAND} -DMODE=cpp -DSHA=${XBE_SHA1_FILE} -DALSO=${XBE_ALSO_SHA1_ARG} -DOUT=${XBE_HASH}
            -P ${XBE_ROOT_DIR}/cmake/xbe_sha1.cmake
        DEPENDS ${XBE_SHA1_FILE} ${XBE_ROOT_DIR}/cmake/xbe_sha1.cmake
        VERBATIM)
    # Everything but the title's own code: the runtime, the game's hooks, ImGui and the xbe's hash. It reads only the
    # addresses in image_symbols.h, so it can be built ahead and linked with game code recompiled on another machine
    # (a player-side build, see add_xbe_player_kit).
    # Two of it from the same sources: <target>_host without the debug features, <target>_host_debug with them
    # (XBE_DEBUG_FEATURES, core/diag.h). The game links the one the option names; a player kit carries both.
    foreach(host ${target}_host ${target}_host_debug)
        add_library(${host} STATIC ${XBE_RUNTIME_SOURCES} ${XBE_HOST_SOURCES} ${GAME_SOURCES} ${XBE_IMGUI_SOURCES} ${XBE_HASH})
        add_dependencies(${host} recompile_${target})
        target_include_directories(${host} PUBLIC ${XBE_GAME_SRC} ${XBE_ROOT_DIR}/src/runtime ${GEN})
        # ImGui's headers, its copy of stb_truetype among them for a game's hooks that draw glyphs
        target_include_directories(${host} SYSTEM PRIVATE ${imgui_SOURCE_DIR})
        target_compile_options(${host} PUBLIC -fno-strict-aliasing)
        target_compile_definitions(${host} PUBLIC ${XBE_HOST_DEFINITIONS})
        target_link_libraries(${host} PUBLIC tomlplusplus::tomlplusplus $<LINK_ONLY:SDL3::SDL3-static> ${XBE_HOST_SYSTEM_LIBS})
        # the game's hooks see an SDL window (src/conker/game), the runtime's input code hands it the controllers
        target_compile_definitions(${host} PRIVATE XBE_SDL)
        foreach(lib ${XBE_GLSLANG_LIBS})
            target_link_libraries(${host} PUBLIC $<LINK_ONLY:${lib}>)
        endforeach()
    endforeach()
    target_compile_definitions(${target}_host PRIVATE XBE_DEBUG_FEATURES=0)
    target_compile_definitions(${target}_host_debug PRIVATE XBE_DEBUG_FEATURES=1)
    set(game_host ${target}_host)
    if(XBE_DEBUG_FEATURES)
        set(game_host ${target}_host_debug)
    endif()

    if(ANDROID)
        # the app's libmain.so, which SDL's activity loads and calls SDL_main in
        add_library(${target} SHARED ${GEN_SOURCES})
        set_target_properties(${target} PROPERTIES OUTPUT_NAME main)
        # ES 2/3's library ahead of SDL's ES 1 one: ImGui's OpenGL backend links its calls, which bind to the first
        target_link_options(${target} PRIVATE ${XBE_ANDROID_LINK_OPTIONS} -lGLESv2)
    else()
        add_executable(${target} WIN32 ${GEN_SOURCES})
    endif()
    xbe_output(${target})
    add_dependencies(${target} recompile_${target})
    if(TARGET xbe_dlss)
        add_dependencies(${target} xbe_dlss)  # built with the game, beside it
    endif()
    target_include_directories(${target} PRIVATE ${XBE_ROOT_DIR}/src/runtime ${GEN})
    # whole: an archive member is otherwise only taken for a symbol nothing defines yet, and every function the host
    # replaces already has the recompiled weak definition, so the replacements would be left out
    target_link_libraries(${target} PRIVATE "$<LINK_LIBRARY:XBE_WHOLE_ARCHIVE,${game_host}>")
    # lld keeps the recompiled weak functions overridable by the host ones; Apple's linker does the same (a strong
    # definition beats a weak one)
    if(APPLE)
        target_link_options(${target} PRIVATE -Wl,-stack_size,0x4000000)  # the main thread's room, as Spawn's threads
        # the Metal renderer's upscaler (MetalFX, macOS 13 on): linked weakly, the game starts without it
        target_link_options(${target} PRIVATE -Wl,-weak_framework,MetalFX)
        set_target_properties(${target} PROPERTIES MACOSX_BUNDLE OFF)
    else()
        target_link_options(${target} PRIVATE -fuse-ld=lld -g)
    endif()
    if(WIN32)
        target_link_options(${target} PRIVATE -municode -Wl,--subsystem,windows)  # the host's entry is wWinMain; Zig ignores -mwindows, which WIN32 adds
        xbe_link_icon(${target})
        if(XBE_PDB)
            target_compile_options(${target}_host PRIVATE -g -gcodeview)
            target_compile_options(${target}_host_debug PRIVATE -g -gcodeview)
            target_compile_options(${target} PRIVATE -g -gcodeview)
            # zig writes <target>.pdb itself for a COFF link with debug info, and takes no --pdb
            target_link_options(${target} PRIVATE -g)
        endif()
    endif()
    set_target_properties(${target} PROPERTIES XBE_FILE ${xbe} XBE_SHA1_FILE ${XBE_SHA1_FILE} XBE_CONFIG ${config}
        XBE_GEN ${GEN})
endfunction()

# A player kit for an image (the Zig builds, cmake/zig-windows.cmake and cmake/zig-glibc.cmake): everything a player needs
# to build the game from their own copy, and none of the title's code. Staged in <build>/package/<target>, one half of
# it per build (tools/package.cmake puts the two together):
#   setup-windows.exe  Setup: finds the game, recompiles, compiles and links <target>.exe (or <target>) beside it
#   kit/kit.toml       what Setup reads first: the release's sha1, the config, the recompiler, the headers
#   kit/<os>.toml      how to build for that OS (windows: <target>.exe, linux: the native <target>): the compiler, its
#                      flags and the libraries
#   kit/bin/           xbe_recomp (the packaging script adds the Linux one, and setup-linux beside setup-windows.exe)
#   kit/config, xdk/   the image's config and the XDK tables
#   kit/include/       the headers the generated code includes, and image_symbols.h to check the recompile against
#   kit/lib/<os>/      the prebuilt host (runtime, game hooks, ImGui) with and without the debug features, glslang and SDL
#   kit/files/<os>/    what Setup puts beside the game as it is: the DLSS module and NVIDIA's library (cmake/Dlss.cmake)
# <os>.toml's [toolchain.windows] and [toolchain.linux] (the archive of the compiler of the version the kit was
# built with, Zig, for the host it runs on, kit/toolchain/<archive> inside Setup, and its SHA-256) are added by the packaging script; Setup
# unpacks it into kit/toolchain/<os>-<host> on the first run, and cxx is relative to that.
# title is the name Setup shows.
function(add_xbe_player_kit target title)
    if(NOT XBE_ZIG_TARGET)
        message(FATAL_ERROR "add_xbe_player_kit needs a Zig build (cmake/zig-windows.cmake or cmake/zig-glibc.cmake): "
            "players build with the same toolchain")
    elseif(WIN32)
        set(os windows)
    elseif(APPLE)
        set(os macos)
    else()
        set(os linux)
    endif()
    get_target_property(xbe ${target} XBE_FILE)
    get_target_property(sha1_file ${target} XBE_SHA1_FILE)
    get_target_property(config ${target} XBE_CONFIG)
    get_target_property(gen ${target} XBE_GEN)
    set(pkg ${CMAKE_BINARY_DIR}/package/${target})
    set(kit ${pkg}/kit)
    string(REPLACE ";" "," XBE_ALSO_SHA1_ARG "${XBE_ALSO_SHA1}")
    set(lib lib/${os})

    # the compile line of the generated sources, as add_xbe_image's target has it in a Release build
    separate_arguments(cxx_flags NATIVE_COMMAND "${XBE_KIT_CXX_FLAGS} -DNDEBUG")
    set(cxxflags ${cxx_flags} ${CMAKE_CXX20_EXTENSION_COMPILE_OPTION})
    foreach(d ${XBE_HOST_DEFINITIONS})
        list(APPEND cxxflags -D${d})
    endforeach()
    list(APPEND cxxflags ${XBE_GEN_COMPILE_OPTIONS})
    # the link line: the host whole (its replacements beat the recompiled weak functions), glslang, SDL and its system
    # libraries (SDL3staticTargets.cmake), the host's, CMake's defaults for a C++ program
    separate_arguments(std_libs NATIVE_COMMAND "${CMAKE_CXX_STANDARD_LIBRARIES}")
    if(os STREQUAL "macos")
        set(libs -Xlinker -force_load -Xlinker ${lib}/lib${target}_host.a)
    else()
        set(libs -Wl,--whole-archive ${lib}/lib${target}_host.a -Wl,--no-whole-archive)
    endif()
    foreach(l ${XBE_GLSLANG_LIBS})
        list(APPEND libs ${lib}/$<TARGET_FILE_NAME:${l}>)
    endforeach()
    list(APPEND libs ${lib}/libSDL3.a)
    if(os STREQUAL "windows")
        set(sdl_libs m kernel32 user32 gdi32 winmm imm32 ole32 oleaut32 version uuid advapi32 setupapi shell32 dinput8)
        separate_arguments(ldflags NATIVE_COMMAND "${XBE_KIT_CXX_FLAGS}")
        list(APPEND ldflags -Wl,--subsystem,windows -municode -fuse-ld=lld)  # Zig ignores -mwindows
        list(APPEND libs ${lib}/icon.res)  # the exe's icon
        set(cxx zig)
        set(driver c++)
    elseif(os STREQUAL "macos")
        set(sdl_libs m)
        # the compile flags too, as CMake links, but not this machine's SDK (-isysroot, -iframework, -F): the player's
        # Mac needs none, Setup links against the kit's own stubs (tools/macos_stubs.py)
        separate_arguments(ldflags NATIVE_COMMAND "${XBE_KIT_CXX_FLAGS}")
        set(kept)
        set(skip OFF)
        foreach(f ${ldflags})
            if(skip)
                set(skip OFF)
            elseif(f STREQUAL "-isysroot" OR f STREQUAL "-iframework")
                set(skip ON)
            elseif(NOT f MATCHES "^-F")
                list(APPEND kept ${f})
            endif()
        endforeach()
        set(ldflags ${kept} -Wl,-stack_size,0x4000000)  # the main thread's room, as Spawn's threads
        # the cxxflags, the same
        set(kept)
        set(skip OFF)
        foreach(f ${cxxflags})
            if(skip)
                set(skip OFF)
            elseif(f STREQUAL "-isysroot" OR f STREQUAL "-iframework")
                set(skip ON)
            elseif(NOT f MATCHES "^-F")
                list(APPEND kept ${f})
            endif()
        endforeach()
        set(cxxflags ${kept})
        set(cxx zig)
        set(driver c++)
    else()
        set(sdl_libs m)
        # the compile flags too, as CMake links: without zig's -target the game would ask for this host's glibc
        separate_arguments(ldflags NATIVE_COMMAND "${XBE_KIT_CXX_FLAGS}")
        list(APPEND ldflags -fuse-ld=lld -pthread)
        set(cxx zig)
        set(driver c++)  # zig's own first argument, before every compile and link
    endif()
    # stripped: what Setup links is for playing, Zig's own libc++ and unwinder come with their debug info otherwise (a
    # build from source is the one to debug)
    list(APPEND ldflags -s)
    foreach(l ${sdl_libs} ${XBE_HOST_SYSTEM_LIBS})
        list(APPEND libs -l${l})
    endforeach()
    if(os STREQUAL "macos")
        # what SDL's own build links (SDL3's CMake picks them from the SDK: the Game's link line has the list)
        foreach(f ${XBE_MACOS_FRAMEWORKS})
            list(APPEND libs -framework ${f})
        endforeach()
        # MetalFX (the Metal renderer's upscaler) is macOS 13 on: linked weakly, the game starts without it
        list(APPEND libs -weak_framework MetalFX)
        # what the SDK's stubs bring in through the frameworks above, and the kit's own do not
        list(APPEND libs -framework AppKit -framework CoreFoundation -framework CoreGraphics -framework CoreServices
            -lobjc)
    endif()
    list(APPEND libs ${std_libs})
    # beside the game: the DLSS module and NVIDIA's DLSS library, when this build makes them
    set(files)
    set(copy_files)
    if(TARGET xbe_dlss)
        set(files files/${os}/$<TARGET_FILE_NAME:xbe_dlss>)
        foreach(runtime ${XBE_DLSS_RUNTIME})
            get_filename_component(runtime_name ${runtime} NAME)
            list(APPEND files files/${os}/${runtime_name})
        endforeach()
        set(copy_files COMMAND ${CMAKE_COMMAND} -E make_directory ${kit}/files/${os}
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:xbe_dlss> ${XBE_DLSS_RUNTIME} ${kit}/files/${os}/
            COMMAND ${CMAKE_COMMAND} -E copy ${XBE_DLSS_DIR}/LICENSE.txt ${pkg}/NVIDIA_RTX_SDKS_LICENSE.txt)
    endif()
    set(toml "# written by add_xbe_player_kit; Setup reads it\n")
    # the sha1 is filled in at build time, from the game in assets/ then (xbe_sha1.cmake)
    string(APPEND toml "title = \"${title}\"\nexe = \"${target}\"\nxbe = \"${xbe}\"\nsha1 = \"@XBE_SHA1@\"\nalso_sha1 = [@XBE_ALSO_SHA1@]\n")
    get_filename_component(config_name ${config} NAME)
    string(APPEND toml "config = \"config/${config_name}\"\nxdk = \"xdk\"\nrecomp = \"bin/xbe_recomp\"\n")
    string(APPEND toml "include = [\"include\"]\n")
    file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/${target}_kit.toml.in CONTENT "${toml}")
    set(toml "# written by add_xbe_player_kit: building ${target} for ${os}; Setup reads it\ncxx = \"${cxx}\"\n")
    foreach(key driver cxxflags ldflags libs files)
        set(items)
        foreach(v ${${key}})
            list(APPEND items "\"${v}\"")
        endforeach()
        list(JOIN items ", " items)
        string(APPEND toml "${key} = [${items}]\n")
    endforeach()
    # the host in libs, and the one Setup links in its place with the debug features (--debug-features)
    string(APPEND toml "host = \"${lib}/lib${target}_host.a\"\nhost_debug = \"${lib}/lib${target}_host_debug.a\"\n")
    file(GENERATE OUTPUT ${kit}/${os}.toml CONTENT "${toml}")

    set(extra)
    if(os STREQUAL "windows")
        set(extra COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:setup> ${pkg}/
            COMMAND ${CMAKE_COMMAND} -E copy ${XBE_ICON_RES} ${kit}/${lib}/)
    endif()
    set(glslang_libs)
    foreach(l ${XBE_GLSLANG_LIBS})
        list(APPEND glslang_libs $<TARGET_FILE:${l}>)
    endforeach()
    # <os>.toml is written at configure time, so the rest of the folder is cleared around it
    add_custom_target(${target}_kit
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${pkg}/assets ${pkg}/THIRD_PARTY.txt ${pkg}/NVIDIA_RTX_SDKS_LICENSE.txt
            ${kit}/bin ${kit}/config ${kit}/xdk
            ${kit}/include ${kit}/lib ${kit}/files/${os} ${kit}/kit.toml
        COMMAND ${CMAKE_COMMAND} -E make_directory ${kit}/bin ${kit}/config ${kit}/include/cpu
            ${kit}/${lib}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:xbe_recomp> ${kit}/bin/
        COMMAND ${CMAKE_COMMAND} -DMODE=kit -DSHA=${sha1_file} -DALSO=${XBE_ALSO_SHA1_ARG} -DIN=${CMAKE_BINARY_DIR}/${target}_kit.toml.in
            -DOUT=${kit}/kit.toml -P ${XBE_ROOT_DIR}/cmake/xbe_sha1.cmake
        COMMAND ${CMAKE_COMMAND} -E copy ${XBE_GAME_SRC}/${config} ${kit}/config/
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${XBE_XDK_DIR} ${kit}/xdk
        COMMAND ${CMAKE_COMMAND} -E copy ${XBE_ROOT_DIR}/src/runtime/cpu/x86_ops.h ${XBE_ROOT_DIR}/src/runtime/cpu/x86_context.h
            ${kit}/include/cpu/
        COMMAND ${CMAKE_COMMAND} -E copy ${gen}/image_symbols.h ${kit}/include/
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}_host> $<TARGET_FILE:${target}_host_debug>
            $<TARGET_FILE:SDL3::SDL3-static> ${kit}/${lib}/
        COMMAND ${CMAKE_COMMAND} -E copy ${glslang_libs} ${kit}/${lib}/
        ${copy_files}
        ${extra}
        COMMAND ${CMAKE_COMMAND} -E copy ${XBE_ROOT_DIR}/THIRD_PARTY.txt ${pkg}/
        DEPENDS ${target}_host ${target}_host_debug setup xbe_recomp SDL3::SDL3-static ${XBE_GLSLANG_LIBS} ${sha1_file}
            $<TARGET_NAME_IF_EXISTS:xbe_dlss> $<TARGET_NAME_IF_EXISTS:xbe_icon>
        COMMENT "Staging the ${os} player kit for ${target} in ${pkg}"
        VERBATIM)
endfunction()

# The Android kit for an image (cmake/zig-android.cmake), Setup's Android half: everything a player's PC
# needs to build libmain.so from their own copy, and none of the title's code. Staged in <build>/package/<target>-android;
# tools/package.cmake adds the base APK (apk/base.apk) and puts what
# Setup does not already carry inside each Setup.
#   kit/kit.toml       as a player kit's (add_xbe_player_kit)
#   kit/android.toml   how to build libmain.so: the compiler, its flags and the libraries. {kit} in a flag is the
#                      folder the kit is unpacked in; a library not starting with - is a path in it
#   kit/config, xdk/, include/  as a player kit's
#   kit/lib/android/   the prebuilt host (runtime, game hooks, ImGui, the JNI calls of the app), with and without the
#                      debug features, glslang and SDL
#   kit/sysroot/       the NDK's sysroot, its headers and the link stubs of the system libraries the game uses
function(add_xbe_android_kit target title)
    get_target_property(xbe ${target} XBE_FILE)
    get_target_property(sha1_file ${target} XBE_SHA1_FILE)
    get_target_property(config ${target} XBE_CONFIG)
    get_target_property(gen ${target} XBE_GEN)
    set(pkg ${CMAKE_BINARY_DIR}/package/${target}-android)
    set(kit ${pkg}/kit)
    string(REPLACE ";" "," XBE_ALSO_SHA1_ARG "${XBE_ALSO_SHA1}")
    set(lib lib/android)
    set(crt usr/lib/aarch64-linux-android/${XBE_ANDROID_API})

    # the generated sources' compile line, as add_xbe_image's target has it in a Release build
    separate_arguments(cxx_flags NATIVE_COMMAND "${XBE_KIT_CXX_FLAGS} -DNDEBUG")
    set(cxxflags ${cxx_flags} ${CMAKE_CXX20_EXTENSION_COMPILE_OPTION})
    foreach(d ${XBE_HOST_DEFINITIONS})
        list(APPEND cxxflags -D${d})
    endforeach()
    list(APPEND cxxflags ${XBE_GEN_COMPILE_OPTIONS})
    # the link line: a shared library, the host whole, glslang, SDL and the system libraries SDL and the host link
    separate_arguments(ldflags NATIVE_COMMAND "${XBE_KIT_CXX_FLAGS}")
    list(APPEND ldflags -shared -fuse-ld=lld -pthread ${XBE_ANDROID_LINK_OPTIONS} "-L{kit}/sysroot/${crt}")
    list(APPEND ldflags -s)  # stripped, as the desktop kits
    set(libs -Wl,--whole-archive ${lib}/lib${target}_host.a -Wl,--no-whole-archive)
    foreach(l ${XBE_GLSLANG_LIBS})
        list(APPEND libs ${lib}/$<TARGET_FILE_NAME:${l}>)
    endforeach()
    list(APPEND libs ${lib}/libSDL3.a)
    # ES 2 first, as above; log and android are SDL's, which the app's own CMake build gets from SDL's target
    set(system_libs OpenSLES GLESv2 GLESv1_CM log android ${XBE_HOST_SYSTEM_LIBS} m)
    # by their paths in the kit, not -l: for a library it found by name, Zig 0.17 gives lld -L/ -l:<its full path>, which
    # no Windows path survives ("unable to find library -l:C:\...\libGLESv2.so"). Their SONAMEs are what the app needs
    foreach(l ${system_libs})
        list(APPEND libs sysroot/${crt}/lib${l}.so)
    endforeach()
    set(toml "# written by add_xbe_android_kit; Setup reads it\n")
    string(APPEND toml "title = \"${title}\"\nexe = \"${target}\"\nxbe = \"${xbe}\"\nsha1 = \"@XBE_SHA1@\"\nalso_sha1 = [@XBE_ALSO_SHA1@]\n")
    get_filename_component(config_name ${config} NAME)
    string(APPEND toml "config = \"config/${config_name}\"\nxdk = \"xdk\"\nrecomp = \"bin/xbe_recomp\"\n")
    string(APPEND toml "include = [\"include\"]\n")
    file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/${target}_android_kit.toml.in CONTENT "${toml}")
    set(toml "# written by add_xbe_android_kit: building libmain.so for Android (API ${XBE_ANDROID_API}); Setup reads it\n")
    string(APPEND toml "cxx = \"zig\"\nsysroot = \"sysroot\"\napi = ${XBE_ANDROID_API}\n")
    set(driver c++)
    foreach(key driver cxxflags ldflags libs)
        set(items)
        foreach(v ${${key}})
            list(APPEND items "\"${v}\"")
        endforeach()
        list(JOIN items ", " items)
        string(APPEND toml "${key} = [${items}]\n")
    endforeach()
    # the host in libs, and the one Setup links in its place with the debug features
    string(APPEND toml "host = \"${lib}/lib${target}_host.a\"\nhost_debug = \"${lib}/lib${target}_host_debug.a\"\n")
    file(GENERATE OUTPUT ${kit}/android.toml CONTENT "${toml}")

    set(glslang_libs)
    foreach(l ${XBE_GLSLANG_LIBS})
        list(APPEND glslang_libs $<TARGET_FILE:${l}>)
    endforeach()
    # the sysroot's link stubs for the libraries above, and the start and end of a shared library
    set(stubs crtbegin_so.o crtend_so.o libc.so libm.so libdl.so)
    foreach(l ${system_libs})
        list(APPEND stubs lib${l}.so)
    endforeach()
    list(REMOVE_DUPLICATES stubs)
    list(TRANSFORM stubs PREPEND ${XBE_ANDROID_SYSROOT}/${crt}/)
    add_custom_target(${target}_android_kit
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${pkg}/THIRD_PARTY.txt ${kit}/bin ${kit}/apk ${kit}/config ${kit}/xdk
            ${kit}/include ${kit}/lib ${kit}/sysroot ${kit}/kit.toml
        COMMAND ${CMAKE_COMMAND} -E make_directory ${kit}/config ${kit}/include/cpu ${kit}/${lib} ${kit}/sysroot/${crt}
        COMMAND ${CMAKE_COMMAND} -DMODE=kit -DSHA=${sha1_file} -DALSO=${XBE_ALSO_SHA1_ARG}
            -DIN=${CMAKE_BINARY_DIR}/${target}_android_kit.toml.in -DOUT=${kit}/kit.toml -P ${XBE_ROOT_DIR}/cmake/xbe_sha1.cmake
        COMMAND ${CMAKE_COMMAND} -E copy ${XBE_GAME_SRC}/${config} ${kit}/config/
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${XBE_XDK_DIR} ${kit}/xdk
        COMMAND ${CMAKE_COMMAND} -E copy ${XBE_ROOT_DIR}/src/runtime/cpu/x86_ops.h ${XBE_ROOT_DIR}/src/runtime/cpu/x86_context.h
            ${kit}/include/cpu/
        COMMAND ${CMAKE_COMMAND} -E copy ${gen}/image_symbols.h ${kit}/include/
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}_host> $<TARGET_FILE:${target}_host_debug>
            $<TARGET_FILE:SDL3::SDL3-static> ${kit}/${lib}/
        COMMAND ${CMAKE_COMMAND} -E copy ${glslang_libs} ${kit}/${lib}/
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${XBE_ANDROID_SYSROOT}/usr/include ${kit}/sysroot/usr/include
        COMMAND ${CMAKE_COMMAND} -E copy ${stubs} ${kit}/sysroot/${crt}/
        COMMAND ${CMAKE_COMMAND} -E copy ${XBE_ROOT_DIR}/THIRD_PARTY.txt ${pkg}/
        DEPENDS ${target}_host ${target}_host_debug SDL3::SDL3-static ${XBE_GLSLANG_LIBS} ${sha1_file}
        COMMENT "Staging the Android kit for ${target} in ${pkg}"
        VERBATIM)
endfunction()
