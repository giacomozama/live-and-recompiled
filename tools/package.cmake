# package.cmake - build the player releases, on Linux or Windows: setup-windows.exe and setup-linux, each with the kit
# (everything but the game's code) inside it, and with a macOS SDK ($SDKROOT) the Mac's Setup too: an app bundle with the
# kit beside its executable. Then the Android release (-DAPK_BUILDER=OFF leaves it out): the APK builders for the same
# platforms (apk-builder-windows.exe, apk-builder-linux and the Mac's app bundle), each with the Android kit inside.
#
# Players build the game on their own machine from their own copy: Setup takes the game from where it is pointed, unpacks
# the pinned Zig it carries for its host, recompiles the game, compiles the result and links it: Game.exe on Windows, the
# native Game on Linux (against glibc). The APK builder takes the game's default.xbe, downloads the pinned Zig for its host,
# recompiles the game, compiles the result for 64-bit ARM Android, links libmain.so and puts it in the base APK this script
# builds with Gradle, signed with the player's own key; the game's files go onto the device separately, and the app unpacks
# them there the first time it runs. Nothing in a release is the title's code.
#
#   cmake -P tools/package.cmake                    every Setup this host can build: tested against the game in assets/, zipped
#   cmake "-DPLATFORMS=windows;linux;macos" -P tools/package.cmake      only the named platforms'
#   cmake -DAPK_BUILDER=OFF -P tools/package.cmake  the Setups alone
#   cmake -DTEST=OFF ... -P tools/package.cmake     skip the tests
#   cmake -DJOBS=N ... -P tools/package.cmake       parallel jobs (default: every core)
#   cmake -DTEST_DOWNLOAD=ON -P tools/package.cmake    test with the compiler the APK builder downloads
#   cmake "-DBUILDERS=linux;windows;macos" -P tools/package.cmake
#       only the named hosts' APK builders, with the kit inside, into out/build/zig-*/bin/: no test, no archives,
#       out/release left alone (--apk-builder of tools/build.sh and tools\build.bat)
# tools/package.sh and tools/package.bat run it, the platforms named by their flags.
#
# Output in out/release/:
#   LiveAndRecompiled/, LiveAndRecompiled-<version>-windows-x86_64.zip and, packaged on Linux,
#   LiveAndRecompiled-<version>-linux-x86_64.tar.gz and, with a macOS SDK, -macos-arm64.zip
#   for the APK builders: LiveAndRecompiled-android/, LiveAndRecompiled-<version>-android-builder-windows.zip and, packaged on
#   Linux, -android-builder-linux.tar.gz and, with a macOS SDK, -android-builder-macos-arm64.zip
# Everything is built with the pinned Zig: Game.exe and setup-windows.exe for Windows, on either host, and on Linux
# setup-linux and the native game's prebuilt host against glibc 2.31 (the X11, Wayland, Pango, Cairo and audio headers
# SDL and FLTK need are Linux's): a release packaged on Windows has setup-windows.exe (or apk-builder-windows.exe) alone.
# A test runs this host's Setup or APK builder, so it is skipped when this host is not among the platforms.
#
# The APK builders need, besides what the Setups do: an Android NDK (for its sysroot, cmake/zig-android.cmake
# finds it), the Android SDK with platform 37 ($ANDROID_HOME, default ~/Android/Sdk) and a JDK 21 or newer for Gradle
# ($JAVA_HOME).
cmake_minimum_required(VERSION 3.25)
include(${CMAKE_CURRENT_LIST_DIR}/configure.cmake)

set(OUT ${XBE_ROOT}/out/release)
set(NAME LiveAndRecompiled)
if(CMAKE_HOST_WIN32)
    set(HOST windows)
else()
    set(HOST linux)
endif()
if(NOT DEFINED PLATFORMS)
    set(PLATFORMS ${HOST})
    if(NOT CMAKE_HOST_WIN32)
        list(APPEND PLATFORMS windows)
        if(DEFINED ENV{SDKROOT} OR XBE_MACOS_SDK)
            list(APPEND PLATFORMS macos)
        else()
            message(STATUS "no macOS SDK (SDKROOT): macOS is left out")
        endif()
    endif()
endif()
foreach(p ${PLATFORMS})
    if(NOT p MATCHES "^(windows|linux|macos)$")
        message(FATAL_ERROR "-DPLATFORMS takes windows, linux and macos, not '${p}'")
    elseif(CMAKE_HOST_WIN32 AND NOT p STREQUAL "windows")
        message(FATAL_ERROR "Windows packages for Windows alone, not ${p}")
    elseif(p STREQUAL "macos" AND NOT DEFINED ENV{SDKROOT} AND NOT XBE_MACOS_SDK)
        message(FATAL_ERROR "macOS needs its SDK: set SDKROOT (cmake/zig-macos.cmake)")
    endif()
endforeach()
if(NOT DEFINED APK_BUILDER)
    set(APK_BUILDER ON)
endif()
if(NOT JOBS)
    cmake_host_system_information(RESULT JOBS QUERY NUMBER_OF_LOGICAL_CORES)
endif()
execute_process(COMMAND git -C ${XBE_ROOT} describe --tags --always --dirty OUTPUT_VARIABLE version
    OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE code ERROR_QUIET)
if(code OR NOT version)
    set(version dev)
endif()

function(build dir)
    execute_process(COMMAND ${CMAKE_COMMAND} --build ${XBE_BUILDS}/${dir}/obj --target ${ARGN} -j ${JOBS}
        COMMAND_ERROR_IS_FATAL ANY)
endfunction()

function(require_game)
    if(NOT EXISTS ${XBE_ROOT}/assets/default.xbe)
        message(FATAL_ERROR "no game in assets/: put the supported release there first (see README.md)")
    endif()
endfunction()

# the kit goes inside each Setup and APK builder: a zip of the files of stage, appended to the executable and then a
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

# the desktop release: the Setups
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
    endif()
    # macOS (Apple Silicon): built here too, with a macOS SDK ($SDKROOT: cmake/zig-macos.cmake) and the recompiler above; without
    # one, the release has no macOS half. The Mac's own recompiler, host library and Setup come from this build
    set(MACOS OFF)
    if("macos" IN_LIST PLATFORMS)
        set(MACOS ON)
        xbe_configure(zig-macos)
        build(zig-macos Game_kit setup)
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
    file(COPY ${XBE_ROOT}/LICENSE DESTINATION ${DEST})
    # Windows opens a file by its extension, so that archive carries the licence as LICENSE.txt
    file(COPY_FILE ${XBE_ROOT}/LICENSE ${DEST}/LICENSE.txt ONLY_IF_DIFFERENT)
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

    # the kit inside a Setup: this host's files of it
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
            trebuc_fetch(trebuc_exe)
            # THIRD_PARTY.txt has the licence in full
            file(COPY ${trebuc_exe} ${XBE_ROOT}/THIRD_PARTY.txt DESTINATION ${stage}/trebuc)
            set(font trebuc)
        endif()
        append_kit("${setup}" ${stage} XBEKIT01 kit.toml ${os}.toml config xdk include lib bin toolchain
            ${files} ${font})
    endfunction()
    message(STATUS "      the kit inside each Setup")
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
    file(REMOVE_RECURSE ${DEST}/kit)

    message(STATUS "[4/5] test")
    if(TEST AND HOST IN_LIST PLATFORMS)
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
        file(REMOVE_RECURSE ${scratch})
    else()
        message(STATUS "      skipped")
    endif()

    message(STATUS "[5/5] archives")
    # one archive per platform, each a LiveAndRecompiled/ folder with that platform's Setup
    function(archive os setup license ext)
        set(arch x86_64)
        if(os STREQUAL "macos")
            set(arch arm64)
        endif()
        # NVIDIA's terms, for its DLSS library in the kit
        set(nvidia)
        if(EXISTS ${OUT}/${NAME}/NVIDIA_RTX_SDKS_LICENSE.txt AND NOT os STREQUAL "macos")
            set(nvidia ${NAME}/NVIDIA_RTX_SDKS_LICENSE.txt)
        endif()
        write_archive(${NAME}-${version}-${os}-${arch}.${ext} ${OUT}
            ${NAME}/${setup} ${NAME}/${license} ${NAME}/THIRD_PARTY.txt ${nvidia})
    endfunction()
    if("windows" IN_LIST PLATFORMS)
        archive(windows setup-windows.exe LICENSE.txt zip)
    endif()
    if("linux" IN_LIST PLATFORMS)
        archive(linux setup-linux LICENSE tar.gz)
    endif()
    if(MACOS)
        archive(macos "Live & Recompiled Setup.app" LICENSE zip)
    endif()
endfunction()

# the Android release: the APK builders
function(package_android)
    if(NOT DEFINED TEST)
        set(TEST ON)
    endif()
    if(BUILDERS)
        set(OUT ${XBE_ROOT}/out/build/apk-builder)  # staging
        set(TEST OFF)
        if(CMAKE_HOST_WIN32 AND NOT BUILDERS STREQUAL "windows")
            message(FATAL_ERROR "on Windows -DBUILDERS takes windows alone")
        endif()
    else()
        set(BUILDERS ${PLATFORMS})
        set(ARCHIVE ON)
    endif()
    # the app's version code, which must grow from one release to the next for Android to install it as an update
    execute_process(COMMAND git -C ${XBE_ROOT} rev-list --count HEAD OUTPUT_VARIABLE version_code
        OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE code ERROR_QUIET)
    if(code OR NOT version_code)
        set(version_code 1)
    endif()

    message(STATUS "[1/6] toolchain")
    toolchain_fetch(ZIG ${TOOLCHAIN_HOST})
    require_game()

    message(STATUS "[2/6] the builders and the kit")
    # the recompilers and the builders for the hosts; the codegen tool first (zig-glibc's on Linux, zig-windows' on
    # Windows), then the Android build that uses it
    if(NOT CMAKE_HOST_WIN32)
        xbe_configure(zig-glibc)
        build(zig-glibc xbe_recomp)
        if("linux" IN_LIST BUILDERS)
            build(zig-glibc apkbuilder)
        endif()
    endif()
    if("windows" IN_LIST BUILDERS)
        xbe_configure(zig-windows)
        build(zig-windows xbe_recomp apkbuilder)
    endif()
    # macOS (Apple Silicon): built here too, with a macOS SDK ($SDKROOT: cmake/zig-macos.cmake)
    set(MACOS OFF)
    if("macos" IN_LIST BUILDERS)
        set(MACOS ON)
        xbe_configure(zig-macos)
        build(zig-macos xbe_recomp apkbuilder)
    endif()
    xbe_configure(zig-android)
    build(zig-android Game_android_kit)

    message(STATUS "[3/6] the base APK")
    # the app without libmain.so, which the builder adds; Gradle with the SDK and JDK the environment names
    if(CMAKE_HOST_WIN32)
        set(gradlew ${XBE_ROOT}/src/android/gradlew.bat)
    else()
        set(gradlew ${XBE_ROOT}/src/android/gradlew)
    endif()
    if(NOT DEFINED ENV{ANDROID_HOME} AND NOT DEFINED ENV{ANDROID_SDK_ROOT} AND EXISTS "$ENV{HOME}/Android/Sdk")
        set(ENV{ANDROID_HOME} "$ENV{HOME}/Android/Sdk")
    endif()
    set(sdl_java ${XBE_BUILDS}/zig-android/obj/_deps/sdl3-src/android-project/app/src/main/java)
    execute_process(COMMAND ${gradlew} --no-daemon -q assembleRelease -PsdlJava=${sdl_java} -PversionName=${version}
            -PversionCode=${version_code}
        WORKING_DIRECTORY ${XBE_ROOT}/src/android COMMAND_ERROR_IS_FATAL ANY)
    set(base_apk ${XBE_BUILDS}/android/app/outputs/apk/release/app-release-unsigned.apk)
    if(NOT EXISTS ${base_apk})
        message(FATAL_ERROR "Gradle made no ${base_apk}")
    endif()

    set(DEST ${OUT}/${NAME}-android)
    message(STATUS "[4/6] staging ${DEST}")
    file(REMOVE_RECURSE ${DEST})
    file(COPY ${XBE_BUILDS}/zig-android/obj/package/Game-android/ DESTINATION ${DEST})
    file(COPY ${XBE_ROOT}/LICENSE DESTINATION ${DEST})
    file(MAKE_DIRECTORY ${DEST}/kit/apk)
    file(COPY_FILE ${base_apk} ${DEST}/kit/apk/base.apk)
    # the text font. Windows has Trebuchet MS Bold of its own, which that builder copies. The Linux builder carries
    # Microsoft's installer of it, whole and unaltered, with its licence, which allows passing it on that way and never for
    # profit, and takes the font out of it for the APK it makes
    trebuc_fetch(trebuc_exe)
    file(COPY ${trebuc_exe} ${XBE_ROOT}/THIRD_PARTY.txt DESTINATION ${DEST}/kit/trebuc)
    file(MAKE_DIRECTORY ${DEST}/kit/bin)
    if("windows" IN_LIST BUILDERS)
        file(COPY ${XBE_BUILDS}/zig-windows/obj/xbe_recomp.exe DESTINATION ${DEST}/kit/bin)
        file(COPY ${XBE_BUILDS}/zig-windows/obj/apk-builder-windows.exe DESTINATION ${DEST})
    endif()
    if("linux" IN_LIST BUILDERS)
        file(COPY ${XBE_BUILDS}/zig-glibc/obj/xbe_recomp DESTINATION ${DEST}/kit/bin)
        file(COPY ${XBE_BUILDS}/zig-glibc/obj/apk-builder-linux DESTINATION ${DEST})
    endif()
    # no compiler in the release: the builder downloads the Zig of the same release for its host
    set(toml "\n# the compiler (Zig ${ZIG_VERSION}) for the host the builder runs on, downloaded into work/toolchain/android-<host> once\n")
    set(hosts linux windows)
    if(MACOS)
        list(APPEND hosts macos)
    endif()
    foreach(host ${hosts})
        string(APPEND toml "[toolchain.${host}]\nurl = \"${ZIG_URL}/${ZIG_${host}_ARCHIVE}\"\nsha256 = \"${ZIG_${host}_SHA256}\"\n")
    endforeach()
    file(APPEND ${DEST}/kit/android.toml "${toml}")

    # the kit inside a builder: its files with that host's recompiler
    function(embed_kit builder recomp)
        set(stage ${OUT}/.apk-kit)
        file(REMOVE_RECURSE ${stage})
        file(MAKE_DIRECTORY ${stage}/bin)
        foreach(f kit.toml android.toml)
            file(COPY ${DEST}/kit/${f} DESTINATION ${stage})
        endforeach()
        set(dirs config xdk include lib sysroot apk)
        if(builder STREQUAL "apk-builder-linux" OR builder MATCHES "\\.app$")
            list(APPEND dirs trebuc)
        endif()
        foreach(d ${dirs})
            file(COPY ${DEST}/kit/${d} DESTINATION ${stage})
        endforeach()
        if(IS_ABSOLUTE ${recomp})
            file(COPY ${recomp} DESTINATION ${stage}/bin)
        else()
            file(COPY ${DEST}/kit/bin/${recomp} DESTINATION ${stage}/bin)
        endif()
        append_kit("${builder}" ${stage} XBEAPK01 kit.toml android.toml ${dirs} bin)
    endfunction()
    if("windows" IN_LIST BUILDERS)
        embed_kit(apk-builder-windows.exe xbe_recomp.exe)
    endif()
    if(EXISTS ${DEST}/apk-builder-linux)
        embed_kit(apk-builder-linux xbe_recomp)
    endif()
    if(MACOS)
        set(APP "Live & Recompiled APK Builder.app")
        mac_app("Live & Recompiled APK Builder" io.github.giacomozama.liveandrecompiled.apkbuilder
            ${XBE_BUILDS}/zig-macos/obj/apk-builder-macos)
        embed_kit("${APP}" ${XBE_BUILDS}/zig-macos/obj/xbe_recomp)
    endif()
    file(REMOVE_RECURSE ${DEST}/kit)

    message(STATUS "[5/6] test")
    if(TEST AND HOST IN_LIST BUILDERS)
        # a player's steps on this host: the release's builder, the game's default.xbe, this host's compiler from
        # toolchain/ (or, with TEST_DOWNLOAD, the one the builder downloads), and a key of the test's own
        string(RANDOM LENGTH 6 tag)
        set(scratch ${OUT}/.test-android-${tag})
        file(MAKE_DIRECTORY ${scratch}/assets)
        file(COPY_FILE ${XBE_ROOT}/assets/default.xbe ${scratch}/assets/default.xbe)
        if(CMAKE_HOST_WIN32)
            set(builder apk-builder-windows.exe)
        else()
            set(builder apk-builder-linux)
        endif()
        file(COPY ${DEST}/${builder} DESTINATION ${scratch})
        set(args --cli --source ${scratch}/assets --jobs ${JOBS} --key ${scratch}/key.toml --out ${scratch})
        if(NOT TEST_DOWNLOAD)
            list(APPEND args --toolchain ${ZIG_HOST_DIR})
        endif()
        execute_process(COMMAND ${scratch}/${builder} ${args} RESULT_VARIABLE code)
        if(code OR NOT EXISTS ${scratch}/LiveAndRecompiled.apk)
            message(FATAL_ERROR "the test build made no LiveAndRecompiled.apk (exit ${code})")
        endif()
        if(EXISTS ${scratch}/work/generated)
            message(FATAL_ERROR "the builder left its generated code behind in ${scratch}/work")
        endif()
        # the SDK's own check of the signature, when it is there
        set(sdk "$ENV{ANDROID_HOME}")
        if(NOT sdk)
            set(sdk "$ENV{ANDROID_SDK_ROOT}")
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
        file(REMOVE_RECURSE ${scratch})
    else()
        message(STATUS "      skipped")
    endif()

    if(NOT ARCHIVE)
        message(STATUS "[6/6] the builders")
        function(install_builder folder builder)
            set(bin ${XBE_BUILDS}/${folder}/bin)
            file(REMOVE_RECURSE "${bin}/${builder}")
            file(COPY "${DEST}/${builder}" DESTINATION ${bin})
            message(STATUS "      ${bin}/${builder}")
        endfunction()
        if("windows" IN_LIST BUILDERS)
            install_builder(zig-windows apk-builder-windows.exe)
        endif()
        if("linux" IN_LIST BUILDERS)
            install_builder(zig-glibc apk-builder-linux)
        endif()
        if(MACOS)
            install_builder(zig-macos "Live & Recompiled APK Builder.app")
        endif()
        file(REMOVE_RECURSE ${OUT})
        return()
    endif()
    message(STATUS "[6/6] archives")
    # one archive per platform, each a LiveAndRecompiled/ folder with that platform's builder
    function(archive os builder ext)
        file(REMOVE_RECURSE ${OUT}/.archive)
        file(MAKE_DIRECTORY ${OUT}/.archive/${NAME})
        file(COPY ${DEST}/${builder} ${DEST}/LICENSE ${DEST}/THIRD_PARTY.txt DESTINATION ${OUT}/.archive/${NAME})
        write_archive(${NAME}-${version}-android-builder-${os}.${ext} ${OUT}/.archive ${NAME})
        file(REMOVE_RECURSE ${OUT}/.archive)
    endfunction()
    if("windows" IN_LIST BUILDERS)
        archive(windows apk-builder-windows.exe zip)
    endif()
    if(MACOS)
        archive(macos-arm64 "Live & Recompiled APK Builder.app" zip)
    endif()
    if(EXISTS ${DEST}/apk-builder-linux)
        archive(linux apk-builder-linux tar.gz)
    endif()
endfunction()

if(BUILDERS)
    package_android()
else()
    package_setup()
    if(APK_BUILDER)
        package_android()
    endif()
endif()
