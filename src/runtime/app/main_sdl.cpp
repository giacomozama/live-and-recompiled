// The host on SDL3, on every platform: window, events, display modes, the Vulkan surface; the game is described by
// app::kGame. The window thread is the main thread, which SDL's video wants. Its events reach GameInfo::message as a
// Win32 window's would (app.h). Windows adds its relaunch handover (handover.cpp), a
// console when started from one, and raw keyboard input, so each keyboard is told apart as on Linux.
//
// On Android the same code is the app's libmain.so: SDL's activity calls SDL_main (SDL_main.h renames main), the
// window is the whole screen, the back button is Escape (the menu), the on-screen controller is drawn over the game
// (touch.cpp), and the app going into the background takes the window's surface with it (SurfacePaused).
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <timeapi.h>
#else
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#ifdef __ANDROID__
#include <SDL3/SDL_main.h>
#include <jni.h>
#include <dlfcn.h>
#include <unistd.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#endif

#include <set>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <climits>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_sdl3.h>

#include "app/app.h"
#include "app/icon.h"
#include "app/touch.h"
#include "core/diag.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/opengl_glsl.h"
#include "gpu/openxr.h"
#include "gpu/shader_gen.h"
#include "gpu/stereo.h"
#include "image_symbols.h"
#include "kernel/kernel.h"
#include "xdk/dsound.h"

void x86_profile_dump();  // cpu/dispatch.cpp
void x86_profile_mark();

#ifdef __APPLE__
#include <memory>
static void (*g_imgui_ime)(ImGuiContext*, ImGuiViewport*, ImGuiPlatformImeData*);
#endif

namespace app {

namespace {

std::atomic<bool> g_mouse_held{false};  // HoldMouse: the pointer hidden, the mouse the game's
std::atomic<bool> g_background{false};  // Background(): set by the window's focus messages

SDL_Window* g_window = nullptr;
int g_instance = 0;
int g_port = 0;
std::string g_join;
uint32_t g_user = 0;  // the event type Post, ApplyDisplay and OpenGameWindow send to the window thread
enum : int32_t { kUserPost, kUserApply, kUserOpen, kUserText };
std::atomic<uint64_t> g_desktop{0};  // width << 32 | height, read on any thread
std::atomic<uint32_t> g_refresh{60};  // the window's display's refresh rate in Hz, read on any thread
std::atomic<double> g_refresh_hz{60};  // the same, unrounded
// Android: the app is in the background, its window has no surface (SurfacePaused); the renderer has let go of its
// own when g_surface_released is set
std::atomic<bool> g_surface_paused{false};
std::atomic<bool> g_surface_released{false};
std::atomic<uint32_t> g_surface_losses{0};

// virtual-key codes and the keys SDL names by position; the generic Shift, Ctrl and Alt take either side
constexpr int kVkShift = 0x10, kVkCtrl = 0x11, kVkAlt = 0x12;
constexpr int kVkF3 = 0x72, kVkF4 = 0x73, kVkF7 = 0x76, kVkF8 = 0x77, kVkF9 = 0x78, kVkF11 = 0x7A, kVkF2 = 0x71;

const std::array<SDL_Scancode, 256>& ScancodeOf() {
    static const auto table = [] {
        std::array<SDL_Scancode, 256> t{};
        t.fill(SDL_SCANCODE_UNKNOWN);
        for (int i = 0; i < 26; i++) t['A' + i] = SDL_Scancode(SDL_SCANCODE_A + i);
        t['0'] = SDL_SCANCODE_0;
        for (int i = 1; i <= 9; i++) t['0' + i] = SDL_Scancode(SDL_SCANCODE_1 + i - 1);
        for (int i = 0; i < 12; i++) t[0x70 + i] = SDL_Scancode(SDL_SCANCODE_F1 + i);
        t[0x60] = SDL_SCANCODE_KP_0;
        for (int i = 1; i <= 9; i++) t[0x60 + i] = SDL_Scancode(SDL_SCANCODE_KP_1 + i - 1);
        const std::pair<int, SDL_Scancode> fixed[] = {
            {0x08, SDL_SCANCODE_BACKSPACE}, {0x09, SDL_SCANCODE_TAB}, {0x0D, SDL_SCANCODE_RETURN},
            {0x13, SDL_SCANCODE_PAUSE}, {0x14, SDL_SCANCODE_CAPSLOCK}, {0x1B, SDL_SCANCODE_ESCAPE},
            {0x20, SDL_SCANCODE_SPACE}, {0x21, SDL_SCANCODE_PAGEUP}, {0x22, SDL_SCANCODE_PAGEDOWN},
            {0x23, SDL_SCANCODE_END}, {0x24, SDL_SCANCODE_HOME}, {0x25, SDL_SCANCODE_LEFT}, {0x26, SDL_SCANCODE_UP},
            {0x27, SDL_SCANCODE_RIGHT}, {0x28, SDL_SCANCODE_DOWN}, {0x2D, SDL_SCANCODE_INSERT},
            {0x2E, SDL_SCANCODE_DELETE}, {0x6A, SDL_SCANCODE_KP_MULTIPLY}, {0x6B, SDL_SCANCODE_KP_PLUS},
            {0x6D, SDL_SCANCODE_KP_MINUS}, {0x6E, SDL_SCANCODE_KP_PERIOD}, {0x6F, SDL_SCANCODE_KP_DIVIDE},
            {0xA0, SDL_SCANCODE_LSHIFT}, {0xA1, SDL_SCANCODE_RSHIFT}, {0xA2, SDL_SCANCODE_LCTRL},
            {0xA3, SDL_SCANCODE_RCTRL}, {0xA4, SDL_SCANCODE_LALT}, {0xA5, SDL_SCANCODE_RALT},
            {0xBA, SDL_SCANCODE_SEMICOLON}, {0xBB, SDL_SCANCODE_EQUALS}, {0xBC, SDL_SCANCODE_COMMA},
            {0xBD, SDL_SCANCODE_MINUS}, {0xBE, SDL_SCANCODE_PERIOD}, {0xBF, SDL_SCANCODE_SLASH},
            {0xC0, SDL_SCANCODE_GRAVE}, {0xDB, SDL_SCANCODE_LEFTBRACKET}, {0xDC, SDL_SCANCODE_BACKSLASH},
            {0xDD, SDL_SCANCODE_RIGHTBRACKET}, {0xDE, SDL_SCANCODE_APOSTROPHE},
        };
        for (const auto& [vk, sc] : fixed) t[size_t(vk)] = sc;
        return t;
    }();
    return table;
}

// the virtual-key code a mouse button stands for: 1 left, 2 right, 4 middle, 5 and 6 the side ones; 0 for the rest
int VkOfButton(uint8_t button) {
    switch (button) {
        case SDL_BUTTON_LEFT: return 1;
        case SDL_BUTTON_RIGHT: return 2;
        case SDL_BUTTON_MIDDLE: return 4;
        case SDL_BUTTON_X1: return 5;
        case SDL_BUTTON_X2: return 6;
        default: return 0;
    }
}

// the players' keyboards and mice (input.h): SDL names each, the Wayland seat's as one
void AddKeyboard(SDL_KeyboardID id) {
    const char* name = SDL_GetKeyboardNameForID(id);
    input::AddDevice(input::Kind::Keyboard, id, name ? name : "");
}
void AddMouse(SDL_MouseID id) {
    const char* name = SDL_GetMouseNameForID(id);
    input::AddDevice(input::Kind::Mouse, id, name ? name : "");
}
void AddInputDevices() {
    int n = 0;
    if (SDL_KeyboardID* ids = SDL_GetKeyboards(&n)) {
        for (int i = 0; i < n; i++) AddKeyboard(ids[i]);
        SDL_free(ids);
    }
    if (SDL_MouseID* ids = SDL_GetMice(&n)) {
        for (int i = 0; i < n; i++) AddMouse(ids[i]);
        SDL_free(ids);
    }
}

// the virtual-key code a key event names, 0 for a key without one; Android's back button is Escape
int VkOf(SDL_Scancode sc) {
    if (sc == SDL_SCANCODE_AC_BACK) return 0x1B;
    static const auto table = [] {
        std::array<uint8_t, SDL_SCANCODE_COUNT> t{};
        const auto& to = ScancodeOf();
        for (int vk = 1; vk < 256; vk++)
            if (to[size_t(vk)] != SDL_SCANCODE_UNKNOWN) t[to[size_t(vk)]] = uint8_t(vk);
        return t;
    }();
    return sc > 0 && sc < SDL_SCANCODE_COUNT ? table[sc] : 0;
}

std::string Utf8(const std::wstring& w) {
    std::string s;
    for (wchar_t wc : w) {
        uint32_t c = uint32_t(wc);
        if (c < 0x80) {
            s += char(c);
        } else if (c < 0x800) {
            s += char(0xC0 | c >> 6);
            s += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            s += char(0xE0 | c >> 12);
            s += char(0x80 | (c >> 6 & 0x3F));
            s += char(0x80 | (c & 0x3F));
        } else {
            s += char(0xF0 | c >> 18);
            s += char(0x80 | (c >> 12 & 0x3F));
            s += char(0x80 | (c >> 6 & 0x3F));
            s += char(0x80 | (c & 0x3F));
        }
    }
    return s;
}

// the connected displays with the names the monitor setting keeps: a second of the same name gets " #2", and so on
std::vector<std::pair<SDL_DisplayID, std::string>> NamedDisplays() {
    std::vector<std::pair<SDL_DisplayID, std::string>> v;
    int n = 0;
    if (SDL_DisplayID* ids = SDL_GetDisplays(&n)) {
        for (int i = 0; i < n; i++) {
            const char* name = SDL_GetDisplayName(ids[i]);
            std::string base = name && *name ? name : "Display " + std::to_string(i + 1);
            std::string unique = base;
            for (int k = 2; std::any_of(v.begin(), v.end(), [&](const auto& e) { return e.second == unique; }); k++)
                unique = base + " #" + std::to_string(k);
            v.emplace_back(ids[i], std::move(unique));
        }
        SDL_free(ids);
    }
    return v;
}

// the monitor setting's display; the window's when the setting is "" or names one not connected
SDL_DisplayID TargetDisplay() {
    const std::string& want = Get().monitor;
    if (!want.empty())
        for (const auto& [id, name] : NamedDisplays())
            if (name == want) return id;
    SDL_DisplayID d = g_window ? SDL_GetDisplayForWindow(g_window) : 0;
    return d ? d : SDL_GetPrimaryDisplay();
}

void StoreDesktop() {
    SDL_DisplayID d = g_window ? SDL_GetDisplayForWindow(g_window) : SDL_GetPrimaryDisplay();
    if (const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(d))
        g_desktop = uint64_t(uint32_t(m->w)) << 32 | uint32_t(m->h);
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(d))
        if (m->refresh_rate >= 24.0f) {
            g_refresh = uint32_t(std::lround(m->refresh_rate));
            g_refresh_hz = m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0
                               ? double(m->refresh_rate_numerator) / double(m->refresh_rate_denominator)
                               : double(m->refresh_rate);
        }
}

void DumpThreads() {
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGE("thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 32);
        }
    kernel::LogPendingIo();
    dsound::LogState();
}

// window thread only
void ApplyNow() {
#ifdef __ANDROID__
    return;  // the whole screen, always
#endif
    const Settings& s = Get();
    // VR theater mode: the headset shows the game, the window is only a window (fullscreen would cover the desktop
    // with a mirror of nothing); the setting is kept for the monitor
    if (s.display_mode == DisplayMode::Windowed || gpu::xr::Active()) {
        // the window keeps the size it had windowed (1280x720 at first, then as resized), centred on the monitor
        // setting's display
        const SDL_DisplayID target = TargetDisplay();
        SDL_SetWindowFullscreen(g_window, false);
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target));
        return;
    }
    // fullscreen at the mode the settings name, the desktop's own one when that is it; borderless keeps the desktop's.
    // Both on the monitor setting's display: the window goes there first, out of fullscreen if it is on another
    // (an exclusive fullscreen window ignores a move), and borderless fullscreen takes the display the window is on
    const SDL_DisplayID target = TargetDisplay();
    const bool move = SDL_GetDisplayForWindow(g_window) != target;
    if (move) {
        if (SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN) {
            SDL_SetWindowFullscreen(g_window, false);
            SDL_SyncWindow(g_window);
        }
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target));
        SDL_SyncWindow(g_window);
    }
    SDL_DisplayMode mode{};
    const SDL_DisplayMode* desk = SDL_GetDesktopDisplayMode(target);
    const bool change = s.display_mode == DisplayMode::Fullscreen && s.width && s.height && desk &&
                        (int(s.width) != desk->w || int(s.height) != desk->h) &&
                        SDL_GetClosestFullscreenDisplayMode(target, int(s.width), int(s.height), 0, true, &mode);
    SDL_SetWindowFullscreenMode(g_window, change ? &mode : nullptr);
    SDL_SetWindowFullscreen(g_window, true);
    // where the system kept the window from moving while windowed (Wayland), a borderless fullscreen one moves now
    if (move) {
        SDL_SyncWindow(g_window);
        if (SDL_GetDisplayForWindow(g_window) != target)
            SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target));
    }
    StoreDesktop();
    const Mode d = Desktop();
    LOGI("window: %s at %ux%u%s (desktop %ux%u, pixel density %.2f; borderless draws %.0f%% of the window's pixels "
         "across)",
         s.display_mode == DisplayMode::Fullscreen ? "fullscreen" : "borderless", s.width, s.height,
         change ? ", the display's mode changed" : (s.display_mode == DisplayMode::Fullscreen ? ", the desktop's mode" : ""),
         d.width, d.height, double(PixelDensity()), double(ResolutionShare()) * 100.0);
}

// to GameInfo::message; true: the game took it
bool Send(uint32_t msg, uintptr_t wp = 0, intptr_t lp = 0) {
    intptr_t result = 0;
    return kGame.message && kGame.message(g_window, msg, wp, lp, &result);
}

void PushUser(int32_t code, uintptr_t data) {
    if (!g_user) return;
    SDL_Event e{};
    e.type = g_user;
    e.user.code = code;
    e.user.data1 = reinterpret_cast<void*>(data);
    SDL_PushEvent(&e);
}

// whether the mouse state is a finger's (SDL makes a mouse of touches, which ImGui's menus use, but the game's own
// pointer reads must not: on Android every tap would be a left click, and an A press in the menus)
std::atomic<bool> g_touch_mouse{false};

// the event to ImGui (UiLock held). On Android a finger's press is held back: a tap is a press and a lift together, a
// drag mostly sideways starts the press where the finger began (a slider takes it), and one mostly vertical never
// presses anything but scrolls the page (touch::FingerScrolling), so starting a drag no longer operates what is under it
void FeedUi(const SDL_Event& e) {
#ifdef __ANDROID__
    static SDL_Event down;
    static bool held = false, scrolling = false;
    auto replay = [&] {  // the pointer back at the start, the press, then on with the event
        SDL_Event at{};
        at.type = SDL_EVENT_MOUSE_MOTION;
        at.motion.windowID = down.button.windowID;
        at.motion.which = SDL_TOUCH_MOUSEID;
        at.motion.x = down.button.x;
        at.motion.y = down.button.y;
        ImGui_ImplSDL3_ProcessEvent(&at);
        ImGui_ImplSDL3_ProcessEvent(&down);
        held = false;
    };
    // fingers on the screen: a second one makes the touch a two-finger scroll, which presses nothing
    static std::set<SDL_FingerID> fingers;
    static bool two = false, grabbed = false;
    if (e.type == SDL_EVENT_FINGER_DOWN) fingers.insert(e.tfinger.fingerID);
    if (e.type == SDL_EVENT_FINGER_UP || e.type == SDL_EVENT_FINGER_CANCELED) fingers.erase(e.tfinger.fingerID);
    if (fingers.size() >= 2 && !two && !grabbed) {
        two = true;
        held = scrolling = false;  // the press held back is dropped, a page scroll in progress stops
        touch::SetFingerScroll(false);
        touch::SetTwoFingers(true);
    } else if (fingers.empty() && two) {
        two = false;
        touch::SetTwoFingers(false);
    }
    if (two && (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_MOUSE_MOTION) &&
        (e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.which : e.button.which) == SDL_TOUCH_MOUSEID) {
        // the motion still moves the pointer (the list reads its delta), a press or lift is not passed on
        if (e.type == SDL_EVENT_MOUSE_MOTION) ImGui_ImplSDL3_ProcessEvent(&e);
        return;
    }
    const bool finger_button = (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
                               e.button.which == SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT;
    if (finger_button && e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && touch::InGrabRect(e.button.x, e.button.y)) {
        grabbed = true;  // a scrollbar: the press goes through now
        ImGui_ImplSDL3_ProcessEvent(&e);
        return;
    }
    if (finger_button && e.type == SDL_EVENT_MOUSE_BUTTON_UP && grabbed) {
        grabbed = false;
        ImGui_ImplSDL3_ProcessEvent(&e);
        return;
    }
    if (finger_button && e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        down = e;
        held = true;
        scrolling = false;
        touch::SetFingerScroll(false);
        return;
    }
    if (finger_button) {  // the lift
        const bool swallow = scrolling;
        if (held) replay();
        held = scrolling = false;
        touch::SetFingerScroll(false);
        if (!swallow) ImGui_ImplSDL3_ProcessEvent(&e);
        return;
    }
    if (held && e.type == SDL_EVENT_MOUSE_MOTION && e.motion.which == SDL_TOUCH_MOUSEID) {
        const float dx = e.motion.x - down.button.x, dy = e.motion.y - down.button.y;
        int w = 0, h = 0;
        SDL_GetWindowSize(g_window, &w, &h);
        const float slop = float(std::min(w, h)) * 0.015f;
        if (std::fabs(dx) <= slop && std::fabs(dy) <= slop) return;
        if (std::fabs(dy) > std::fabs(dx)) {
            held = false;
            scrolling = true;
            touch::SetFingerScroll(true);
        } else {
            replay();
        }
    }
    if (scrolling && e.type == SDL_EVENT_MOUSE_MOTION && e.motion.which != SDL_TOUCH_MOUSEID) scrolling = false;
#endif
    ImGui_ImplSDL3_ProcessEvent(&e);
}

// false once the window is to close
// The game's names and chat lines. On Android the keyboard is asked not to correct or suggest: a "visible password"
// field, which keyboards honour where some ignore the no-suggestions flag alone. Ignored elsewhere.
void StartTextInput() {
    constexpr Sint64 kTypeClassText = 0x1, kVariationVisiblePassword = 0x90, kFlagNoSuggestions = 0x80000;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER,
                          kTypeClassText | kVariationVisiblePassword | kFlagNoSuggestions);
    SDL_StartTextInputWithProperties(g_window, props);
    SDL_DestroyProperties(props);
}

bool Handle(const SDL_Event& e) {
    if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP)
        g_touch_mouse = e.button.which == SDL_TOUCH_MOUSEID || e.button.which == SDL_PEN_MOUSEID;
    else if (e.type == SDL_EVENT_MOUSE_MOTION)
        g_touch_mouse = e.motion.which == SDL_TOUCH_MOUSEID || e.motion.which == SDL_PEN_MOUSEID;
    {
        std::lock_guard lock(UiLock());
        FeedUi(e);
    }
    // a real keyboard or mouse (not a touch's mouse, nor the system's Back key) puts the on-screen controller away
    if ((e.type == SDL_EVENT_KEY_DOWN && e.key.scancode != SDL_SCANCODE_AC_BACK) ||
        (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.which != SDL_TOUCH_MOUSEID && e.button.which != SDL_PEN_MOUSEID) ||
        (e.type == SDL_EVENT_MOUSE_MOTION && e.motion.which != SDL_TOUCH_MOUSEID && e.motion.which != SDL_PEN_MOUSEID))
        touch::OtherUsed();
    // the on-screen controller's fingers, and its menu button
    int touch_wheel = 0;
    bool touch_horizontal = false;
    if (touch::Handle(&e, touch_wheel, touch_horizontal)) Send(kMsgKeyDown, 0x70);  // the Options pill: F1
    // a drag on a frontend screen turns the wheel
    if (touch_wheel)  // lp 1 a drag up or down, 2 across
        Send(kMsgMouseWheel, uintptr_t(uint16_t(int16_t(std::clamp(touch_wheel, -32768, 32767)))) << 16, touch_horizontal ? 2 : 1);
    switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            return false;
        case SDL_EVENT_KEY_UP:
            input::Key(e.key.which, VkOf(e.key.scancode), false);
            break;
        case SDL_EVENT_KEY_DOWN: {
            // Android's back button is the overlay's top left button (Escape while the overlay is hidden)
            if (e.key.scancode == SDL_SCANCODE_AC_BACK && (e.key.repeat || touch::BackPressed())) break;
            int vk = VkOf(e.key.scancode);
            input::Key(e.key.which, vk, true);
            if (!vk || Send(kMsgKeyDown, uintptr_t(vk), e.key.repeat ? 1 << 30 : 0)) break;
            if (!e.key.repeat && (vk == kVkF11 || (vk == 0x0D && (e.key.mod & SDL_KMOD_ALT)))) ToggleWindowed();
            if constexpr (diag::kDebugFeatures) {
                if (vk == kVkF3) DumpThreads();
                if (vk == kVkF4 && !e.key.repeat) gpu::g_record_dump = true;
                // F5 and F6 are the save states' (src/conker/game/ui.cpp)
                if (vk == kVkF9 && !e.key.repeat) x86_profile_dump();
                if (vk == kVkF2 && !e.key.repeat) x86_profile_mark();
                if (vk == kVkF7 && !e.key.repeat) gpu::ToggleFreeze();
                if (vk == kVkF8) gpu::StepFrozen();  // on auto repeat too: frame by frame while held
            }
            break;
        }
        case SDL_EVENT_TEXT_INPUT:  // UTF-8, a character at a time to the game
            for (const unsigned char* p = reinterpret_cast<const unsigned char*>(e.text.text); p && *p;) {
                uint32_t c = *p++;
                int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
                c &= more == 3 ? 0x07 : more == 2 ? 0x0F : more == 1 ? 0x1F : 0x7F;
                for (; more && (*p & 0xC0) == 0x80; more--) c = c << 6 | (*p++ & 0x3F);
                if (!more) Send(kMsgChar, c);
            }
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            g_background = false;
            Send(kMsgActivate, 1);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            input::ReleaseAll();  // SDL lets the keys go as no device's
            g_background = true;
            Send(kMsgActivate, 0);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which != SDL_TOUCH_MOUSEID && e.button.which != SDL_PEN_MOUSEID)
                input::Button(e.button.which, VkOfButton(e.button.button), e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            break;
        case SDL_EVENT_MOUSE_WHEEL: {
            // in notches, which may come as fractions: the rest is kept for the next
            static float rest = 0;
            rest += e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
            const int turn = int(rest * 120);
            rest -= float(turn) / 120;
            if (turn) Send(kMsgMouseWheel, uintptr_t(uint16_t(int16_t(std::clamp(turn, -32768, 32767)))) << 16);
            break;
        }
        case SDL_EVENT_KEYBOARD_ADDED:
            AddKeyboard(e.kdevice.which);
            break;
        case SDL_EVENT_KEYBOARD_REMOVED:
            input::RemoveDevice(input::Kind::Keyboard, e.kdevice.which);
            break;
        case SDL_EVENT_MOUSE_ADDED:
            AddMouse(e.mdevice.which);
            break;
        case SDL_EVENT_MOUSE_REMOVED:
            input::RemoveDevice(input::Kind::Mouse, e.mdevice.which);
            break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            Send(kMsgSize);
            break;
        case SDL_EVENT_WINDOW_MOVED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            StoreDesktop();
            Send(kMsgMove);
            break;
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
            StoreDesktop();
            break;
        case SDL_EVENT_MOUSE_MOTION: {
            // relative motion in counts, which may come as fractions: each mouse's rest is kept for its next event
            static std::vector<std::pair<SDL_MouseID, std::array<float, 2>>> rests;
            if (!SDL_GetWindowRelativeMouseMode(g_window) || e.motion.which == SDL_TOUCH_MOUSEID ||
                e.motion.which == SDL_PEN_MOUSEID)
                break;
            auto it = std::find_if(rests.begin(), rests.end(), [&](const auto& r) { return r.first == e.motion.which; });
            if (it == rests.end()) it = rests.insert(rests.end(), {e.motion.which, {0.0f, 0.0f}});
            float& fx = it->second[0];
            float& fy = it->second[1];
            fx += e.motion.xrel;
            fy += e.motion.yrel;
            int32_t dx = int32_t(fx), dy = int32_t(fy);
            fx -= float(dx);
            fy -= float(dy);
            if (dx || dy) Send(kMsgMouseMotion, MotionWp(dx, dy), intptr_t(e.motion.which));
            break;
        }
        case SDL_EVENT_GAMEPAD_ADDED:
        case SDL_EVENT_GAMEPAD_REMOVED:
            input::HandleEvent(&e);
            break;
        case SDL_EVENT_DID_ENTER_BACKGROUND:
            // the game waits in the menu for the player's return, rather than running on unseen
            if (!kernel::Held()) Send(kMsgKeyDown, 0x1B);
            break;
        default:
            if (e.type != g_user) break;
            if (e.user.code == kUserPost) {
                Send(uint32_t(reinterpret_cast<uintptr_t>(e.user.data1)));
            } else if (e.user.code == kUserApply) {
                ApplyNow();
            } else if (e.user.code == kUserText) {
                if (e.user.data1) StartTextInput();
                else SDL_StopTextInput(g_window);
            } else if (e.user.code == kUserOpen) {
                if (e.user.data1) ApplyNow();
                SDL_ShowWindow(g_window);
                SDL_RaiseWindow(g_window);
            }
            break;
    }
    return true;
}

#if defined(__linux__) && !defined(__ANDROID__)
// Two Wayland protocols SDL doesn't speak. content-type-v1 (wp_content_type_v1) marks the window's surface as a game's,
// which compositors read for their own choices: Hyprland's VRR on fullscreen video and games (misc:vrr 3) and direct
// scanout for games alone (render:direct_scanout 2). color-management-v1 (wp_color_manager_v1) tells the HDR levels
// the compositor would have the surface drawn for, its preferred image description: the SDR white it maps (the
// reference luminance) and the display's peak (the target luminance), the defaults of paper white and peak.
// libwayland-client is SDL's own, loaded at run time, so its few calls come by name and the protocols' interfaces are
// written out here (wl_interface's layout is libwayland's stable ABI). On a private queue, so SDL's own events aren't
// dispatched from here
namespace wl {
struct Interface;
struct Message {
    const char* name;
    const char* signature;
    const Interface* const* types;
};
struct Interface {
    const char* name;
    int version;
    int method_count;
    const Message* methods;
    int event_count;
    const Message* events;
};
struct RegistryListener {
    void (*global)(void* data, void* registry, uint32_t name, const char* interface, uint32_t version);
    void (*global_remove)(void* data, void* registry, uint32_t name);
};
extern const Interface kContentType, kFeedback, kDesc, kInfo;
const Interface* const kNone[8] = {};
const Interface* const kGetType[] = {&kContentType, nullptr};
const Message kManagerRequests[] = {{"destroy", "", kNone}, {"get_surface_content_type", "no", kGetType}};
const Interface kManager = {"wp_content_type_manager_v1", 1, 2, kManagerRequests, 0, nullptr};
const Message kTypeRequests[] = {{"destroy", "", kNone}, {"set_content_type", "u", kNone}};
const Interface kContentType = {"wp_content_type_v1", 1, 2, kTypeRequests, 0, nullptr};
// color-management-v1 at version 1: the requests as far as get_surface_feedback, every event
const Interface* const kGetFeedback[] = {&kFeedback, nullptr};
const Message kColorRequests[] = {{"destroy", "", kNone},
                                  {"get_output", "no", kNone},
                                  {"get_surface", "no", kNone},
                                  {"get_surface_feedback", "no", kGetFeedback}};
const Message kColorEvents[] = {{"supported_intent", "u", kNone},
                                {"supported_feature", "u", kNone},
                                {"supported_tf_named", "u", kNone},
                                {"supported_primaries_named", "u", kNone},
                                {"done", "", kNone}};
const Interface kColor = {"wp_color_manager_v1", 1, 4, kColorRequests, 5, kColorEvents};
const Interface* const kGetDesc[] = {&kDesc};
const Message kFeedbackRequests[] = {{"destroy", "", kNone}, {"get_preferred", "n", kGetDesc}};
const Message kFeedbackEvents[] = {{"preferred_changed", "u", kNone}, {"preferred_changed2", "2uu", kNone}};
const Interface kFeedback = {"wp_color_management_surface_feedback_v1", 1, 2, kFeedbackRequests, 2, kFeedbackEvents};
const Interface* const kGetInfo[] = {&kInfo};
const Message kDescRequests[] = {{"destroy", "", kNone}, {"get_information", "n", kGetInfo}};
const Message kDescEvents[] = {{"failed", "us", kNone}, {"ready", "u", kNone}, {"ready2", "2uu", kNone}};
const Interface kDesc = {"wp_image_description_v1", 1, 2, kDescRequests, 3, kDescEvents};
const Message kInfoEvents[] = {{"done", "", kNone},
                               {"icc_file", "hu", kNone},
                               {"primaries", "iiiiiiii", kNone},
                               {"primaries_named", "u", kNone},
                               {"tf_power", "u", kNone},
                               {"tf_named", "u", kNone},
                               {"luminances", "uuu", kNone},
                               {"target_primaries", "iiiiiiii", kNone},
                               {"target_luminance", "uu", kNone},
                               {"target_max_cll", "u", kNone},
                               {"target_max_fall", "u", kNone}};
const Interface kInfo = {"wp_image_description_info_v1", 1, 0, nullptr, 11, kInfoEvents};
constexpr uint32_t kDisplayGetRegistry = 1, kRegistryBind = 0, kManagerDestroy = 0, kManagerGetType = 1,
                   kTypeSet = 1, kTypeGame = 3, kMarshalDestroy = 1, kColorDestroy = 0, kColorGetFeedback = 3,
                   kFeedbackGetPreferred = 1, kDescDestroy = 0, kDescGetInformation = 1, kTfPq = 11;

// what the image description's events tell
struct Desc {
    bool ready = false, failed = false, done = false;
    uint32_t tf = 0, reference = 0, target_max = 0;
};
using Fn = void (*)();
template <class... A>
Fn F(void (*f)(void*, void*, A...)) {
    return reinterpret_cast<Fn>(f);
}
const Fn kDescListener[] = {
    F(+[](void* d, void*, uint32_t, const char*) { static_cast<Desc*>(d)->failed = true; }),
    F(+[](void* d, void*, uint32_t) { static_cast<Desc*>(d)->ready = true; }),
    F(+[](void* d, void*, uint32_t, uint32_t) { static_cast<Desc*>(d)->ready = true; })};
using I = int32_t;
using U = uint32_t;
const Fn kInfoListener[] = {
    F(+[](void* d, void*) { static_cast<Desc*>(d)->done = true; }),
    F(+[](void*, void*, I fd, U) { close(fd); }),
    F(+[](void*, void*, I, I, I, I, I, I, I, I) {}),
    F(+[](void*, void*, U) {}),
    F(+[](void*, void*, U) {}),
    F(+[](void* d, void*, U tf) { static_cast<Desc*>(d)->tf = tf; }),
    F(+[](void* d, void*, U, U, U reference) { static_cast<Desc*>(d)->reference = reference; }),
    F(+[](void*, void*, I, I, I, I, I, I, I, I) {}),
    F(+[](void* d, void*, U, U max) { static_cast<Desc*>(d)->target_max = max; }),
    F(+[](void*, void*, U) {}),
    F(+[](void*, void*, U) {})};

// the calls, the display and the surface's color feedback, kept for ReadDisplayHdr
struct Client {
    void* (*marshal)(void*, uint32_t, const Interface*, uint32_t, uint32_t, ...) = nullptr;
    int (*add_listener)(void*, Fn*, void*) = nullptr;
    uint32_t (*version)(void*) = nullptr;
    void (*destroy)(void*) = nullptr;
    int (*roundtrip)(void*, void*) = nullptr;
    void* display = nullptr;
    void* queue = nullptr;     // the feedback's, and the descriptions asked through it
    void* feedback = nullptr;  // none without color-management-v1
    std::mutex lock;
};
Client g_client;
}  // namespace wl

void TagGameContent() {
    if (std::strcmp(SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "", "wayland")) return;
    SDL_PropertiesID props = SDL_GetWindowProperties(g_window);
    void* display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    void* surface = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    void* lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!display || !surface || !lib) return;
    auto sym = [&](const char* name) { return dlsym(lib, name); };
    auto marshal = reinterpret_cast<void* (*)(void*, uint32_t, const wl::Interface*, uint32_t, uint32_t, ...)>(
        sym("wl_proxy_marshal_flags"));  // libwayland 1.20 on
    auto add_listener = reinterpret_cast<int (*)(void*, wl::Fn*, void*)>(sym("wl_proxy_add_listener"));
    auto version = reinterpret_cast<uint32_t (*)(void*)>(sym("wl_proxy_get_version"));
    auto destroy = reinterpret_cast<void (*)(void*)>(sym("wl_proxy_destroy"));
    auto set_queue = reinterpret_cast<void (*)(void*, void*)>(sym("wl_proxy_set_queue"));
    auto create_wrapper = reinterpret_cast<void* (*)(void*)>(sym("wl_proxy_create_wrapper"));
    auto wrapper_destroy = reinterpret_cast<void (*)(void*)>(sym("wl_proxy_wrapper_destroy"));
    auto create_queue = reinterpret_cast<void* (*)(void*)>(sym("wl_display_create_queue"));
    auto queue_destroy = reinterpret_cast<void (*)(void*)>(sym("wl_event_queue_destroy"));
    auto roundtrip = reinterpret_cast<int (*)(void*, void*)>(sym("wl_display_roundtrip_queue"));
    auto flush = reinterpret_cast<int (*)(void*)>(sym("wl_display_flush"));
    auto registry_iface = static_cast<const wl::Interface*>(sym("wl_registry_interface"));
    if (!marshal || !add_listener || !version || !destroy || !set_queue || !create_wrapper || !wrapper_destroy ||
        !create_queue || !queue_destroy || !roundtrip || !flush || !registry_iface) {
        LOGI("Wayland: content type not set, libwayland-client lacks a call");
        dlclose(lib);
        return;
    }
    struct Found {
        decltype(marshal) bind;
        void* manager = nullptr;
        void* color = nullptr;
    } found{marshal};
    static const wl::RegistryListener listener = {
        [](void* data, void* registry, uint32_t name, const char* interface, uint32_t) {
            auto* f = static_cast<Found*>(data);
            for (auto [slot, iface] : {std::pair{&f->manager, &wl::kManager}, std::pair{&f->color, &wl::kColor}}) {
                if (*slot || std::strcmp(interface, iface->name)) continue;
                *slot = f->bind(registry, wl::kRegistryBind, iface, 1, 0, name, iface->name, 1u, nullptr);
            }
        },
        [](void*, void*, uint32_t) {}};
    void* queue = create_queue(display);
    void* wrapped = create_wrapper(display);
    set_queue(wrapped, queue);
    void* registry = marshal(wrapped, wl::kDisplayGetRegistry, registry_iface, version(wrapped), 0, nullptr);
    add_listener(registry, reinterpret_cast<wl::Fn*>(const_cast<wl::RegistryListener*>(&listener)), &found);
    roundtrip(display, queue);
    if (found.manager) {
        // kept for the window's life: the object's destruction would take the content type back to none
        void* type = marshal(found.manager, wl::kManagerGetType, &wl::kContentType, version(found.manager), 0,
                             nullptr, surface);
        marshal(type, wl::kTypeSet, nullptr, version(type), 0, wl::kTypeGame);
        set_queue(type, nullptr);
        marshal(found.manager, wl::kManagerDestroy, nullptr, version(found.manager), wl::kMarshalDestroy);
        flush(display);
        LOGI("Wayland: window marked as game content");
    } else {
        LOGI("Wayland: the compositor has no content-type-v1");
    }
    destroy(registry);
    wrapper_destroy(wrapped);
    if (found.color) {
        // the feedback kept on the private queue for ReadDisplayHdr, its preferred_changed events dropped there
        wl::Client& c = wl::g_client;
        c.marshal = marshal, c.add_listener = add_listener, c.version = version, c.destroy = destroy;
        c.roundtrip = roundtrip, c.display = display, c.queue = queue;
        c.feedback = marshal(found.color, wl::kColorGetFeedback, &wl::kFeedback, version(found.color), 0, nullptr,
                             surface);
        marshal(found.color, wl::kColorDestroy, nullptr, version(found.color), wl::kMarshalDestroy);
        ReadDisplayHdr();
    } else {
        LOGI("Wayland: the compositor has no color-management-v1");
        queue_destroy(queue);
    }
    // the library stays loaded: SDL holds it too, and the content type object lives on
}
#else
void TagGameContent() {}
#endif

}  // namespace

#if defined(__linux__) && !defined(__ANDROID__)
// the surface's preferred image description asked for again: its levels, when it is an HDR one (PQ), the display's
void ReadDisplayHdr() {
    wl::Client& c = wl::g_client;
    std::lock_guard lock(c.lock);
    if (!c.feedback) return;
    wl::Desc d;
    void* desc = c.marshal(c.feedback, wl::kFeedbackGetPreferred, &wl::kDesc, c.version(c.feedback), 0, nullptr);
    c.add_listener(desc, const_cast<wl::Fn*>(wl::kDescListener), &d);
    for (int i = 0; i < 4 && !d.ready && !d.failed; i++)
        if (c.roundtrip(c.display, c.queue) < 0) break;
    if (d.ready) {
        void* info = c.marshal(desc, wl::kDescGetInformation, &wl::kInfo, c.version(desc), 0, nullptr);
        c.add_listener(info, const_cast<wl::Fn*>(wl::kInfoListener), &d);
        for (int i = 0; i < 4 && !d.done; i++)
            if (c.roundtrip(c.display, c.queue) < 0) break;
        c.destroy(info);  // done is its destructor event: the proxy is the client's to free
    }
    c.marshal(desc, wl::kDescDestroy, nullptr, c.version(desc), wl::kMarshalDestroy);
    const bool hdr = d.done && d.tf == wl::kTfPq;
    const uint32_t paper = hdr ? d.reference : 0, peak = hdr ? d.target_max : 0;
    static bool told = false;
    if (!std::exchange(told, true) || paper != DisplayHdrPaperWhite() || peak != DisplayHdrPeak()) {
        if (hdr) LOGR("Wayland: the compositor's HDR levels: SDR white %u nits, peak %u nits", paper, peak);
        else LOGI("Wayland: the compositor's preferred image description is %s", d.done ? "not HDR" : "not known");
    }
    SetDisplayHdr(paper, peak);
}
#else
void ReadDisplayHdr() {}
#endif

namespace {
// this executable's path, empty when the system won't say
const std::filesystem::path& ExePath() {
    static const std::filesystem::path path = [] {
#ifdef _WIN32
        wchar_t p[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
        return n ? std::filesystem::path(p) : std::filesystem::path();
#elif defined(__APPLE__)
        char p[PATH_MAX] = {};
        uint32_t size = sizeof(p);
        if (_NSGetExecutablePath(p, &size) != 0) return std::filesystem::path();
        char real[PATH_MAX] = {};
        return std::filesystem::path(realpath(p, real) ? real : p);
#else
        char p[PATH_MAX] = {};
        ssize_t n = readlink("/proc/self/exe", p, sizeof(p) - 1);
        return n > 0 ? std::filesystem::path(std::string(p, size_t(n))) : std::filesystem::path();
#endif
    }();
    return path;
}
}  // namespace

std::filesystem::path ExeDir() {
#ifdef __ANDROID__
    // the app's own files: the game's in assets (the app's first screen puts them there), settings and saves
    static const std::filesystem::path dir = [] {
        const char* p = SDL_GetAndroidInternalStoragePath();
        return std::filesystem::path(p ? p : "/data/local/tmp");
    }();
#else
    static const std::filesystem::path dir =
        ExePath().empty() ? std::filesystem::current_path() : ExePath().parent_path();
#endif
    return dir;
}

int RunSelf(const std::vector<std::string>& args, const std::atomic<bool>* stop) {
    if (ExePath().empty()) return -1;
    const std::u8string exe = ExePath().u8string();
    std::vector<std::string> all{std::string(exe.begin(), exe.end())};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<const char*> argv;
    for (const std::string& a : all) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    SDL_Process* p = SDL_CreateProcess(argv.data(), false);
    if (!p) {
        LOGW("run: %s", SDL_GetError());
        return -1;
    }
    int code = -1;
    while (!SDL_WaitProcess(p, false, &code)) {
        if (stop && stop->load()) {
            SDL_KillProcess(p, true);
            SDL_WaitProcess(p, true, &code);
            code = -1;
            break;
        }
        SDL_Delay(50);
    }
    SDL_DestroyProcess(p);
    return code;
}

int Instance() { return g_instance; }
int PortArg() { return g_port; }
const std::string& JoinArg() { return g_join; }

void* Window() { return g_window; }
void* NativeWindow() {
#ifdef _WIN32
    if (g_window) return SDL_GetPointerProperty(SDL_GetWindowProperties(g_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
#endif
    return nullptr;
}

uint64_t LinuxWindow(bool* wayland) {
    *wayland = false;
#if defined(__linux__) && !defined(__ANDROID__)
    if (!g_window) return 0;
    const SDL_PropertiesID p = SDL_GetWindowProperties(g_window);
    if (const Sint64 x = SDL_GetNumberProperty(p, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)) return uint64_t(x);
    if (void* s = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr)) {
        *wayland = true;
        return uint64_t(uintptr_t(s));
    }
#endif
    return 0;
}

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

void ApplyDisplay() { PushUser(kUserApply, 0); }

void OpenFolder(const std::filesystem::path& dir) {
#ifdef _WIN32
    std::wstring cmd = L"explorer.exe \"" + dir.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#else
    // a file URL with what a path may hold escaped; the desktop opens it in its file manager
    std::string url = "file://";
    for (unsigned char c : dir.string()) {
        if (std::isalnum(c) || std::strchr("/-._~", c)) url += char(c);
        else {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%%%02X", c);
            url += hex;
        }
    }
    if (!SDL_OpenURL(url.c_str())) LOGE("open folder: %s", SDL_GetError());
#endif
}
void OpenGameWindow(bool apply) { PushUser(kUserOpen, apply); }

#ifndef _WIN32
// a relaunch execs in place: there is no window to hand over (kernel::Relaunch)
bool StartHandover() { return false; }
bool HandingOver() { return false; }
void FinishHandover() {}
#endif

void KeepFullscreenOnFocusLoss() { SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0"); }

bool Pump() {
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (!Handle(e)) return false;
    return true;
}

bool KeyDown(int vk) {
    if (vk <= 0 || vk > 0xFF) return false;
    // mouse buttons: 1 left, 2 right, 4 middle, 5 and 6 the side ones
    constexpr int kButton[7] = {0, SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, 0, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2};
    if (float tx, ty; vk == 1) {
        if (bool down; touch::Pointer(tx, ty, down)) return down;  // a tap on a frontend screen
    }
    if (vk < 7) return kButton[vk] && !g_touch_mouse && (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_MASK(kButton[vk]));
    const bool* keys = SDL_GetKeyboardState(nullptr);
    if (!keys) return false;
    if (vk == kVkShift) return keys[SDL_SCANCODE_LSHIFT] || keys[SDL_SCANCODE_RSHIFT];
    if (vk == kVkCtrl) return keys[SDL_SCANCODE_LCTRL] || keys[SDL_SCANCODE_RCTRL];
    if (vk == kVkAlt) return keys[SDL_SCANCODE_LALT] || keys[SDL_SCANCODE_RALT];
    SDL_Scancode sc = ScancodeOf()[size_t(vk)];
    return sc != SDL_SCANCODE_UNKNOWN && keys[sc];
}

bool Cursor(float& x, float& y, float& w, float& h) {
    if (bool down; g_window && touch::Pointer(x, y, down)) {  // a tap on a frontend screen
        int ww = 0, wh = 0;
        SDL_GetWindowSize(g_window, &ww, &wh);
        w = float(ww), h = float(wh);
        return x >= 0 && y >= 0 && x < w && y < h;
    }
    if (!g_window || g_touch_mouse || SDL_GetMouseFocus() != g_window) return false;
    int ww = 0, wh = 0;
    SDL_GetMouseState(&x, &y);
    SDL_GetWindowSize(g_window, &ww, &wh);
    w = float(ww), h = float(wh);
    return x >= 0 && y >= 0 && x < w && y < h;
}

void Post(uint32_t msg) { PushUser(kUserPost, msg); }

void TextInput(bool on) { PushUser(kUserText, on); }

void Quit() {
    SDL_Event e{};
    e.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&e);
}

void SetTitle(const std::wstring& title) {
    if (g_window) SDL_SetWindowTitle(g_window, Utf8(title).c_str());
}

bool Background() { return g_background.load(std::memory_order_relaxed); }

bool Focused() {
    if (!g_window) return false;
    SDL_WindowFlags f = SDL_GetWindowFlags(g_window);
    return (f & SDL_WINDOW_INPUT_FOCUS) && !(f & SDL_WINDOW_MINIMIZED);
}

// relative mode: the cursor hidden and held, the motion unaccelerated
void HoldMouse(bool hold) {
    g_mouse_held = hold;
    if (g_window) SDL_SetWindowRelativeMouseMode(g_window, hold);
}
// window thread: the desktop's pointer hidden over the game while the overlay draws one for both eyes (UiNewFrame)
void MatchCursor() {
    const bool hide = gpu::stereo::Wanted() != gpu::stereo::Output::kOff;
    if (hide == !SDL_CursorVisible()) return;
    if (hide) SDL_HideCursor();
    else SDL_ShowCursor();
}

bool Alert(const std::wstring& text, bool ask) {
    std::string title = Utf8(kGame.short_title), message = Utf8(text);
    if (!ask) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title.c_str(), message.c_str(), g_window);
        return false;
    }
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "No"},
        {0, 1, "Yes"},
    };
    SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, g_window, title.c_str(), message.c_str(), 2, buttons, nullptr};
    int chosen = 0;
    return SDL_ShowMessageBox(&box, &chosen) && chosen == 1;
}

Mode Desktop() {
    uint64_t d = g_desktop.load();
    if (!d) return {1280, 720};
    return {uint32_t(d >> 32), uint32_t(d)};
}

std::vector<Mode> DisplayModes() {
    std::vector<Mode> v;
    int n = 0;
    SDL_DisplayID d = TargetDisplay();
    if (SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(d, &n)) {
        for (int i = 0; i < n; i++) {
            Mode m{uint32_t(modes[i]->w), uint32_t(modes[i]->h)};
            if (std::find_if(v.begin(), v.end(), [&](const Mode& e) {
                    return e.width == m.width && e.height == m.height;
                }) == v.end())
                v.push_back(m);
        }
        SDL_free(modes);
    }
    if (v.empty()) v.push_back(Desktop());
#ifdef __ANDROID__
    // Android lists only the screen's own mode, as the surface is scaled by the system: the common heights below it,
    // at the screen's shape
    {
        const Mode desk = v.front();
        const uint32_t native = std::min(desk.width, desk.height), longer = std::max(desk.width, desk.height);
        for (uint32_t h : {2160u, 1440u, 1080u, 900u, 720u, 540u, 480u}) {
            if (h >= native) continue;
            uint32_t w = uint32_t(std::lround(double(longer) * h / native)) & ~1u;
            Mode m = desk.width >= desk.height ? Mode{w, h} : Mode{h, w};
            if (std::find_if(v.begin(), v.end(), [&](const Mode& e) { return e.width == m.width && e.height == m.height; }) == v.end())
                v.push_back(m);
        }
    }
#endif
    std::sort(v.begin(), v.end(), [](const Mode& a, const Mode& b) {
        return a.width != b.width ? a.width > b.width : a.height > b.height;
    });
    return v;
}

std::vector<std::string> Monitors() {
    std::vector<std::string> v;
    for (auto& [id, name] : NamedDisplays()) v.push_back(std::move(name));
    return v;
}

std::vector<const char*> VulkanExtensions() {
    Uint32 n = 0;
    const char* const* names = SDL_Vulkan_GetInstanceExtensions(&n);
    return names ? std::vector<const char*>(names, names + n) : std::vector<const char*>{};
}

void* AndroidJavaVm() {
#ifdef __ANDROID__
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    JavaVM* vm = nullptr;
    return env && env->GetJavaVM(&vm) == JNI_OK ? vm : nullptr;
#else
    return nullptr;
#endif
}

void* AndroidActivity() {
#ifdef __ANDROID__
    // SDL's is a local reference of the calling thread: a global one of it is kept
    static jobject activity = [] {
        JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        jobject local = static_cast<jobject>(SDL_GetAndroidActivity());
        jobject global = env && local ? env->NewGlobalRef(local) : nullptr;
        if (env && local) env->DeleteLocalRef(local);
        return global;
    }();
    return activity;
#else
    return nullptr;
#endif
}

void* VulkanLoaderProc() {
#ifdef __APPLE__
    return reinterpret_cast<void*>(SDL_Vulkan_GetVkGetInstanceProcAddr());
#else
    return nullptr;
#endif
}

#ifdef __ANDROID__
std::filesystem::path AndroidDir(int kind) {
    const char* p = kind == 2 ? SDL_GetAndroidExternalStoragePath() : kind == 3 ? SDL_GetAndroidCachePath() : nullptr;
    return p ? std::filesystem::path(p) : ExeDir();
}

std::vector<uint8_t> ReadApkAsset(const char* name) {
    std::vector<uint8_t> data;
    size_t size = 0;
    if (void* p = SDL_LoadFile(name, &size)) {  // a relative name is the APK's assets for SDL on Android
        data.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + size);
        SDL_free(p);
    }
    return data;
}
#endif

bool SurfacePaused() { return g_surface_paused.load(); }
void SurfaceReleased() { g_surface_released.store(true); }
uint32_t SurfaceLosses() { return g_surface_losses.load(); }

bool VulkanSurface(void* instance, void* surface) {
#ifdef __APPLE__
    // macOS: the surface is a Metal view SDL adds to the window, which AppKit shows only when added on the main
    // thread; the renderer starts on the title's, so the view is made on the window thread, waited for
    struct Make {
        VkInstance instance;
        VkSurfaceKHR* surface;
        bool ok;
    } make{static_cast<VkInstance>(instance), static_cast<VkSurfaceKHR*>(surface), false};
    if (!g_window) return false;
    const bool ran = SDL_RunOnMainThread(
        [](void* p) {
            auto* m = static_cast<Make*>(p);
            m->ok = SDL_Vulkan_CreateSurface(g_window, m->instance, nullptr, m->surface);
        },
        &make, true);
    if (!ran) LOGE("SDL: the Vulkan surface could not be made on the main thread: %s", SDL_GetError());
    return ran && make.ok;
#else
    return g_window && SDL_Vulkan_CreateSurface(g_window, static_cast<VkInstance>(instance), nullptr,
                                                static_cast<VkSurfaceKHR*>(surface));
#endif
}

void* MetalLayer() {
#ifdef __APPLE__
    // the view is added to the window, which AppKit shows only when it is made on the main thread
    struct Make {
        SDL_MetalView view;
    } make{nullptr};
    if (!g_window) return nullptr;
    if (!SDL_RunOnMainThread([](void* p) { static_cast<Make*>(p)->view = SDL_Metal_CreateView(g_window); }, &make,
                             true)) {
        LOGE("SDL: the Metal view could not be made on the main thread: %s", SDL_GetError());
        return nullptr;
    }
    return make.view ? SDL_Metal_GetLayer(make.view) : nullptr;
#else
    return nullptr;
#endif
}

void PixelSize(uint32_t& w, uint32_t& h) {
    int pw = 0, ph = 0;
    if (g_window) SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
    w = uint32_t(std::max(pw, 0));
    h = uint32_t(std::max(ph, 0));
}

float PixelDensity() { return g_window ? SDL_GetWindowPixelDensity(g_window) : 0.0f; }

void UiNewFrame() {
    ImGui_ImplSDL3_NewFrame();
    // the backend, opening no pads of its own (Manual), says there are none: ImGui would drop the pad keys the menu
    // feeds it (ui.cpp)
    ImGuiIO& io = ImGui::GetIO();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    // stereoscopic 3D: the overlay is laid out on an eye's picture as the display shows it and drawn over both, the
    // pointer with it (the desktop's is in one of them alone, MatchCursor). Where that is half the window
    // (OverlayShareX), the pointer goes over the whole of it as the mouse goes over the window
    const gpu::stereo::Output out = gpu::stereo::Wanted();
    const float ox = gpu::stereo::OverlayShareX(out), oy = gpu::stereo::OverlayShareY(out);
    const float ex = gpu::stereo::EyeShareX(out), ey = gpu::stereo::EyeShareY(out);
    io.MouseDrawCursor = out != gpu::stereo::Output::kOff && g_window && !g_mouse_held.load(std::memory_order_relaxed);
    // where the pointer's window coordinates land on the overlay
    float mouse_x = ox, mouse_y = oy;
    const ImVec2 fb = io.DisplayFramebufferScale;
    // VR: the menu on its floating panel (the backend draws the overlay into an image of the panel's own size), laid out
    // one layout unit to a pixel. The window's pointer means nothing there: the controllers' ray is the pointer (below)
    const bool panel = gpu::xr::PanelOn();
    if (panel) {
        io.DisplaySize = ImVec2(float(gpu::xr::kPanelWidth), float(gpu::xr::kPanelHeight));
        io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
        io.MouseDrawCursor = false;  // the controller's ray and a dot where it lands (Draw, ui.cpp)
    } else if (gpu::xr::Active()) {
        // VR theater mode: the overlay is laid out at the screen's own size, the picture's shape at the VR resolution's
        // height, whatever the render scale makes the picture (laid out on that, the menu followed the render scale's
        // percentage), and the frame buffer scale carries it into the picture. The window's own size is not the
        // SBS output's, so the shares above would lay the menu out at half the eye's width and cut it off.
        const float pw = float(gpu::xr::EyeWidth()), ph = float(gpu::xr::EyeHeight());
        const float h = gpu::xr::ContentHeight() ? float(gpu::xr::ContentHeight()) : ph;
        const float w = ph > 0 ? h * pw / ph : 0.0f;
        mouse_x = io.DisplaySize.x > 0 ? w / io.DisplaySize.x : 1.0f;
        mouse_y = io.DisplaySize.y > 0 ? h / io.DisplaySize.y : 1.0f;
        io.DisplaySize = ImVec2(w, h);
        io.DisplayFramebufferScale = ImVec2(w > 0 ? pw / w : 1.0f, h > 0 ? ph / h : 1.0f);
        static bool logged = false;
        if (!logged && w > 0) {
            logged = true;
            LOGI("overlay: VR screen laid out %.0fx%.0f for a %.0fx%.0f picture, the pointer's window position scaled %.3fx%.3f", w, h,
                 pw, ph, mouse_x, mouse_y);
        }
    } else {
        // the overlay is laid out on the eye's shape as the display shows it (the overlay share) and put into the eye's
        // picture (the eye's share): the frame buffer scale carries the layout the rest of the way, so the backend's
        // viewport and clip rectangles land in the eye's picture and not the whole window, which cut the menu in half
        io.DisplaySize.x *= ox;
        io.DisplaySize.y *= oy;
        io.DisplayFramebufferScale.x = fb.x * ex / ox;
        io.DisplayFramebufferScale.y = fb.y * ey / oy;
    }
    static ImGuiID seen = 0;
    for (ImGuiInputEvent& e : ImGui::GetCurrentContext()->InputEventsQueue) {
        if (e.EventId <= seen) continue;
        seen = e.EventId;
        if (e.Type != ImGuiInputEventType_MousePos || e.MousePos.PosX == -FLT_MAX) continue;
        if (panel) {
            e.MousePos.PosX = e.MousePos.PosY = -FLT_MAX;
            continue;
        }
        e.MousePos.PosX *= mouse_x;
        e.MousePos.PosY *= mouse_y;
    }
    // the controller's ray on the panel as a mouse: where it points, the trigger as the left button (a pull shorter than
    // a frame still clicks), a thumbstick as the wheel
    static bool pointer_down = false, held = false, scrolling = false, was_panel = false;
    static float held_x = 0.0f, held_y = 0.0f;
    static uint32_t pulls_seen = 0;
    if (panel) {
        const gpu::xr::PanelPointer p = gpu::xr::GetPanelPointer();
        // as a finger on a phone: the press waits to see where the drag goes. A tap clicks where it began, a drag mostly
        // sideways presses there and goes on (a slider takes it), one mostly vertical presses nothing but scrolls the page
        // (touch::FingerScrolling, which the page follows)
        const bool pulled = p.presses != std::exchange(pulls_seen, p.presses);
        if (pulled && !pointer_down && !held) {
            held = true;
            scrolling = false;
            held_x = p.x, held_y = p.y;
        }
        if (held) {
            if (!p.down) {
                if (!scrolling) {
                    io.AddMousePosEvent(held_x, held_y);
                    io.AddMouseButtonEvent(0, true);
                    io.AddMouseButtonEvent(0, false);
                }
                held = scrolling = false;
                touch::SetFingerScroll(false);
            } else if (!scrolling && p.on) {
                const float dx = p.x - held_x, dy = p.y - held_y;
                const float slop = 0.025f * float(gpu::xr::kPanelHeight);
                if (std::fabs(dx) > slop || std::fabs(dy) > slop) {
                    if (std::fabs(dy) > std::fabs(dx)) {
                        scrolling = true;
                        touch::SetFingerScroll(true);
                    } else {
                        io.AddMousePosEvent(held_x, held_y);
                        io.AddMouseButtonEvent(0, true);
                        pointer_down = true;
                        held = false;
                    }
                }
            }
        }
        // a drag the ray takes off the panel stays at the edge it left by (an invalid position would size a window being
        // resized down to its minimum)
        static float last_x = 0.0f, last_y = 0.0f;
        if (p.on) last_x = p.x, last_y = p.y;
        const bool hold_edge = !p.on && pointer_down && p.down;
        if (hold_edge)
            io.AddMousePosEvent(std::clamp(last_x, 0.0f, float(gpu::xr::kPanelWidth)),
                                std::clamp(last_y, 0.0f, float(gpu::xr::kPanelHeight)));
        else
            io.AddMousePosEvent(p.on ? p.x : -FLT_MAX, p.on ? p.y : -FLT_MAX);
        if (pointer_down && !p.down) {
            io.AddMouseButtonEvent(0, false);
            pointer_down = false;
        }
        if (p.on && std::fabs(p.scroll) > 0.0f) io.AddMouseWheelEvent(0.0f, p.scroll * 8.0f * io.DeltaTime);
    } else {
        if (pointer_down) io.AddMouseButtonEvent(0, false);
        // the ray's last spot is not the screen's pointer: without this the arrow stays where the ray left the panel
        if (was_panel) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        pointer_down = held = scrolling = false;
        // the flag is a finger's too (FeedUi): only the ray's own use of it ends here
        if (was_panel) touch::SetFingerScroll(false);
    }
    was_panel = panel;
}

#ifdef __ANDROID__
namespace {
// XBE_ECO (the app sets it when its files folder holds a file named eco): Android's performance hints (ADPF, API 33),
// so the CPU's clocks follow the work a frame needs against the frame's time instead of the load alone, and Pace
// sleeping to the frame's time instead of spinning its last 2 ms. The work a frame is the longer of the game thread's
// (from Pace to Pace, its wait left out) and the render thread's (gpu::g_render_busy_ns); both threads are in the
// session. libandroid's calls come by name, as the app runs from API 28
bool Eco() {
    static const bool on = std::getenv("XBE_ECO") != nullptr;  // in every build, as the app sets it
    return on;
}

struct Hint {
    using GetManager = void* (*)();
    using Create = void* (*)(void*, const int32_t*, size_t, int64_t);
    using Report = int (*)(void*, int64_t);
    using Target = int (*)(void*, int64_t);
    Report report = nullptr;
    Target target = nullptr;
    void* session = nullptr;
    int64_t target_ns = 0;
    bool tried = false;

    // the session, once the render thread has started; false while there is none
    bool Open(int64_t want_ns) {
        if (session) return true;
        if (tried) return false;
        const int render = gpu::g_render_tid.load(std::memory_order_relaxed);
        if (!render) return false;
        tried = true;
        void* lib = dlopen("libandroid.so", RTLD_NOW);
        auto get = lib ? reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager")) : nullptr;
        auto create = lib ? reinterpret_cast<Create>(dlsym(lib, "APerformanceHint_createSession")) : nullptr;
        report = lib ? reinterpret_cast<Report>(dlsym(lib, "APerformanceHint_reportActualWorkDuration")) : nullptr;
        target = lib ? reinterpret_cast<Target>(dlsym(lib, "APerformanceHint_updateTargetWorkDuration")) : nullptr;
        void* manager = get ? get() : nullptr;
        const int32_t tids[] = {int32_t(gettid()), int32_t(render)};
        session = manager && create && report && target ? create(manager, tids, 2, want_ns) : nullptr;
        if (session) {
            target_ns = want_ns;
            LOGI("eco: performance hints on, %.2f ms a frame", want_ns / 1e6);
        } else {
            LOGW("eco: no performance hints on this device (Android 13 and up), pacing alone");
        }
        return session != nullptr;
    }

    void Frame(int64_t want_ns, int64_t work_ns) {
        if (!Open(want_ns)) return;
        if (want_ns != target_ns) {
            target(session, want_ns);
            target_ns = want_ns;
        }
        if (work_ns > 0) report(session, work_ns);
    }
};
}  // namespace
#endif

void Pace(uint32_t vblanks) {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    uint32_t cap = Get().fps_cap;
    if (vblanks > 1) cap = cap ? std::min(cap, 60 / vblanks) : 60 / vblanks;
    auto now = clock::now();
#ifdef __ANDROID__
    if (Eco()) {
        static Hint hint;
        static clock::time_point work_from{};
        const uint64_t render = gpu::g_render_busy_ns.exchange(0, std::memory_order_relaxed);
        const int64_t game =
            work_from == clock::time_point{} ? 0
                                             : std::chrono::duration_cast<std::chrono::nanoseconds>(now - work_from).count();
        const uint32_t rate = cap ? cap : MonitorRefresh();
        hint.Frame(int64_t(1000000000ull / rate), std::max(game, int64_t(render)));
        if (cap) {
            auto period = std::chrono::nanoseconds(1000000000ull / cap);
            next += period;
            if (next < now - period) next = now;
            std::this_thread::sleep_until(next);
        } else {
            next = now;
        }
        work_from = clock::now();
        return;
    }
#endif
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    // with vsync, a cap of a whole number of refreshes a frame (60 on a 60 or 120 Hz screen) waits that many of the
    // screen's measured refreshes: a screen of 119.88 Hz otherwise drifts against a 60.000 timer, a frame's present
    // crossing a refresh every 15 s or so and showing for one refresh and three in place of two
    if (Vsync(Get())) {
        const double hz = MonitorHz(), refreshes = hz / cap, whole = std::round(refreshes);
        if (whole >= 1.0 && std::abs(refreshes - whole) < 0.05)
            period = std::chrono::nanoseconds(uint64_t(whole / hz * 1e9));
    }
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (clock::now() < next) std::this_thread::yield();
}

uint32_t MonitorRefresh() { return std::max(g_refresh.load(), 24u); }
double MonitorHz() { return g_refresh.load() >= 24 ? std::max(g_refresh_hz.load(), 24.0) : 24.0; }

void PaceMenu() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    auto now = clock::now();
    auto period = std::chrono::nanoseconds(1000000000ull / std::max(g_refresh.load(), 24u));
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (clock::now() < next) std::this_thread::yield();
}

}  // namespace app

namespace {

// "--name value" or "--name=value" at argv[i]; i steps past the value
const char* ArgValue(int argc, char** argv, int& i, const char* name) {
    const size_t n = std::strlen(name);
    if (std::strncmp(argv[i], name, n)) return nullptr;
    if (argv[i][n] == '=') return argv[i] + n + 1;
    if (argv[i][n] || i + 1 >= argc) return nullptr;
    return argv[++i];
}

#ifdef _WIN32
// a GUI program has no console of its own: started from a shell, print into that shell's (unless output is redirected)
void AttachParentConsole() {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), err = GetStdHandle(STD_ERROR_HANDLE);
    bool need_out = !out || out == INVALID_HANDLE_VALUE, need_err = !err || err == INVALID_HANDLE_VALUE;
    if (!(need_out || need_err) || !AttachConsole(ATTACH_PARENT_PROCESS)) return;
    if (need_out) std::freopen("CONOUT$", "w", stdout);
    if (need_err) std::freopen("CONOUT$", "w", stderr);
}
#endif

int Run(int argc, char** argv) {
    bool relaunched = false;
    std::string stereo;   // --stereo KEY (gpu/stereo.h kOutputs), Setup's choice: the setting from here on
    std::string gen_out;  // --make-shader-records PATH (gpu/shader_gen.h), the renderer's state with --gen-*
    gpu::shader_gen::Context gen;
    for (int i = 1; i < argc; i++) {
        if (const char* v = ArgValue(argc, argv, i, "--make-shader-records")) gen_out = v;
        else if (const char* v = ArgValue(argc, argv, i, "--gen-rtfmt")) gen.rtfmt = uint32_t(std::atoi(v));
        else if (const char* v = ArgValue(argc, argv, i, "--gen-samples")) gen.samples = uint32_t(std::max(1, std::atoi(v)));
        else if (!std::strcmp(argv[i], "--gen-tess")) gen.tess = true;
        else if (!std::strcmp(argv[i], "--gen-vrs")) gen.vrs = true;
        else if (const char* v = ArgValue(argc, argv, i, "--instance")) app::g_instance = std::clamp(std::atoi(v), 0, 8);
        else if (const char* v = ArgValue(argc, argv, i, "--port")) app::g_port = std::clamp(std::atoi(v), 0, 65535);
        else if (const char* v = ArgValue(argc, argv, i, "--join")) app::g_join = v;
        else if (const char* v = ArgValue(argc, argv, i, "--stereo")) stereo = v;
        else if (!std::strcmp(argv[i], "--vr")) gpu::xr::Enable();  // VR theater mode through OpenXR
        else if (!std::strcmp(argv[i], "--relaunched")) relaunched = true;
    }
    // XBE_VR=1: the same, for where there are no arguments (the Android app sets it on a headset)
    if (const char* vr = diag::Env("XBE_VR"); vr && *vr == '1') gpu::xr::Enable();
#ifdef _WIN32
    AttachParentConsole();
    timeBeginPeriod(1);  // Sleep(1) a millisecond, for Pace
    // each keyboard its own device, for the players' keyboards (input.h), as Linux has them; Windows' own messages
    // tell them all as one
    SDL_SetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD, "1");
#endif
    app::InstallCrashHandler();
    // one log a session: a relaunch into another image carries on its predecessor's
    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    if (!gen_out.empty()) log += "-shadergen";
    logx::Init((app::StateDir() / "logs").string(), log, relaunched);
    if (gen_out.empty()) app::MoveOldData();
    app::Load();
    // not again in an image relaunched into, which starts with these arguments: the menu may have changed it since. On a
    // first run nothing is saved before the welcome screen, whose absence of a settings file it goes by
    if (!stereo.empty() && (!relaunched || app::FirstRun())) {
        const gpu::stereo::Output o = gpu::stereo::Parse(stereo);
        app::Get().stereo_output = gpu::stereo::kOutputs[int(o)].key;
        if (!app::FirstRun()) app::Save();
    }
    if (app::kGame.init) app::kGame.init();
    // the records the disc's static push buffers make, written to gen_out, and no more: no window, no title
    if (!gen_out.empty()) {
        app::GameFiles game;
        const int code = app::FindGame(game) && kernel::LoadTitleImage(std::move(game.xbe), IMAGE_XBE)
                             ? gpu::shader_gen::Run(std::u8string(gen_out.begin(), gen_out.end()), gen)
                             : 1;
        logx::Flush();
        std::_Exit(code);
    }
    SDL_SetHint(SDL_HINT_APP_NAME, app::Utf8(app::kGame.title).c_str());
#ifdef __ANDROID__
    // the back button comes as a key (Escape, the menu), the screen stays landscape, and fingers are fingers: ImGui takes
    // the menu's taps as SDL's own mouse it makes from them
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGE("SDL: no video: %s", SDL_GetError());
        app::Alert(L"The game window could not open (" + std::wstring(SDL_GetError(), SDL_GetError() + std::strlen(SDL_GetError())) + L").");
        return 1;
    }
#ifdef __ANDROID__
    // the render thread lets go of the surface before the app goes into the background (the renderer's ResizeSwap),
    // waited for here, as the app pauses
    SDL_AddEventWatch(
        [](void*, SDL_Event* e) {
            if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
                app::g_surface_released = false;
                app::g_surface_paused = true;
                app::g_surface_losses++;
                for (int i = 0; i < 100 && !app::g_surface_released.load(); i++) SDL_Delay(5);
            } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
                app::g_surface_paused = false;
            }
            return true;
        },
        nullptr);
#endif
    app::StoreDesktop();
    if (relaunched && !logx::kVerbose) LOGR("Relaunched: %s", IMAGE_XBE);
    else app::LogSystem();

    app::GameFiles game;
    if (!app::FindGame(game)) return 1;
    app::MountMods();

    const bool welcome = app::FirstRun() && app::kGame.welcome;
    const bool handover = app::StartHandover();

    app::g_user = SDL_RegisterEvents(1);
    std::wstring title = app::kGame.title;
    if (app::Instance()) title += L" [" + std::to_wstring(app::Instance()) + L"]";
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifdef __ANDROID__
    flags |= SDL_WINDOW_FULLSCREEN;
#endif
#ifdef __APPLE__
    // Vulkan on macOS is MoltenVK: the copy beside the game (tools/build.sh puts it there), else wherever the
    // system finds one; without it the window is made for OpenGL
    if (gpu::RendererName() == "vulkan") {
        const std::filesystem::path molten = app::ExeDir() / "libMoltenVK.dylib";
        std::error_code ec;
        const bool beside = std::filesystem::exists(molten, ec);
        if (!SDL_Vulkan_LoadLibrary(beside ? molten.string().c_str() : nullptr)) {
            LOGW("SDL: no Vulkan library (%s): drawing with OpenGL", SDL_GetError());
            gpu::ForceRenderer("opengl");
        } else {
            LOGR("Vulkan: %s", beside ? molten.string().c_str() : "the system's library");
        }
    }
#endif
#if defined(__ANDROID__) || defined(_WIN32)
    // asked before the window is made, which is for one API: a device Vulkan can't draw on gets OpenGL (ES on Android)
    if (gpu::RendererName() == "vulkan" && !gpu::VulkanUsable()) {
        LOGW("vulkan: unavailable, drawing with OpenGL");
        gpu::ForceRenderer("opengl");
    }
#endif
#ifdef __APPLE__
    if (gpu::RendererName() == "metal")
        app::g_window = SDL_CreateWindow(app::Utf8(title).c_str(), 1280, 720, flags | SDL_WINDOW_METAL);
#endif
    // the OpenGL renderer's window is an OpenGL one (a window is made for one API): a GL 4.0 core context's
    // framebuffer, double buffered, no depth of its own (gpu/opengl.cpp draws into its own targets)
    if (!app::g_window && gpu::RendererName() == "opengl") {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            gpu::kGlEs ? SDL_GL_CONTEXT_PROFILE_ES : SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, gpu::kGlMajor);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, gpu::kGlMinor);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
        app::g_window = SDL_CreateWindow(app::Utf8(title).c_str(), 1280, 720, flags | SDL_WINDOW_OPENGL);
        if (!app::g_window) LOGW("SDL: no OpenGL window (%s), opening one for Vulkan", SDL_GetError());
    }
    if (!app::g_window)
        app::g_window = SDL_CreateWindow(app::Utf8(title).c_str(), 1280, 720, flags | SDL_WINDOW_VULKAN);
    if (!app::g_window) {
        LOGE("SDL: no window: %s", SDL_GetError());
        app::Alert(L"The game window could not open, see the log: " + std::filesystem::path(logx::Path()).wstring());
        return 1;
    }
#ifndef _WIN32
    // Windows' window class has the exe's icon (app/icon/icon.rc); elsewhere the window gets it here
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(app::kIconSize, app::kIconSize, SDL_PIXELFORMAT_RGBA32,
            const_cast<uint8_t*>(app::kIcon), app::kIconSize * 4)) {
        SDL_SetWindowIcon(app::g_window, icon);
        SDL_DestroySurface(icon);
    }
#endif
    app::TagGameContent();
    app::StoreDesktop();
    app::ApplyNow();
    // handed over, the window stays hidden until the new instance's first frames (OpenGameWindow); Windows alone
    if (!handover) SDL_ShowWindow(app::g_window);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    app::UiFont();
    // the renderer's thread starts each frame: the cursor's shape is set on the window thread alone
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ImGui_ImplSDL3_InitForVulkan(app::g_window);
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);  // the menu feeds its own (ui.cpp)
#ifdef __APPLE__
    // ImGui ends its frame on the renderer's thread, and the backend's text input calls (SDL_StopTextInput) remove
    // an NSView there: AppKit throws off the main thread (crash in ImGui::EndFrame). Run them on the main thread.
    g_imgui_ime = ImGui::GetPlatformIO().Platform_SetImeDataFn;
    ImGui::GetPlatformIO().Platform_SetImeDataFn = [](ImGuiContext* ctx, ImGuiViewport* vp, ImGuiPlatformImeData* data) {
        struct Call { ImGuiContext* ctx; ImGuiViewport* vp; ImGuiPlatformImeData data; };
        SDL_RunOnMainThread([](void* p) {
            std::unique_ptr<Call> c(static_cast<Call*>(p));
            g_imgui_ime(c->ctx, c->vp, &c->data);
        }, new Call{ctx, vp, *data}, false);
    };
#endif

    input::Init();
    app::AddInputDevices();
    touch::Init();
    if (app::kGame.window) app::kGame.window(app::g_window);
    if (!app::RunWelcome()) {
        logx::Flush();
        kernel::Shutdown(0);
    }
    std::string hdd = app::Instance() > 1 ? "hdd" + std::to_string(app::Instance()) : "hdd";
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::DataDir() / hdd).string())) {
        app::Alert(L"The game failed to start, see the log: " + std::filesystem::path(logx::Path()).wstring());
        return 1;
    }

    for (;;) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, 100) && !app::Handle(e)) break;
        app::MatchCursor();
    }
    logx::Flush();
    kernel::Shutdown(0);
    return 0;
}

}  // namespace

#ifdef _WIN32
// the arguments in UTF-8, as main has them elsewhere
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 0; wide && i < argc; i++) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string a(size_t(std::max(n, 1)), '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, a.data(), n, nullptr, nullptr);
        a.resize(std::strlen(a.c_str()));
        args.push_back(std::move(a));
    }
    if (wide) LocalFree(wide);
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    return Run(int(args.size()), argv.data());
}
#else
int main(int argc, char** argv) { return Run(argc, argv); }
#endif
