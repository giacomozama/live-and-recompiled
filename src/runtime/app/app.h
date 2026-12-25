#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace input {
struct Pad;
}

// the host side: window, settings
namespace app {

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
// the title's distance fog: as the title draws it, every surface unfogged, or the haze gone and the fogged draws
// tinted by the fog color's hue as far as the fog would reach (gpu::PixelKey::fog_tint)
enum class Fog : uint32_t { Enabled, Disabled, TintOnly };

// adaptive frame interpolation (Settings::adaptive_interp): false, never run and not in the settings menu
inline constexpr bool kAdaptiveInterp = false;

// a folder in ModsDir and whether it is in use
struct ModEntry {
    std::string name;
    bool enabled = true;
    bool operator==(const ModEntry&) const = default;
};

// their defaults are the game's (GameInfo::settings): nothing reads them before Load
struct Settings {
    DisplayMode display_mode{};
    // the display the game is shown on, by the name app::Monitors gives it; "" the one the window is on
    std::string monitor{};
    uint32_t width{}, height{};      // 0 is the desktop mode
    uint32_t render_percent{};       // of the size the frame is shown at (RenderScale)
    // a temporal upscaler over the frame's pictures, which then sets the render size itself: "off", "dlss" (an NVIDIA
    // RTX GPU, with the DLSS module beside the game) or "fsr3" (AMD FSR 3.1, any GPU the Vulkan renderer runs it on);
    // its quality, XbeDlssQuality (gpu/dlss.h), FSR 3.1's modes in the same order with native AA for DLAA, then 5
    // Custom: the render size upscaler_percent % of the output's each way. MetalFX's temporal scaler (the Metal renderer's
    // "metalfx_temporal", and its frame generation) takes upscaler_percent alone, no quality
    std::string upscaler{};
    uint32_t upscaler_quality{};
    uint32_t upscaler_percent{};
    // the Metal renderer's Retina default (MetalBackend::RetinaDefault) has been applied, once: a size picked after it stays
    bool retina_default_done{};
    // the network DLSS runs: 0 the one recommended for the GPU (gpu::DlssCnn), 1 the transformer, 2 the CNN
    uint32_t dlss_network{};
    // RCAS (FSR 1's sharpening) over DLSS's or FSR 3.1's picture, in % (0 off); fsr_sharpness is FSR 1's own
    uint32_t dlss_sharpness{};
    // super fur's shells shaded once per 2x1 or 2x2 pixels as far as the frame rate needs it (VulkanBackend::AutoFurRate),
    // else once per pixel, with DLSS or without: under DLSS it rebuilds their strands from the jitter alike, at a
    // fraction of the cost in a close-up (gpu::ProgramShading::coarse). The name is from when it was DLSS's alone
    bool dlss_fur_auto{};
    uint32_t fps_cap{};              // 0 unlimited
    // pictures past the monitor's refresh rate with vsync, one a refresh (VulkanBackend::InStep): false, each frame's
    // own picture shown at the refresh nearest it, up to half a refresh off, one scene drawn a picture; true, every
    // picture at its own time, most of them drawn again (dearer)
    bool picture_timing_exact{};
    // frame interpolation (frame_generation past 1) drawing fewer pictures a frame while the ones between keep the game
    // from its rate (VulkanBackend::AutoInterp), back up as there's room again. Off and out of the menu for now
    // (kAdaptiveInterp), whatever the settings file says
    bool adaptive_interp{};
    bool vsync{};
    // the Vulkan swap chain's present mode with vsync, where the surface offers mailbox: mailbox (the newest picture at
    // each refresh, none queued behind it) or FIFO (every picture, in turn: pictures past the refresh rate hold the
    // game back)
    bool vsync_mailbox{};
    // HDR output (an HDR10 swap chain, where the display and compositor offer one): the SDR picture shown with its
    // white at hdr_paper_white nits, 0 the display's (HdrPaperWhite)
    bool hdr{};
    uint32_t hdr_paper_white{};
    // the 3D picture's highlights taken above paper white, under the 2D: how far down they start in % (0 off), and
    // the nits white reaches, 0 the display's peak (HdrPeak)
    uint32_t hdr_highlights{};
    uint32_t hdr_peak{};
    // the display gamma the picture is shown for, in hundredths: 220 as it was drawn, higher darker in the midtones
    uint32_t gamma{};
    // the black level in % of white, -20 to 20: raised above 0, shadows taken down to black below it; white kept
    int32_t brightness{};
    // the CRT filter (gpu/crt_glsl.h) over the finished picture, at the output's pixels: scanlines, the phosphor mask,
    // the glow around bright parts and the glass's curve, each in % (0 off)
    bool crt{};
    uint32_t crt_scanlines{};
    uint32_t crt_mask{};
    uint32_t crt_glow{};
    uint32_t crt_curvature{};
    // pictures shown per frame the title presents: 1 (off), or 2 to 4, the ones between made from the frames around
    // them; the title sets it (Conker from its frame rate), it isn't saved
    uint32_t frame_generation = 1;
    // what makes those pictures: "game" (the title's own frame drawn again between, gpu::interp), "fsr3" (AMD's FSR 3
    // frame generation over the frame's pictures and the motion pass) or "dlss" (NVIDIA's, through NGX)
    std::string frame_generator{};
    uint32_t aniso{};                // 0 as the game asks
    uint32_t msaa{};                 // samples per pixel of the frame-sized targets: 1 (off), 2, 4 or 8
    // effects over the 3D picture, before the title's 2D draws: SMAA, then film grain and chromatic aberration in %
    bool smaa{};
    uint32_t film_grain{};
    uint32_t chromatic_aberration{};
    // ambient occlusion from the depth buffer, first: its strength in % (0 off) and its reach in the title's units
    uint32_t ambient_occlusion{};
    uint32_t ambient_occlusion_radius{};
    // motion blur from the camera's turning and moving (the picture's depth through the camera's view now and a frame
    // before, gpu::ViewConstants::camera): the blur's length as a % of the camera's motion between two pictures, 0 off
    uint32_t motion_blur{};
    // the title's depth of field: off, its blur is never laid over the picture (gpu::SkipDepthOfField, every renderer)
    bool depth_of_field{};
    // the title's depth of field drawn as a lens blur at the picture's size, in place of its 128x128 copy of the frame
    // cross-faded in (the Vulkan renderer's SmoothDepthOfField)
    bool smooth_depth_of_field{};
    Fog fog{};
    // the levels' baked lightmaps made larger, their aliased light and shadow edges smoothed along themselves
    // (the Vulkan renderer's lightmap smoother, gpu::PrepareLightmap)
    bool smooth_lightmaps{};
    uint32_t lightmap_smoothing{};     // how far along an edge each texel averages, in lightmap texels (1 to 10)
    uint32_t lightmap_size{};          // the largest a smoothed lightmap gets across: 256 to 2048, powers of two
    // the characters' shadow silhouettes drawn larger than the render scale and read back down, so their edges are
    // anti-aliased (the Vulkan renderer's silhouettes_)
    bool smooth_character_shadows{};
    // the texture pack's pictures drawn in place of the title's textures (gpu/texture_pack.h); the folder is read at
    // launch, this switches between them and the game's own at once
    bool texture_pack{};
    // AMD FidelityFX Super Resolution 1.0 (EASU spatial upscaling + RCAS contrast-adaptive sharpening)
    bool fsr{};
    uint32_t fsr_sharpness{};
    uint32_t fur_sharpness{};    // the share of fsr_sharpness fur takes, in % (ProgramShading::unsharpened)
    uint32_t volume{};               // the game's sound in %, the mixer's output scaled by its square
    std::string audio_device{};       // an audio::Device id, "" the system default
    bool menu_sounds{};               // the settings menu's sounds (audio::Play)
    bool achievement_sound{};         // the sound as an achievement's toast appears
    bool mute_in_background{};        // silent while the game window lacks the focus (Background)
    // the speakers the console reports and the mixer plays on: stereo, or 5.1 surround; read at launch (audio::Channels)
    bool surround{};
    // the mixer's choices where no one agrees what the console sounds like; the defaults are what the console's own
    // code does (dsound.cpp, dsfx.cpp), read as the mix runs
    bool stereo_full_backs{};        // on two speakers the backs fold into their side at 0 dB, not the encoder's -3 dB
    bool stereo_sub{};               // on two speakers the sub folds into both sides at -3 dB, which the encoder drops
    uint32_t reverb{};               // the room reverb's level in % (the DSP's reverb is approximated, not run)
    bool crosstalk{};                // the GP's crosstalk cancellers on 3D sounds; off passes their inputs through
    bool doppler{};                  // 3D voices' Doppler pitch shift
    bool distance_filters{};         // 3D voices' I3DL2 direct and room low-pass filters
    uint32_t resampler{};            // how voices are read between their samples: 0 linear, 1 cubic, 2 sinc
    bool voice_headroom{};           // voices keep the library's headroom (-6 dB on most 2D ones) and SetHeadroom's
    bool soft_clip{};                // the mix bends towards full scale instead of clipping at it
    bool envelopes{};                // XACT's volume, pitch and cutoff envelopes, release envelopes and release tails
    bool lfo{};                      // XACT's LFOs (vibrato, tremolo, filter sweeps); their rate and depth are a guess
    bool voice_filters{};            // XACT's per-sound DLS2 low-pass filters
    bool shader_warmup{};            // make the shaders shaders.rec lists while the title boots
    std::string gpu{};                // the name of the graphics adapter to draw with, "" the best there is (read at launch)
    std::string renderer{};           // which gpu::Backend draws, read at launch (gpu/backend.cpp)
    // stereoscopic 3D (gpu/stereo.h, the Vulkan renderer's): how the two eyes' pictures are put on screen, a key of
    // gpu::stereo::kOutputs, "off" for one picture
    std::string stereo_output{};
    uint32_t stereo_depth{};         // how far apart the two cameras are, in % (0 flat)
    uint32_t stereo_convergence{};   // the distance at the screen's depth, in the title's units: nearer comes out of it
    bool stereo_auto_convergence{};  // brought nearer while something is closer to the camera than that (close-ups)
    bool stereo_dynamic_convergence{};  // worked out from the picture instead, shot by shot (stereo::AutoConvergence)
    // the red-cyan output (gpu/stereo.h Anaglyph): how the colours are made, a key of gpu::stereo::kAnaglyphModes
    std::string stereo_anaglyph_mode{};
    uint32_t stereo_anaglyph_red{};        // a gain on the red, green and blue the glasses get, in % (the filters' tint)
    uint32_t stereo_anaglyph_green{};
    uint32_t stereo_anaglyph_blue{};
    uint32_t stereo_anaglyph_crosstalk{};  // the share of one eye's light the other lens passes, in %, taken out of what that eye is shown
    bool stereo_swap_eyes{};         // the left eye's picture to the right eye, for a display that has them the other way
    // VR theater mode's screen (gpu/openxr.h): the picture's height in pixels (read when the headset starts), and where
    // it hangs, in cm and %: its distance, its width, how far it wraps round the viewer, how round its corners
    uint32_t vr_height{};
    uint32_t vr_distance{};
    uint32_t vr_screen_width{};
    uint32_t vr_curvature{};
    uint32_t vr_corner_radius{};
    int32_t vr_seat_x{}, vr_seat_y{}, vr_seat_z{}, vr_seat_base_y{};  // the seat in the room, cm: right and towards the screen, and the height's base (all set by lifting both hands); up (a slider, a bias on the base)
    bool vr_controller_aim{};  // aiming (a weapon out, a scope, a tank's turret) follows where the right controller points
    bool vr_left_handed{};  // the controllers' roles swap: the left one aims, shoots and has A / B, the right one walks
    bool vr_room{};  // a cosy room round the seat instead of the black void (vulkan.cpp's XrRoomGlsl)
    bool vr_room_door{true};  // the room has a door in its left wall (some find a closed room too close, some an unwatched way in)
    std::string aspect{};            // "W:H" ("4:3", "16:9", "21:9", ...), or "auto": the output's own shape
    std::string join_ip{};            // host[:port]: a system link host past the LAN (or on this PC) the search also asks
    uint32_t system_link_port{};       // the UDP port system link binds, read as the network starts
    // the console's language (XC_LANGUAGE), by its name in kLanguages; the title reads it once at boot
    std::string language{};
    // the language of the settings menu and its prompts (by name in kLanguages, as far as it has text for), live; apart
    // from the game's; a file without it gets the game's
    std::string ui_language{};
    // the mods in ModsDir, the first winning where two replace the same file; read at launch (MountMods)
    std::vector<ModEntry> mods{};
};

// the console's languages: the language setting's name for each and its XC_LANGUAGE number
struct Language {
    const char* key;
    const char* name;
    uint32_t code;
};
inline constexpr Language kLanguages[] = {
    {"english", "English", 1},   {"japanese", "Japanese", 2},     {"german", "German", 3},
    {"french", "French", 4},     {"spanish", "Spanish", 5},       {"italian", "Italian", 6},
    {"korean", "Korean", 7},     {"chinese", "Chinese", 8},       {"portuguese", "Portuguese", 9},
};
// the language setting's XC_LANGUAGE, English for a name it doesn't know
inline uint32_t LanguageCode(const std::string& key) {
    for (const Language& l : kLanguages)
        if (key == l.key) return l.code;
    return 1;
}

Settings& Get();
void Load();
void Save();
// there was no settings file to Load: the game's first launch here (the welcome screen shows, RunWelcome)
bool FirstRun();
// Save, when the settings differ from what the file had at Load or last Save; true when it wrote
bool SaveChanged();
std::string SettingsText();  // the settings as Save writes them
void LogSystem();  // the machine, at a run's start
void InstallCrashHandler();          // crash.cpp: unhandled exceptions, aborts and terminate write a report to the log
void ApplyDisplay();  // any thread
void OpenFolder(const std::filesystem::path& dir);  // in the system's file manager
// the HDR levels the display reports, in nits, 0 not known: the SDR white the compositor maps and the display's peak
// (on Wayland the surface's preferred image description, ReadDisplayHdr); any thread
void SetDisplayHdr(uint32_t paper_white, uint32_t peak);
uint32_t DisplayHdrPaperWhite();
uint32_t DisplayHdrPeak();
// the levels asked for again (the platform's; an HDR swap chain was made, the display may have just turned HDR on)
void ReadDisplayHdr();
// the settings' paper white and peak, or the display's where a setting is 0 (within the settings' ranges), else 200
// and 1000
uint32_t HdrPaperWhite();
uint32_t HdrPeak();
constexpr uint32_t kPaperWhiteMin = 80, kPaperWhiteMax = 500, kPeakMin = 300, kPeakMax = 4000;
// F11 and Alt+Enter: windowed, or back to the fullscreen or borderless it was in last; any thread
void ToggleWindowed();
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
Mode Output();
// host pixels per console pixel across and down: the guest frame drawn at the size the window shows it (the output
// letterboxed to FrameAspect) times render_percent, so a 4:3 frame shown 16:9 draws with more pixels across than down
struct Scale {
    float x, y;
};
Scale RenderScale(uint32_t guest_width, uint32_t guest_height);
// borderless with a resolution set: the window covers the desktop, and the picture is made at the resolution's size,
// this share of the window's picture each way, then stretched to it (as a fullscreen mode change has the display do).
// 1 otherwise (fullscreen's window is the mode's size, windowed's its own)
float ResolutionShare();
// the render size's share of the shown size, render_percent as the renderer uses it: on a Retina screen (macOS, 2
// pixels a point) at most 100 %, the screen's own pixels already being 4 times its points'
uint32_t RenderPercent();
uint32_t RenderPercentMax();
// the render size a screen starts at: on a Retina screen its points' share of its pixels (50 % at 2 pixels a point),
// the least that still draws a pixel for each point; elsewhere the setting's default
uint32_t RenderPercentDefault();
// on a Retina screen with the render size at 100 % and no upscaler but FSR 1.0: the size to RenderPercentDefault and
// the picture brought to the window by MetalFX's spatial scaler (metal) or FSR 1.0. False where nothing changed
bool ApplyRetinaDefault(bool metal);
// the display shape the aspect setting asks for, width over height: with "auto" the output's own
float Aspect();
// the display is 3:2 or wider: the console reports a widescreen TV and the frame is shown 16:9, else 4:3 as on a 4:3 TV
bool Widescreen();
// the shape of the frame the title draws, which the window letterboxes: GameInfo::aspect's for a title patched to
// draw any, else 16:9 on a widescreen TV and 4:3 on a 4:3 one
float FrameAspect();

// A new scene: a level warped to, the frontend's menu, a cutscene. The game says so when it sees the level change
// (warp's Poll); the renderer's temporal state, whose pictures between are the scene before's, starts over on it
void NoteSceneChange();
uint32_t SceneGeneration();

std::filesystem::path ExeDir();
// this executable run again with args (UTF-8), waited for: its exit code, -1 when it couldn't start or stop was set
// (the run killed then). Any thread
int RunSelf(const std::vector<std::string>& args, const std::atomic<bool>* stop = nullptr);
// where the game writes (paths.cpp), each folder made: the platform's for the user (%APPDATA% and %LOCALAPPDATA%, the
// XDG folders elsewhere), or ExeDir with a portable.txt beside the exe
std::filesystem::path ConfigDir();  // the settings file
std::filesystem::path DataDir();    // the hard disk: saves
std::filesystem::path StateDir();   // logs, crash dumps, captures
std::filesystem::path CacheDir();   // shaders.rec and shader_programs.bin
// mods (mods.cpp): each a folder in ModsDir laid out like the game's disc, its files used in place of the game's
std::filesystem::path ModsDir();  // ConfigDir/mods, made
// the mods setting brought in line with ModsDir's folders: ones gone are dropped, new ones added at the end, in use
void ScanMods();
// at launch, before Boot: scans, then D: shows the mods in use through it (kernel::MountMods)
void MountMods();
// the mods in use, in order, differ from the ones this launch mounted
bool ModsChanged();
// at launch, after the log is open: a settings file, hard disks and shader records left beside the exe by an older
// build go to their folders above, when those have none yet
void MoveOldData();
// the game in assets (game_files.cpp): its folder and this executable's xbe, from the extracted files or a disc
// image (.iso), which it mounts as D:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xbe;
};
bool FindGame(GameFiles& game);
// FindGame's folder (its extracted files, or the one with the disc image kernel::MountedDisc reads), empty before
const std::filesystem::path& GameDir();
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
int PortArg();   // --port N on the command line, 0 without: this copy's system link port, over the setting
const std::string& JoinArg();  // --join host[:port] on the command line, "" without: over the join_ip setting
void* Window();  // the SDL_Window
void* NativeWindow();  // the SDL window's HWND on Windows, else null
// Linux: the SDL window's X11 window id, or under Wayland its wl_surface (*wayland set), for LeiaSR's weaver; 0 with no
// window or elsewhere
uint64_t LinuxWindow(bool* wayland);

// The SDL window as the game's hooks see it. GameInfo::message's numbers are Win32's, and the window sends them the
// Win32 way: kMsgKeyDown with the
// virtual-key code in wp and bit 30 of lp set on auto repeat, kMsgMouseWheel as WM_MOUSEWHEEL, kMsgActivate with LOWORD(wp) 0 when the window loses
// the focus, kMsgSize and kMsgMove without arguments, kMsgChar as WM_CHAR (one character, while TextInput is on), and
// messages Post sent.
enum : uint32_t {
    kMsgMove = 0x0003,
    kMsgSize = 0x0005,
    kMsgActivate = 0x0006,
    kMsgKeyDown = 0x0100,
    kMsgChar = 0x0102,  // a character typed, its code point in wp
    kMsgMouseWheel = 0x020A,  // the signed turn in HIWORD(wp), 120 a notch, away from the player positive
    kMsgApp = 0x8000,                  // WM_APP: a game's own from here
    // raw relative motion: int32 dx in wp's low half and dy in its high half (MotionWp), the mouse's input::Device id
    // in lp; only while HoldMouse holds it
    kMsgMouseMotion = kMsgApp + 0x3F,
};
inline uintptr_t MotionWp(int32_t dx, int32_t dy) { return uintptr_t(uint32_t(dx)) | uintptr_t(uint32_t(dy)) << 32; }
// a key or mouse button held, by Windows virtual-key code (the codes settings.toml's key names stand for); any thread
bool KeyDown(int vk);
// the cursor in the game window's client area, in its own units (w by h the area); false without a window or when the
// cursor is outside it; any thread
bool Cursor(float& x, float& y, float& w, float& h);
void Post(uint32_t msg);                    // any thread: msg to GameInfo::message on the window thread
void Quit();                                // any thread: closes the window, as its X does
void SetTitle(const std::wstring& title);   // window thread
bool Focused();                             // window thread: the game window has the keyboard
bool Background();                          // any thread: the game window lost the focus, as of its last message
void HoldMouse(bool hold);                  // window thread: the cursor hidden, motion as kMsgMouseMotion
// any thread: typed text comes as kMsgChar while on (the SDL window's text input)
void TextInput(bool on);
// a message box over the game; ask: Yes and No, true for Yes
bool Alert(const std::wstring& text, bool ask = false);
// the display's modes (the monitor setting's display), de-duplicated by size, largest first
std::vector<Mode> DisplayModes();
// the connected displays' names for the monitor setting, a second of the same name with " #2" and so on
std::vector<std::string> Monitors();
#ifdef _WIN32
// the graphics driver's version for the adapter with this PCI vendor and device ID, its four parts packed 16 bits each
// (31.0.101.2135 is 0x001F000000650857), 0 when Windows does not say
uint64_t GpuDriverVersion(uint32_t vendor, uint32_t device);
#endif

// the SDL window for the Vulkan renderer: the instance extensions it needs, its surface (VkInstance, VkSurfaceKHR*),
// its size in pixels, and ImGui's platform frame; any thread
std::vector<const char*> VulkanExtensions();
bool VulkanSurface(void* instance, void* surface);
// the window's CAMetalLayer for the Metal renderer (macOS; the view made on the main thread), null elsewhere or on failure
void* MetalLayer();
// the Vulkan library SDL loaded for the window: its vkGetInstanceProcAddr (macOS: MoltenVK, bundled beside the game),
// null for the system's loader
void* VulkanLoaderProc();
// Android: the app's Java VM and its activity (a global reference), for the OpenXR loader; null elsewhere
void* AndroidJavaVm();
void* AndroidActivity();
void PixelSize(uint32_t& w, uint32_t& h);
// the window's pixels a point each way: 2 on a Retina screen (macOS), 1 on most others; 0 with no window
float PixelDensity();
void UiNewFrame();
// any thread, before handing the window over to a relaunched instance (kernel::Relaunch): losing the focus to it no
// longer minimizes an exclusive fullscreen window, which would give the desktop's mode back for the new one's start
void KeepFullscreenOnFocusLoss();
// Android: the app is in the background and its window has no surface. The renderer lets go of its own and says so
// (render thread), and makes a new one once this is false again. Never set elsewhere
bool SurfacePaused();
// Android: how many times the app has gone into the background, each taking the window's surface with it
uint32_t SurfaceLosses();
// any thread: counted by each picture the game and the renderer put on screen; the Android watchdog (crash_posix.cpp)
// logs every thread's stack when it stops moving for a while with the app in front
inline std::atomic<uint64_t> g_heartbeat{0};
void SurfaceReleased();
#ifdef __ANDROID__
// where ConfigDir, DataDir, StateDir and CacheDir (0 to 3) are: the app's internal files for the first two, its
// external files for the logs and captures (a file manager or adb reaches them), its cache
std::filesystem::path AndroidDir(int kind);
// a file of the APK's assets by its name there, empty when it has none
std::vector<uint8_t> ReadApkAsset(const char* name);
#endif
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// relaunched: the previous instance keeps its window up until this one has shown its first frames (handover.cpp)
bool StartHandover();   // window thread, at launch; true: the game window starts hidden
bool HandingOver();
void FinishHandover();  // any thread but the window thread's: opens the game window, lets the old instance go
// window thread: the window's waiting messages handled; false once the window is to close
bool Pump();
// the first launch (FirstRun) of a game with GameInfo::welcome: before Boot, on the window thread, the renderer made
// early and the welcome screen drawn over black until the player is done, then the settings saved; the title's device
// takes the renderer over (gpu::g_early). False when the window was closed on it
bool RunWelcome();
bool Welcoming();  // any thread: RunWelcome is up
void DrawWelcome();  // the renderer, inside the ImGui frame while Welcoming, in place of GameInfo::ui; UiLock held

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();
// the overlay's font (ui_font.cpp), sized to the window's height
void UiFont();        // after ImGui::CreateContext
void UiAccent(int index);  // the accent color, 0 to 6; UiLock held
void UiAccentColor(int index, float rgb[3]);  // that accent, for the settings menu's swatches
void UiFontResize();  // each frame before ImGui's, UiLock held

// The settings file's registry: every setting that is one value, the host's (Settings) and the game's alike, each
// with its key, storage, default, what the welcome screen's presets make it and its range. The game defines it once
// (GameInfo::settings); the file's loading and saving, the defaults, the menu's sliders and the presets go by it
inline constexpr int kPresets = 6;  // the welcome screen offers the first four; the fifth is the phone's, the sixth the headset's, set without a choice
// a setting's value, or none: a preset that leaves the setting as it is
struct Value {
    std::variant<std::monostate, bool, int64_t, const char*, DisplayMode, Fog> v;
    Value() = default;
    Value(bool b) : v(b) {}
    Value(int n) : v(int64_t(n)) {}
    Value(uint32_t n) : v(int64_t(n)) {}
    Value(const char* s) : v(s) {}
    Value(DisplayMode m) : v(m) {}
    Value(Fog f) : v(f) {}
    explicit operator bool() const { return v.index() != 0; }
};
// what each preset makes a setting, by name: {.medium = 8, .high = 16} sets two and leaves the others as they are.
// Android's, when not given, is Low's; the Quest's, Android's
struct Presets {
    Value low, medium, high, ultra, android, quest;
    static Presets None() { return {}; }
    static Presets Same(Value v) { return {v, v, v, v, {}}; }  // the same in all four the welcome screen offers
    // preset: an index of presets::Preset
    const Value& For(int preset) const {
        switch (preset) {
            case 0: return low;
            case 1: return medium;
            case 2: return high;
            case 3: return ultra;
            case 5: return quest ? quest : android ? android : low;
            default: return android ? android : low;
        }
    }
};
struct Setting {
    using Storage = std::variant<bool*, uint32_t*, int32_t*, std::string*, DisplayMode*, Fog*>;
    const char* key;
    Storage storage;
    Value def;
    Presets presets = {};  // none: the presets leave it
    int64_t min = 0, max = 0;  // equal: no range
    bool zero_ok = false;      // 0 stands outside the range
    bool mix = false;          // one of the audio Mix section's, which its reset button takes back

    // a value written to the storage; none leaves it
    void Set(const Value& value) const {
        std::visit(
            [&](auto* to) {
                using T = std::remove_pointer_t<decltype(to)>;
                if constexpr (std::is_same_v<T, uint32_t> || std::is_same_v<T, int32_t>) {
                    if (const int64_t* n = std::get_if<int64_t>(&value.v)) *to = T(*n);
                } else if constexpr (std::is_same_v<T, std::string>) {
                    if (const char* const* text = std::get_if<const char*>(&value.v)) *to = *text;
                } else {
                    if (const T* x = std::get_if<T>(&value.v)) *to = *x;
                }
            },
            storage);
    }
    bool IsDefault() const {
        return std::visit(
            [&](auto* at) {
                using T = std::remove_pointer_t<decltype(at)>;
                if constexpr (std::is_same_v<T, uint32_t> || std::is_same_v<T, int32_t>)
                    return int64_t(*at) == std::get<int64_t>(def.v);
                else if constexpr (std::is_same_v<T, std::string>)
                    return *at == std::get<const char*>(def.v);
                else
                    return *at == std::get<T>(def.v);
            },
            storage);
    }
};

// what the game repo defines once
struct GameInfo {
    const wchar_t* title;        // window
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings_file;   // settings file in ConfigDir
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xbe file name, executable name
    std::span<const Setting> (*settings)();
    // the settings file's toml::table, for what settings cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad);  // a polled pad before the game gets it
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    // the shape of the frame the title draws for a display of this shape (width over height), for a title whose
    // projection the game patches to fit any; null: the console's 16:9 or 4:3 (Widescreen)
    float (*aspect)(float display);
    // the first launch's welcome screen (RunWelcome), before boot: each frame inside the ImGui frame in place of ui,
    // UiLock held; true once the player is done with it. Null: no welcome screen
    bool (*welcome)();
    // shader records shipped with the game, in shaders.rec's format with gpu::kRecordLayout: what the title's own code
    // draws, which the disc's records (gpu/shader_gen.h) can't find, made ahead with them. Null: none
    const uint8_t* base_shaders = nullptr;
    size_t base_shaders_size = 0;
};
extern const GameInfo kGame;

// every setting taken to its default
inline void ResetSettings() {
    for (const Setting& s : kGame.settings()) s.Set(s.def);
}
// the setting kept at `storage`, which must be one of the registry's
inline const Setting& SettingAt(const void* storage) {
    for (const Setting& s : kGame.settings())
        if (std::visit([](auto* p) { return static_cast<const void*>(p); }, s.storage) == storage) return s;
    std::abort();
}
// the settings as the welcome screen's preset has them
inline void ApplyPreset(int preset) {
    if (preset < 0 || preset >= kPresets) return;
    for (const Setting& s : kGame.settings()) {
        const Value& value = s.presets.For(preset);
        if (value) s.Set(value);
    }
}

// sleeps out the rest of the frame for the fps cap, and for the console's presentation interval: a title that
// presents every vblanks-th 60 Hz blank (D3DPRESENT_INTERVAL_TWO is 2) never runs faster than 60 / vblanks
void Pace(uint32_t vblanks = 1);
// the same for a picture of the held title shown again under the host menu (Redisplay): at the monitor's refresh rate,
// not the cap, so the menu moves as smoothly as the display can show it
void PaceMenu();
// the window's monitor's refresh rate in Hz (60 when unknown)
uint32_t MonitorRefresh();
// the same, unrounded where the system gives it (164.958 for a 165 Hz mode): frame generation spaces the pictures it
// shows a refresh apart by it
double MonitorHz();
// the pictures a second (the cap times frame generation) pass the monitor's refresh: frame generation then goes in
// step with it (VulkanBackend::InStep)
inline bool PastRefresh(const Settings& s) {
    return s.fps_cap && double(s.fps_cap) * double(s.frame_generation > 1 ? s.frame_generation : 1) > MonitorHz() + 0.5;
}
// Vsync, the swap chain's: the setting
inline bool Vsync(const Settings& s) { return s.vsync; }

}  // namespace app
