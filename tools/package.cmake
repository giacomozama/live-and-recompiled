# package.cmake - build the player release, on Linux or Windows: setup-windows.exe and setup-linux, each with the kit
# (everything but the game's code) inside it, and on Linux with a macOS SDK ($SDKROOT) the Mac's Setup too: an app bundle
# with the kit beside its executable, in a LiveAndRecompiled-<version>-macos-arm64.zip.
#
# Players build the game on their own machine from their own copy: Setup takes the game from where it is pointed, unpacks the
# pinned Zig it carries for its host, recompiles the game, compiles the result and links it: Game.exe on Windows, the native Game
# on Linux (against glibc). Nothing in the release is the title's code.
#
#   cmake -P tools/package.cmake                    build the kit, test it against the game in assets/, zip it
#   cmake -DTEST=OFF -P tools/package.cmake         skip the test
#   cmake -DJOBS=N -P tools/package.cmake           parallel jobs (default: every core)
# tools/package.sh and tools/package.bat run it with the same options as flags.
#
# Output: out/release/LiveAndRecompiled/, out/release/LiveAndRecompiled-<version>-windows-x86_64.zip and, packaged on Linux,
# out/release/LiveAndRecompiled-<version>-linux-x86_64.tar.gz
# Everything is built with the pinned Zig: Game.exe and setup-windows.exe for Windows, on either host, and on Linux
# setup-linux and the native game's prebuilt host against glibc 2.31 (the X11, Wayland, Pango, Cairo and audio headers
# SDL and FLTK need are Linux's): a release packaged on Windows has setup-windows.exe alone. The test runs this host's
# Setup: setup-linux on Linux for the native Game, setup-windows.exe on Windows for Game.exe.
cmake_minimum_required(VERSION 3.25)
include(${CMAKE_CURRENT_LIST_DIR}/configure.cmake)

set(OUT ${XBE_ROOT}/out/release)
set(NAME LiveAndRecompiled)
if(NOT DEFINED TEST)
    set(TEST ON)
endif()
if(NOT JOBS)
    cmake_host_system_information(RESULT JOBS QUERY NUMBER_OF_LOGICAL_CORES)
endif()

function(build dir)
    execute_process(COMMAND ${CMAKE_COMMAND} --build ${XBE_BUILDS}/${dir}/obj --target ${ARGN} -j ${JOBS}
        COMMAND_ERROR_IS_FATAL ANY)
endfunction()

message(STATUS "[1/5] toolchain")
toolchain_fetch(ZIG ${TOOLCHAIN_HOST})

message(STATUS "[2/5] kit")
if(NOT EXISTS ${XBE_ROOT}/assets/default.xbe)
    message(FATAL_ERROR "no game in assets/: put the supported release there first (see README.md)")
endif()
if(NOT CMAKE_HOST_WIN32)
    # first: its xbe_recomp is the zig-windows build's codegen tool here; on Windows that build runs its own
    xbe_configure(zig-glibc)
    build(zig-glibc Game_kit setup)
endif()
xbe_configure(zig-windows)
build(zig-windows Game_kit)
# macOS (Apple Silicon): built here too, with a macOS SDK ($SDKROOT: cmake/zig-macos.cmake) and the recompiler above; without
# one, the release has no macOS half. The Mac's own recompiler, host library and Setup come from this build
set(MACOS OFF)
if(NOT CMAKE_HOST_WIN32 AND (DEFINED ENV{SDKROOT} OR XBE_MACOS_SDK))
    set(MACOS ON)
    xbe_configure(zig-macos)
    build(zig-macos Game_kit setup)
else()
    message(STATUS "      no macOS SDK (SDKROOT): the release has no macOS Setup")
endif()

set(DEST ${OUT}/${NAME})
message(STATUS "[3/5] staging ${DEST}")
file(REMOVE_RECURSE ${DEST})
file(COPY ${XBE_BUILDS}/zig-windows/obj/package/Game/ DESTINATION ${DEST})
file(COPY ${XBE_ROOT}/LICENSE DESTINATION ${DEST})
# Windows opens a file by its extension, so that archive carries the licence as LICENSE.txt
file(COPY_FILE ${XBE_ROOT}/LICENSE ${DEST}/LICENSE.txt ONLY_IF_DIFFERENT)
if(NOT CMAKE_HOST_WIN32)
    # the Linux half beside it: kit.toml and the rest are the same in both
    file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/linux.toml DESTINATION ${DEST}/kit)
    file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/lib/linux DESTINATION ${DEST}/kit/lib)
    if(EXISTS ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/files/linux)
        file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/files/linux DESTINATION ${DEST}/kit/files)
    endif()
    file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/bin/xbe_recomp DESTINATION ${DEST}/kit/bin)
endif()
if(NOT CMAKE_HOST_WIN32)
    # dynamic against glibc 2.31 like the game: its window needs X11, which a static musl program cannot load
    file(COPY ${XBE_BUILDS}/zig-glibc/bin/setup-linux DESTINATION ${DEST})
endif()
# the compiler goes inside each Setup with the kit: the pinned Zig's own archive for the host Setup runs on, which Setup
# unpacks into its working folder on the player's machine (for Game.exe on Windows, the native Game on Linux)
# the kit of an OS is in ${DEST}/kit, but for macOS: its own recompiler is in the bin of that folder too (KIT_FROM_macos)
function(kit_dir_of os var)
    if(DEFINED KIT_FROM_${os})
        set(${var} ${KIT_FROM_${os}} PARENT_SCOPE)
    else()
        set(${var} ${DEST}/kit PARENT_SCOPE)
    endif()
endfunction()
function(kit_toolchain os host)
    toolchain_archive(ZIG ${host} archive)
    file(SHA256 ${archive} sha)
    set(toml "\n# the compiler (Zig ${ZIG_VERSION}) for the host Setup runs on: the archive inside Setup, unpacked into ")
    string(APPEND toml "work/toolchain/${os}-<host> once\n")
    string(APPEND toml "[toolchain.${host}]\narchive = \"${ZIG_${host}_ARCHIVE}\"\nsha256 = \"${sha}\"\n")
    kit_dir_of(${os} from)
    file(APPEND ${from}/${os}.toml "${toml}")
    set(KIT_TOOLCHAIN_${os} ${archive} PARENT_SCOPE)
endfunction()
kit_toolchain(windows windows)
message(STATUS "      setup-windows.exe carries Zig ${ZIG_VERSION} for Game.exe")
if(EXISTS ${DEST}/kit/linux.toml)
    kit_toolchain(linux linux)
    message(STATUS "      setup-linux carries Zig ${ZIG_VERSION} for the native Game")
endif()
if(MACOS)
    # the Mac's half apart from the other two: the same folder names (bin/xbe_recomp, lib/<os>) with other contents
    set(KIT_FROM_macos ${OUT}/.kit-macos-src)
    file(REMOVE_RECURSE ${KIT_FROM_macos})
    file(COPY ${XBE_BUILDS}/zig-macos/obj/package/Game/kit/ DESTINATION ${KIT_FROM_macos}
        PATTERN linux.toml EXCLUDE)
    file(COPY ${XBE_BUILDS}/zig-macos/obj/xbe_recomp DESTINATION ${KIT_FROM_macos}/bin)
    kit_toolchain(macos macos)
    message(STATUS "      Setup for macOS carries Zig ${ZIG_VERSION} for the native Game")
    # MoltenVK, beside the game (Setup puts a kit's files there), for the Vulkan renderer: the game loads libMoltenVK.dylib
    # from its own folder (app/main_sdl.cpp). The kit's macos.toml lists it
    include(${XBE_ROOT}/tools/moltenvk.cmake)
    file(COPY ${MOLTENVK_DYLIB} DESTINATION ${KIT_FROM_macos}/files/macos)
    file(READ ${KIT_FROM_macos}/macos.toml macos_toml)
    string(REPLACE "files = []" "files = [\"files/macos/libMoltenVK.dylib\"]" macos_toml "${macos_toml}")
    file(WRITE ${KIT_FROM_macos}/macos.toml "${macos_toml}")
    message(STATUS "      and MoltenVK ${MOLTENVK_VERSION} for the Vulkan renderer")
endif()

# the kit goes inside each Setup: a zip of this host's files, appended to the executable and then a footer of
# "XBEKIT01" and the zip's size in 16 decimal digits (Setup unpacks it into its working folder on the first run)
function(embed_kit os setup recomp)
    kit_dir_of(${os} from)
    set(stage ${OUT}/.kit-${os})
    file(REMOVE_RECURSE ${stage})
    file(MAKE_DIRECTORY ${stage}/bin ${stage}/lib)
    foreach(f kit.toml ${os}.toml)
        file(COPY ${from}/${f} DESTINATION ${stage})
    endforeach()
    foreach(d config xdk include)
        file(COPY ${from}/${d} DESTINATION ${stage})
    endforeach()
    file(COPY ${from}/lib/${os} DESTINATION ${stage}/lib)
    file(COPY ${from}/bin/${recomp} DESTINATION ${stage}/bin)
    file(COPY ${KIT_TOOLCHAIN_${os}} DESTINATION ${stage}/toolchain)
    # what Setup puts beside the game (the DLSS module and NVIDIA's library), when the build made it
    set(files)
    if(EXISTS ${from}/files/${os})
        file(COPY ${from}/files/${os} DESTINATION ${stage}/files)
        set(files files)
    endif()
    # Linux has no Trebuchet MS of its own: Microsoft's installer of it, whole and with its licence, which allows
    # passing it on that way and never for profit. It is not in the repository: downloaded into toolchain/archives/
    # once, and checked
    set(font)
    if(os STREQUAL "linux")
        include(${XBE_ROOT}/tools/trebuc.cmake)
        # THIRD_PARTY.txt has the licence in full
        file(COPY ${TREBUC_EXE} ${XBE_ROOT}/THIRD_PARTY.txt DESTINATION ${stage}/trebuc)
        set(font trebuc)
    endif()
    set(zip ${OUT}/.kit-${os}.zip)
    file(REMOVE ${zip})
    execute_process(COMMAND ${CMAKE_COMMAND} -E tar cf ${zip} --format=zip kit.toml ${os}.toml config xdk include lib bin toolchain
            ${files} ${font}
        WORKING_DIRECTORY ${stage} COMMAND_ERROR_IS_FATAL ANY)
    file(SIZE ${zip} size)
    string(LENGTH "${size}" digits)
    math(EXPR pad "16 - ${digits}")
    string(REPEAT "0" ${pad} zeros)
    file(WRITE ${OUT}/.kit-footer "XBEKIT01${zeros}${size}")
    if(os STREQUAL "macos")
        # a signed Mach-O is left as it is: the kit is a file of its own in the bundle (Setup looks for kit.payload there)
        execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${zip} ${OUT}/.kit-footer
            OUTPUT_FILE ${DEST}/${setup}/Contents/Resources/kit.payload COMMAND_ERROR_IS_FATAL ANY)
        file(REMOVE_RECURSE ${stage})
        file(REMOVE ${zip} ${OUT}/.kit-footer)
        return()
    endif()
    execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${DEST}/${setup} ${zip} ${OUT}/.kit-footer
        OUTPUT_FILE ${DEST}/.${setup} COMMAND_ERROR_IS_FATAL ANY)
    file(RENAME ${DEST}/.${setup} ${DEST}/${setup})
    if(NOT os STREQUAL "windows")
        file(CHMOD ${DEST}/${setup} PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
            WORLD_READ WORLD_EXECUTE)
    endif()
    file(REMOVE_RECURSE ${stage})
    file(REMOVE ${zip} ${OUT}/.kit-footer)
endfunction()
message(STATUS "      the kit inside each Setup")
embed_kit(windows setup-windows.exe xbe_recomp.exe)
if(EXISTS ${DEST}/kit/linux.toml)
    embed_kit(linux setup-linux xbe_recomp)
endif()
if(MACOS)
    # Setup for the Mac is an app bundle, the kit in its Resources. Unsigned beyond the linker's ad hoc signature: a
    # download of it has to be opened once from the context menu (System Settings > Privacy & Security on the newest)
    set(APP "Live & Recompiled Setup.app")
    file(REMOVE_RECURSE "${DEST}/${APP}")
    file(MAKE_DIRECTORY "${DEST}/${APP}/Contents/MacOS" "${DEST}/${APP}/Contents/Resources")
    file(COPY ${XBE_BUILDS}/zig-macos/bin/setup-macos DESTINATION "${DEST}/${APP}/Contents/MacOS"
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    file(WRITE "${DEST}/${APP}/Contents/Info.plist" "<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\">
<dict>
    <key>CFBundleName</key><string>Live &amp; Recompiled Setup</string>
    <key>CFBundleDisplayName</key><string>Live &amp; Recompiled Setup</string>
    <key>CFBundleIdentifier</key><string>io.github.giacomozama.liveandrecompiled.setup</string>
    <key>CFBundleExecutable</key><string>setup-macos</string>
    <key>CFBundleIconFile</key><string>LiveAndRecompiled</string>
    <key>CFBundleIconName</key><string>LiveAndRecompiled</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>LSMinimumSystemVersion</key><string>13.0</string>
    <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
")
    # without -I, which would hide a Pillow installed for the user
    execute_process(COMMAND python3 ${XBE_ROOT}/tools/art/apple/apple_icon.py
        ${XBE_ROOT}/tools/art/apple/LiveAndRecompiled.icon "${DEST}/${APP}/Contents/Resources" COMMAND_ERROR_IS_FATAL ANY)
    embed_kit(macos "${APP}" xbe_recomp)
    file(REMOVE_RECURSE ${KIT_FROM_macos})
endif()
file(REMOVE_RECURSE ${DEST}/kit)

message(STATUS "[4/5] test")
if(TEST)
    # a player's steps on this host: the release's Setup with its recompiler and compiler, and the game's default.xbe
    string(RANDOM LENGTH 6 tag)
    set(scratch ${OUT}/.test-${tag})
    file(MAKE_DIRECTORY ${scratch}/assets)
    file(COPY_FILE ${XBE_ROOT}/assets/default.xbe ${scratch}/assets/default.xbe)
    if(NOT CMAKE_HOST_WIN32)
        file(COPY ${DEST}/setup-linux DESTINATION ${scratch})
        set(setup ${scratch}/setup-linux)
        set(game Game)
    else()
        file(COPY ${DEST}/setup-windows.exe DESTINATION ${scratch})
        set(setup ${scratch}/setup-windows.exe)
        set(game Game.exe)
    endif()
    set(args --source ${scratch}/assets --jobs ${JOBS})
    execute_process(COMMAND ${setup} ${args} RESULT_VARIABLE code)
    if(code OR NOT EXISTS ${scratch}/game/${game})
        message(FATAL_ERROR "the test build made no game/${game} (exit ${code})")
    endif()
    if(EXISTS ${scratch}/work/generated)
        message(FATAL_ERROR "Setup left its generated code behind in ${scratch}/work")
    endif()
    message(STATUS "      the kit builds ${game}")
    file(REMOVE_RECURSE ${scratch})
else()
    message(STATUS "      skipped")
endif()

message(STATUS "[5/5] archives")
execute_process(COMMAND git -C ${XBE_ROOT} describe --tags --always --dirty OUTPUT_VARIABLE version
    OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE code ERROR_QUIET)
if(code OR NOT version)
    set(version dev)
endif()
# one archive per platform, each a LiveAndRecompiled/ folder with that platform's Setup: a zip for Windows, and for Linux a
# .tar.gz, which keeps setup-linux executable (unzip tools often drop the bit)
function(archive os setup license ext flags format)
    set(arch x86_64)
    if(os STREQUAL "macos")
        set(arch arm64)
    endif()
    set(file ${OUT}/${NAME}-${version}-${os}-${arch}.${ext})
    file(REMOVE ${file})
    # NVIDIA's terms, for its DLSS library in the kit
    set(nvidia)
    if(EXISTS ${OUT}/${NAME}/NVIDIA_RTX_SDKS_LICENSE.txt AND NOT os STREQUAL "macos")
        set(nvidia ${NAME}/NVIDIA_RTX_SDKS_LICENSE.txt)
    endif()
    execute_process(COMMAND ${CMAKE_COMMAND} -E tar ${flags} ${file} --format=${format}
            ${NAME}/${setup} ${NAME}/${license} ${NAME}/THIRD_PARTY.txt ${nvidia}
        WORKING_DIRECTORY ${OUT} COMMAND_ERROR_IS_FATAL ANY)
    file(SIZE ${file} size)
    math(EXPR mb "(${size} + 524288) / 1048576")
    message(STATUS "      ${file} (${mb} MB)")
endfunction()
archive(windows setup-windows.exe LICENSE.txt zip cf zip)
if(EXISTS ${DEST}/setup-linux)
    archive(linux setup-linux LICENSE tar.gz czf gnutar)
endif()
if(MACOS)
    archive(macos "Live & Recompiled Setup.app" LICENSE zip cf zip)
endif()
