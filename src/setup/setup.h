#pragma once

// What Setup's build (main.cpp) offers its window (gui.cpp): the choices a player makes, a check of the game's source
// and the build itself, which tells its progress through a sink.
#include <filesystem>
#include <string>

namespace setup {

// what a player picks; the game starts empty, the other paths start as Defaults() fills them in
struct Options {
    std::filesystem::path root;       // the folder Setup is in
    std::filesystem::path source;     // the game: a DefaultPackage, a disc image (.iso), a folder with default.xbe, or a
                                      // folder holding one of these
    std::filesystem::path work;       // the kit, the compiler and, while building, the generated code and objects
    std::filesystem::path game_dir;   // where the game is made: its executable, and the game's files in its assets folder
    std::filesystem::path out_dir;    // Android: where the APK is written
    std::filesystem::path key;        // Android: another signing key; empty for the one in the user's settings
    unsigned jobs = 1;
    bool android = false;             // build the Android app, not the game for this computer
    bool quest = false;               // with android: the app for a Meta Quest headset, not the phone's
    bool sign = true;                 // Android; off: the APK is left for the player to sign
    bool no_obb = false;              // Quest: leave out the headset's game file (the game as a disc image, .obb)
    bool source_found = false;        // Setup found source by itself: the window may put another in its place
    bool portable = false;            // put portable.txt in the game folder: settings and saves stay beside the game
    bool keep = false;                // leave the generated code, the objects and the unpacked kit in the work folder
    bool shortcut = false;            // add a desktop icon (Windows) or applications menu launcher (Linux)
    bool debug_features = false;      // link the host with the debug features (XBE_* variables, F3-F8, the Debug tab)
    std::string stereo;               // the 3D display's output the game is started with (kStereo's key), empty: its own
    bool launcher = false;            // start the game, building it first when it is missing or from another kit
};

// the kit's own facts: what the window shows before anything is chosen
struct KitInfo {
    std::string title;
    std::string game;                     // the executable's file name, in the game folder
    std::string error;                    // set when the kit cannot be read
    bool android = false;                 // the kit can build the Android app
    std::string licenses;                 // the licences' text, for the window to show
};

// the APK's file name in the output folder
inline constexpr const char* kApkName = "LiveAndRecompiled.apk";
inline constexpr const char* kUnsignedApkName = "LiveAndRecompiled-unsigned.apk";
// the headset's app (Meta Quest), made in the phone's place
inline constexpr const char* kQuestApkName = "LiveAndRecompiled-quest.apk";
inline constexpr const char* kUnsignedQuestApkName = "LiveAndRecompiled-quest-unsigned.apk";
// the headset's game file: a disc image the app reads where it lies, to be sent to /sdcard/Android/obb/<package>/
inline constexpr const char* kObbName = "main.1.io.github.giacomozama.liveandrecompiled.obb";

KitInfo ReadKit();

// the game's stereoscopic 3D outputs (gpu/stereo.h kOutputs), as --stereo takes them, and what the window calls them
struct Stereo {
    const char *key, *label;
};
constexpr Stereo kStereo[] = {
    {"", "As set in the game"},
    {"off", "Off"},
    {"sbs", "Side by side (half width)"},
    {"sbs_full", "Side by side (full width)"},
    {"over_under", "Over-under (half height)"},
    {"over_under_full", "Over-under (full height)"},
    {"leiasr", "LeiaSR display (Acer SpatialLabs, Samsung Odyssey 3D)"},
    {"anaglyph", "Red-cyan glasses (any display)"},
};

// the default of every choice but the game: the working folder, the game folder (game) and the APK's (android)
Options Defaults(const std::filesystem::path& root);

// the game Setup made in the game folder, when it is there and was made from this kit with the same debug features;
// empty otherwise (missing, from another Setup, or linked the other way)
std::filesystem::path BuiltGame(const Options& opt);

// runs the game from its folder; on Linux in place of Setup, on Windows waiting for it. Returns its exit code (or 1
// when it cannot be started)
int Launch(const std::filesystem::path& game, const std::string& stereo);

// where the Microsoft Store installed the game (Windows), for the window to start with; empty when it isn't found
std::filesystem::path FindStoreInstall();

// what opt.game_dir holds already: a game, which a build updates (or repairs, when it came from this same kit), and the game's files in its assets folder, when this
// Setup can build from them (empty otherwise)
struct Existing {
    bool game = false;
    bool current = false;  // the game was made from this kit, with or without the debug features
    std::filesystem::path source;
};
Existing FindExisting(const Options& opt);

// what is at opt.source, for the window to show: ok when the build can use it
struct Probe {
    bool ok = false;
    std::string text;
};
Probe CheckSource(const Options& opt);

// the build, to the end; false when it failed or was cancelled. Everything it says goes to stdout, and
// to the sink when there is one.
bool Build(const Options& opt);
void SetSink(void (*sink)(const char* text));
// called from the build's thread with how much of it is done, 0 to 1; it only goes up
void SetProgress(void (*progress)(double fraction));
void Cancel();
bool Cancelled();

// a window with the three choices and the build's progress; the exit code, or kNoWindow when none could open (Linux:
// neither window module loads, for a library the desktop lacks), and the console build goes on instead
int RunWindow(const Options& defaults);
bool WindowAvailable();
constexpr int kNoWindow = -1;

// Linux: the window is a module Setup carries inside itself and loads as it opens one (gui_linux.cpp), built twice from
// gui.cpp, against FLTK for X11 alone and for Wayland alone, so Setup needs neither and a desktop needs only its own.
// The module calls the build through this (gui_module.cpp); its one export is
//   extern "C" int setup_gui_run(const GuiApi* api, const Options* defaults)   RunWindow's exit code
struct GuiApi {
    KitInfo (*read_kit)();
    Existing (*find_existing)(const Options&);
    Probe (*check_source)(const Options&);
    bool (*build)(const Options&);
    void (*set_sink)(void (*sink)(const char* text));
    void (*set_progress)(void (*progress)(double fraction));
    void (*cancel)();
};

}  // namespace setup
