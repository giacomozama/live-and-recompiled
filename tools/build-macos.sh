#!/usr/bin/env bash
# build-macos.sh - the native macOS port (Apple Silicon or Intel), from a checkout: the game into assets/, the
# recompile, out/build/macos/Game and a "Live & Recompiled.app" beside it. It draws with OpenGL 4.1, or with Vulkan
# through MoltenVK (Metal) when Homebrew's molten-vk is installed: picked under Graphics, Display.
#
#   tools/build-macos.sh                 build from the game in assets/
#   tools/build-macos.sh --iso FILE      first extract the disc image into assets/
#   tools/build-macos.sh --store PATH    first unpack the digital release's DefaultPackage (or its folder) into assets/
#   tools/build-macos.sh --game DIR      first copy extracted files into assets/ (default.xbe, dvddata/, media/)
#   tools/build-macos.sh --check         no game needed: build the tools and compile the host (runtime and hooks) alone
#   tools/build-macos.sh --debug         with the debug features (XBE_* variables, F3-F8, the Debug tab)
#   tools/build-macos.sh -j N            parallel jobs (default: every core)
#
# Needs Xcode's command line tools (a clang with #embed: Xcode 26, or Homebrew's llvm) and, from Homebrew:
#   brew install cmake ninja resvg python  &&  python3 -m pip install numpy Pillow
#   brew install molten-vk     (optional: the Vulkan renderer, libMoltenVK.dylib is copied beside the game)
# Homebrew's llvm is used when it is installed (brew install llvm): its clang is newer than Apple's.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/out/build/macos"
ASSETS="$ROOT/assets"
JOBS="$(sysctl -n hw.ncpu)"
ISO="" STORE="" FROM="" CHECK=0 DEBUG=0

while [ $# -gt 0 ]; do
    case "$1" in
        --iso) ISO="${2:-}"; [ -n "$ISO" ] || { echo "--iso needs a file" >&2; exit 2; }; shift ;;
        --store) STORE="${2:-}"; [ -n "$STORE" ] || { echo "--store needs a package" >&2; exit 2; }; shift ;;
        --game) FROM="${2:-}"; [ -n "$FROM" ] || { echo "--game needs a folder" >&2; exit 2; }; shift ;;
        --check) CHECK=1 ;;
        --debug) DEBUG=1 ;;
        -j) JOBS="${2:-}"; [ -n "$JOBS" ] || { echo "-j needs a number" >&2; exit 2; }; shift ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

[ "$(uname -s)" = Darwin ] || { echo "build-macos.sh is for macOS (tools/build.sh elsewhere)" >&2; exit 1; }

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

configure() {
    cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 ${SDK:+-DCMAKE_OSX_SYSROOT="$SDK"} \
        -DCMAKE_EXE_LINKER_FLAGS="$LLVM_LDFLAGS" \
        -DPython3_EXECUTABLE="$PYTHON" \
        -DXBE_HOST_CHECK="$([ "$CHECK" = 1 ] && echo ON || echo OFF)" \
        -DXBE_DEBUG_FEATURES="$([ "$DEBUG" = 1 ] && echo ON || echo OFF)" >/dev/null
}

ready_assets() {
    mkdir -p "$ASSETS"
    if [ -e "$ASSETS/default.xbe" ]; then
        echo "      assets/ already holds a game (empty it to put in another)"
        return 1
    fi
}

echo "[2/5] game"
if [ -n "$ISO$STORE" ]; then
    configure
    cmake --build "$BUILD" --target xbe_unpack -j "$JOBS" >/dev/null
fi
if [ -n "$ISO" ]; then
    [ -f "$ISO" ] || { echo "no such disc image: $ISO" >&2; exit 1; }
    if ready_assets; then
        echo "      extracting $(basename "$ISO") -> assets/"
        "$BUILD/xbe_unpack" --iso "$ISO" "$ASSETS"
    fi
elif [ -n "$STORE" ]; then
    if ready_assets; then
        echo "      unpacking $(basename "$STORE") -> assets/"
        "$BUILD/xbe_unpack" --store "$STORE" "$ASSETS"
    fi
elif [ -n "$FROM" ]; then
    for d in default.xbe dvddata media; do
        [ -e "$FROM/$d" ] || { echo "no $d in $FROM" >&2; exit 1; }
    done
    if ready_assets; then
        echo "      copying $FROM -> assets/"
        cp -Rc "$FROM/default.xbe" "$FROM/dvddata" "$FROM/media" "$ASSETS/" 2>/dev/null ||
            cp -R "$FROM/default.xbe" "$FROM/dvddata" "$FROM/media" "$ASSETS/"
    fi
fi
if [ -f "$ASSETS/default.xbe" ]; then
    echo "      $(shasum "$ASSETS/default.xbe" | cut -c1-40)  default.xbe"
    CHECK=0
elif [ "$CHECK" = 0 ]; then
    echo "no game in assets/: pass --iso FILE, --store PATH or --game DIR (or --check to compile without it)" >&2
    exit 1
else
    echo "      none: compiling the host alone (--check)"
fi

echo "[3/5] configure"
configure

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

# an app bundle beside it: the executable and its icon, the game found by walking up from it to assets/
APP="$BUILD/Live & Recompiled.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$BUILD/Game" "$APP/Contents/MacOS/Game"
# MoltenVK beside the game, for the Vulkan renderer (app/main_sdl.cpp loads it from there)
MOLTEN=""
for m in "$(brew --prefix molten-vk 2>/dev/null || true)/lib/libMoltenVK.dylib" /opt/homebrew/lib/libMoltenVK.dylib \
         /usr/local/lib/libMoltenVK.dylib; do
    if [ -f "$m" ]; then MOLTEN="$m"; break; fi
done
if [ -n "$MOLTEN" ]; then
    # Homebrew's copy is read only, and so is the one a build before made: replaced, not written over
    for to in "$BUILD/libMoltenVK.dylib" "$APP/Contents/MacOS/libMoltenVK.dylib"; do
        rm -f "$to"
        cp -L "$MOLTEN" "$to"
        chmod u+w "$to"
    done
    echo "      MoltenVK: $MOLTEN (Vulkan available under Graphics, Display)"
else
    echo "      no MoltenVK (brew install molten-vk for the Vulkan renderer): Metal and OpenGL alone"
fi
# the game's files: assets/ beside the executable, as the game looks for it (app/game_files.cpp)
ln -s "$ASSETS" "$APP/Contents/MacOS/assets"
# the icon from the Windows one, the largest picture it holds
ICO="$ROOT/src/runtime/app/icon/icon.ico"
if [ -f "$ICO" ] && command -v sips >/dev/null && command -v iconutil >/dev/null; then
    ICONSET="$BUILD/icon.iconset"
    rm -rf "$ICONSET" && mkdir -p "$ICONSET"
    if sips -s format png "$ICO" --out "$BUILD/icon.png" >/dev/null 2>&1; then
        for s in 16 32 128 256 512; do
            sips -z $s $s "$BUILD/icon.png" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
            sips -z $((s * 2)) $((s * 2)) "$BUILD/icon.png" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
        done
        iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/Game.icns" 2>/dev/null || true
    fi
    rm -rf "$ICONSET"
fi
cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>Live &amp; Recompiled</string>
    <key>CFBundleDisplayName</key><string>Live &amp; Recompiled</string>
    <key>CFBundleIdentifier</key><string>io.github.giacomozama.liveandrecompiled</string>
    <key>CFBundleExecutable</key><string>Game</string>
    <key>CFBundleIconFile</key><string>Game</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>LSMinimumSystemVersion</key><string>13.0</string>
    <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>GCSupportsControllerUserInteraction</key><true/>
</dict>
</plist>
PLIST
codesign --force --deep -s - "$APP" >/dev/null 2>&1 || true
echo "      $BUILD/Game"
echo "      $APP"
