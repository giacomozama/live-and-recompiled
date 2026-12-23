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
#                                  app-phone-debug.apk (Gradle's debug key;
#                                  needs the NDK, the SDK and a JDK 21 or newer: ANDROID_NDK_HOME, ANDROID_HOME, JAVA_HOME)
#   tools/build.sh --macos         the native macOS port and its .app. On Linux, cross-compiled for Apple Silicon into
#                                  out/build/zig-macos/bin/ against the SDK in SDKROOT
#   tools/build.sh --all           every platform this system builds: Windows, Linux, Android and macOS (with SDKROOT);
#                                  on macOS, macOS
#
# Every platform is built with the debug features (XBE_* variables, F3-F8, the Debug tab), optimised all the same.
#
# With them:
#   tools/build.sh --no-debug-features   without them, as a player's game is
#   tools/build.sh --quest         with --android: the headset's app (Meta Quest, VR theater mode), app-quest-*.apk, not the
#                                  phone's app-phone-*.apk, and assets/ as its game file, main.1.<package>.obb
#   tools/build.sh --release       with --android: a release APK, app-phone-release.apk (minified, not debuggable, signed with
#                                  Gradle's debug key so it installs over a debug one)
#   tools/build.sh --iso FILE      first extract the disc image into assets/
#   tools/build.sh --store PATH    first unpack the digital release's DefaultPackage (or its folder) into assets/
#   tools/build.sh --game DIR      first copy extracted files into assets/ (default.xbe, dvddata/, media/)
#   tools/build.sh -j N            parallel jobs (default: every core)
#
# Linux:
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

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ON_MACOS=0
ASSETS="$ROOT/assets"
EXTRACT_XISO="${EXTRACT_XISO:-extract-xiso}"
ISO_FILE=""
STORE_PACKAGE=""
GAME_DIR=""
BUILD_HARNESS=0
BUILD_WINDOWS=0
BUILD_LINUX=0
BUILD_ANDROID=0
BUILD_MACOS=0
BUILD_ALL=0
WRITE_PDB=0
HOST_CHECK=0
DEBUG_FEATURES=ON
ANDROID_RELEASE=0
ANDROID_FLAVOR=phone

[ "$(uname -s)" = Darwin ] && ON_MACOS=1
if [ "$ON_MACOS" = 1 ]; then
	MACOS_OBJ="$ROOT/out/build/macos"
	MACOS_BIN="$MACOS_OBJ" # where bundle_macos finds Game and puts the app
	JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"
else
	LINUX_OBJ="$ROOT/out/build/zig-glibc/obj"
	LINUX_BIN="$ROOT/out/build/zig-glibc/bin"
	WINDOWS_OBJ="$ROOT/out/build/zig-windows/obj"
	WINDOWS_BIN="$ROOT/out/build/zig-windows/bin"
	JOBS="${JOBS:-$(nproc)}"
fi

# only_on OPTION 0|1: the option is for Linux (0) or macOS (1) alone
only_on() {
	[ "$ON_MACOS" = "$2" ] && return
	echo "$1 is for $([ "$2" = 1 ] && echo macOS || echo Linux)" >&2
	exit 2
}

while [ $# -gt 0 ]; do
	case "$1" in
	--iso)
		ISO_FILE="${2:-}"
		[ -n "$ISO_FILE" ] || {
			echo "--iso needs a file" >&2
			exit 2
		}
		shift
		;;
	--store)
		STORE_PACKAGE="${2:-}"
		[ -n "$STORE_PACKAGE" ] || {
			echo "--store needs a package" >&2
			exit 2
		}
		shift
		;;
	--game)
		GAME_DIR="${2:-}"
		[ -n "$GAME_DIR" ] || {
			echo "--game needs a folder" >&2
			exit 2
		}
		shift
		;;
	--harness)
		only_on "$1" 0
		BUILD_HARNESS=1
		;;
	--windows)
		only_on "$1" 0
		BUILD_WINDOWS=1
		;;
	--linux)
		only_on "$1" 0
		BUILD_LINUX=1
		;;
	--macos) BUILD_MACOS=1 ;;
	--all) BUILD_ALL=1 ;;
	--android)
		only_on "$1" 0
		BUILD_ANDROID=1
		;;
	--release)
		only_on "$1" 0
		ANDROID_RELEASE=1
		;;
	--quest)
		only_on "$1" 0
		ANDROID_FLAVOR=quest
		;;
	--pdb)
		only_on "$1" 0
		WRITE_PDB=1
		;;
	--check)
		only_on "$1" 1
		HOST_CHECK=1
		;;
	--no-debug-features) DEBUG_FEATURES=OFF ;;
	-j)
		JOBS="${2:-}"
		[ -n "$JOBS" ] || {
			echo "-j needs a number" >&2
			exit 2
		}
		shift
		;;
	-h | --help)
		sed -n '2,/^set -/{/^set -/!p;}' "$0"
		exit 0
		;;
	*)
		echo "unknown option: $1" >&2
		exit 2
		;;
	esac
	shift
done

if [ "$BUILD_ALL" = 1 ]; then
	if [ "$ON_MACOS" = 1 ]; then
		BUILD_MACOS=1
	else
		BUILD_WINDOWS=1 BUILD_LINUX=1 BUILD_ANDROID=1 BUILD_MACOS=1
	fi
fi
if [ "$ANDROID_RELEASE" = 1 ] && [ "$BUILD_ANDROID" = 0 ]; then
	echo "--release goes with --android" >&2
	exit 2
fi
if [ "$ANDROID_FLAVOR" = quest ] && [ "$BUILD_ANDROID" = 0 ]; then
	echo "--quest goes with --android" >&2
	exit 2
fi
if [ "$BUILD_WINDOWS$BUILD_LINUX$BUILD_ANDROID$BUILD_MACOS$BUILD_HARNESS" = 00000 ]; then
	echo "nothing to build: pass $([ "$ON_MACOS" = 1 ] && echo --macos || echo "--windows, --linux, --android, --macos or --harness") or --all (-h for help)" >&2
	exit 2
fi
if [ "$BUILD_MACOS" = 1 ] && [ "$ON_MACOS" = 0 ] && [ -z "${SDKROOT:-}" ]; then
	echo "macOS needs a macOS SDK: set SDKROOT to the .sdk folder (cmake/zig-macos.cmake)" >&2
	exit 2
fi
if [ "$WRITE_PDB" = 1 ] && [ "$BUILD_WINDOWS" = 0 ]; then
	echo "--pdb goes with --windows" >&2
	exit 2
fi

# set_debug_features DIR: the configured build folder switched to them, when it has the other
set_debug_features() {
	grep -qx "XBE_DEBUG_FEATURES:BOOL=$DEBUG_FEATURES" "$1/CMakeCache.txt" ||
		cmake -DXBE_DEBUG_FEATURES="$DEBUG_FEATURES" "$1" >/dev/null
}

# assets_free: true when assets/ is free for a game; links an older checkout left there (to iso/) are removed
assets_free() {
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

# bundle_macos: an app bundle beside $MACOS_BIN/Game, with $PYTHON making its icon
bundle_macos() {
	APP_BUNDLE="$MACOS_BIN/Live & Recompiled.app"
	rm -rf "$APP_BUNDLE"
	mkdir -p "$APP_BUNDLE/Contents/MacOS" "$APP_BUNDLE/Contents/Resources"
	cp "$MACOS_BIN/Game" "$APP_BUNDLE/Contents/MacOS/Game"
	# MoltenVK beside the game, for the Vulkan renderer (app/main_sdl.cpp loads it from there)
	MOLTENVK=""
	if [ "$ON_MACOS" = 1 ]; then
		for m in "$(brew --prefix molten-vk 2>/dev/null || true)/lib/libMoltenVK.dylib" /opt/homebrew/lib/libMoltenVK.dylib \
			/usr/local/lib/libMoltenVK.dylib; do
			if [ -f "$m" ]; then
				MOLTENVK="$m"
				break
			fi
		done
	else
		# the release's, downloaded once (tools/downloads.cmake)
		cmake -DMOLTENVK=ON -P "$ROOT/tools/downloads.cmake"
		for m in "${XBE_TOOLCHAIN_ROOT:-$ROOT/toolchain}"/moltenvk-*/libMoltenVK.dylib; do
			if [ -f "$m" ]; then MOLTENVK="$m"; fi
		done
	fi
	if [ -n "$MOLTENVK" ]; then
		# Homebrew's copy is read only, and so is the one a build before made: replaced, not written over
		for to in "$MACOS_BIN/libMoltenVK.dylib" "$APP_BUNDLE/Contents/MacOS/libMoltenVK.dylib"; do
			rm -f "$to"
			cp -L "$MOLTENVK" "$to"
			chmod u+w "$to"
		done
		echo "      MoltenVK: $MOLTENVK (Vulkan available under Graphics, Display)"
	else
		echo "      no MoltenVK (brew install molten-vk for the Vulkan renderer): Metal and OpenGL alone"
	fi
	# the game's files: assets/ beside the executable, as the game looks for it (app/game_files.cpp). A bundle built on
	# Linux goes to another machine, where its link leads to the assets/ put beside the .app
	if [ "$ON_MACOS" = 1 ]; then
		ln -s "$ASSETS" "$APP_BUNDLE/Contents/MacOS/assets"
	else
		ln -s ../../../assets "$APP_BUNDLE/Contents/MacOS/assets"
	fi
	# the icon, before the signing below
	"$PYTHON" "$ROOT/tools/art/apple/apple_icon.py" "$ROOT/tools/art/apple/LiveAndRecompiled.icon" "$APP_BUNDLE/Contents/Resources"
	cat >"$APP_BUNDLE/Contents/Info.plist" <<'PLIST'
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
	if [ "$ON_MACOS" = 1 ]; then codesign --force --deep -s - "$APP_BUNDLE" >/dev/null 2>&1 || true; fi
	echo "      $MACOS_BIN/Game"
	echo "      $APP_BUNDLE"
}

STEP_COUNT=$((3 + BUILD_WINDOWS))
[ "$ON_MACOS" = 1 ] && STEP_COUNT=5

if [ "$ON_MACOS" = 1 ]; then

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
	EMBED_TEST_DIR="$(mktemp -d)"
	printf 'x' >"$EMBED_TEST_DIR/data.bin"
	printf 'const unsigned char d[] = {\n#embed "data.bin"\n};\nint main() { return d[0] != 120; }\n' >"$EMBED_TEST_DIR/t.cpp"
	has_embed() { "$1" -x c++ -std=c++20 -Wno-c23-extensions -fsyntax-only "$EMBED_TEST_DIR/t.cpp" 2>>"$EMBED_TEST_DIR/err"; }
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
			cat "$EMBED_TEST_DIR/err" >&2
			rm -rf "$EMBED_TEST_DIR"
			echo "no clang with #embed: install Xcode 26 or Homebrew's llvm (brew install llvm)" >&2
			exit 1
		fi
	fi
	rm -rf "$EMBED_TEST_DIR"
	echo "      $("$CXX" --version | head -1)"

	configure_macos() {
		cmake -S "$ROOT" -B "$MACOS_OBJ" -G Ninja -DCMAKE_BUILD_TYPE=Release \
			-DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
			-DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 ${SDK:+-DCMAKE_OSX_SYSROOT="$SDK"} \
			-DCMAKE_EXE_LINKER_FLAGS="$LLVM_LDFLAGS" \
			-DPython3_EXECUTABLE="$PYTHON" \
			-DXBE_HOST_CHECK="$([ "$HOST_CHECK" = 1 ] && echo ON || echo OFF)" \
			-DXBE_DEBUG_FEATURES="$DEBUG_FEATURES" >/dev/null
	}

fi

echo "[$([ "$ON_MACOS" = 1 ] && echo 2 || echo 1)/$STEP_COUNT] game"
# macOS unpacks with xbe_unpack, built here; Linux with extract-xiso and setup-linux
if [ "$ON_MACOS" = 1 ] && [ -n "$ISO_FILE$STORE_PACKAGE" ]; then
	configure_macos
	cmake --build "$MACOS_OBJ" --target xbe_unpack -j "$JOBS" >/dev/null
fi
if [ -n "$ISO_FILE" ]; then
	[ -f "$ISO_FILE" ] || {
		echo "no such disc image: $ISO_FILE" >&2
		exit 1
	}
	if assets_free; then
		[ "$ON_MACOS" = 1 ] || command -v "$EXTRACT_XISO" >/dev/null ||
			{
				echo "missing $EXTRACT_XISO (or set EXTRACT_XISO)" >&2
				exit 1
			}
		echo "      extracting $(basename "$ISO_FILE") -> assets/"
		if [ "$ON_MACOS" = 1 ]; then
			"$MACOS_OBJ/xbe_unpack" --iso "$ISO_FILE" "$ASSETS"
		else
			"$EXTRACT_XISO" -q -x "$ISO_FILE" -d "$ASSETS"
		fi
	fi
elif [ -n "$STORE_PACKAGE" ]; then
	if assets_free; then
		if [ "$ON_MACOS" = 1 ]; then
			echo "      unpacking $(basename "$STORE_PACKAGE") -> assets/"
			"$MACOS_OBJ/xbe_unpack" --store "$STORE_PACKAGE" "$ASSETS"
		else
			cmake -DWHAT=zig-glibc -P "$ROOT/tools/configure.cmake"
			cmake --build "$LINUX_OBJ" --target setup -j "$JOBS" >/dev/null
			echo "      unpacking $(basename "$STORE_PACKAGE") -> assets/"
			"$LINUX_BIN/setup-linux" --unpack "$STORE_PACKAGE" "$ASSETS"
		fi
	fi
elif [ -n "$GAME_DIR" ]; then
	for d in default.xbe dvddata media; do
		[ -e "$GAME_DIR/$d" ] || {
			echo "no $d in $GAME_DIR" >&2
			exit 1
		}
	done
	if assets_free; then
		echo "      copying $GAME_DIR -> assets/"
		# a clone where the file system has them: cp -c on macOS, --reflink on Linux
		if [ "$ON_MACOS" = 1 ]; then
			cp -Rc "$GAME_DIR/default.xbe" "$GAME_DIR/dvddata" "$GAME_DIR/media" "$ASSETS/" 2>/dev/null ||
				cp -R "$GAME_DIR/default.xbe" "$GAME_DIR/dvddata" "$GAME_DIR/media" "$ASSETS/"
		else
			cp -r --reflink=auto "$GAME_DIR/default.xbe" "$GAME_DIR/dvddata" "$GAME_DIR/media" "$ASSETS/"
		fi
	fi
fi
if [ -f "$ASSETS/default.xbe" ]; then
	echo "      $(if [ "$ON_MACOS" = 1 ]; then shasum "$ASSETS/default.xbe"; else sha1sum "$ASSETS/default.xbe"; fi |
		cut -c1-40)  default.xbe"
	HOST_CHECK=0
elif [ "$HOST_CHECK" = 0 ]; then
	echo "no game in assets/: pass --iso FILE (a disc image), --store PATH (the digital release's package) or" >&2
	echo "--game DIR (extracted files)$([ "$ON_MACOS" = 1 ] && echo ", or --check to compile without it")" >&2
	exit 1
else
	echo "      none: compiling the host alone (--check)"
fi

if [ "$ON_MACOS" = 1 ]; then

	echo "[3/5] configure"
	configure_macos

	echo "[4/5] recompiler"
	cmake --build "$MACOS_OBJ" --target xbe_recomp xbe_symbols -j "$JOBS"

	if [ "$HOST_CHECK" = 1 ]; then
		echo "[5/5] host (runtime and hooks, no game)"
		cmake --build "$MACOS_OBJ" --target Game_host_check -j "$JOBS"
		echo "      the host compiles: put the game in assets/ to build the port"
		exit 0
	fi

	echo "[5/5] Game"
	cmake --build "$MACOS_OBJ" --target Game -j "$JOBS"

	bundle_macos
	exit 0
fi

echo "[2/$STEP_COUNT] toolchain"
cmake -P "$ROOT/tools/downloads.cmake"

echo "[3/$STEP_COUNT] recompiler"
cmake -DWHAT=zig-glibc -P "$ROOT/tools/configure.cmake"
cmake --build "$LINUX_OBJ" --target xbe_recomp -j "$JOBS"

if [ "$BUILD_WINDOWS" = 1 ]; then
	echo "[4/$STEP_COUNT] Game.exe"
	cmake -DWHAT=zig-windows -P "$ROOT/tools/configure.cmake"
	set_debug_features "$WINDOWS_OBJ"
	[ "$WRITE_PDB" = 1 ] && cmake -DXBE_PDB=ON "$WINDOWS_OBJ" >/dev/null
	cmake --build "$WINDOWS_OBJ" --target Game -j "$JOBS"
	echo "      $WINDOWS_BIN/Game.exe"
fi

if [ "$BUILD_LINUX" = 1 ]; then
	echo "[+] native Linux port"
	set_debug_features "$LINUX_OBJ"
	cmake --build "$LINUX_OBJ" --target Game -j "$JOBS"
	echo "      $LINUX_BIN/Game"
fi

if [ "$BUILD_MACOS" = 1 ]; then
	echo "[+] macOS port (Apple Silicon)"
	cmake -DWHAT=zig-macos -P "$ROOT/tools/configure.cmake"
	MACOS_OBJ="$ROOT/out/build/zig-macos/obj"
	MACOS_BIN="$ROOT/out/build/zig-macos/bin"
	set_debug_features "$MACOS_OBJ"
	cmake --build "$MACOS_OBJ" --target Game -j "$JOBS"
	PYTHON=python3
	bundle_macos
fi

if [ "$BUILD_ANDROID" = 1 ]; then
	echo "[+] Android port"
	ANDROID_OBJ="$ROOT/out/build/zig-android/obj"
	ANDROID_BIN="$ROOT/out/build/zig-android/bin"
	cmake -DWHAT=zig-android -P "$ROOT/tools/configure.cmake"
	set_debug_features "$ANDROID_OBJ"
	cmake --build "$ANDROID_OBJ" --target Game -j "$JOBS"
	mkdir -p "$ANDROID_OBJ/apk/arm64-v8a"
	cp "$ANDROID_BIN/libmain.so" "$ANDROID_OBJ/apk/arm64-v8a/"
	# the headset's game file: assets/ as a disc image the app reads where it lies, made again when the game there is newer
	if [ "$ANDROID_FLAVOR" = quest ]; then
		OBB="$ANDROID_BIN/main.1.io.github.giacomozama.liveandrecompiled.obb"
		if [ ! -e "$OBB" ] || [ "$ROOT/assets/default.xbe" -nt "$OBB" ]; then
			cmake --build "$LINUX_OBJ" --target xbe_obb -j "$JOBS"
			"$LINUX_BIN/xbe_obb" "$ROOT/assets" "$OBB"
		fi
		echo "      $OBB (adb push it to /sdcard/Android/obb/io.github.giacomozama.liveandrecompiled/)"
	fi
	[ -n "${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}" ] || [ ! -d "$HOME/Android/Sdk" ] || export ANDROID_HOME="$HOME/Android/Sdk"
	# the text font, out of Microsoft's installer (downloaded once) as the release's builder does; without
	# cabextract the game's own font is shown
	FONT_ASSETS="$ANDROID_OBJ/font-assets"
	if [ ! -e "$FONT_ASSETS/fonts/Trebucbd.ttf" ]; then
		rm -rf "$FONT_ASSETS"
		if ! command -v cabextract >/dev/null; then
			echo "      no cabextract: Trebuchet MS not in the app"
		elif ! { cmake -DTREBUC=ON -P "$ROOT/tools/downloads.cmake" && cabextract -q -F Trebucbd.ttf -d "$FONT_ASSETS/fonts" \
			"${XBE_TOOLCHAIN_ROOT:-$ROOT/toolchain}/archives/trebuc32.exe"; }; then
			rm -rf "$FONT_ASSETS"
			echo "      Trebuchet MS not in the app"
		fi
	fi
	# the phone's app, or with --quest the headset's (Meta Quest: VR theater mode)
	flavor_cap="$(tr '[:lower:]' '[:upper:]' <<<"${ANDROID_FLAVOR:0:1}")${ANDROID_FLAVOR:1}"
	apk_type=debug apk_task="assemble${flavor_cap}Debug" apk_args=()
	[ "$ANDROID_RELEASE" = 0 ] || { apk_type=release apk_task="assemble${flavor_cap}Release" apk_args=(-PsignWithDebugKey); }
	(cd "$ROOT/src/android" && ./gradlew -q "$apk_task" -PnativeLibs="$ANDROID_OBJ/apk" \
		${apk_args[@]+"${apk_args[@]}"} ${FONT_ASSETS:+-PfontAssets="$FONT_ASSETS"})
	cp "$ROOT/out/build/android/app/outputs/apk/$ANDROID_FLAVOR/$apk_type/app-$ANDROID_FLAVOR-$apk_type.apk" "$ANDROID_BIN/"
	echo "      $ANDROID_BIN/app-$ANDROID_FLAVOR-$apk_type.apk (adb install -r it)"
fi

if [ "$BUILD_HARNESS" = 1 ]; then
	echo "[+] headless harness"
	# the game's recompiled C, which a platform's build makes on its way
	cmake --build "$LINUX_OBJ" --target recompile_Game -j "$JOBS"
	(cd "$ROOT" && JOBS="$JOBS" bash src/harness/build.sh -r . -g generated/game -o out/harness -n conker)
	echo "      $ROOT/out/harness/conker"
fi
