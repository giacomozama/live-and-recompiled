# Building Live & Recompiled from source

How to build the port from a checkout and how to package a release. For playing, see the
[README](README.md).

## Where things are

| Path | What it is |
|---|---|
| `src/runtime/` | The Xbox kernel, the XDK libraries (`xdk/`, with the XDK 1.0.5849 tables in `xdk/5849/`), the Vulkan renderer, audio and the host app |
| `src/conker/` | The game: `game.toml` (the recompiler's config), `common/` and `game/` (hooks, patches, input, the Esc menu) |
| `src/recomp/`, `src/symbols/` | `xbe_recomp`, the x86 to C++ recompiler, and `xbe_symbols`, which writes a new title's config |
| `src/setup/` | Setup, the player's build: unpacks the game, recompiles it and links it, or makes the signed Android APK |
| `src/android/` | The Android app (Gradle, Kotlin): SDL's activity for the game and the first screen that unpacks the game on the device |
| `src/harness/` | A headless Linux build for testing, with no window or GPU |
| `cmake/` | `XbeRecomp.cmake` (the build of all of the above) and the Zig toolchain files |
| `tools/` | `build.sh` and `build.bat`, `package.sh` and `package.bat`, the toolchain pin and the Python helpers (`re/` for reverse engineering, `debug/` for debugging, `extract/` for reading the game's files, `graphics/` for making the port's art) |
| `assets/`, `generated/`, `out/`, `toolchain/` | Not in git: the game, the recompiled code, the build folders and the downloaded Zig |

## Building the port

### What you need

- **Your copy of the game**, a supported release (USA or European disc, or the digital release, see the [README](README.md#installation)), as a disc image (`.iso`), extracted files
  (`default.xbe` with `dvddata/` and `media/` beside it), or the digital release's package (`DefaultPackage` and its
  `DefaultPackage.data` folder), which Setup's unpacker (`setup-linux --unpack`) unpacks (a Microsoft Store install keeps it in
  `C:\XboxGames\Conker- Live and Reloaded\Content\Game`; see the README's Installation).
- **Linux:** `cmake` (3.25 or newer), `ninja` and `git`. Add `extract-xiso`
  to build from a disc image, and Wine or Proton to run `Game.exe`. The native port (`--linux`) also needs the X11 and
  Wayland development headers SDL builds against (SDL loads the libraries themselves at run time), and a Vulkan 1.3
  driver to run. `ndisasm` is only for `tools/re/xbe_disasm.py`.
- **Python 3** with `numpy` and `Pillow`, and `resvg` on the PATH: the build rasterizes the redrawn HUD art from its
  SVGs (`tools/graphics/hud_art.py`, into the build folder; only the SVGs are in the repository). A release has them built in.
- **Windows:** CMake (3.25 or newer), Ninja and Git. `tools\build.bat` offers to install whichever is missing with
  `winget`. No Visual Studio: the compiler is the pinned Zig, as on Linux and in releases.
- **macOS:** Xcode's command line tools and [Homebrew](https://brew.sh), see [On macOS](#on-macos).

### On Linux

```bash
tools/build.sh --linux --iso path/to/disc.iso    # first build, from a disc image: extracts it into assets/
tools/build.sh --linux --store path/to/package   # or from the digital release's DefaultPackage (or its folder): unpacks into assets/
tools/build.sh --linux --game path/to/files      # or from files you already extracted: copies them into assets/
tools/build.sh --linux                           # after a change: incremental
out/build/zig-glibc/bin/Game
```

To compile and run in one step, use `tools/run.sh`, from the repository root, once the game is in `assets/`:

```bash
tools/run.sh              # incremental build of the native port, then launch it
tools/run.sh --proton     # the same for the Windows port, under GE-Proton (needs umu-launcher)
```

It runs the game from `run/linrun/` (`run/winrun/` with `--proton`), where its settings, saves and logs stay.
`tools/run.sh --help` lists the other options.

The Windows port can be built on Linux too, and run under Wine or Proton:

```bash
tools/build.sh --windows
umu-run out/build/zig-windows/bin/Game.exe
```

`--iso`, `--store` and `--game` put the game in `assets/`. You only need them once; to switch to another copy, empty
`assets/` and run one again, and the build notices the switch and recompiles. The first run downloads the pinned Zig into `toolchain/` and checks
its SHA-256, then recompiles the whole XBE and compiles the result, so it takes a while. Later builds redo only what
changed.

The game reads `assets/` from its own folder; the build puts a link to the checkout's there. It keeps `settings.toml`,
its logs, shader records and saves beside itself, and so does the native `Game`. The native port is the same game in an
SDL3 window, drawn with Vulkan and played through SDL3's audio; it has everything `Game.exe` has but the window kept up
across a relaunch. Every build, the native one and the harness included, uses the pinned Zig against glibc 2.31 with
Zig's libc++, as a release's native `Game` does (see [Building a release](#building-a-release)), so what is measured in
one holds for what players run. `tools/build.sh --harness` also builds `out/harness/conker`, a headless Linux build with
no window or GPU, for testing.

### On Windows

```bat
tools\build.bat --windows --iso path\to\disc.iso    :: first build, from a disc image (needs extract-xiso)
tools\build.bat --windows --store path\to\package   :: or from the digital release's DefaultPackage (or its folder)
tools\build.bat --windows --game path\to\files      :: or from files you already extracted
tools\build.bat --windows                           :: after a change: incremental
out\build\zig-windows\bin\Game.exe
```

It checks for CMake, Ninja and Git, downloads Zig into `toolchain\` on the first run, recompiles the XBE and builds the
port. `--iso`, `--store` and `--game` put the game in `assets\`, as on Linux. `--android` builds the Android app (see
[Android](#android)), `--all` both.

It's the same build as on Linux and in releases, with the same compiler and flags. `tools\build.bat --windows --pdb` also writes
`Game.pdb`, for debugging in Visual Studio or WinDbg; it makes builds slower, and
`cmake -DXBE_PDB=OFF out\build\zig-windows\obj` turns it off again. (`tools/build.sh --windows --pdb` does the same on Linux.)
The debug features (the `XBE_*` environment variables, the F3 to F8 keys and the settings menu's Debug tab) are in
every build of `tools/build.sh`, `tools\build.bat` and `tools/run.sh`, which take
`--no-debug-features`. A release's Setup has an "Include debug features" box (`--debug-features`).
IDEs that read `CMakePresets.json` get the same build as the `zig-windows` preset, once `tools\build.bat` has fetched
the compiler.

### On macOS

A Mac (Apple Silicon or Intel) builds the macOS port from a checkout. Install the tools first:

```bash
xcode-select --install
brew install cmake ninja resvg python
python3 -m pip install numpy Pillow
brew install molten-vk    # optional: the Vulkan renderer
```

The build needs a clang with `#embed`: Apple's from Xcode 26 on, or else Homebrew's (`brew install llvm`), which is
used when it's there.

```bash
tools/build.sh --macos --iso path/to/disc.iso    # first build; --store and --game work as on Linux
tools/build.sh --macos                           # after a change: incremental
open "out/build/macos/Live & Recompiled.app"
tools/build.sh --macos --check                   # without the game: compiles the tools, the runtime and the hooks
```

It makes `out/build/macos/Game` and `Live & Recompiled.app` beside it, which finds `assets/` through a link, so run it
where it is. With `molten-vk` installed, its library is copied into the app and Vulkan can be picked under Graphics,
Display. A Mac builds with Apple's or Homebrew's clang, not the pinned Zig that releases use. It can't build the other
platforms or package releases.

Linux can also cross-compile the macOS port for Apple Silicon, with the pinned Zig: set `SDKROOT` to a macOS SDK and
run `tools/build.sh --macos`. The app is in `out/build/zig-macos/bin/`; copy it to the Mac and put `assets/` beside it.

### Android

The Android port is the same game as a shared library, `libmain.so`, for 64-bit ARM, built with the pinned Zig against
the Android NDK's sysroot (only its headers and link stubs, never its compiler: `cmake/zig-android.cmake`). The app
around it is `src/android/`, a Gradle project in Kotlin whose game activity is SDL's.

You need the [Android NDK](https://developer.android.com/ndk) (found at `$ANDROID_NDK_HOME`, or the newest in
`$ANDROID_HOME/ndk` or `~/Android/Sdk/ndk`), the Android SDK with platform 37 (`$ANDROID_HOME`, default
`~/Android/Sdk`) and a JDK 21 or newer for Gradle (`$JAVA_HOME`).

```bash
The game has to be in `assets/`, as for the other builds (`--iso`, `--store` and `--game` work here too). On Linux:

```bash
tools/build.sh --android     # out/build/zig-android/bin/libmain.so, and the app with it in, signed with Gradle's debug key
adb install -r out/build/zig-android/bin/app-phone-debug.apk
```

`--quest` builds the headset's app instead (Meta Quest: it opens as a VR app, VR theater mode through OpenXR, with
Khronos's loader in it), `app-quest-debug.apk`; Setup makes one or the other, `LiveAndRecompiled.apk` for
**Android** and `LiveAndRecompiled-quest.apk` for **Meta Quest** (`--quest`).

On Windows the Android SDK defaults to `%LOCALAPPDATA%\Android\Sdk` and the JDK to Android Studio's own:

```bat
tools\build.bat --android
adb install -r out\build\zig-android\bin\app-phone-debug.apk
```

Android can't be built on a Mac from a checkout; players there use the released Setup.

The renderer needs Vulkan 1.1 and a swap chain; what else the device has it uses, and does without otherwise. Timeline semaphores are optional: without them, or with `XBE_NO_TIMELINE_SEMAPHORES=1`, each submission has a fence, kept in order, and a value is done when its fence and every one before it is (the VR presenter's thread waits for its picture on the host). Extended dynamic state is optional: without it, or with `XBE_NO_EXTENDED_DYNAMIC_STATE=1`, culling, winding, the depth and stencil tests, the topology and the vertex strides are in the pipelines (a few percent more of them; strips are not joined into runs; no pipelines are made ahead from the records). Dynamic rendering is optional too (and with it render pass 2 and depth stencil resolve): without it, or with `XBE_NO_DYNAMIC_RENDERING=1`, the passes are render passes, and the samples' depth is resolved by draws (`XBE_DS_RESOLVE=0` does the latter alone). Without host query reset the queries are reset by commands (`gpu/vulkan_polyfill.h`; `XBE_NO_QUERY_RESET=1` does that on any device). Push descriptors are used when the device has them; without them (or with `XBE_NO_PUSH=1`) each draw's descriptors are a set made as it is drawn, and FSR 3, its frame generation and the lightmap smoother are off. Phones' GPUs without geometry shaders draw no point lists, and
without BC textures the DXT ones are decoded when they are uploaded. The app keeps the game's files in its own storage
(`files/assets`); its first screen unpacks them there from what the player picks (`SetupActivity.kt`, and
`src/runtime/app/android.cpp` for the disc image and the package). `adb logcat` shows SDL's messages; the game's log is
in `Android/data/io.github.giacomozama.liveandrecompiled/files/logs`.

## Building a release

A release is `setup-windows.exe` and `setup-linux`, each with its own kit inside (appended to the executable, unpacked into
its working folder, `work/` beside it, on the first run): the recompiler, the prebuilt runtime and hooks for that OS, the config, the headers
the generated code includes, and the pinned compiler's address and SHA-256. It contains none of the game.

### On Linux

Put a supported release in `assets/` (any `tools/build.sh` above does that), then:

```bash
tools/package.sh --all                   # writes out/release/<version>/LiveAndRecompiled-<version>-windows-x86_64.zip, -linux-x86_64.tar.gz and -macos-arm64.zip
```

It downloads the pinned Zig if it's missing (the pin is in `tools/downloads.cmake`). Zig builds both halves of the kit: the Windows one (`out/build/zig-windows`: Setup,
`xbe_recomp` and the runtime for `x86_64-windows-gnu`, with Zig's own mingw-w64 and static libc++), and the Linux one
(`out/build/zig-glibc`): `setup-linux` and the native port's runtime against glibc 2.31 and Zig's static libc++.
Setup's window is FLTK built twice, for Wayland alone (Cairo and Pango) and for X11 alone (Xft), into two modules
`setup-linux` carries and loads at run time, so Setup itself links only glibc. Those and the native SDL need Linux's
X11, Xft, Wayland, xkbcommon, Cairo, Pango, ALSA, PulseAudio and PipeWire headers (SDL loads its libraries at run time). A player's Zig links the game code with the same
libc++ into a `Game` that needs only glibc, or a `Game.exe` that needs only system DLLs. Then it tests the release as
a Linux player would: the packaged `setup-linux` builds the native `Game` from the game in
`assets/`, and the test fails unless it comes out. `--no-test` skips the test. Only the platforms named are packaged: `--windows`, `--linux`, `--macos`, or `--all`. Each gets
a Setup that builds [for Android](#the-android-half) too unless `--no-android` is given. The Zig archive for each host goes inside its
Setup (downloaded once into `toolchain/archives/`), so players download nothing.

The macOS halves (`Live & Recompiled Setup.app`) are packaged on Linux alone, with a macOS SDK
in `SDKROOT`; without one, `--macos` and `--all` stop before anything is built.

The kit accepts the XBE it was packaged from and those of the supported releases (`XBE_ALSO_SHA1` in `CMakeLists.txt`),
so package from a supported release.

### On Windows

You need the same CMake, Ninja and Git as for building (running `tools\build.bat` once sets them up). Packaging
builds with the pinned Zig, which it downloads into `toolchain\`. Put a supported release in
`assets\`, then:

```bat
tools\package.bat --windows
```

It writes `out\release\<version>\LiveAndRecompiled-<version>-windows-x86_64.zip` and takes the same `--no-test` and
`-j N` options. Here the test runs the packaged `setup-windows.exe`.

`setup-linux` and the kit's Linux half need Linux's headers: a release packaged on Windows has `setup-windows.exe`
alone, which builds `Game.exe`.

Both scripts run `tools/package.cmake`, which can also be run directly: `cmake -P tools/package.cmake`, with
`-DPLATFORMS=...`, `-DANDROID=OFF`, `-DTEST=OFF` or `-DJOBS=N` before `-P`.

### The Android half

It needs what [Android](#android) above does. Packaging builds the Android kit (`out/build/zig-android`: the prebuilt
runtime with and without the debug features, SDL and glslang for Android, the headers and a trimmed copy of the NDK's
sysroot) and the base APK with Gradle (the app without `libmain.so`), and puts both inside each Setup. The test then
runs the packaged Setup with `--android` on the game in `assets/`, and `apksigner verify` (when the SDK has it) checks
the APK's signature. See [docs/distribution.md](docs/distribution.md#android).

## The digital release's package

The digital, backwards compatible release is a small `DefaultPackage` file and a `DefaultPackage.data` folder of
`Data0000`, `Data0001`, ... It's an Xbox 360 Games-on-Demand package: the disc's file system cut into 4 KiB blocks
with a table of hashes after every 204 of them. Nothing in it is encrypted, so Setup only needs to
leave the hash tables out and find where the files start. `src/setup/store.cpp` has the layout. It writes the same 881
files as extracting the disc does, and Setup still compares the XBE's SHA-1: the USA disc's, or the European disc's,
which the Microsoft Store has too, with the same code and data and only a different header (`XBE_ALSO_SHA1` in
`CMakeLists.txt`).

```bash
setup-linux                              # the window: the game (package, image or files), working and game folder
setup-linux --cli --source DefaultPackage --work DIR --game-dir DIR   # the same on the console
setup-linux --unpack DefaultPackage outdir # only the unpacking
tools/build.sh --windows --store DefaultPackage    # builds setup-linux first, unpacks into assets/, builds the port
```

It is read only on the package, never touches keys or signatures, and takes about 5 GB of space and a few seconds.
