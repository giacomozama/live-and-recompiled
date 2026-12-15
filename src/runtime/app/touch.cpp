// The on-screen controller for phones and tablets: two sticks that appear where a thumb lands (the left one on the
// left of the screen, the right one anywhere else free), A B X Y, black and white, the triggers and Start (a frontend screen has Back and
// an Options button that opens the menu). Its report goes to the first player while no controller drives that
// player; a controller plugged in hides it, the menu hides it too (its own taps are ImGui's, from the mouse SDL makes
// of them).
//
// The layout is in the overlay's units (ImGui's display size, the window's size in points, which SDL's finger
// positions are fractions of), sized by the screen's short side so it is the same under the thumbs on any screen.
#include "app/touch.h"

#ifdef __ANDROID__

#include <SDL3/SDL.h>
#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

#include "app/app.h"
#include "core/input.h"
#include "kernel/kernel.h"

namespace touch {

namespace {

// the controls: the pad's digital buttons by their bit, the analog ones (A B X Y black white LT RT) after them
enum Control : int {
    kUp, kDown, kLeft, kRight, kStart, kBack,
    kA = 8, kB, kX, kY, kBlack, kWhite, kLt, kRt,
    kMenu = 16, kControls,
    kLeftStick = 32, kRightStick, kSwipe, kFire, kCrouch,  // kSwipe: a finger on a frontend screen, which drags or taps
    // kFire: a second finger on the right half while the aim thumb is down: RT, for as long as it is held
    // kCrouch: a finger that landed on the crouch corner: RT (single player's duck) until it leaves, then it is the left stick
};

struct Button {
    int control;
    const char* label;
    float x, y, r;  // centre and radius, in the layout's units
    float hw = 0;   // a pill: half its width, r its half height; 0 a circle
};

struct Finger {
    SDL_FingerID id = 0;
    int control = -1;  // a button, a stick, -1 free
    float x0 = 0, y0 = 0, x = 0, y = 0;  // where it landed and where it is, in points
    bool moved = false;      // a swipe: it went past a tap's reach
    bool turned = false;     // a swipe: it already took its one step across
    uint64_t down_ms = 0;
    bool fire = false;       // an aim thumb that landed on the heels of a tap: it holds RT too
    float lx = 0, ly = 0;    // the camera thumb: where it was at its last step
    bool latched = false;    // the left thumb began on the crouch corner: it ducks until it lifts
};

std::mutex g_lock;
Finger g_fingers[10];
float g_w = 0, g_h = 0;  // the window, in points, as of the last finger
bool g_shown = false;
bool (*g_menu_query)() = nullptr;
bool (*g_back_query)() = nullptr;
bool (*g_match_query)() = nullptr;
void (*g_look_sink)(int, int) = nullptr;
bool (*g_melee_query)() = nullptr;
int (*g_cover_query)() = nullptr;
// a tap on a frontend screen: where, and when (SDL_GetTicks)
// (atomics, not under g_lock: Pointer is read by app::KeyDown from inside input's own lock, while Handle holds g_lock and
// asks input, so a lock in Pointer would be taken in the other order)
std::atomic<float> g_tap_x{0}, g_tap_y{0};
std::atomic<uint64_t> g_tap_ms{0};
std::atomic<bool> g_tap_set{false};
// a pinch on a frontend screen: the fingers' distance when the second landed, and whether it shrank enough (Back, held
// for kClickMs from g_back_ms)
float g_pinch_d0 = 0;
bool g_pinch_done = false;
uint64_t g_back_ms = 0;
uint64_t g_tap_up_ms = 0;  // when an aim thumb last lifted from a tap, for a double tap to catch
constexpr uint64_t kDoubleMs = 300;
uint64_t g_fire_ms = 0;  // when a fire finger last landed: RT stays down for a tap's moment
bool g_back_set = false;
// LT toggled by a pinch in play (spread: on, closed: off), and the fingers' distance when the second landed
bool g_zoom = false, g_zoom_done = true;
float g_zoom_d0 = 0;
constexpr uint64_t kTapMs = 500, kClickMs = 150, kHoldMs = 700;

constexpr ImU32 kFill = IM_COL32(255, 255, 255, 40), kPressed = IM_COL32(255, 255, 255, 110),
                kLine = IM_COL32(255, 255, 255, 90), kText = IM_COL32(255, 255, 255, 170);

// over a movie or a load: nothing drawn, taps only
int CoverKind() { return g_cover_query ? g_cover_query() : 0; }
bool Covered() { return CoverKind() == 1 || CoverKind() == 2; }
// a cutscene: nothing drawn, and any finger held is a button held, which skips it
bool Cutscene() { return CoverKind() == 3; }

// a frontend screen: swipes and taps, and only the menu button drawn
bool MenuScreen() { return Covered() || (g_menu_query && g_menu_query()); }

// the unit everything is measured in, a tenth of the short side
float Unit(float w, float h) { return std::min(w, h) / 10; }

// the crouch corner is there in single player's play with no melee weapon out (a match's posture is B)
bool CrouchCorner() {
    return !MenuScreen() && !Cutscene() && !(g_match_query && g_match_query()) && !(g_melee_query && g_melee_query());
}

// a finger that ducks: one that began on the corner, on it or on its way to the stick
bool Ducking(const Finger& f) {
    if (!CrouchCorner()) return false;
    return f.control == kCrouch || (f.control == kLeftStick && f.latched);
}

// the buttons where they sit on a w by h screen
std::vector<Button> Layout(float w, float h) {
    float u = Unit(w, h);
    // a frontend screen keeps Back (B) and Menu
    // the Options pill; a frontend screen keeps it and a Back arrow in the top left corner
    const Button options = {kMenu, "Options", w / 2, 0.7f * u, 0.45f * u, 1.25f * u};
    if (Covered() || Cutscene()) return {};
    if (MenuScreen()) return {{kB, "", 0.9f * u, 0.9f * u, 0.55f * u}, options};
    float cx = w - 2.3f * u, cy = h - 2.3f * u;  // the face buttons' diamond
    std::vector<Button> buttons = {
        {kA, "A", cx, cy + 1.0f * u, 0.62f * u},
        {kB, "B", cx + 1.0f * u, cy, 0.62f * u},
        {kX, "X", cx - 1.0f * u, cy, 0.62f * u},
        {kY, "Y", cx, cy - 1.0f * u, 0.62f * u},
        {kStart, "Pause", 2.0f * u, 0.9f * u, 0.45f * u, 1.25f * u},
    };
    // single player ducks on RT, which a melee weapon in hand swings: the corner under the left thumb ducks with it
    if (CrouchCorner()) buttons.push_back({kCrouch, "Duck", 0.8f * u, h - 0.8f * u, 0.55f * u});
    if (g_match_query && g_match_query()) {  // Black and White are a match's
        buttons.push_back({kWhite, "W", cx - 1.6f * u, cy - 2.0f * u, 0.45f * u});
        buttons.push_back({kBlack, "Bk", cx + 0.2f * u, cy - 2.4f * u, 0.45f * u});
    }
    return buttons;
}

// the stick that appears under a thumb landing at x, y: the left one in the lower left, the right one elsewhere
int StickAt(float x, float y, float w, float h) { return x < w * 0.4f && y > h * 0.5f ? kLeftStick : kRightStick; }

// shown while no controller drives the first player and the menu is shut
bool Shown() { return !input::Has(0, input::Kind::Controller) && !kernel::Held(); }


// the two fingers on a frontend screen, null when there are not two
bool Pair(const Finger*& a, const Finger*& b) {
    a = b = nullptr;
    for (const Finger& f : g_fingers) {
        if (f.control != kSwipe) continue;
        if (!a) a = &f;
        else if (!b) b = &f;
        else return false;
    }
    return b != nullptr;
}

float Apart(const Finger& a, const Finger& b) { return std::hypot(a.x - b.x, a.y - b.y); }

bool PlayFinger(const Finger& f) { return f.control == kLeftStick || f.control == kRightStick || f.control == kFire; }

// the two fingers in play, null when there are not two
bool PlayPair(const Finger*& a, const Finger*& b) {
    a = b = nullptr;
    for (const Finger& f : g_fingers) {
        if (!PlayFinger(f)) continue;
        if (!a) a = &f;
        else if (!b) b = &f;
        else return false;
    }
    return b != nullptr;
}

// the zoom is play's: a menu, a cutscene, a load, the settings menu or no touch controller drop it
void DropZoom() {
    if (!g_shown || MenuScreen() || Cutscene()) g_zoom = false;
}

Finger* Find(SDL_FingerID id) {
    for (Finger& f : g_fingers)
        if (f.control != -1 && f.id == id) return &f;
    return nullptr;
}

// how far the left thumb goes from where it landed for the full throw
float Range(float u) { return u * 1.33f; }

// the resting stick's area, where the drag from the crouch corner turns into the stick
bool InStickArea(float x, float y) {
    const float u = Unit(g_w, g_h);
    return std::hypot(x - 2.6f * u, y - (g_h - 2.6f * u)) <= Range(u);
}

// the camera thumb is a mouse: its drag is relative motion, in the counts a mouse sends (the game's mouse look turns
// the camera by them). A unit of drag (a tenth of the short side) is this many counts, 0.04 degrees each at the
// mouse's sensitivity setting: a swipe across the short side turns about a half turn
constexpr float kCountsPerUnit = 300.0f;
// events come in uneven bursts and the game reads once a frame, so the drag waits in a pool that Merge lets out as an
// exponential ease of this many seconds (a drag stops this long after the finger does)
constexpr float kLookEase = 0.035f;
float g_pool_x = 0, g_pool_y = 0;  // counts not let out yet
float g_rest_x = 0, g_rest_y = 0;  // the fractions of a count let out so far
uint64_t g_pool_us = 0;            // when Merge last let some out

// a stick's deflection, -1 to 1 each way, y up
void Deflection(const Finger& f, float& x, float& y) {
    float range = Range(Unit(g_w, g_h));
    x = (f.x - f.x0) / range;
    y = (f.y0 - f.y) / range;
    float len = std::sqrt(x * x + y * y);
    if (len > 1) x /= len, y /= len;
}

int16_t Axis(float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767); }

}  // namespace

// the prompts follow the last input used, and with no controller that is the keyboard's: a finger is a pad's
void Init() {
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");
    input::Used(0, input::Source::Controller);
}

void SetMenuQuery(bool (*query)()) { g_menu_query = query; }
void SetBackQuery(bool (*query)()) { g_back_query = query; }
void SetMatchQuery(bool (*query)()) { g_match_query = query; }
void SetLookSink(void (*sink)(int, int)) { g_look_sink = sink; }
void SetMeleeQuery(bool (*query)()) { g_melee_query = query; }

bool Active(int port) {
    if (port != 0) return false;
    std::lock_guard lock(g_lock);
    return g_shown || Shown();
}
void SetCoverQuery(int (*query)()) { g_cover_query = query; }

bool Pointer(float& x, float& y, bool& down) {
    if (!g_tap_set.load()) return false;
    const uint64_t age = SDL_GetTicks() - g_tap_ms.load();
    if (age > kHoldMs) return g_tap_set.store(false), false;
    x = g_tap_x.load(), y = g_tap_y.load();
    down = age < kClickMs;
    return true;
}

bool Handle(const void* sdl_event, int& wheel, bool& horizontal) {
    wheel = 0;
    horizontal = false;
    const SDL_Event& e = *static_cast<const SDL_Event*>(sdl_event);
    if (e.type != SDL_EVENT_FINGER_DOWN && e.type != SDL_EVENT_FINGER_MOTION && e.type != SDL_EVENT_FINGER_UP &&
        e.type != SDL_EVENT_FINGER_CANCELED)
        return false;
    int w = 0, h = 0;
    SDL_GetWindowSize(static_cast<SDL_Window*>(app::Window()), &w, &h);
    std::lock_guard lock(g_lock);
    g_w = float(w);
    g_h = float(h);
    g_shown = Shown();
    float x = e.tfinger.x * g_w, y = e.tfinger.y * g_h;
    if (e.type == SDL_EVENT_FINGER_DOWN) input::Used(0, input::Source::Controller);
    DropZoom();
    if (!g_shown) {
        for (Finger& f : g_fingers) f.control = -1;
        return false;
    }
    if (!MenuScreen())  // a swipe cut short by the screen changing
        for (Finger& f : g_fingers)
            if (f.control == kSwipe) f.control = -1;
    if (e.type == SDL_EVENT_FINGER_DOWN) {
        Finger* f = std::find_if(std::begin(g_fingers), std::end(g_fingers), [](const Finger& f) { return f.control == -1; });
        if (f == std::end(g_fingers)) return false;
        const bool menu_screen = MenuScreen();
        *f = {e.tfinger.fingerID, menu_screen ? kSwipe : StickAt(x, y, g_w, g_h), x, y, x, y, false, false, SDL_GetTicks()};
        f->lx = x, f->ly = y;
        for (const Button& b : Layout(g_w, g_h)) {
            // a little past the drawn circle: thumbs land wide
            float r = b.r * 1.25f;
            const float dx = std::max(std::fabs(x - b.x) - std::max(b.hw - b.r, 0.0f), 0.0f);
            if (dx * dx + (y - b.y) * (y - b.y) <= r * r) f->control = b.control;
        }
        if (const Finger *a, *b; f->control == kSwipe && Pair(a, b)) {
            // the second finger: a pinch, not a drag or a tap
            for (Finger& g : g_fingers)
                if (g.control == kSwipe) g.moved = true;
            g_pinch_d0 = Apart(*a, *b), g_pinch_done = false;
        }
        if (f->control == kRightStick) {  // the aim thumb is down already: this finger fires
            for (const Finger& g : g_fingers)
                if (&g != f && g.control == kRightStick) f->control = kFire, g_fire_ms = SDL_GetTicks();
            // tap, then touch again and stay: this thumb aims and holds RT, for a bat swing or an uzi
            if (f->control == kRightStick && g_tap_up_ms && SDL_GetTicks() - g_tap_up_ms < kDoubleMs) f->fire = true;
            g_tap_up_ms = 0;
        }
        if (const Finger *a, *b; PlayFinger(*f) && PlayPair(a, b)) g_zoom_d0 = Apart(*a, *b), g_zoom_done = false;
        return f->control == kMenu;
    }
    Finger* f = Find(e.tfinger.fingerID);
    if (!f) return false;
    f->x = x;
    f->y = y;
    // dragged from the corner into the stick's area: the finger is the left stick from there (no movement before), and
    // keeps ducking until it lifts
    if (f->control == kCrouch && e.type == SDL_EVENT_FINGER_MOTION && InStickArea(x, y)) {
        f->control = kLeftStick, f->latched = true;
        f->x0 = x, f->y0 = y;
    }
    // the camera thumb: how far it moved since its last step, as mouse counts (the whole ones go on, the rest waits)
    if (f->control == kRightStick && e.type == SDL_EVENT_FINGER_MOTION && g_look_sink && !Cutscene()) {
        const float k = kCountsPerUnit / Unit(g_w, g_h);
        g_pool_x += (x - f->lx) * k, g_pool_y += (y - f->ly) * k;
        f->lx = x, f->ly = y;
    }
    // a pinch in play: spreading holds LT (zoom in) and must start with the fingers close together, closing lets it go
    if (const Finger *a, *b; e.type == SDL_EVENT_FINGER_MOTION && !g_zoom_done && PlayFinger(*f) && PlayPair(a, b)) {
        const float u = Unit(g_w, g_h), d = Apart(*a, *b);
        if (g_zoom_d0 < 8.0f * u && d > g_zoom_d0 + 1.5f * u) g_zoom = true, g_zoom_done = true;
        else if (g_zoom_d0 > 3.0f * u && d < g_zoom_d0 * 0.75f) g_zoom = false, g_zoom_done = true;
    }
    if (const Finger *a, *b; f->control == kSwipe && Pair(a, b)) {
        // closing in by a quarter, from a hand's width or so apart: Back
        if (!g_pinch_done && e.type == SDL_EVENT_FINGER_MOTION && g_pinch_d0 > 1.5f * Unit(g_w, g_h) &&
            Apart(*a, *b) < g_pinch_d0 * 0.75f) {
            g_pinch_done = true;
            g_back_ms = SDL_GetTicks(), g_back_set = true;
        }
    } else if (f->control == kSwipe) {
        const float u = Unit(g_w, g_h);
        float dx = x - f->x0, dy = y - f->y0;
        if (!f->moved && dx * dx + dy * dy > 0.35f * u * 0.35f * u) f->moved = true;
        // a notch for each unit of drag along the way it goes most; the anchor follows by what was taken
        if (e.type == SDL_EVENT_FINGER_MOTION && f->moved) {
            const bool vertical = std::fabs(dy) >= std::fabs(dx);
            horizontal = !vertical;
            float& d = vertical ? dy : dx;
            const float step = 0.9f * u;
            while (std::fabs(d) >= step) {
                const float s = d < 0 ? -1.0f : 1.0f;
                // across, a drag is one step however far it flings (a page, a picture); along, a notch each unit
                if (vertical || !f->turned) wheel += int(s) * 120;  // up and left go on, as a drag moves the page the other way
                if (!vertical) f->turned = true;
                (vertical ? f->y0 : f->x0) += s * step;
                d -= s * step;
            }
        } else if (e.type == SDL_EVENT_FINGER_UP && !f->moved && SDL_GetTicks() - f->down_ms < kTapMs) {
            g_tap_x = x, g_tap_y = y, g_tap_ms = SDL_GetTicks(), g_tap_set = true;  // the flag last
        }
    }
    if (f->control == kRightStick && e.type == SDL_EVENT_FINGER_UP && !f->fire) {  // a short, still touch is a tap
        const float u = Unit(g_w, g_h);
        if (SDL_GetTicks() - f->down_ms < kDoubleMs && std::hypot(x - f->x0, y - f->y0) < 0.35f * u) {
            g_tap_up_ms = SDL_GetTicks();
            // with a melee weapon in hand the tap itself is the swing, on the lift: a look drag starts as a touch too
            if (g_melee_query && g_melee_query()) g_fire_ms = g_tap_up_ms;
        }
    }
    const bool was_pair = f->control == kSwipe && g_pinch_d0 > 0;
    if (e.type != SDL_EVENT_FINGER_MOTION) f->control = -1;
    // a finger left alone after a pinch starts its drag from where it is
    if (was_pair && e.type != SDL_EVENT_FINGER_MOTION)
        for (Finger& g : g_fingers)
            if (g.control == kSwipe) g.x0 = g.x, g.y0 = g.y;
    return false;
}

void Merge(int port, input::Pad& pad) {
    if (port != 0) return;
    std::lock_guard lock(g_lock);
    if (!Shown()) g_zoom = false;
    // the camera thumb's pool: an ease's share of it goes to the game each poll
    {
        const uint64_t now = SDL_GetTicksNS() / 1000;
        const float dt = std::min(float(now - g_pool_us) * 1e-6f, 0.1f);
        g_pool_us = now;
        if (!Shown() || Cutscene() || !g_look_sink) {
            g_pool_x = g_pool_y = g_rest_x = g_rest_y = 0;
        } else if (g_pool_x != 0 || g_pool_y != 0) {
            const float share = 1.0f - std::exp(-dt / kLookEase);
            float ox = g_pool_x * share, oy = g_pool_y * share;
            g_pool_x -= ox, g_pool_y -= oy;
            ox += g_rest_x, oy += g_rest_y;
            const int dx = int(ox), dy = int(oy);
            g_rest_x = ox - float(dx), g_rest_y = oy - float(dy);
            if (dx || dy) g_look_sink(dx, dy);
        }
    }
    if (!g_shown && !Shown()) return;
    DropZoom();
    pad.connected = true;
    if (g_zoom) pad.analog[kLt - kA] = 0xFF;
    // Back (the arrow or a pinch): B, or the pad's Back where it asks to quit
    auto back = [&] {
        if (g_back_query && g_back_query()) pad.buttons |= 1 << kBack;
        else pad.analog[kB - kA] = 0xFF;
    };
    // a tap over a movie is A, which skips it
    if (g_tap_set && SDL_GetTicks() - g_tap_ms.load() < kClickMs && CoverKind() == 1) pad.analog[0] = 0xFF;
    if (g_fire_ms && SDL_GetTicks() - g_fire_ms < kClickMs) pad.analog[kRt - kA] = 0xFF;
    if (g_back_set && SDL_GetTicks() - g_back_ms < kClickMs) back();
    if (Cutscene()) {
        for (const Finger& f : g_fingers)
            if (f.control != -1) pad.analog[0] = 0xFF;
        return;
    }
    for (const Finger& f : g_fingers) {
        if (f.control == -1) continue;
        if (Ducking(f)) pad.analog[kRt - kA] = 0xFF;
        if (f.control == kCrouch) continue;
        if (f.control < 8) {
            pad.buttons |= uint16_t(1 << f.control);
        } else if (f.control == kB && MenuScreen()) {
            back();
        } else if (f.control < kMenu) {
            pad.analog[f.control - kA] = 0xFF;
        } else if (f.control == kFire) {
            pad.analog[kRt - kA] = 0xFF;
        } else if (f.control == kRightStick) {  // the camera thumb moves no stick: Handle sends its drag as mouse motion
            if (f.fire) pad.analog[kRt - kA] = 0xFF;
        } else if (f.control == kLeftStick) {
            float x, y;
            Deflection(f, x, y);
            // not plain negation, as input::Poll has it: the console's range is -32768 to 32767
            pad.lx = Axis(x);
            pad.ly = Axis(y);
        }
    }
}

void Draw() {
    std::lock_guard lock(g_lock);
    g_shown = Shown();
    if (!g_shown) return;
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    if (size.x <= 0 || size.y <= 0) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    float u = Unit(size.x, size.y);
    auto held = [&](int control) {
        return std::any_of(std::begin(g_fingers), std::end(g_fingers), [&](const Finger& f) { return f.control == control; });
    };
    const bool fire_held = std::any_of(std::begin(g_fingers), std::end(g_fingers), [](const Finger& f) { return f.control == kRightStick && f.fire; });
    for (const Button& b : Layout(size.x, size.y)) {
        ImVec2 c(b.x, b.y);
        const ImU32 fill = held(b.control) || (b.control == kCrouch && std::any_of(std::begin(g_fingers), std::end(g_fingers), Ducking)) || (b.control == kRt && (held(kFire) || fire_held)) ? kPressed : kFill;
        if (b.hw > 0) {
            dl->AddRectFilled(ImVec2(c.x - b.hw, c.y - b.r), ImVec2(c.x + b.hw, c.y + b.r), fill, b.r);
            dl->AddRect(ImVec2(c.x - b.hw, c.y - b.r), ImVec2(c.x + b.hw, c.y + b.r), kLine, b.r, ImDrawFlags_RoundCornersAll, 2.0f);
        } else {
            dl->AddCircleFilled(c, b.r, fill);
            dl->AddCircle(c, b.r, kLine, 0, 2);
        }
        if (b.control == kMenu) {  // a gear and the word
            const float fs = b.r * 1.0f, g = b.r * 0.55f;
            ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, b.label);
            const float total = g * 2 + b.r * 0.4f + ts.x, left = c.x - total / 2;
            const ImVec2 gc(left + g, c.y);
            for (int i = 0; i < 8; i++) {  // the teeth
                const float a = float(i) * 3.14159265f / 4;
                dl->AddLine(ImVec2(gc.x + std::cos(a) * g * 0.7f, gc.y + std::sin(a) * g * 0.7f),
                            ImVec2(gc.x + std::cos(a) * g, gc.y + std::sin(a) * g), kText, g * 0.5f);
            }
            dl->AddCircle(gc, g * 0.72f, kText, 0, g * 0.28f);
            dl->AddCircle(gc, g * 0.28f, kText, 0, g * 0.2f);
            dl->AddText(ImGui::GetFont(), fs, ImVec2(left + g * 2 + b.r * 0.4f, c.y - ts.y / 2), kText, b.label);
            continue;
        }
        if (b.control == kB && !*b.label) {  // the back arrow
            const float a = b.r * 0.5f;
            dl->AddLine(ImVec2(c.x + a, c.y), ImVec2(c.x - a, c.y), kText, 3);
            dl->AddLine(ImVec2(c.x - a * 0.05f, c.y - a * 0.95f), ImVec2(c.x - a, c.y), kText, 3);
            dl->AddLine(ImVec2(c.x - a * 0.05f, c.y + a * 0.95f), ImVec2(c.x - a, c.y), kText, 3);
            continue;
        }
        if (!*b.label) continue;
        float fs = b.r * (b.hw > 0 ? 1.0f : std::strlen(b.label) > 2 ? 0.55f : 0.8f);  // a pill's word is as big as Options
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, b.label);
        dl->AddText(ImGui::GetFont(), fs, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), kText, b.label);
    }
    // the sticks under their thumbs, and where the left one is when no thumb holds it
    bool left = false;
    for (const Finger& f : g_fingers) {
        if (f.control == kRightStick) {  // no stick: a ring under the thumb
            dl->AddCircleFilled(ImVec2(f.x, f.y), u * 0.55f, kFill);
            dl->AddCircle(ImVec2(f.x, f.y), u * 0.55f, kLine, 0, 2);
            continue;
        }
        if (f.control != kLeftStick) continue;
        left = true;
        float x, y;
        Deflection(f, x, y);
        float range = Range(u);
        dl->AddCircleFilled(ImVec2(f.x0, f.y0), range, kFill);
        dl->AddCircle(ImVec2(f.x0, f.y0), range, kLine, 0, 2);
        dl->AddCircleFilled(ImVec2(f.x0 + x * range, f.y0 - y * range), u * 0.55f, kPressed);
    }
    if (!left && !MenuScreen()) {
        ImVec2 c(2.6f * u, size.y - 2.6f * u);
        dl->AddCircle(c, u * 1.33f, kLine, 0, 2);
        dl->AddCircleFilled(c, u * 0.55f, kFill);
    }
}

}  // namespace touch

#else  // only Android shows one

namespace touch {

void Init() {}
bool Handle(const void*, int& wheel, bool& horizontal) { return wheel = 0, horizontal = false; }
void SetMenuQuery(bool (*)()) {}
bool Pointer(float&, float&, bool&) { return false; }
void SetBackQuery(bool (*)()) {}
void SetCoverQuery(int (*)()) {}
void SetMatchQuery(bool (*)()) {}
void SetLookSink(void (*)(int, int)) {}
void SetMeleeQuery(bool (*)()) {}
bool Active(int) { return false; }
void Draw() {}
void Merge(int, input::Pad&) {}

}  // namespace touch

#endif
