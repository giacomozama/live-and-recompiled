#!/usr/bin/env bash
# build.sh - build the port from a checkout: the game into assets/, then the recompile. On Linux, Game.exe with the
# pinned toolchain; on macOS (Apple Silicon or Intel), out/build/macos/Game and a "Live & Recompiled.app" beside it,
# which draws with OpenGL 4.1, or with Vulkan through MoltenVK (Metal) when Homebrew's molten-vk is installed: picked
# under Graphics, Display.
#
# Only the platforms named are built:
#
#   tools/build.sh --windows       out/build/zig-windows/bin/Game.exe (on Linux)
#   tools/build.sh --linux         the native Linux port, out/build/zig-glibc/bin/Game (SDL3, Vulkan)
#   tools/build.sh --android       the Android port, out/build/zig-android/bin/: libmain.so, and the app with it in,
#                                  app-debug.apk (Gradle's debug key;
#                                  needs the NDK, the SDK and a JDK 21 or newer: ANDROID_NDK_HOME, ANDROID_HOME, JAVA_HOME)
#   tools/build.sh --macos         the native macOS port and its .app. On Linux, cross-compiled for Apple Silicon into
#                                  out/build/zig-macos/bin/ against the SDK in SDKROOT
#   tools/build.sh --all           every platform this system builds: Windows, Linux, Android and, with SDKROOT set,
#                                  macOS; on macOS, macOS
#
# Every platform is built with the debug features (XBE_* variables, F3-F8, the Debug tab), optimised all the same.
#
# With them:
#   tools/build.sh --no-debug-features   without them, as a player's game is
#   tools/build.sh --iso FILE      first extract the disc image into assets/
#   tools/build.sh --store PATH    first unpack the digital release's DefaultPackage (or its folder) into assets/
#   tools/build.sh --game DIR      first copy extracted files into assets/ (default.xbe, dvddata/, media/)
#   tools/build.sh -j N            parallel jobs (default: every core)
#
# Linux:
#   tools/build.sh --apk-builder   with --windows, --linux, --macos or --all: also the APK builder for those systems, its
#                                  kit inside, into their out/build/zig-*/bin/ (needs what --android does)
#   tools/build.sh --harness       the Linux headless harness, out/harness/conker (alone, or beside the platforms)
#   tools/build.sh --pdb           with --windows: also write Game.pdb (off again: cmake -DXBE_PDB=OFF out/build/zig-windows/obj)
#
# On macOS, with --macos:
#   tools/build.sh --check         no game needed: build the tools and compile the host (runtime and hooks) alone
#
# On Linux each out/build/zig-*/ has bin/ (what is run or shipped) and obj/ (the CMake build folder).
# The first build recompiles the XBE and compiles the result, which takes a while; later ones are incremental.
# The game reads assets/ beside itself, where the build links the checkout's: run it from where it is.
# env overrides: XBE_TOOLCHAIN_ROOT (the toolchain, default toolchain/), JOBS, EXTRACT_XISO (extract-xiso path)
#
# macOS needs Xcode's command line tools (a clang with #embed: Xcode 26, or Homebrew's llvm) and, from Homebrew:
#   brew install cmake ninja resvg python  &&  python3 -m pip install numpy Pillow
#   brew install molten-vk     (optional: the Vulkan renderer, libMoltenVK.dylib is copied beside the game)
# Homebrew's llvm is used when it is installed (brew install llvm): its clang is newer than Apple's.
set -euo pipefail

MACOS=0
[ "$(uname -s)" = Darwin ] && MACOS=1
if [ "$MACOS" = 1 ]; then
    ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
    BUILD="$ROOT/out/build/macos"
    OUT="$BUILD"  # where bundle_mac finds Game and puts the app
    JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"
else
    source "$(dirname "${BASH_SOURCE[0]}")/configure.sh"
fi
ASSETS="$ROOT/assets"
EXTRACT_XISO="${EXTRACT_XISO:-extract-xiso}"
ISO="" STORE="" FROM=""
HARNESS=0 WINDOWS=0 LINUX=0 ANDROID=0 MAC=0 ALL=0 PDB=0 CHECK=0 DEBUG=1 APK=0

# only_on OPTION 0|1: the option is for Linux (0) or macOS (1) alone
only_on() {
    [ "$MACOS" = "$2" ] && return
    echo "$1 is for $([ "$2" = 1 ] && echo macOS || echo Linux)" >&2
    exit 2
}

while [ $# -gt 0 ]; do
    case "$1" in
        --iso) ISO="${2:-}"; [ -n "$ISO" ] || { echo "--iso needs a file" >&2; exit 2; }; shift ;;
        --store) STORE="${2:-}"; [ -n "$STORE" ] || { echo "--store needs a package" >&2; exit 2; }; shift ;;
        --game) FROM="${2:-}"; [ -n "$FROM" ] || { echo "--game needs a folder" >&2; exit 2; }; shift ;;
        --harness) only_on "$1" 0; HARNESS=1 ;;
        --windows) only_on "$1" 0; WINDOWS=1 ;;
        --linux) only_on "$1" 0; LINUX=1 ;;
        --macos) MAC=1 ;;
        --all) ALL=1 ;;
        --android) only_on "$1" 0; ANDROID=1 ;;
        --apk-builder) only_on "$1" 0; APK=1 ;;
        --pdb) only_on "$1" 0; PDB=1 ;;
        --check) only_on "$1" 1; CHECK=1 ;;
        --no-debug-features) DEBUG=0 ;;
        -j) JOBS="${2:-}"; [ -n "$JOBS" ] || { echo "-j needs a number" >&2; exit 2; }; shift ;;
        -h|--help) sed -n '2,/^set -/{/^set -/!p;}' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

if [ "$ALL" = 1 ]; then
    if [ "$MACOS" = 1 ]; then
        MAC=1
    else
        WINDOWS=1 LINUX=1 ANDROID=1
        if [ -n "${SDKROOT:-}" ]; then MAC=1; else echo "no macOS SDK (SDKROOT): --all leaves macOS out" >&2; fi
    fi
fi
if [ "$WINDOWS$LINUX$ANDROID$MAC$HARNESS" = 00000 ]; then
    echo "nothing to build: pass $([ "$MACOS" = 1 ] && echo --macos || echo "--windows, --linux, --android, --macos or --harness") or --all (-h for help)" >&2
    exit 2
fi
if [ "$MAC" = 1 ] && [ "$MACOS" = 0 ] && [ -z "${SDKROOT:-}" ]; then
    echo "--macos needs a macOS SDK: set SDKROOT to the .sdk folder (cmake/zig-macos.cmake)" >&2
    exit 2
fi
if [ "$APK" = 1 ] && [ "$WINDOWS$LINUX$MAC" = 000 ]; then
    echo "--apk-builder goes with --windows, --linux, --macos or --all: the systems it runs on" >&2
    exit 2
fi
if [ "$PDB" = 1 ] && [ "$WINDOWS" = 0 ]; then echo "--pdb goes with --windows" >&2; exit 2; fi

FEATURES="$([ "$DEBUG" = 1 ] && echo ON || echo OFF)"
# set_features DIR: the configured build folder switched to them, when it has the other
set_features() {
    grep -qx "XBE_DEBUG_FEATURES:BOOL=$FEATURES" "$1/CMakeCache.txt" ||
        cmake -DXBE_DEBUG_FEATURES="$FEATURES" "$1" >/dev/null
}

# ready_assets: true when assets/ is free for a game; links an older checkout left there (to iso/) are removed
ready_assets() {
    mkdir -p "$ASSETS"
    local d
    for d in default.xbe dvddata media; do
        if [ -L "$ASSETS/$d" ]; then rm "$ASSETS/$d"; fi
    done
    if [ -e "$ASSETS/default.xbe" ]; then
        echo "      assets/ already holds a game (empty it to put in another)"
        return 1
    fi
}

# bundle_mac: an app bundle beside $OUT/Game, with $PYTHON making its icon
bundle_mac() {
APP="$OUT/Live & Recompiled.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$OUT/Game" "$APP/Contents/MacOS/Game"
# MoltenVK beside the game, for the Vulkan renderer (app/main_sdl.cpp loads it from there)
MOLTEN=""
if [ "$MACOS" = 1 ]; then
    for m in "$(brew --prefix molten-vk 2>/dev/null || true)/lib/libMoltenVK.dylib" /opt/homebrew/lib/libMoltenVK.dylib \
             /usr/local/lib/libMoltenVK.dylib; do
        if [ -f "$m" ]; then MOLTEN="$m"; break; fi
    done
else
    # the release's, downloaded once (tools/downloads.cmake)
    cmake -DMOLTENVK=ON -P "$ROOT/tools/downloads.cmake"
    for m in "${XBE_TOOLCHAIN_ROOT:-$ROOT/toolchain}"/moltenvk-*/libMoltenVK.dylib; do
        if [ -f "$m" ]; then MOLTEN="$m"; fi
    done
fi
if [ -n "$MOLTEN" ]; then
    # Homebrew's copy is read only, and so is the one a build before made: replaced, not written over
    for to in "$OUT/libMoltenVK.dylib" "$APP/Contents/MacOS/libMoltenVK.dylib"; do
        rm -f "$to"
        cp -L "$MOLTEN" "$to"
        chmod u+w "$to"
    done
    echo "      MoltenVK: $MOLTEN (Vulkan available under Graphics, Display)"
else
    echo "      no MoltenVK (brew install molten-vk for the Vulkan renderer): Metal and OpenGL alone"
fi
# the game's files: assets/ beside the executable, as the game looks for it (app/game_files.cpp). A bundle built on
# Linux goes to another machine, where its link leads to the assets/ put beside the .app
if [ "$MACOS" = 1 ]; then
    ln -s "$ASSETS" "$APP/Contents/MacOS/assets"
else
    ln -s ../../../assets "$APP/Contents/MacOS/assets"
fi
# the icon, before the signing below
"$PYTHON" "$ROOT/tools/art/apple/apple_icon.py" "$ROOT/tools/art/apple/LiveAndRecompiled.icon" "$APP/Contents/Resources"
cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>Live &amp; Recompiled</string>
    <key>CFBundleDisplayName</key><string>Live &amp; Recompiled</string>
    <key>CFBundleIdentifier</key><string>io.github.giacomozama.liveandrecompiled</string>
    <key>CFBundleExecutable</key><string>Game</string>
    <key>CFBundleIconFile</key><string>LiveAndRecompiled</string>
    <key>CFBundleIconName</key><string>LiveAndRecompiled</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>LSMinimumSystemVersion</key><string>13.0</string>
    <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>GCSupportsControllerUserInteraction</key><true/>
</dict>
</plist>
PLIST
# (on Linux the linker's ad hoc signature of the executable is all it has)
if [ "$MACOS" = 1 ]; then codesign --force --deep -s - "$APP" >/dev/null 2>&1 || true; fi
echo "      $OUT/Game"
echo "      $APP"
}

STEPS=$((3 + WINDOWS))
[ "$MACOS" = 1 ] && STEPS=5

if [ "$MACOS" = 1 ]; then

# Homebrew's tools first, wherever it lives
for b in /opt/homebrew/bin /usr/local/bin "$HOME/.homebrew/bin"; do
    [ -d "$b" ] && PATH="$b:$PATH"
done
export PATH

echo "[1/5] tools"
missing=()
for t in cmake ninja python3 resvg git; do command -v "$t" >/dev/null || missing+=("$t"); done
if [ ${#missing[@]} -gt 0 ]; then
    echo "missing: ${missing[*]} (brew install ${missing[*]})" >&2
    exit 1
fi
# the python3 that has numpy and Pillow is the one the build runs (CMake would take the newest it finds)
PYTHON="$(command -v python3)"
"$PYTHON" -c 'import numpy, PIL' 2>/dev/null || {
    echo "python3 lacks numpy or Pillow: python3 -m pip install --user numpy Pillow" >&2
    exit 1
}
# #embed (src/conker/game/game_fonts.cpp) came with LLVM 19: Apple's clang has it from Xcode 26, else Homebrew's llvm
EMBED_TEST="$(mktemp -d)"
printf 'x' > "$EMBED_TEST/data.bin"
printf 'const unsigned char d[] = {\n#embed "data.bin"\n};\nint main() { return d[0] != 120; }\n' > "$EMBED_TEST/t.cpp"
has_embed() { "$1" -x c++ -std=c++20 -Wno-c23-extensions -fsyntax-only "$EMBED_TEST/t.cpp" 2>>"$EMBED_TEST/err"; }
SDK="$(xcrun --show-sdk-path 2>/dev/null || true)"
LLVM_LDFLAGS=""
if has_embed /usr/bin/clang++; then
    CC=/usr/bin/clang CXX=/usr/bin/clang++
else
    CC="" CXX=""
    for llvm in "$(brew --prefix llvm 2>/dev/null || true)" /opt/homebrew/opt/llvm /usr/local/opt/llvm; do
        if [ -n "$llvm" ] && [ -x "$llvm/bin/clang++" ] && has_embed "$llvm/bin/clang++"; then
            CC="$llvm/bin/clang" CXX="$llvm/bin/clang++"
            # Homebrew's clang compiles against its own libc++: linked with it too (brew info llvm)
            LLVM_LDFLAGS="-L$llvm/lib/c++ -L$llvm/lib/unwind -lunwind -Wl,-rpath,$llvm/lib/c++"
            break
        fi
    done
    if [ -z "$CXX" ]; then
        cat "$EMBED_TEST/err" >&2
        rm -rf "$EMBED_TEST"
        echo "no clang with #embed: install Xcode 26 or Homebrew's llvm (brew install llvm)" >&2
        exit 1
    fi
fi
rm -rf "$EMBED_TEST"
echo "      $("$CXX" --version | head -1)"

configure_macos() {
    cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 ${SDK:+-DCMAKE_OSX_SYSROOT="$SDK"} \
        -DCMAKE_EXE_LINKER_FLAGS="$LLVM_LDFLAGS" \
        -DPython3_EXECUTABLE="$PYTHON" \
        -DXBE_HOST_CHECK="$([ "$CHECK" = 1 ] && echo ON || echo OFF)" \
        -DXBE_DEBUG_FEATURES="$FEATURES" >/dev/null
}

fi

echo "[$([ "$MACOS" = 1 ] && echo 2 || echo 1)/$STEPS] game"
# macOS unpacks with xbe_unpack, built here; Linux with extract-xiso and setup-linux
if [ "$MACOS" = 1 ] && [ -n "$ISO$STORE" ]; then
    configure_macos
    cmake --build "$BUILD" --target xbe_unpack -j "$JOBS" >/dev/null
fi
if [ -n "$ISO" ]; then
    [ -f "$ISO" ] || { echo "no such disc image: $ISO" >&2; exit 1; }
    if ready_assets; then
        [ "$MACOS" = 1 ] || command -v "$EXTRACT_XISO" >/dev/null ||
            { echo "missing $EXTRACT_XISO (or set EXTRACT_XISO)" >&2; exit 1; }
        echo "      extracting $(basename "$ISO") -> assets/"
        if [ "$MACOS" = 1 ]; then
            "$BUILD/xbe_unpack" --iso "$ISO" "$ASSETS"
        else
            "$EXTRACT_XISO" -q -x "$ISO" -d "$ASSETS"
        fi
    fi
elif [ -n "$STORE" ]; then
    if ready_assets; then
        if [ "$MACOS" = 1 ]; then
            echo "      unpacking $(basename "$STORE") -> assets/"
            "$BUILD/xbe_unpack" --store "$STORE" "$ASSETS"
        else
            configure_linux
            cmake --build "$LIN" --target setup -j "$JOBS" >/dev/null
            echo "      unpacking $(basename "$STORE") -> assets/"
            "$LIN_BIN/setup-linux" --unpack "$STORE" "$ASSETS"
        fi
    fi
elif [ -n "$FROM" ]; then
    for d in default.xbe dvddata media; do
        [ -e "$FROM/$d" ] || { echo "no $d in $FROM" >&2; exit 1; }
    done
    if ready_assets; then
        echo "      copying $FROM -> assets/"
        # a clone where the file system has them: cp -c on macOS, --reflink on Linux
        if [ "$MACOS" = 1 ]; then
            cp -Rc "$FROM/default.xbe" "$FROM/dvddata" "$FROM/media" "$ASSETS/" 2>/dev/null ||
                cp -R "$FROM/default.xbe" "$FROM/dvddata" "$FROM/media" "$ASSETS/"
        else
            cp -r --reflink=auto "$FROM/default.xbe" "$FROM/dvddata" "$FROM/media" "$ASSETS/"
        fi
    fi
fi
if [ -f "$ASSETS/default.xbe" ]; then
    echo "      $(if [ "$MACOS" = 1 ]; then shasum "$ASSETS/default.xbe"; else sha1sum "$ASSETS/default.xbe"; fi |
        cut -c1-40)  default.xbe"
    CHECK=0
elif [ "$CHECK" = 0 ]; then
    echo "no game in assets/: pass --iso FILE (a disc image), --store PATH (the digital release's package) or" >&2
    echo "--game DIR (extracted files)$([ "$MACOS" = 1 ] && echo ", or --check to compile without it")" >&2
    exit 1
else
    echo "      none: compiling the host alone (--check)"
fi

if [ "$MACOS" = 1 ]; then

echo "[3/5] configure"
configure_macos

echo "[4/5] recompiler"
cmake --build "$BUILD" --target xbe_recomp xbe_symbols -j "$JOBS"

if [ "$CHECK" = 1 ]; then
    echo "[5/5] host (runtime and hooks, no game)"
    cmake --build "$BUILD" --target Game_host_check -j "$JOBS"
    echo "      the host compiles: put the game in assets/ to build the port"
    exit 0
fi

echo "[5/5] Game"
cmake --build "$BUILD" --target Game -j "$JOBS"

bundle_mac
    exit 0
fi

echo "[2/$STEPS] toolchain"
cmake -P "$ROOT/tools/downloads.cmake"

echo "[3/$STEPS] recompiler"
configure_linux
cmake --build "$LIN" --target xbe_recomp -j "$JOBS"

if [ "$WINDOWS" = 1 ]; then
    echo "[4/$STEPS] Game.exe"
    configure_windows
    set_features "$BUILD"
    [ "$PDB" = 1 ] && cmake -DXBE_PDB=ON "$BUILD" >/dev/null
    cmake --build "$BUILD" --target Game -j "$JOBS"
    echo "      $BUILD_BIN/Game.exe"
fi

if [ "$LINUX" = 1 ]; then
    echo "[+] native Linux port"
    set_features "$LIN"
    cmake --build "$LIN" --target Game -j "$JOBS"
    echo "      $LIN_BIN/Game"
fi

if [ "$MAC" = 1 ]; then
    echo "[+] macOS port (Apple Silicon)"
    cmake -DWHAT=zig-macos -P "$ROOT/tools/configure.cmake"
    BUILD="$ROOT/out/build/zig-macos/obj"
    OUT="$ROOT/out/build/zig-macos/bin"
    set_features "$BUILD"
    cmake --build "$BUILD" --target Game -j "$JOBS"
    PYTHON=python3
    bundle_mac
fi

if [ "$ANDROID" = 1 ]; then
    echo "[+] Android port"
    AND="$ROOT/out/build/zig-android/obj"
    AND_BIN="$ROOT/out/build/zig-android/bin"
    cmake -DWHAT=zig-android -P "$ROOT/tools/configure.cmake"
    set_features "$AND"
    cmake --build "$AND" --target Game -j "$JOBS"
    mkdir -p "$AND/apk/arm64-v8a"
    cp "$AND_BIN/libmain.so" "$AND/apk/arm64-v8a/"
    [ -n "${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}" ] || [ ! -d "$HOME/Android/Sdk" ] || export ANDROID_HOME="$HOME/Android/Sdk"
    # the text font, out of Microsoft's installer (downloaded once) as the release's builder does, with its licence; without
    # cabextract the game's own font is shown
    FONTS="$AND/font-assets"
    if [ ! -e "$FONTS/fonts/Trebucbd.ttf" ]; then
        rm -rf "$FONTS"
        if ! command -v cabextract >/dev/null; then
            echo "      no cabextract: Trebuchet MS not in the app"
        elif cmake -DTREBUC=ON -P "$ROOT/tools/downloads.cmake" && cabextract -q -F Trebucbd.ttf -d "$FONTS/fonts" \
                "${XBE_TOOLCHAIN_ROOT:-$ROOT/toolchain}/archives/trebuc32.exe"; then
            cp "$ROOT/THIRD_PARTY.txt" "$FONTS/fonts/"
        else
            rm -rf "$FONTS"
            echo "      Trebuchet MS not in the app"
        fi
    fi
    (cd "$ROOT/src/android" && ./gradlew -q assembleDebug -PnativeLibs="$AND/apk" \
        ${FONTS:+-PfontAssets="$FONTS"})
    cp "$ROOT/out/build/android/app/outputs/apk/debug/app-debug.apk" "$AND_BIN/"
    echo "      $AND_BIN/app-debug.apk (adb install -r it)"
fi

if [ "$APK" = 1 ]; then
    echo "[+] APK builder"
    builders=()
    [ "$WINDOWS" = 0 ] || builders+=(windows)
    [ "$LINUX" = 0 ] || builders+=(linux)
    [ "$MAC" = 0 ] || builders+=(macos)
    cmake -DANDROID=ON "-DBUILDERS=$(IFS=';'; echo "${builders[*]}")" "-DJOBS=$JOBS" -P "$ROOT/tools/package.cmake"
fi

if [ "$HARNESS" = 1 ]; then
    echo "[+] headless harness"
    # the game's recompiled C, which a platform's build makes on its way
    cmake --build "$LIN" --target recompile_Game -j "$JOBS"
    (cd "$ROOT" && JOBS="$JOBS" bash src/harness/build.sh -r . -g generated/game -o out/harness -n conker)
    echo "      $ROOT/out/harness/conker"
fi
