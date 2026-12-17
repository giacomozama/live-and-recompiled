# configure.sh - the build folders for tools/build.sh, configured by tools/configure.cmake the way package.cmake does.
# Sourced. The programs go to the bin/ beside each ($LIN_BIN, $BUILD_BIN).
#
#   $LIN    out/build/zig-glibc/obj    native Linux, with the pinned Zig: xbe_recomp (the codegen tool of the other builds),
#                                 the native Game and setup-linux
#   $BUILD  out/build/zig-windows/obj  Windows, with the pinned Zig: Game.exe and the player kit's Windows half
#
# env overrides: XBE_TOOLCHAIN_ROOT (the toolchain, default toolchain/), JOBS

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LIN="$ROOT/out/build/zig-glibc/obj"
BUILD="$ROOT/out/build/zig-windows/obj"
LIN_BIN="$ROOT/out/build/zig-glibc/bin"
BUILD_BIN="$ROOT/out/build/zig-windows/bin"
JOBS="${JOBS:-$(nproc)}"

configure_linux() { cmake -DWHAT=zig-glibc -P "$ROOT/tools/configure.cmake"; }
configure_windows() { cmake -DWHAT=zig-windows -P "$ROOT/tools/configure.cmake"; }
