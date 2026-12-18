#!/usr/bin/env bash
# package.sh - build, test and zip the player releases (tools/package.cmake, which says what it does).
#
# Only the platforms named are packaged, each with its Setup and its APK builder (Android), which needs the Android NDK and
# SDK (ANDROID_NDK_HOME, ANDROID_HOME) and a JDK 21 or newer (JAVA_HOME):
#
#   tools/package.sh --windows        setup-windows.exe and apk-builder-windows.exe
#   tools/package.sh --linux          setup-linux and apk-builder-linux
#   tools/package.sh --macos          the Mac's two apps: needs the macOS SDK in SDKROOT
#   tools/package.sh --all            all of them (without SDKROOT, macOS is left out)
#
# With them:
#   tools/package.sh --no-apk-builder the Setups alone
#   tools/package.sh --no-test        skip the tests (they need the game in assets/, and run for Linux's programs alone)
#   tools/package.sh --test-download  test the APK builder with the compiler it downloads, not toolchain/'s
#   tools/package.sh -j N             parallel jobs (default: every core)
#
# Output: out/release/LiveAndRecompiled/ and LiveAndRecompiled-<version>-<platform>-*, and for the APK builders
# out/release/LiveAndRecompiled-android/ and LiveAndRecompiled-<version>-android-builder-*
# env overrides: XBE_TOOLCHAIN_ROOT (the toolchain, default toolchain/)
set -euo pipefail

ARGS=()
WINDOWS=0 LINUX=0 MAC=0 ALL=0 APK=1
while [ $# -gt 0 ]; do
    case "$1" in
        --windows) WINDOWS=1 ;;
        --linux) LINUX=1 ;;
        --macos) MAC=1 ;;
        --all) ALL=1 ;;
        --no-apk-builder) APK=0 ;;
        --no-test) ARGS+=(-DTEST=OFF) ;;
        --test-download) ARGS+=(-DTEST_DOWNLOAD=ON) ;;
        -j) ARGS+=("-DJOBS=${2:?-j needs a number}"); shift ;;
        -h|--help) sed -n '2,/^set -/{/^set -/!p;}' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

if [ "$ALL" = 1 ]; then
    WINDOWS=1 LINUX=1
    if [ -n "${SDKROOT:-}" ]; then MAC=1; else echo "no macOS SDK (SDKROOT): --all leaves macOS out" >&2; fi
fi
if [ "$WINDOWS$LINUX$MAC" = 000 ]; then
    echo "nothing to package: pass --windows, --linux, --macos or --all (-h for help)" >&2
    exit 2
fi
if [ "$MAC" = 1 ] && [ -z "${SDKROOT:-}" ]; then
    echo "--macos needs a macOS SDK: set SDKROOT to the .sdk folder (cmake/zig-macos.cmake)" >&2
    exit 2
fi
platforms=()
[ "$WINDOWS" = 0 ] || platforms+=(windows)
[ "$LINUX" = 0 ] || platforms+=(linux)
[ "$MAC" = 0 ] || platforms+=(macos)
ARGS+=("-DPLATFORMS=$(IFS=';'; echo "${platforms[*]}")")
[ "$APK" = 1 ] || ARGS+=(-DAPK_BUILDER=OFF)

exec cmake "${ARGS[@]}" -P "$(dirname "${BASH_SOURCE[0]}")/package.cmake"
