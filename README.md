<h1 align="center">Live & Recompiled</h1>

<p align="center">
  <img src=".github/logo.svg" alt="Live &amp; Recompiled" width="400">
</p>

An unofficial *Conker: Live & Reloaded* native recompilation and enhancement project for Windows, Linux, [macOS](#macos), [Android](#android) and [Meta Quest](#meta-quest) headsets.

This project is **NOT** affiliated with or endorsed by Rare or Microsoft. *Conker* and *Conker: Live & Reloaded* are
trademarks of their respective owners.

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own copy of
> the game. The game [can currently be purchased from the XBOX Store](https://www.xbox.com/games/store/conker-live-and-reloaded/bvfb8cbs75r6). The XBOX Store version is fully compatible with this project.

> [!WARNING]
> **AI disclaimer**  
> ALL first-party code here is LLM-generated and was NOT reviewed line-by-line.

## Features

- **High frame rates** - 60, 120, 180 or 240 FPS instead of the original 30, through frame interpolation or AMD FSR 3, NVIDIA DLSS or MetalFX frame generation.
- **Any aspect ratio** - Play the game at any aspect ratio, with an adjustable field of view.
- **Better graphics** - Vulkan rendering at any resolution (with additional support for OpenGL/ES and Metal for maximum compatibility), anti-aliasing, upscaling with AMD FSR 1.0 or 3.1, NVIDIA DLSS, MetalFX (macOS) or SGSR (Android), per-pixel lighting, ambient occlusion, smooth baked and character shadows, detailed eyes, dynamic water, smooth depth of field, motion blur, HDR output, and toggles for fog, depth of field, vignette and more.
- **Stereoscopic 3D** - The game drawn from two cameras, one for each eye, for side-by-side and over-under displays and headsets (half or full size) and for glasses-free LeiaSR displays such as Acer SpatialLabs and Samsung Odyssey 3D, with their own runtime installed (on Linux, Leia's leiasr-runtime package). Vulkan renderer; on a monitor without FSR 3 and DLSS frame generation (they upscale, at 60 FPS or less). Set under Graphics, Stereoscopic 3D, on the first launch, or in Setup.
- **Redone fur** - Optional strand-based fur with hair lighting, tuned per character.
- **Conker's colors** - Recolor his hoodie, shorts, shoes, fur and eyes.
- **Redrawn HUD and text** - Vector-drawn sights, menu and multiplayer HUD art, redrawn speech bubbles or subtitles, and high-quality fonts.
- **Controls** - Full gamepad and keyboard + mouse support, with key prompts in place of button icons, and touch controls on Android.
- **Multiplayer** - Full multiplayer support, with local split-screen, LAN autodiscovery and direct IP over the internet. It adds text chat, a Friendly Fire match option, accessibility options, a controller aim assist toggle, netcode fixes, a visible medgun beam, high quality character models, colorblind-friendly team colors, health bars, player outlines, rank emblems and name toggles, a nearby grenade indicator and a combo timing ring for the Sneeker.
- **Save states** - Five slots, saved with F5 and loaded with F6. A state only loads in the build that saved it.
- **Photo mode** - Press P to freeze the game and fly the camera around (single player and local one-view matches). F10 hides
  the HUD during play, and F12 takes a screenshot.
- **Achievements** - Local achievements, kept with your saves.
- **Mods** - Convenient, plug-and-play modding layer to easily install mods, such as the [Decensor Patch/Mod](https://github.com/nastys/conker-live-and-reloaded-decensor) by nastys.
- **Texture packs** - Replace the game's textures with your own pictures. See [TEXTURE_PACKS.md](TEXTURE_PACKS.md).
- **Quality of life** - Bypass loading screens and skip any cutscene without having seen it once first. Optional English speech bubbles in the throne monologues, and an easier baseball bat combo.
- **Improvements to the original game** - Bugfixes, animation improvements, improved rope physics, real hoodie cord and zipper physics.
- **Steam Deck** - Runs the Linux release, and Setup can add the game to your Steam library.
- **Settings menu** - A comprehensive settings menu worthy of a PC game, translated into the game's languages.

The settings are in the Esc menu and in `settings.toml`.

Settings and saves live in `%APPDATA%\LiveAndRecompiled` on Windows and in `~/.config/LiveAndRecompiled` and
`~/.local/share/LiveAndRecompiled` on Linux; logs and caches in `%LOCALAPPDATA%\LiveAndRecompiled`, or
`~/.local/state` and `~/.cache` on Linux. On macOS, settings and saves are in
`~/Library/Application Support/LiveAndRecompiled`, logs in `~/Library/Logs` and caches in `~/Library/Caches`. Put an empty `portable.txt` beside the game's executable to keep them all
in its folder instead.

## Status

The recomp is fully implemented, both single and multiplayer.

That does not mean there won't be bugs or that no more features can be added. Bug reports and feature requests are very much appreciated.

See [KNOWN_ISSUES.md](KNOWN_ISSUES.md) for the known issues.

## Installation

Releases contain neither the game's code nor its assets. Setup builds the game on your computer from your own copy,
which takes a few minutes. Nothing of the game is uploaded.

**Supported versions** (modified copies, such as patched disc images, are not accepted):
- The USA disc release (`default.xbe` SHA-1 = `2232a1b3874d67b4bb4cf53a940420d2dab59535`)
- The European disc release (`default.xbe` SHA-1 = `68a37f0d03d73dabc86a848df5ec1820dd551254`)
- The digital XBOX Backwards Compatibility release from the XBOX Store (the same `default.xbe` as the European disc)

**Your copy** can be any one of:
- a disc image (`.iso`)
- the folder with the extracted files (`default.xbe` with the game's folders beside it)
- the XBOX Store release's `DefaultPackage`, with its `DefaultPackage.data` folder beside it (needs about 5 GB free)

The XBOX Store installs to `C:\XboxGames\Conker- Live and Reloaded\Content\Game` by default. Run the original game
once before using those files, or they might not decode correctly.

On non-Windows systems, you'll have to copy that folder from a Windows installation, or use [~~Xodus~~](https://github.com/xodus-gaming/xodus)
(the Windows Store package has changed to the MSIXVC2 format, which Xodus doesn't support at the moment. You can try third-party forks like
[nexus-backend](https://github.com/domsvoboda/nexus-backend) in the meanwhile).

| System | Download | Run |
|---|---|---|
| [Windows](#windows) | `LiveAndRecompiled-<version>-windows-x86_64.zip` | `setup-windows.exe` |
| [Linux and Steam Deck](#linux-and-steam-deck) | `LiveAndRecompiled-<version>-linux-x86_64.tar.gz` | `./setup-linux` |
| [macOS](#macos) (Apple Silicon, 13+) | `LiveAndRecompiled-<version>-macos-arm64.zip` | `Live & Recompiled Setup.app` |
| [Android](#android) | the download for your computer | its Setup, with **Android** chosen |

### Setup

On Windows, Linux and macOS, unpack the download and run Setup. It builds for that computer, or for [Android](#android).
For the computer, it asks for:
- **The game:** your copy, in any of the forms above.
- **Working folder:** in your system's temporary folder by default. The compiler inside Setup is unpacked here and
  the game is built in it; both are removed afterwards.
- **Game folder:** `game` by default. The finished game goes here, its files in `assets`.

By default the game folder is beside Setup on Windows, and in `~/Games/LiveAndRecompiled` on Linux and macOS.

Press Start, then run the game from the game folder. Run Setup again after updating to a new release.

Setup also runs in a terminal, when there is no display or when given options: `--cli --source <your copy>`, with
`--work`, `--game-dir` and `--shortcut` optional (`--help` lists them all).

### Windows

Run `setup-windows.exe`, then `Game.exe` in the game folder. **Add a desktop icon** makes a shortcut.

### Linux and Steam Deck

Run `./setup-linux` (from Desktop mode on Steam Deck), then `./Game` in the game folder. **Add the game to the applications menu** makes a `.desktop`
entry; on a Steam Deck the option is **Add the game to Steam** (restart Steam to see it).

- "Permission denied" means your archive tool dropped the executable bit: `chmod +x setup-linux`.
- "no wayland window" or "no x11 window" means a library is missing and Setup carries on in the terminal. For the
  window, install on Debian or Ubuntu `libwayland-client0 libwayland-cursor0 libxkbcommon0 libcairo2 libpango-1.0-0
  libpangocairo-1.0-0` (Wayland) or `libx11-6 libxft2` (X11); on Arch `wayland libxkbcommon cairo pango` or
  `libx11 libxft`.

### macOS

1. Open **Live & Recompiled Setup.app**. It isn't signed by an Apple developer, so the first time Control-click it and
   choose Open, or press **Open Anyway** under System Settings > Privacy & Security.
2. Run `Game` in the game folder. **Add the game to Applications** puts it in Launchpad and Spotlight.

### Android

You need a 64-bit ARM device with Android 9 or newer, about 6 GB free, and a GPU driver with one of these:

- **Vulkan 1.1** or newer. Some features may be gated
behind more recent Vulkan extensions.
- **OpenGL ES 3.2**

A controller is recommended; without one, controls are drawn on the screen. The app is built on your computer and the
game's files are copied to the device separately.

1. **Build the app** with [Setup](#setup) on your computer: choose **Android** at the top, pick your copy and press
   Build APK. It writes `LiveAndRecompiled.apk` in the output folder: `android` beside Setup on Windows, or
   `~/Games/LiveAndRecompiled/android` on Linux and macOS. In a terminal: `--cli --android --source <your copy>`.
2. **Install it:** copy the APK to the device and install it, or `adb install LiveAndRecompiled.apk`.
  [Android developer verification](https://support.google.com/android/answer/17065026) may cause your phone to refuse to install the APK.
  If you haven't already done so, you can turn on the [Allow apps from unverified developers](https://support.google.com/android/answer/17588095) setting,
  which allows you to get around the restriction. Installing via `adb` doesn't require this step.
3. **Copy your copy of the game** to the device.
4. **Open the app** and pick the disc image or folder you just copied. You can delete the copy after the game is done unpacking it.

Setup signs with a default key that is the same everywhere, so a new build installs over the old one, whichever
computer made it. That key is public, so only install APKs you built yourself. To use your own key, tick **Don't sign
the APK** (`--unsigned`) and sign `LiveAndRecompiled-unsigned.apk` with the Android SDK's `apksigner`. The same goes
for the Meta Quest app (`LiveAndRecompiled-quest-unsigned.apk`).

The back button opens the menu. Logs are in `Android/data/io.github.giacomozama.liveandrecompiled/files/logs`. To use another copy
of the game, clear the app's storage in Android's settings, which deletes the saves too.

### Meta Quest

The game runs on Quest 2, Quest Pro, Quest 3 and Quest 3S headsets as a VR app: it is shown on a virtual screen in front
of you (theater mode) and played with the controllers. The headsets' Vulkan 1.1 driver is enough. The left menu button
opens the settings menu on a panel you point at with a controller.

1. **Build the app and the game file** with [Setup](#setup) on your computer: choose **Meta Quest** at the top, pick
   your copy and press Build APK. It writes `LiveAndRecompiled-quest.apk` and the game file
   `main.1.io.github.giacomozama.liveandrecompiled.obb` (the game as a disc image, about 5 GB) in the output folder.
   Tick **Don't generate the .obb game file** to make the APK only. In a terminal:
   `--cli --quest --source <your copy>`, with `--no-obb` to skip the game file.
2. **Turn on developer mode** for the headset in the Meta Horizon phone app.
3. **Install the headset's APK** with [SideQuest](https://sidequestvr.com) or `adb install`.
4. **Send the game file** to `/sdcard/Android/obb/io.github.giacomozama.liveandrecompiled/` with SideQuest or
   `adb push`. The game reads it from there, so nothing is unpacked and no second copy is made.
5. **Open the app** from Unknown Sources in the headset's library.

If the game's files are missing, the app lists where it looks. The extracted files (`default.xbe` with its folders) also
work, in the folder it shows.

## Contributing

When reporting bugs, provide as much information as you can: a detailed description, your recomp settings and version, screenshots, your OS and hardware.

New feature suggestions and/or PRs are also welcome.

## Building from source

On Linux, with your game in `assets/`, `tools/run.sh` compiles the port and runs it (`--proton` for the Windows build
under Proton). See [BUILDING.md](BUILDING.md) for what it needs and for the other platforms.

## Credits

- [Xbox XBE Recomp](https://github.com/TGP482/XboxXBERecomp), the recompiler and runtime this was originally built on.
- [xemu](https://github.com/xemu-project/xemu) and [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) as references for the Xbox's hardware and API behavior.
- [SMAA](http://www.iryoku.com/smaa/) by Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro and Diego Gutierrez (MIT).
- [toml++](https://github.com/marzer/tomlplusplus) for the configs.
- [Dear ImGui](https://github.com/ocornut/imgui) for the settings overlay.
- [FLTK](https://www.fltk.org) for the Setup UI.
- [libmspack](https://github.com/kyz/libmspack) by Stuart Caie, for the Linux Setup's font installation (LGPL 2.1).
- [micro-ecc](https://github.com/kmackay/micro-ecc) for signing the Android app.
- [SDL](https://github.com/libsdl-org/SDL) for the window, input and controllers.
- [Zig](https://ziglang.org) (`zig c++`: Clang, LLD, mingw-w64 and glibc stubs, libc++), the compiler Setup builds the game with, on both systems.
- [The ConkerXbox60FPSWidescreen patch](https://www.moddb.com/downloads/conkerxbox60fpswidescreen) for important information about game code.
- [Rare Limited](https://www.rare.co.uk/) for creating the original game.

## License

This project is licensed under the GNU General Public License, version 3 only (see [LICENSE](LICENSE)). The parts that
come from Xbox XBE Recomp keep its MIT license, and the libraries it uses keep theirs (both in
[THIRD_PARTY.txt](THIRD_PARTY.txt)). The game itself is not part of it.

### Additional permission under GNU GPL version 3 section 7

If you modify this Program, or any covered work, by linking or combining it with the NVIDIA DLSS SDK (or a modified
version of that library), containing parts covered by the terms of the NVIDIA RTX SDKs License, the licensors of this
Program grant you additional permission to convey the resulting work.

The DLSS support uses this: the DLSS module (`src/dlss`, built as `xbe_dlss.dll` and `libxbe_dlss.so`) links NVIDIA's
NGX library, and NVIDIA's DLSS library ships beside the game. Both of NVIDIA's are under NVIDIA's own terms
(shown by Setup's Licenses button), not this project's.
