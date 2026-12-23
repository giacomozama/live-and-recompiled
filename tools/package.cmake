# package.cmake - build the player releases, on Linux or Windows: setup-windows.exe and setup-linux, each with the kit
# (everything but the game's code) inside it, and with a macOS SDK ($SDKROOT) the Mac's Setup too: an app bundle with the
# kit beside its executable. Each Setup also builds the Android app, from the Android kit inside it (-DANDROID=OFF leaves
# that out).
#
# Players build the game on their own machine from their own copy: Setup takes the game from where it is pointed, unpacks
# the pinned Zig it carries for its host, recompiles the game, compiles the result and links it: Game.exe on Windows, the
# native Game on Linux (against glibc). For Android it takes the game's default.xbe, compiles for 64-bit ARM, links
# libmain.so and puts it in the base APK this script builds with Gradle, signed with the player's own key; the game's
# files go onto the device separately, and the app unpacks them there the first time it runs. Nothing in a release is the
# title's code.
#
#   cmake -P tools/package.cmake                    every Setup this host can build: tested against the game in assets/, zipped
#   cmake "-DPLATFORMS=windows;linux;macos" -P tools/package.cmake      only the named platforms'
#   cmake -DANDROID=OFF -P tools/package.cmake      Setups that build for their own system alone
#   cmake -DTEST=OFF ... -P tools/package.cmake     skip the tests
#   cmake -DJOBS=N ... -P tools/package.cmake       parallel jobs (default: every core)
# tools/package.sh and tools/package.bat run it, the platforms named by their flags.
#
# Output in out/release/<version>/ (the version is git describe's):
#   LiveAndRecompiled/, LiveAndRecompiled-<version>-windows-x86_64.zip and, packaged on Linux,
#   LiveAndRecompiled-<version>-linux-x86_64.tar.gz and, with a macOS SDK, -macos-arm64.zip
# Everything is built with the pinned Zig: Game.exe and setup-windows.exe for Windows, on either host, and on Linux
# setup-linux and the native game's prebuilt host against glibc 2.31 (the X11, Wayland, Pango, Cairo and audio headers
# SDL and FLTK need are Linux's): a release packaged on Windows has setup-windows.exe alone.
# A test runs this host's Setup, so it is skipped when this host is not among the platforms.
#
# For Android it needs besides: an Android NDK (for its sysroot, cmake/zig-android.cmake finds it), the Android SDK with
# platform 37 ($ANDROID_HOME, default ~/Android/Sdk) and a JDK 21 or newer for Gradle ($JAVA_HOME).
cmake_minimum_required(VERSION 3.25)
include(${CMAKE_CURRENT_LIST_DIR}/configure.cmake)

set(NAME LiveAndRecompiled)
if(CMAKE_HOST_WIN32)
    set(HOST windows)
else()
    set(HOST linux)
endif()
if(NOT DEFINED PLATFORMS)
    set(PLATFORMS ${HOST})
    if(NOT CMAKE_HOST_WIN32)
        list(APPEND PLATFORMS windows macos)
    endif()
endif()
foreach(p ${PLATFORMS})
    if(NOT p MATCHES "^(windows|linux|macos)$")
        message(FATAL_ERROR "-DPLATFORMS takes windows, linux and macos, not '${p}'")
    elseif(CMAKE_HOST_WIN32 AND NOT p STREQUAL "windows")
        message(FATAL_ERROR "Windows packages for Windows alone, not ${p}")
    endif()
endforeach()
# the macOS SDK looked for before anything is built
if("macos" IN_LIST PLATFORMS)
    set(sdk "$ENV{SDKROOT}")
    if(XBE_MACOS_SDK)
        set(sdk "${XBE_MACOS_SDK}")
    endif()
    if(NOT sdk OR NOT EXISTS "${sdk}/System/Library/Frameworks")
        message(FATAL_ERROR "macOS needs its SDK: set SDKROOT to the .sdk folder (cmake/zig-macos.cmake), not '${sdk}'")
    endif()
endif()
if(NOT DEFINED ANDROID)
    set(ANDROID ON)
endif()
if(NOT JOBS)
    cmake_host_system_information(RESULT JOBS QUERY NUMBER_OF_LOGICAL_CORES)
endif()
execute_process(COMMAND git -C ${XBE_ROOT} describe --tags --always --dirty OUTPUT_VARIABLE version
    OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE code ERROR_QUIET)
if(code OR NOT version)
    set(version dev)
endif()
set(OUT ${XBE_ROOT}/out/release/${version})

function(build dir)
    execute_process(COMMAND ${CMAKE_COMMAND} --build ${XBE_BUILDS}/${dir}/obj --target ${ARGN} -j ${JOBS}
        COMMAND_ERROR_IS_FATAL ANY)
endfunction()

function(require_game)
    if(NOT EXISTS ${XBE_ROOT}/assets/default.xbe)
        message(FATAL_ERROR "no game in assets/: put the supported release there first (see README.md)")
    endif()
endfunction()

# the kit goes inside each Setup: a zip of the files of stage, appended to the executable and then a
# footer of magic and the zip's size in 16 decimal digits (the program unpacks it into its working folder on the first
# run). program is in DEST; an app bundle keeps the kit apart. stage is removed
function(append_kit program stage magic)
    set(zip ${OUT}/.kit.zip)
    set(footer ${OUT}/.kit-footer)
    file(REMOVE ${zip})
    execute_process(COMMAND ${CMAKE_COMMAND} -E tar cf ${zip} --format=zip ${ARGN}
        WORKING_DIRECTORY ${stage} COMMAND_ERROR_IS_FATAL ANY)
    file(SIZE ${zip} size)
    string(LENGTH "${size}" digits)
    math(EXPR pad "16 - ${digits}")
    string(REPEAT "0" ${pad} zeros)
    file(WRITE ${footer} "${magic}${zeros}${size}")
    if(program MATCHES "\\.app$")
        # a signed Mach-O is left as it is: the kit is a file of its own in the bundle (the program looks for
        # kit.payload there)
        execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${zip} ${footer}
            OUTPUT_FILE "${DEST}/${program}/Contents/Resources/kit.payload" COMMAND_ERROR_IS_FATAL ANY)
    else()
        execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${DEST}/${program} ${zip} ${footer}
            OUTPUT_FILE ${DEST}/.${program} COMMAND_ERROR_IS_FATAL ANY)
        file(RENAME ${DEST}/.${program} ${DEST}/${program})
        if(NOT program MATCHES "\\.exe$")
            file(CHMOD ${DEST}/${program} PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
                WORLD_READ WORLD_EXECUTE)
        endif()
    endif()
    file(REMOVE_RECURSE ${stage})
    file(REMOVE ${zip} ${footer})
endfunction()

# the compiler for host as Setup carries it, a tar.xz with one folder around the files (Setup strips it): the pinned
# archive as it is, but for Windows', a .zip, whose files are compressed again once and kept beside it until the pin changes
function(zig_kit_path host var)
    if(NOT host STREQUAL "windows")
        toolchain_archive(ZIG ${host} archive)
        set(${var} ${archive} PARENT_SCOPE)
        return()
    endif()
    string(SUBSTRING "${ZIG_${host}_SHA256}" 0 8 pin)
    set(${var} ${TOOLCHAIN_ROOT}/archives/kit-zig-${ZIG_VERSION}-${host}-${pin}.tar.xz PARENT_SCOPE)
endfunction()

# kit.tar.xz in each staged kit (${OUT}/.kit-<os>, of its KIT_PATHS_<os>) with tools/compress.cmake, and the compilers
# that zig_kit_path says should be there and are not, all at once
function(compress_kits)
    set(script ${XBE_ROOT}/tools/compress.cmake)
    set(jobs)
    set(made)
    # the first job is the one to show progress (the lines of several would overwrite each other): a compiler, when one
    # is to be compressed, as it is the longest
    set(quiet OFF)
    foreach(os ${ARGN})
        set(host ${KIT_HOST_${os}})
        zig_kit_path(${host} kept)
        if(NOT EXISTS ${kept})
            message(STATUS "      and Zig for ${host}, once per Zig version")
            toolchain_archive(ZIG ${host} archive)
            set(zig_stage ${OUT}/.zig-${host})
            file(REMOVE_RECURSE ${zig_stage})
            file(ARCHIVE_EXTRACT INPUT ${archive} DESTINATION ${zig_stage}/.zig)
            file(GLOB zig ${zig_stage}/.zig/*)
            file(RENAME ${zig} ${zig_stage}/toolchain)
            list(APPEND jobs COMMAND ${CMAKE_COMMAND} -E chdir ${zig_stage}
                ${CMAKE_COMMAND} -DPATHS=toolchain -DQUIET=${quiet} -P ${script})
            list(APPEND made ${host})
            set(quiet ON)
        endif()
    endforeach()
    foreach(os ${ARGN})
        list(APPEND jobs COMMAND ${CMAKE_COMMAND} -E chdir ${OUT}/.kit-${os}
            ${CMAKE_COMMAND} -DPATHS=${KIT_PATHS_${os}} -DQUIET=${quiet} -P ${script})
        set(quiet ON)
    endforeach()
    # the COMMANDs of one execute_process run at once, each's output piped to the next, which reads none
    execute_process(${jobs} COMMAND_ERROR_IS_FATAL ANY)
    foreach(host ${made})
        zig_kit_path(${host} kept)
        set(zig_stage ${OUT}/.zig-${host})
        # copied beside it first (the toolchain may be on another disk), so that a run cut short leaves no half of one
        file(COPY_FILE ${zig_stage}/kit.tar.xz ${kept}.part)
        file(RENAME ${kept}.part ${kept})
        file(REMOVE_RECURSE ${zig_stage})
    endforeach()
endfunction()

# an app bundle for the Mac, DEST/<title>.app, around the executable at exe. Unsigned beyond the linker's ad hoc signature:
# a download of it has to be opened once from the context menu (System Settings > Privacy & Security on the newest)
function(mac_app title id exe)
    set(app "${DEST}/${title}.app")
    cmake_path(GET exe FILENAME name)
    string(REPLACE "&" "&amp;" xml_title "${title}")
    file(REMOVE_RECURSE "${app}")
    file(MAKE_DIRECTORY "${app}/Contents/MacOS" "${app}/Contents/Resources")
    file(COPY ${exe} DESTINATION "${app}/Contents/MacOS"
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    file(WRITE "${app}/Contents/Info.plist" "<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\">
<dict>
    <key>CFBundleName</key><string>${xml_title}</string>
    <key>CFBundleDisplayName</key><string>${xml_title}</string>
    <key>CFBundleIdentifier</key><string>${id}</string>
    <key>CFBundleExecutable</key><string>${name}</string>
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
        ${XBE_ROOT}/tools/art/apple/LiveAndRecompiled.icon "${app}/Contents/Resources" COMMAND_ERROR_IS_FATAL ANY)
endfunction()

# the archive OUT/<file> of what the paths after dir name in it: a zip, or a .tar.gz, which keeps a Linux program
# executable (unzip tools often drop the bit)
function(write_archive file dir)
    set(path ${OUT}/${file})
    file(REMOVE ${path})
    if(file MATCHES "\\.zip$")
        set(flags cf)
        set(format zip)
    else()
        set(flags czf)
        set(format gnutar)
    endif()
    execute_process(COMMAND ${CMAKE_COMMAND} -E tar ${flags} ${path} --format=${format} ${ARGN}
        WORKING_DIRECTORY ${dir} COMMAND_ERROR_IS_FATAL ANY)
    file(SIZE ${path} size)
    math(EXPR mb "(${size} + 524288) / 1048576")
    message(STATUS "      ${path} (${mb} MB)")
endfunction()

# the Android kit and the base APK into dir, for each Setup to carry
function(stage_android dir)
    # this host's recompiler is the Android build's codegen tool: zig-glibc's, or on Windows zig-windows' own
    xbe_configure(zig-android)
    build(zig-android Game_android_kit)

    # the app without libmain.so, which Setup adds; Gradle with the SDK and JDK the environment names
    if(CMAKE_HOST_WIN32)
        set(gradlew ${XBE_ROOT}/src/android/gradlew.bat)
    else()
        set(gradlew ${XBE_ROOT}/src/android/gradlew)
    endif()
    if(NOT DEFINED ENV{ANDROID_HOME} AND NOT DEFINED ENV{ANDROID_SDK_ROOT} AND EXISTS "$ENV{HOME}/Android/Sdk")
        set(ENV{ANDROID_HOME} "$ENV{HOME}/Android/Sdk")
    endif()
    # the app's version code, which must grow from one release to the next for Android to install it as an update
    execute_process(COMMAND git -C ${XBE_ROOT} rev-list --count HEAD OUTPUT_VARIABLE version_code
        OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE code ERROR_QUIET)
    if(code OR NOT version_code)
        set(version_code 1)
    endif()
    set(sdl_java ${XBE_BUILDS}/zig-android/obj/_deps/sdl3-src/android-project/app/src/main/java)
    execute_process(COMMAND ${gradlew} --no-daemon -q assemblePhoneRelease assembleQuestRelease -PsdlJava=${sdl_java}
            -PversionName=${version} -PversionCode=${version_code}
        WORKING_DIRECTORY ${XBE_ROOT}/src/android COMMAND_ERROR_IS_FATAL ANY)
    # the phone's app and the headset's
    foreach(flavor phone quest)
        set(base_apk_${flavor} ${XBE_BUILDS}/android/app/outputs/apk/${flavor}/release/app-${flavor}-release-unsigned.apk)
        if(NOT EXISTS ${base_apk_${flavor}})
            message(FATAL_ERROR "Gradle made no ${base_apk_${flavor}}")
        endif()
    endforeach()

    file(REMOVE_RECURSE ${dir})
    file(COPY ${XBE_BUILDS}/zig-android/obj/package/Game-android/kit/ DESTINATION ${dir})
    file(MAKE_DIRECTORY ${dir}/apk)
    file(COPY_FILE ${base_apk_phone} ${dir}/apk/base.apk)
    file(COPY_FILE ${base_apk_quest} ${dir}/apk/quest.apk)
endfunction()

# the release: the Setups
function(package_setup)
    if(NOT DEFINED TEST)
        set(TEST ON)
    endif()

    message(STATUS "[1/5] toolchain")
    toolchain_fetch(ZIG ${TOOLCHAIN_HOST})

    message(STATUS "[2/5] kit")
    require_game()
    if(NOT CMAKE_HOST_WIN32)
        # first: its xbe_recomp is the zig-windows build's codegen tool here; on Windows that build runs its own
        xbe_configure(zig-glibc)
        if("linux" IN_LIST PLATFORMS)
            build(zig-glibc Game_kit setup)
        else()
            build(zig-glibc xbe_recomp)
        endif()
    endif()
    if("windows" IN_LIST PLATFORMS)
        xbe_configure(zig-windows)
        build(zig-windows Game_kit)
    elseif(CMAKE_HOST_WIN32)
        xbe_configure(zig-windows)
        build(zig-windows xbe_recomp)
    endif()
    # macOS (Apple Silicon): built here too, with a macOS SDK ($SDKROOT: cmake/zig-macos.cmake) and the recompiler above.
    # The Mac's own recompiler, host library and Setup come from this build
    set(MACOS OFF)
    if("macos" IN_LIST PLATFORMS)
        set(MACOS ON)
        xbe_configure(zig-macos)
        build(zig-macos Game_kit setup)
    endif()
    set(android_kit ${OUT}/.kit-android-src)
    if(ANDROID)
        message(STATUS "      the Android kit and the base APK")
        stage_android(${android_kit})
    endif()

    set(DEST ${OUT}/${NAME})
    message(STATUS "[3/5] staging ${DEST}")
    file(REMOVE_RECURSE ${DEST})
    # the files every release has, and the kit's common half, are the same in every build's
    if("windows" IN_LIST PLATFORMS)
        set(base zig-windows)
    elseif("linux" IN_LIST PLATFORMS)
        set(base zig-glibc)
    else()
        set(base zig-macos)
    endif()
    file(COPY ${XBE_BUILDS}/${base}/obj/package/Game/ DESTINATION ${DEST})
    # the licences go inside each Setup, which shows them (its Licenses button): no text files beside it
    file(READ ${XBE_ROOT}/LICENSE license)
    file(READ ${XBE_ROOT}/THIRD_PARTY.txt third_party)
    string(REPEAT "-" 80 line)
    set(rule "\n${line}\n\n")
    set(licenses "${license}${rule}${third_party}")
    set(nvidia_license)
    if(EXISTS ${DEST}/NVIDIA_RTX_SDKS_LICENSE.txt)
        # NVIDIA's terms, for its DLSS library in the Windows and Linux kits
        file(READ ${DEST}/NVIDIA_RTX_SDKS_LICENSE.txt nvidia_license)
    endif()
    file(REMOVE ${DEST}/THIRD_PARTY.txt ${DEST}/NVIDIA_RTX_SDKS_LICENSE.txt)
    if("linux" IN_LIST PLATFORMS)
        # the Linux half beside it: kit.toml and the rest are the same in both
        file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/linux.toml DESTINATION ${DEST}/kit)
        file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/lib/linux DESTINATION ${DEST}/kit/lib)
        if(EXISTS ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/files/linux)
            file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/files/linux DESTINATION ${DEST}/kit/files)
        endif()
        file(COPY ${XBE_BUILDS}/zig-glibc/obj/package/Game/kit/bin/xbe_recomp DESTINATION ${DEST}/kit/bin)
        # dynamic against glibc 2.31 like the game: its window needs X11, which a static musl program cannot load
        file(COPY ${XBE_BUILDS}/zig-glibc/bin/setup-linux DESTINATION ${DEST})
    endif()
    # the compiler goes inside each Setup with the kit: the pinned Zig for the host Setup runs on, its files unpacked
    # from its own archive (for Game.exe on Windows, the native Game on Linux)
    # the kit of an OS is in ${DEST}/kit, but for macOS: its own recompiler is in the bin of that folder too (KIT_FROM_macos)
    function(kit_dir_of os var)
        if(DEFINED KIT_FROM_${os})
            set(${var} ${KIT_FROM_${os}} PARENT_SCOPE)
        else()
            set(${var} ${DEST}/kit PARENT_SCOPE)
        endif()
    endfunction()
    function(kit_toolchain os host)
        set(KIT_HOST_${os} ${host} PARENT_SCOPE)
    endfunction()
    if("windows" IN_LIST PLATFORMS)
        kit_toolchain(windows windows)
        message(STATUS "      setup-windows.exe carries Zig ${ZIG_VERSION} for Game.exe")
    endif()
    if("linux" IN_LIST PLATFORMS)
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
        # the stubs the player's Mac links with in place of Apple's SDK, into the kit's lib/macos/sdk
        set(sdk "$ENV{SDKROOT}")
        if(XBE_MACOS_SDK)
            set(sdk "${XBE_MACOS_SDK}")
        endif()
        execute_process(COMMAND python3 ${XBE_ROOT}/tools/macos_stubs.py ${KIT_FROM_macos} ${ZIG_HOST_DIR}/zig${HOST_EXE}
            ${sdk} COMMAND_ERROR_IS_FATAL ANY)
        # MoltenVK, beside the game (Setup puts a kit's files there), for the Vulkan renderer: the game loads libMoltenVK.dylib
        # from its own folder (app/main_sdl.cpp). The kit's macos.toml lists it
        moltenvk_fetch(dylib)
        file(COPY ${dylib} DESTINATION ${KIT_FROM_macos}/files/macos)
        file(READ ${KIT_FROM_macos}/macos.toml macos_toml)
        string(REPLACE "files = []" "files = [\"files/macos/libMoltenVK.dylib\"]" macos_toml "${macos_toml}")
        file(WRITE ${KIT_FROM_macos}/macos.toml "${macos_toml}")
        message(STATUS "      and MoltenVK ${MOLTENVK_VERSION} for the Vulkan renderer")
    endif()

    # a Setup's kit staged, this host's files of it: compress_kits and then finish_kit put it inside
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
        # what Setup puts beside the game (the DLSS module and NVIDIA's library), when the build made it
        set(files)
        if(EXISTS ${from}/files/${os})
            file(COPY ${from}/files/${os} DESTINATION ${stage}/files)
            set(files files)
        endif()
        # Linux has no Trebuchet MS of its own: Microsoft's installer of it, whole, with its licence among Setup's, which
        # allows passing it on that way and never for profit. It is not in the repository: downloaded into
        # toolchain/archives/ once, and checked
        set(font)
        # for Android: what the kit does not already hold (its kit.toml, config, xdk and include are the same)
        if(ANDROID)
            file(COPY ${android_kit}/android.toml DESTINATION ${stage})
            file(COPY ${android_kit}/lib/android DESTINATION ${stage}/lib)
            file(COPY ${android_kit}/sysroot ${android_kit}/apk DESTINATION ${stage})
        endif()
        # Linux's game installs the font and its Android app carries it: Windows and macOS have one of their own to copy
        if(os STREQUAL "linux")
            trebuc_fetch(trebuc_exe)
            file(COPY ${trebuc_exe} DESTINATION ${stage}/trebuc)
            set(font trebuc)
        endif()
        # everything but the tomls and the licences in two .xz files, which are smaller by far than file by file: the
        # compiler's (from zig_kit_path) and the rest
        set(tomls kit.toml ${os}.toml licenses.txt)
        file(WRITE ${stage}/licenses.txt "${licenses}")
        if(nvidia_license AND NOT os STREQUAL "macos")
            # headed by a name and address, as THIRD_PARTY.txt's sections are: Setup lists them
            file(APPEND ${stage}/licenses.txt
                "${rule}NVIDIA RTX SDKs License (https://github.com/NVIDIA/DLSS)\n\n${nvidia_license}")
        endif()
        set(packed config xdk include lib bin ${files} ${font})
        if(ANDROID)
            list(APPEND tomls android.toml)
            list(APPEND packed sysroot apk)
        endif()
        list(JOIN packed "," paths)
        set(KIT_PATHS_${os} ${paths} PARENT_SCOPE)
        set(KIT_TOMLS_${os} ${tomls} PARENT_SCOPE)
        set(KIT_SETUP_${os} "${setup}" PARENT_SCOPE)
        set(KITS ${KITS} ${os} PARENT_SCOPE)
    endfunction()
    message(STATUS "      the kit inside each Setup")
    set(KITS)
    if("windows" IN_LIST PLATFORMS)
        embed_kit(windows setup-windows.exe xbe_recomp.exe)
    endif()
    if("linux" IN_LIST PLATFORMS)
        embed_kit(linux setup-linux xbe_recomp)
    endif()
    if(MACOS)
        # Setup for the Mac is an app bundle, the kit in its Resources
        set(APP "Live & Recompiled Setup.app")
        mac_app("Live & Recompiled Setup" io.github.giacomozama.liveandrecompiled.setup
            ${XBE_BUILDS}/zig-macos/bin/setup-macos)
        embed_kit(macos "${APP}" xbe_recomp)
        file(REMOVE_RECURSE ${KIT_FROM_macos})
    endif()
    message(STATUS "      compressing the kits (a few minutes)")
    compress_kits(${KITS})
    foreach(os ${KITS})
        set(stage ${OUT}/.kit-${os})
        zig_kit_path(${KIT_HOST_${os}} zig)
        file(COPY_FILE ${zig} ${stage}/toolchain.tar.xz)
        append_kit("${KIT_SETUP_${os}}" ${stage} XBEKIT01 ${KIT_TOMLS_${os}} kit.tar.xz toolchain.tar.xz)
    endforeach()
    file(REMOVE_RECURSE ${DEST}/kit ${android_kit})

    message(STATUS "[4/5] test")
    if("${TEST}" AND HOST IN_LIST PLATFORMS)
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
        set(args --source ${scratch}/assets --work ${scratch}/work --game-dir ${scratch}/game --jobs ${JOBS})
        execute_process(COMMAND ${setup} ${args} RESULT_VARIABLE code)
        if(code OR NOT EXISTS ${scratch}/game/${game})
            message(FATAL_ERROR "the test build made no game/${game} (exit ${code})")
        endif()
        if(EXISTS ${scratch}/work/generated)
            message(FATAL_ERROR "Setup left its generated code behind in ${scratch}/work")
        endif()
        message(STATUS "      the kit builds ${game}")
        if(ANDROID)
            # the same for Android, with a settings folder of the test's own, where Setup makes its signing key
            set(args --android --source ${scratch}/assets --work ${scratch}/work --out ${scratch} --jobs ${JOBS})
            execute_process(COMMAND ${CMAKE_COMMAND} -E env XDG_CONFIG_HOME=${scratch}/config APPDATA=${scratch}/config
                ${setup} ${args} RESULT_VARIABLE code)
            if(code OR NOT EXISTS ${scratch}/LiveAndRecompiled.apk)
                message(FATAL_ERROR "the test build made no LiveAndRecompiled.apk (exit ${code})")
            endif()
            if(EXISTS ${scratch}/work/generated)
                message(FATAL_ERROR "Setup left its generated code behind in ${scratch}/work")
            endif()
            # the SDK's own check of the signature, when it is there
            set(sdk "$ENV{ANDROID_HOME}")
            if(NOT sdk)
                set(sdk "$ENV{ANDROID_SDK_ROOT}")
            endif()
            if(NOT sdk)
                set(sdk "$ENV{HOME}/Android/Sdk")
            endif()
            file(GLOB apksigners "${sdk}/build-tools/*/apksigner" "${sdk}/build-tools/*/apksigner.bat")
            if(apksigners)
                list(SORT apksigners COMPARE NATURAL ORDER DESCENDING)
                list(GET apksigners 0 apksigner)
                execute_process(COMMAND ${apksigner} verify ${scratch}/LiveAndRecompiled.apk RESULT_VARIABLE code)
                if(code)
                    message(FATAL_ERROR "apksigner does not take the test build's signature (${scratch}/LiveAndRecompiled.apk)")
                endif()
                message(STATUS "      apksigner verifies the APK's signature")
            endif()
            message(STATUS "      the kit builds LiveAndRecompiled.apk")
        endif()
        file(REMOVE_RECURSE ${scratch})
    else()
        message(STATUS "      skipped")
    endif()

    message(STATUS "[5/5] archives")
    # one archive per platform, each a LiveAndRecompiled/ folder with that platform's Setup
    function(archive os setup ext)
        set(arch x86_64)
        if(os STREQUAL "macos")
            set(arch arm64)
        endif()
        write_archive(${NAME}-${version}-${os}-${arch}.${ext} ${OUT} ${NAME}/${setup})
    endfunction()
    if("windows" IN_LIST PLATFORMS)
        archive(windows setup-windows.exe zip)
    endif()
    if("linux" IN_LIST PLATFORMS)
        archive(linux setup-linux tar.gz)
    endif()
    if(MACOS)
        archive(macos "Live & Recompiled Setup.app" zip)
    endif()
endfunction()

package_setup()
