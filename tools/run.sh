#!/usr/bin/env bash
# run.sh - build the port and run it: the native Linux game (SDL3 window, Vulkan), or with --proton the Windows one
# (Game.exe) under GE-Proton via umu-run.
#
#   tools/run.sh                  build (incremental) then launch
#   tools/run.sh --proton         the same for Game.exe under Proton
# Run it from the repository root.
#
# With either:
#   tools/run.sh --no-build       just launch the game already in run/linrun/ (run/winrun/ with --proton)
#   tools/run.sh --build-only     build and stop
#   tools/run.sh --no-debug-features   build without the debug features (XBE_* variables, F3-F8, the Debug tab),
#                                 as a player's game is; they are on otherwise (XBE_DEBUG_FEATURES)
#
# The native game alone:
#   tools/run.sh --vr             VR theater mode through OpenXR (SteamVR): the two eye pictures on a virtual screen
#                                 in the headset, instead of the monitor
#   tools/run.sh --instances N    launch N copies side by side (--instance 1..N), each with its own hdd folder and
#                                 log; system link as over the internet: the first hosts on UDP 3074, copy k
#                                 binds 3073+k and joins 127.0.0.1
#
# Both need CMake, Ninja and Git. The native build needs the X11 and Wayland development headers SDL builds against, and
# the game a Vulkan 1.3 driver; with cabextract it also puts Trebuchet MS Bold (the high-quality text font) in
# run/linrun/fonts, as Setup does. --proton needs umu-launcher and a GE-Proton; the Windows build uses the pinned Zig,
# fetched on the first run.
# env overrides: JOBS; with --proton PROTONPATH, GAMEID, UMU (umu-run, default: the one on PATH)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="${JOBS:-$(nproc)}"

PROTON_RUN=0
DO_BUILD=1
DO_RUN=1
DEBUG_FEATURES=ON
GAME_ARGS=()
INSTANCES=1
LINUX_ONLY=
while [ $# -gt 0 ]; do
    a="$1"; shift
    case "$a" in
        --proton)    PROTON_RUN=1 ;;
        --no-build)  DO_BUILD=0 ;;
        --build-only) DO_RUN=0 ;;
        --no-debug-features) DEBUG_FEATURES=OFF ;;
        --vr)        GAME_ARGS+=(--vr); LINUX_ONLY=--vr ;;  # VR theater mode through OpenXR
        --instances) INSTANCES="${1:-}"; LINUX_ONLY=--instances; shift || true ;;
        --instances=*) INSTANCES="${a#*=}"; LINUX_ONLY=--instances ;;
        -h|--help)   sed -n '2,/^set -/{/^set -/!p;}' "$0"; exit 0 ;;
        *) echo "unknown option: $a" >&2; exit 2 ;;
    esac
done
[ . -ef "$ROOT" ] || { echo "run it from the repository root: $ROOT" >&2; exit 2; }
case "$INSTANCES" in
    ''|*[!0-9]*) echo "--instances takes a number from 1 to 8" >&2; exit 2 ;;
esac
[ "$INSTANCES" -ge 1 ] && [ "$INSTANCES" -le 8 ] || { echo "--instances takes a number from 1 to 8" >&2; exit 2; }
if [ "$PROTON_RUN" = 1 ] && [ -n "$LINUX_ONLY" ]; then echo "$LINUX_ONLY is for the native game, not --proton" >&2; exit 2; fi

if [ "$PROTON_RUN" = 1 ]; then
    BUILDS="$ROOT/out/build/zig-windows"  # the Windows build tools/build.sh makes Game.exe from
    WHAT=zig-windows GAME=Game.exe
    RUN="$ROOT/run/winrun"
    PROTON="${PROTONPATH:-$HOME/.local/share/Steam/compatibilitytools.d/GE-Proton11-7}"
    UMU="${UMU:-umu-run}"
    export PROTON_ENABLE_WAYLAND=1
    if [ "$DO_RUN" = 1 ]; then
        command -v "$UMU" >/dev/null || { echo "missing umu-run: install umu-launcher or set UMU" >&2; exit 1; }
        [ -d "$PROTON" ] || { echo "missing Proton: $PROTON (set PROTONPATH)" >&2; exit 1; }
    fi
else
    BUILDS="$ROOT/out/build/zig-glibc"  # the native build, the pinned Zig against glibc like a release's Game
    WHAT=zig-glibc GAME=Game
    RUN="$ROOT/run/linrun"
fi
OBJ="$BUILDS/obj"
BIN="$BUILDS/bin"

if [ "$DO_BUILD" = 1 ]; then
    cmake -DWHAT=$WHAT -P "$ROOT/tools/configure.cmake"  # once

    # the debug features on (or off with --no-debug-features): the build folder reconfigured when it has the other
    grep -qx "XBE_DEBUG_FEATURES:BOOL=$DEBUG_FEATURES" "$OBJ/CMakeCache.txt" ||
        cmake -DXBE_DEBUG_FEATURES=$DEBUG_FEATURES "$OBJ" >/dev/null

    echo "== building $GAME =="
    cmake --build "$OBJ" --target Game -j "$JOBS"

    mkdir -p "$RUN"
    cp -f "$BIN/$GAME" "$RUN/$GAME"  # portable.txt below makes the run folder its data folder
    # beside the game, when the build makes them: the DLSS module and NVIDIA's libraries (cmake/Dlss.cmake), and the
    # texture pack's upscaler on branches that build it
    if [ "$PROTON_RUN" = 1 ]; then
        BESIDE=("$BIN/xbe_dlss.dll" "$BIN/nvngx_dlss.dll" "$BIN/nvngx_dlssg.dll")
    else
        BESIDE=("$BIN/texture-upscaler" "$BIN"/libxbe_dlss.so "$BIN"/xbe_nvml_shim.so
                "$BIN"/libnvidia-ngx-dlss.so.* "$BIN"/libnvidia-ngx-dlssg.so.*)
    fi
    for f in "${BESIDE[@]}"; do
        if [ -e "$f" ]; then cp -f "$f" "$RUN/"; fi
    done
    [ -e "$RUN/assets" ] || ln -sf ../../assets "$RUN/assets"
    touch "$RUN/portable.txt"  # settings, saves and logs stay in the run folder
    # the native game's text font, out of Microsoft's installer (downloaded once); without it the game's own font is
    # shown. Game.exe takes Windows' own
    if [ "$PROTON_RUN" = 0 ] && [ ! -e "$RUN/fonts/Trebucbd.ttf" ]; then
        if ! command -v cabextract >/dev/null; then
            echo "no cabextract: Trebuchet MS not installed"
        elif ! { cmake -DTREBUC=ON -P "$ROOT/tools/downloads.cmake" && cabextract -q -F Trebucbd.ttf -d "$RUN/fonts" \
                "${XBE_TOOLCHAIN_ROOT:-$ROOT/toolchain}/archives/trebuc32.exe"; }; then
            echo "Trebuchet MS not installed"
        fi
    fi
fi

if [ "$DO_RUN" = 0 ]; then
    echo "built $RUN/$GAME"
    exit 0
fi

[ -f "$RUN/$GAME" ] || { echo "missing $RUN/$GAME (run without --no-build)" >&2; exit 1; }

if [ "$PROTON_RUN" = 1 ]; then
    echo "== launching under $(basename "$PROTON") =="
else
    echo "== launching =="
fi
cd "$RUN"
if [ "$PROTON_RUN" = 1 ]; then
    echo "   logs: $RUN/logs/game.log   (display required)"
    exec env WINEPREFIX="$ROOT/run/prefix" PROTONPATH="$PROTON" GAMEID="${GAMEID:-conker-lar}" \
        "$UMU" "$RUN/Game.exe"
fi
if [ "$INSTANCES" = 1 ]; then
    echo "   logs: $RUN/logs/game.log"
    exec "$RUN/Game" "${GAME_ARGS[@]}"
fi

# instance 1 keeps hdd/ and game.log, instance k uses hddk/ and game-k.log; instance 1 hosts system link on 3074,
# the others bind a port each and join it by address, as a player past the LAN would
PIDS=()
trap 'kill "${PIDS[@]}" 2>/dev/null' INT TERM
for k in $(seq 1 "$INSTANCES"); do
    port=$((3073 + k))
    net=(--port "$port")
    [ "$k" -gt 1 ] && net+=(--join 127.0.0.1:3074)
    "$RUN/Game" --instance "$k" "${net[@]}" "${GAME_ARGS[@]}" &
    PIDS+=($!)
    echo "   instance $k: pid $!, UDP $port$([ "$k" -gt 1 ] && echo ", joins 127.0.0.1:3074"), logs: $RUN/logs/game$([ "$k" -gt 1 ] && echo "-$k").log"
done
wait
