// The on-screen controller for phones and tablets: two sticks that appear where a thumb lands (the left one on the
// left of the screen, the right one anywhere else free), A B X Y, black and white, the triggers and Start (a frontend screen has Back and
// a gear button in the top right corner that opens the menu). Its report goes to the first player while no controller drives that
// player; a controller plugged in hides it, the menu hides it too (its own taps are ImGui's, from the mouse SDL makes
// of them).
//
// The layout is in the overlay's units (ImGui's display size, the window's size in points, which SDL's finger
// positions are fractions of), sized by the screen's short side so it is the same under the thumbs on any screen.
#include "app/touch.h"

#include <atomic>
#include <chrono>

namespace touch {
bool g_analog_look = false;
bool g_southpaw = false;
uint32_t g_gyro_mode = 0;
uint32_t g_gyro_sens = 100;
bool g_phone_vibration = true;
}

#ifdef __ANDROID__

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

#include <map>
#include <string_view>

#include <jni.h>

#include "app/app.h"
#include "app/screenshot.h"
#include "core/input.h"
#include "gpu/shaders.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace touch {

namespace {

#include "app/touch_icons.inc"

// the controls: the pad's digital buttons by their bit, the analog ones (A B X Y black white LT RT) after them
enum Control : int {
    kUp, kDown, kLeft, kRight, kStart, kBack, kLs, kRs,
    kA = 8, kB, kX, kY, kBlack, kWhite, kLt, kRt,
    kMenu = 16, kControls,
    kLeftStick = 32, kRightStick, kSwipe, kFire, kCrouch, kTrigger, kInert, kPhoto, kShutter,  // kSwipe: a finger on a frontend screen, which drags or taps
    // kFire: a second finger on the right half while the aim thumb is down: RT, for as long as it is held
    // kCrouch: a finger that landed on the crouch corner: RT (single player's duck) until it leaves, then it is the left stick
    // kInert: a button that does nothing (a match's Jump in a tank, jeep, quadbike or turret)
    // kPhoto: single player's photo button and photo mode's way back out, acting on the lift; kShutter: photo mode's
    // screenshot button
    // kTrigger: a finger that landed on a match's Fire wedge: RT while it is held (a weapon a tap fires gets the tap's moment of RT)
};

struct Button {
    int control;
    const char* label;
    float x, y, r;  // centre and radius, in the layout's units
    float hw = 0;   // a pill: half its width, r its half height; 0 a circle
    // a ring segment (shape 3): about (sx, sy) between radii r0 and r1, from angle a0 to a1 (radians, y down); x, y is where
    // its picture sits and r the picture's size
    int shape = 0;
    // o0, o1: how far its first and last edge (radial lines at a0, a1) are moved inwards, so two segments leave a straight gap
    // between them; rho: its corners' radius
    float sx = 0, sy = 0, r0 = 0, r1 = 0, a0 = 0, a1 = 0, o0 = 0, o1 = 0, rho = 0;
    // a half of an upright pill (shape 4): about (sx, sy), half width r1 and half height r0, its flat edge o0 from the
    // centre on side (-1 above it, 1 below), the two corners at that edge rounded by rho
    float side = 0;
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
    // the camera thumb's fling-and-hold (SpinTrack): a wide, fast sideways stroke that stops with the finger still down turns the
    // camera on its own that way until the finger lifts
    float vx = 0, run = 0;         // sideways speed (units a second, smoothed) and the stroke's travel (units, signed)
    int arm = 0;                   // the way a fling went (-1 left, 1 right), 0 none
    bool spin = false;             // turning on its own
    uint64_t last_ms = 0, spin_ms = 0;
    float rest_x = 0, spin0 = 0;   // the spin's furthest point of the finger, and the rate it began at
    bool latched = false;    // the left thumb began on the crouch corner: it ducks until it lifts; a camera thumb began on the Fire wedge
};

std::mutex g_lock;
Finger g_fingers[10];
// the frontend's finger as a list sees it (Drag), and its last moves for the speed it lifts at
MenuDrag g_drag;
SDL_FingerID g_drag_finger = 0;
float g_drag_x = 0, g_drag_y = 0;  // where it landed
struct DragAt {
    uint64_t ms;
    float y;
};
DragAt g_drag_trail[16];
unsigned g_drag_moves = 0;
constexpr uint64_t kTrailMs = 100, kStillMs = 60;  // the speed is over the trail's last moves; no move this long, it had stopped

void DragDown(SDL_FingerID id, float x, float y) {
    g_drag = {g_drag.serial + 1, true, false, false, 0, 0};
    g_drag_finger = id, g_drag_x = x, g_drag_y = y;
    g_drag_trail[0] = {SDL_GetTicks(), y};
    g_drag_moves = 1;
}

// its moves and its lift, u the touch unit and h the window's height
void DragMove(float x, float y, bool up, float u, float h) {
    const float dx = x - g_drag_x, dy = y - g_drag_y;
    const uint64_t now = SDL_GetTicks();
    // (the list moves from a twitch, so that it does not jump to the finger once past a tap's reach)
    if (!g_drag.vertical && dx * dx + dy * dy > 0.05f * u * 0.05f * u && std::fabs(dy) >= std::fabs(dx)) g_drag.vertical = true;
    if (dx * dx + dy * dy > 0.35f * u * 0.35f * u) g_drag.past = true;
    g_drag.dy = dy / h;
    if (!up) {
        g_drag_trail[g_drag_moves++ % std::size(g_drag_trail)] = {now, y};
        return;
    }
    g_drag.down = false;
    const unsigned kept = std::min<unsigned>(g_drag_moves, std::size(g_drag_trail));
    const DragAt last = g_drag_trail[(g_drag_moves - 1) % std::size(g_drag_trail)];
    if (now - last.ms > kStillMs) return;
    DragAt first = last;
    for (unsigned i = 1; i < kept; i++) {
        const DragAt& a = g_drag_trail[(g_drag_moves - 1 - i) % std::size(g_drag_trail)];
        if (last.ms - a.ms > kTrailMs) break;
        first = a;
    }
    // (at least a frame's time: two events in the same millisecond or two would read as a huge speed)
    if (first.ms != last.ms) g_drag.speed = (y - first.y) / h * 1000.0f / float(std::max<uint64_t>(now - first.ms, 16));
}
float g_w = 0, g_h = 0;  // the window, in points, as of the last finger
bool g_shown = false;
bool (*g_menu_query)() = nullptr;
bool (*g_host_menu_query)() = nullptr;
bool (*g_back_query)() = nullptr;
bool (*g_match_query)() = nullptr;
void (*g_look_sink)(int, int) = nullptr;
bool (*g_melee_query)() = nullptr;        // a melee weapon is in hand: Combat's picture
bool (*g_melee_combat_query)() = nullptr;  // combat mode with one: a tap swings, RT is not Duck
bool (*g_gun_query)() = nullptr;
bool (*g_ranged_query)() = nullptr;
bool (*g_toggle_query)() = nullptr;        // in a context-sensitive mode B leaves: Combat is the lightbulb crossed out
bool (*g_aim_query)() = nullptr;           // aiming a single-shot weapon: a tap fires
bool (*g_pad_query)() = nullptr;           // standing on a context-sensitive (B button) pad: Combat is a lightbulb
bool (*g_tank_query)() = nullptr;
bool (*g_nocombat_query)() = nullptr;      // the game takes no combat press here (the alien before the suit): Combat is not drawn
bool (*g_barrel_query)() = nullptr;        // the controllable barrel (Haunted Barrel Roll): Duck and Combat are gone
bool (*g_race_query)() = nullptr;          // the lava race (Ugga's volcano): Duck and Combat are gone
bool (*g_alien_query)() = nullptr;         // the fight with the alien: Combat is the parry (LT), and a pinch does nothing
int (*g_swim_query)() = nullptr;           // 0 not swimming, 1 on the surface (Combat is Dive), 2 under it (up and down), 3 on a surface with no dive
bool (*g_air_query)() = nullptr;           // off the ground, out of the water: Duck and Combat are gone
int (*g_cover_query)() = nullptr;
bool (*g_zoom_query)() = nullptr;         // a match: the class has Zoom
int (*g_chute_query)() = nullptr;         // a match: 1 a press of Jump would open the parachute, 2 it is out
bool (*g_eject_query)() = nullptr;        // a match: the vehicle is left by the ejection (B held)
bool (*g_posture_query)() = nullptr;      // a match: the class can change posture
int (*g_vehicle_query)() = nullptr;        // a match: 0 on foot, 1 in the steed (the Thopter), 2 in another vehicle, 3 in the dropship (the Mule 52)
int (*g_wheel_count)(int, int&) = nullptr;     // a match's wheel: its items and the chosen one
void (*g_wheel_select)(int, int) = nullptr;
// the wheel (0 items, 1 modes, 2 weapons) whose column of buttons is up, -1 none; and when each button last made a short press
int g_column = -1;
uint64_t g_pulse_ms[3] = {};
constexpr uint64_t kWheelMs = 250;  // a hold this long on X, LT or Y puts its column up; a shorter touch presses the button for a tap
bool (*g_scope_query)() = nullptr;         // a match's camera is zoomed in (a scope): the camera thumb drags
void (*g_controls_query)(MatchControls&) = nullptr;
int (*g_photo_query)() = nullptr;          // 1 photo mode can be asked for, 2 it is on
void (*g_photo_toggle)() = nullptr;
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
uint64_t g_start_ms = 0;  // when Pause was last released: Start stays down for a tap's moment
uint64_t g_zoom_tap_ms = 0;  // when the Zoom button last lifted from a tap, for a double tap to catch
uint64_t g_tap_up_ms = 0;  // when an aim thumb last lifted from a tap, for a double tap to catch
constexpr uint64_t kDoubleMs = 300, kBurstMs = 500;
// the RT pulses of taps: when each starts, RT down for a tap's moment. A tap that comes while one is showing waits its turn (after a
// gap, so the game sees a fresh press) instead of merging into it; one tap is held back at most, a faster one is dropped
uint64_t g_fire_q[2] = {};
int g_fire_n = 0;
bool g_back_set = false;
// LT toggled by a pinch in play (spread: on, closed: off), and the fingers' distance when the second landed
bool g_zoom = false, g_zoom_done = true;
float g_zoom_d0 = 0;
constexpr uint64_t kTapMs = 500, kClickMs = 150, kHoldMs = 700, kClickGapMs = 40;

constexpr ImU32 kFill = IM_COL32(255, 255, 255, 40), kPressed = IM_COL32(255, 255, 255, 110),
                kLine = IM_COL32(255, 255, 255, 90), kText = IM_COL32(255, 255, 255, 170);

// The game's hooks read its memory, which is not there yet on the welcome screen (before boot): none until it is.
template <class F>
F Ready(F hook) {
    return mem::Base() ? hook : nullptr;
}

// over a movie or a load: nothing drawn, taps only
int CoverKind() { return Ready(g_cover_query) ? g_cover_query() : 0; }
bool Covered() { return CoverKind() == 1 || CoverKind() == 2; }
// a cutscene: only Pause drawn, and any other finger held is a button held, which skips it (Y, as A would buffer into a jump)
bool Cutscene() { return CoverKind() == 3 || CoverKind() == 4; }  // 4: the frontend's, where the game ignores Pause

// in a tank the Combat button is the aim button (the right stick's click, held), shown as a crosshair, and a pinch does nothing
bool InTank() { return Ready(g_tank_query) && g_tank_query(); }

// the alien fight: Combat is a shield that holds LT (Conker's parry), so the pinch's LT is off
bool InAlien() { return Ready(g_alien_query) && g_alien_query(); }

// the lava race, a level of its own, and the barrel roll: no Duck and no Combat
bool InRace() { return (Ready(g_race_query) && g_race_query()) || (Ready(g_barrel_query) && g_barrel_query()); }
bool NoCombat() { return Ready(g_nocombat_query) && g_nocombat_query(); }

// swimming: 1 on the surface, where Combat (B) dives, 2 under it, where B swims up and A down, 3 on a surface he cannot dive from
// (no Combat)
int Swim() { return Ready(g_swim_query) ? g_swim_query() : 0; }
// in the air on land: the game's own test for standing on the ground gives no Duck and no Combat (not in the water, which has its
// own buttons, nor in a tank or the alien fight, where Combat is aim and parry)
bool Air() { return Ready(g_air_query) && Swim() == 0 && !InTank() && !InAlien() && g_air_query(); }

// a match's controls, as the player's profile scheme has them
MatchControls Controls() {
    MatchControls c;
    if (Ready(g_controls_query)) g_controls_query(c);
    return c;
}

bool InMatch() { return Ready(g_match_query) && g_match_query(); }

int PhotoState() { return Ready(g_photo_query) ? g_photo_query() : 0; }
bool InPhoto() { return PhotoState() == 2; }

// a match's X, LT and Y squares are wheel buttons: held, they put a column up instead of pressing the button (the game's own
// wheel, which a held button opens, is left shut); a short touch is a tap on it
int WheelKind(int control) {
    if (!InMatch() || (Ready(g_vehicle_query) && g_vehicle_query() == 3)) return -1;
    return control == kX ? 0 : control == kLt ? 1 : control == kY ? 2 : -1;
}
constexpr int kWheelControl[3] = {kX, kLt, kY};

// the camera thumb is a right stick, centred where it landed, by g_analog_look (single player and a match alike;
// it drags the camera by default); a match's scope always drags it, the game's zoomed aim turning slowly by a stick
bool AnalogLook() { return g_analog_look && !(InMatch() && Ready(g_scope_query) && g_scope_query()); }

// a frontend screen: swipes and taps, and only the menu button drawn
bool MenuScreen() { return Covered() || (Ready(g_menu_query) && g_menu_query()); }

// the unit everything is measured in, a tenth of the short side
float Unit(float w, float h) { return std::min(w, h) / 10; }

// the crouch corner is there in single player's play with no weapon fired by RT or swung by it out (a match's posture is B), and not
// in the water, on its surface or under it (in_water: as if it were out of it, for the corner shrinking away)
bool CrouchCorner(bool in_water = false) {
    return !InPhoto() && !MenuScreen() && !Cutscene() && !InTank() && !InRace() && (in_water || (Swim() == 0 && !Air())) && !(Ready(g_match_query) && g_match_query()) && !(Ready(g_melee_combat_query) && g_melee_combat_query()) &&
           !(Ready(g_ranged_query) && g_ranged_query());
}

// a finger that ducks: one that began on the corner, on it or on its way to the stick
bool Ducking(const Finger& f) {
    if (!CrouchCorner()) return false;
    return f.control == kCrouch || (f.control == kLeftStick && f.latched);
}

// a ring segment about (sx, sy) from degrees from to to
Button Segment(int control, const char* label, float sx, float sy, float r0, float r1, float from, float to, float o0, float o1, float u) {
    const float rad = 3.14159265f / 180, mid = (from + to) / 2 * rad, rm = (r0 + r1) / 2;
    Button b = {control, label, sx + std::cos(mid) * rm, sy + std::sin(mid) * rm, 0.42f * u};
    b.shape = 3, b.sx = sx, b.sy = sy, b.r0 = r0, b.r1 = r1, b.a0 = from * rad, b.a1 = to * rad, b.o0 = o0, b.o1 = o1, b.rho = 0.2f * u;
    return b;
}

// a ring segment's two straight edges: a point on each, the way it runs out from the centre, and the normal into the segment
struct Edge {
    ImVec2 p, d, n;
};
void SegmentEdges(const Button& b, Edge& first, Edge& last) {
    first.d = ImVec2(std::cos(b.a0), std::sin(b.a0));
    first.n = ImVec2(-std::sin(b.a0), std::cos(b.a0));
    first.p = ImVec2(b.sx + first.n.x * b.o0, b.sy + first.n.y * b.o0);
    last.d = ImVec2(std::cos(b.a1), std::sin(b.a1));
    last.n = ImVec2(std::sin(b.a1), -std::cos(b.a1));
    last.p = ImVec2(b.sx + last.n.x * b.o1, b.sy + last.n.y * b.o1);
}

// where an edge moved in by rho meets the circle of radius R about the centre, the far one
ImVec2 EdgeCorner(const Button& b, const Edge& e, float R) {
    const ImVec2 q(e.p.x + e.n.x * b.rho, e.p.y + e.n.y * b.rho), w(q.x - b.sx, q.y - b.sy);
    const float bq = e.d.x * w.x + e.d.y * w.y, c = w.x * w.x + w.y * w.y - R * R;
    const float t = -bq + std::sqrt(std::max(bq * bq - c, 0.0f));
    return ImVec2(q.x + e.d.x * t, q.y + e.d.y * t);
}

// a path's doubled points removed (each arc ends where the next begins, and the last where the first began): left in, the
// stroke overlaps itself there, whiter dabs on the border
void DropDoubledPoints(ImDrawList* dl) {
    ImVector<ImVec2>& path = dl->_Path;
    int n = 0;
    for (int i = 0; i < path.Size; i++) {
        if (n > 0 && std::fabs(path[i].x - path[n - 1].x) < 0.01f && std::fabs(path[i].y - path[n - 1].y) < 0.01f) continue;
        path[n++] = path[i];
    }
    while (n > 1 && std::fabs(path[n - 1].x - path[0].x) < 0.01f && std::fabs(path[n - 1].y - path[0].y) < 0.01f) n--;
    path.Size = n;
}

// the segment with its corners rounded: the shape shrunk by rho, its edges moved back out and a quarter circle round each
// of its corners
void SegmentPath(ImDrawList* dl, const Button& b) {
    Edge ea, eb;
    SegmentEdges(b, ea, eb);
    const ImVec2 o(b.sx, b.sy);
    const ImVec2 aout = EdgeCorner(b, ea, b.r1 - b.rho), ain = EdgeCorner(b, ea, b.r0 + b.rho);
    const ImVec2 bout = EdgeCorner(b, eb, b.r1 - b.rho), bin = EdgeCorner(b, eb, b.r0 + b.rho);
    auto angle = [](ImVec2 v) { return std::atan2(v.y, v.x); };
    // in turns about the segment's own middle, so an arc across the atan2's wrap (180 degrees) is not the long way round
    const float mid = (b.a0 + b.a1) / 2;
    auto from_o = [&](ImVec2 p) {
        float a = angle(ImVec2(p.x - o.x, p.y - o.y));
        while (a < mid - 3.14159265f) a += 6.2831853f;
        while (a >= mid + 3.14159265f) a -= 6.2831853f;
        return a;
    };
    auto to_o = [&](ImVec2 p) { return angle(ImVec2(o.x - p.x, o.y - p.y)); };
    // a corner's arc, turning on from one direction to another
    auto fillet = [&](ImVec2 c, float from, float to) {
        float d = std::fmod(to - from, 6.2831853f);
        if (d < 0) d += 6.2831853f;
        dl->PathArcTo(c, b.rho, from, from + d, 8);
    };
    const float out_a = angle(ImVec2(-ea.n.x, -ea.n.y)), out_b = angle(ImVec2(-eb.n.x, -eb.n.y));
    dl->PathArcTo(o, b.r1, from_o(aout), from_o(bout), 24);
    fillet(bout, from_o(bout), out_b);
    fillet(bin, out_b, to_o(bin));
    dl->PathArcTo(o, b.r0, from_o(bin), from_o(ain), 24);
    fillet(ain, to_o(ain), out_a);
    fillet(aout, out_a, from_o(aout));
    DropDoubledPoints(dl);
}

// a half of a capsule (shape 4): the top or bottom of an upright pill about (sx, sy), r1 its half width and r0 its half height.
// The end is a half circle, the sides run straight, and the cut across the middle (o0 off the centre) has its corners rounded
void HalfPillPath(ImDrawList* dl, const Button& b) {
    constexpr float kPi = 3.14159265f;
    const float W = b.r1, rho = b.rho;
    const float edge = b.sy + b.side * b.o0;       // the cut
    const float cap = b.sy + b.side * (b.r0 - W);  // the end's circle
    const ImVec2 end(b.sx, cap), right(b.sx + W - rho, edge + b.side * rho), left(b.sx - W + rho, edge + b.side * rho);  // inside, away from the cut
    if (b.side < 0) {  // the top: over the end from the left side to the right, down it and back along the cut
        dl->PathArcTo(end, W, kPi, 2 * kPi, 24);
        dl->PathArcTo(right, rho, 0, kPi / 2, 8);
        dl->PathArcTo(left, rho, kPi / 2, kPi, 8);
    } else {  // the bottom: round the end from the right side to the left, up it and back along the cut
        dl->PathArcTo(end, W, 0, kPi, 24);
        dl->PathArcTo(left, rho, kPi, 1.5f * kPi, 8);
        dl->PathArcTo(right, rho, 1.5f * kPi, 2 * kPi, 8);
    }
    DropDoubledPoints(dl);
}

// the buttons where they sit on a w by h screen; under: 1 lays out the underwater pair, 0 the usual buttons, -1 as the game
// has it now
// duck, combat: 1 has the Duck corner (the Combat segment), 0 not, -1 as the game has it now
std::vector<Button> LayoutRight(float w, float h, int under, int duck, int combat) {
    float u = Unit(w, h);
    // a frontend screen keeps Back (B) and Menu
    // the Options circle (a gear) in the top right corner, the Back arrow's size; a frontend screen keeps it and a Back arrow in the top left corner
    const Button options = {kMenu, "Options", w - 0.9f * u, 0.9f * u, 0.55f * u};
    // photo mode: a Back arrow out of it, the underwater pair's pill to fly up and down, and the shutter beside it
    if (InPhoto()) {
        std::vector<Button> photo = {{kPhoto, "Exit", 0.9f * u, 0.9f * u, 0.55f * u}};
        const float cx = w - 2.0f * u, cy = h - 2.0f * u, half_w = 0.95f * u, half_h = 1.45f * u, gap = 0.2f * u;
        for (const int up : {1, 0}) {
            Button b = {up ? kRt : kLt, up ? "Up" : "Down", cx, cy + (up ? -1 : 1) * (gap / 2 + half_h) / 2, 0.62f * u};
            b.shape = 4, b.sx = cx, b.sy = cy, b.r1 = half_w, b.r0 = half_h, b.o0 = gap / 2, b.rho = 0.2f * u, b.side = up ? -1.0f : 1.0f;
            photo.push_back(b);
        }
        photo.push_back({kShutter, "Shutter", cx - half_w - gap - 1.15f * u, h - 1.9f * u, 1.15f * u});
        return photo;
    }
    if (Covered()) return {};
    if (CoverKind() == 4) return {};  // the intro cutscenes ignore Pause: nothing to press
    if (Cutscene()) return {{kStart, "Pause", 0.9f * u, 0.9f * u, 0.55f * u}};  // a cutscene keeps Pause alone
    if (MenuScreen()) return {{kB, "", 0.9f * u, 0.9f * u, 0.55f * u}, options};
    const bool match = InMatch();
    std::vector<Button> buttons = {{kStart, "Pause", 0.9f * u, 0.9f * u, 0.55f * u}};
    // single player's photo mode, in the top right corner
    if (PhotoState() == 1) buttons.push_back({kPhoto, "Photo", w - 0.9f * u, 0.9f * u, 0.55f * u});
    if (match) {
        // a match: Jump under the thumb as in single player, the Fire wedge above it (RT while held),
        // Reload beside it and Zoom below; Crouch (a toggle: B) is a small circle on the movement side; the weapon cycle (Y), the
        // ability (X) and the vote (black) are small ones. The scheme says which buttons jump, reload and zoom
        const MatchControls mc = Controls();
        const int vehicle = Ready(g_vehicle_query) ? g_vehicle_query() : 0;  // 0 on foot, 1 the steed, 2 another vehicle, 3 the dropship
        const float jx = w - 2.0f * u, jy = h - 1.9f * u, gap = 0.2f * u, in = 0.95f * u + gap, out = in + 0.9f * u;
        // in the dropship Jump is a crosshair for LT, the weapon mode (the keyboard's Z)
        if (vehicle == 3) buttons.push_back({kLt, "Weapon", jx, jy, 0.95f * u});
        // in a tank, jeep, quadbike or turret there is nothing to jump: the button stays, bare and inert
        else buttons.push_back({vehicle == 2 || vehicle == 4 || (Ready(g_chute_query) && g_chute_query() == 2) ? int(kInert) : mc.jump, "Jump", jx, jy, 0.95f * u});
        if (vehicle != 4) buttons.push_back(Segment(kTrigger, "Fire", jx, jy, in, out, 232.5f, 307.5f, 0, 0, u));  // the quadbike has no gun
        if (Ready(g_gun_query) && g_gun_query()) buttons.push_back(Segment(mc.reload, "Reload", jx, jy, in, out, 150, 225, 0, gap / 2, u));
        // (no zoom in the tank, jeeps, quadbike and turrets; the steed and the dropship keep it)
        if (vehicle != 2 && vehicle != 4 && (!Ready(g_zoom_query) || g_zoom_query())) buttons.push_back({mc.zoom, "Zoom", jx + 1.15f * u, jy + 1.15f * u, 0.45f * u});
        // the interact action (open a panel or board, leave a vehicle) is A on the pad in every scheme; where A is not Jump it
        // gets a small circle of its own, below Reload's segment (Reload may be gone, and it is A in some schemes only)
        // (an aircraft can be ejected from at any time, B held: Eject sits beside Use, which lands or leaves it, and Use is drawn then in every scheme)
        const bool eject = Ready(g_eject_query) && g_eject_query();
        if (eject || mc.jump != kA || vehicle >= 2) buttons.push_back({kA, "Use", jx - 0.76f * u, jy + 1.31f * u, 0.4f * u});
        // (Eject is above Use, on the same ring about Jump, with the same gap between its edge and Use's as between Use's and Jump's:
        // Use's centre is 1.514 from Jump's, a gap of 0.164 between the edges, so Eject's centre is 1.514 from Jump's and 0.964 from
        // Use's, which is 2 asin(0.482 / 1.514) = 37.1 degrees further round, 157.1 from Jump's right)
        if (eject) buttons.push_back({kB, "Eject", jx - 1.395f * u, jy + 0.588f * u, 0.4f * u});
        // (posture means nothing in a vehicle, nor for the classes that cannot change it: only the grunt, demolisher and long ranger can)
        if (!vehicle && (!Ready(g_posture_query) || g_posture_query())) buttons.push_back({kB, "Crouch", 1.2f * u, h - 1.2f * u, 0.5f * u});  // below and left of the resting left stick
        // the ability (X), the weapon mode (LT) and the weapon cycle (Y), side by side at the bottom middle as the HUD's panel has them:
        // rounded squares
        // (the game's pictures of them, its weapon panel's, are carried into the squares: gpu::kHudSlot)
        // in a vehicle the three give way: the steed's weapon mode alone stays (the middle one), another vehicle's none
        for (const int i : {0, 1, 2}) {
            if (vehicle >= 2 || (vehicle == 1 && i != 1)) continue;
            Button b = {i == 0 ? kX : i == 1 ? kLt : kY, "", w / 2 + (i - 1) * 1.55f * u, h - 0.95f * u, 0.6f * u};
            b.hw = b.r, b.rho = 0.2f * u;
            buttons.push_back(b);
        }
    } else if (under < 0 ? Swim() == 2 : under == 1) {
        // under water Jump and Combat give way to the two halves of one upright pill, with a gap between: B swims up (the top),
        // A dives (the bottom), as the game reads them there
        const float cx2 = w - 2.0f * u, cy2 = h - 2.0f * u, half_w = 0.95f * u, half_h = 1.45f * u, gap = 0.2f * u;
        for (const int up : {1, 0}) {
            Button b = {up ? kB : kA, up ? "Up" : "Down", cx2, cy2 + (up ? -1 : 1) * (gap / 2 + half_h) / 2, 0.62f * u};
            b.shape = 4, b.sx = cx2, b.sy = cy2, b.r1 = half_w, b.r0 = half_h, b.o0 = gap / 2, b.rho = 0.2f * u, b.side = up ? -1.0f : 1.0f;
            buttons.push_back(b);
        }
    } else {
        // single player: Jump the big one in the corner under the thumb, Combat above it up the edge, Reload (with a
        // magazine to fill) beside it
        const float jx = w - 2.0f * u, jy = h - 1.9f * u, gap = 0.2f * u, in = 0.95f * u + gap, out = in + 0.9f * u;  // one gap everywhere: Jump to the ring, between its segments, the stick to Duck
        buttons.push_back({kA, "Jump", jx, jy, 0.95f * u});
        // 75 degree segments round Jump towards the middle of the screen, with a straight gap between: Reload below (left),
        // Combat above
        if (combat < 0 ? Swim() != 3 && !InRace() && !NoCombat() : combat == 1)
            buttons.push_back(Segment(InTank() ? kRs : InAlien() ? kLt : kB, "Combat", jx, jy, in, out, 225, 300, gap / 2, 0, u));
        // the camera's far and near (the right stick's click, the middle mouse button's): a small circle below and right of Jump
        if (!InTank() && !InAlien()) buttons.push_back({kRs, "Zoom", jx + 1.15f * u, jy + 1.15f * u, 0.45f * u});
        if (Ready(g_gun_query) && g_gun_query()) buttons.push_back(Segment(kX, "Reload", jx, jy, in, out, 150, 225, 0, gap / 2, u));
    }
    // single player ducks on RT, which a melee weapon in hand swings: the corner under the left thumb ducks with it
    // (a wedge straight below the resting stick, 0.15 units short of the screen's bottom; the wide picture sits in it,
    // 1.3 units wide)
    if (duck < 0 ? CrouchCorner() : duck == 1) {
        buttons.push_back(Segment(kCrouch, "Duck", 2.6f * u, h - 2.6f * u, 1.33f * u + 0.2f * u, 2.45f * u, 52.5f, 127.5f, 0, 0, u));
        Button& duck = buttons.back();
        duck.x = 2.6f * u, duck.y = h - 0.65f * u, duck.r = 1.3f * u / 1.15f;
    }
    return buttons;
}

// the touch_southpaw setting: the layout mirrored left to right, the buttons under the left thumb and the movement stick (the
// left one) swapped sides. Pause, Options and the middle row of squares stay where they are
bool Southpaw() { return g_southpaw; }
std::vector<Button> Layout(float w, float h, int under = -1, int duck = -1, int combat = -1) {
    std::vector<Button> buttons = LayoutRight(w, h, under, duck, combat);
    if (!Southpaw() || MenuScreen() || Cutscene()) return buttons;
    for (Button& b : buttons) {
        if (b.control == kStart || b.control == kMenu || b.control == kPhoto || b.hw > 0) continue;
        b.x = w - b.x;
        if (b.shape == 0) continue;
        b.sx = w - b.sx;
        if (b.shape == 3) {  // a ring segment: its angles reflected, the first and last edge swap
            constexpr float kPi = 3.14159265f;
            const float a0 = kPi - b.a1, a1 = kPi - b.a0;
            b.a0 = a0, b.a1 = a1;
            std::swap(b.o0, b.o1);
        }
    }
    return buttons;
}

// the column of buttons a wheel button puts up: n squares of the button's size above it, the first just over it, in the wheel's
// order, in more columns side by side (to the left) where they do not fit the screen's height. out: each one's centre; half: the
// side's half. False when there is no such button on the screen
bool ColumnCells(int kind, int n, float w, float h, std::vector<ImVec2>& out, float& half) {
    out.clear();
    if (kind < 0 || kind > 2 || n <= 0) return false;
    const float u = Unit(w, h);
    for (const Button& b : Layout(w, h)) {
        if (b.control != kWheelControl[kind] || b.hw <= 0) continue;
        half = b.r;
        const float pitch = 2 * b.r + 0.3f * u;
        const int fit = std::max(1, int((b.y - b.r - 0.3f * u - 0.3f * u) / pitch));
        for (int i = 0; i < n; i++)
            out.push_back(ImVec2(b.x - float(i / fit) * pitch, b.y - float(i % fit + 1) * pitch));
        return true;
    }
    return false;
}

// the stick that appears under a thumb landing at x, y: the left one in the lower left, the right one elsewhere
int StickAt(float x, float y, float w, float h) {
    const bool near_side = Southpaw() ? x > w * 0.6f : x < w * 0.4f;
    return near_side && y > h * 0.5f ? kLeftStick : kRightStick;
}

// shown while no controller drives the first player (or a finger landed since it was last used) and the menu is shut
std::atomic<bool> g_touched{false};  // a finger landed since a connected controller was last used
std::atomic<bool> g_other{false};    // a real keyboard or mouse was used since a finger last landed
bool Shown() { return !app::Welcoming() && !g_other && (g_touched || !input::Has(0, input::Kind::Controller)) && !kernel::Held() && !(Ready(g_host_menu_query) && g_host_menu_query()); }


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

void QueueFire() {
    uint64_t at = SDL_GetTicks();
    if (g_fire_n) at = std::max(at, g_fire_q[g_fire_n - 1] + kClickMs + kClickGapMs);
    if (g_fire_n < int(std::size(g_fire_q))) g_fire_q[g_fire_n++] = at;
}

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
    if (!g_shown || MenuScreen() || Cutscene() || InTank() || InAlien() || InMatch() || InPhoto()) g_zoom = false;
}

Finger* Find(SDL_FingerID id) {
    for (Finger& f : g_fingers)
        if (f.control != -1 && f.id == id) return &f;
    return nullptr;
}

// how far the left thumb goes from where it landed for the full throw
float Range(float u) { return u * 1.33f; }
// how many points a millimetre of the glass is, from the device's own dots per inch (the display metrics' xdpi and ydpi), asked
// once; 0 where it is not known
float PointsPerMm() {
    static float k = [] {
        JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
        float dpi = 0;
        if (env && activity) {
            auto clear = [&] { if (env->ExceptionCheck()) env->ExceptionClear(); };
            jclass ac = env->GetObjectClass(activity);
            jmethodID res = env->GetMethodID(ac, "getResources", "()Landroid/content/res/Resources;");
            jobject r = res ? env->CallObjectMethod(activity, res) : nullptr;
            clear();
            jclass rc = r ? env->GetObjectClass(r) : nullptr;
            jmethodID dm = rc ? env->GetMethodID(rc, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;") : nullptr;
            jobject m = dm ? env->CallObjectMethod(r, dm) : nullptr;
            clear();
            if (m) {
                jclass mc = env->GetObjectClass(m);
                jfieldID fx = env->GetFieldID(mc, "xdpi", "F"), fy = env->GetFieldID(mc, "ydpi", "F");
                clear();
                if (fx && fy) dpi = 0.5f * (env->GetFloatField(m, fx) + env->GetFloatField(m, fy));
                env->DeleteLocalRef(mc);
            }
            if (m) env->DeleteLocalRef(m);
            if (rc) env->DeleteLocalRef(rc);
            if (r) env->DeleteLocalRef(r);
            env->DeleteLocalRef(ac);
        }
        if (activity && env) env->DeleteLocalRef(activity);
        return dpi >= 100 && dpi <= 1000 ? dpi / 25.4f : 0.0f;  // pixels in a mm
    }();
    // the window's points are pixels over the density
    const float density = SDL_GetWindowPixelDensity(static_cast<SDL_Window*>(app::Window()));
    return k > 0 && density > 0 ? k / density : 0.0f;
}

// the camera stick's throw: what a console stick's cap travels to its gate, in the glass's own millimetres, so a thumb's
// effort is the same on any phone (the screen's fraction where the dpi is not known)
constexpr float kLookThrowMm = 6.0f;
float LookRange(float u) {
    const float pmm = PointsPerMm();
    return pmm > 0 ? kLookThrowMm * pmm : u * 0.5f;
}

// the device's vibrator: a one-shot of ms at amplitude 1..255 (-1 the default strength), or cancel when ms is 0.
// Any thread (SDL attaches it to the VM)
void Vibrate(long ms, int amplitude) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    auto clear = [&] { if (env->ExceptionCheck()) env->ExceptionClear(); };
    jclass ac = env->GetObjectClass(activity);
    jmethodID get = env->GetMethodID(ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jstring name = env->NewStringUTF("vibrator");
    jobject vib = get ? env->CallObjectMethod(activity, get, name) : nullptr;
    clear();
    if (vib) {
        jclass vc = env->GetObjectClass(vib);
        if (ms <= 0) {
            jmethodID cancel = env->GetMethodID(vc, "cancel", "()V");
            if (cancel) env->CallVoidMethod(vib, cancel);
            clear();
        } else {
            jclass fx = env->FindClass("android/os/VibrationEffect");
            jmethodID make = fx ? env->GetStaticMethodID(fx, "createOneShot", "(JI)Landroid/os/VibrationEffect;") : nullptr;
            jobject effect = make ? env->CallStaticObjectMethod(fx, make, jlong(ms), jint(amplitude)) : nullptr;
            clear();
            jmethodID vibrate = effect ? env->GetMethodID(vc, "vibrate", "(Landroid/os/VibrationEffect;)V") : nullptr;
            if (vibrate) env->CallVoidMethod(vib, vibrate, effect);
            clear();
            if (effect) env->DeleteLocalRef(effect);
            if (fx) env->DeleteLocalRef(fx);
        }
        env->DeleteLocalRef(vc);
        env->DeleteLocalRef(vib);
    }
    env->DeleteLocalRef(name);
    env->DeleteLocalRef(ac);
    env->DeleteLocalRef(activity);
}

// a waveform on the device's vibrator: step i lasts ms[i] at amplitude amp[i] (0..255, 0 off), played once. Any thread
void VibrateWave(const long* ms, const int* amp, int n) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    auto clear = [&] { if (env->ExceptionCheck()) env->ExceptionClear(); };
    jclass ac = env->GetObjectClass(activity);
    jmethodID get = env->GetMethodID(ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jstring name = env->NewStringUTF("vibrator");
    jobject vib = get ? env->CallObjectMethod(activity, get, name) : nullptr;
    clear();
    if (vib) {
        jlongArray times = env->NewLongArray(n);
        jintArray amps = env->NewIntArray(n);
        std::vector<jlong> t(ms, ms + n);
        env->SetLongArrayRegion(times, 0, n, t.data());
        env->SetIntArrayRegion(amps, 0, n, amp);
        jclass fx = env->FindClass("android/os/VibrationEffect");
        jmethodID make = fx ? env->GetStaticMethodID(fx, "createWaveform", "([J[II)Landroid/os/VibrationEffect;") : nullptr;
        jobject effect = make ? env->CallStaticObjectMethod(fx, make, times, amps, jint(-1)) : nullptr;
        clear();
        jclass vc = env->GetObjectClass(vib);
        jmethodID vibrate = effect ? env->GetMethodID(vc, "vibrate", "(Landroid/os/VibrationEffect;)V") : nullptr;
        if (vibrate) env->CallVoidMethod(vib, vibrate, effect);
        clear();
        if (effect) env->DeleteLocalRef(effect);
        if (fx) env->DeleteLocalRef(fx);
        env->DeleteLocalRef(vc);
        env->DeleteLocalRef(times);
        env->DeleteLocalRef(amps);
        env->DeleteLocalRef(vib);
    }
    env->DeleteLocalRef(name);
    env->DeleteLocalRef(ac);
    env->DeleteLocalRef(activity);
}

// a very short buzz (the Duck button reaching the stick). Window thread
void Tick() { Vibrate(18, -1); }

// the Duck button as a finger drags it from where it landed: the corner's wedge, moved with the finger
bool DuckDragged(const Finger& f) { return f.control == kCrouch; }
// how far a finger drags the button for it to have bent into the stick's ring (then it is crouch mode)
float DuckTravel(float u) { return 0.99f * u; }
// how far it has moved: straight up the way the stick is, never below where it began
float DuckRise(const Finger& f) { return std::min(f.y - f.y0, 0.0f); }

// the camera thumb is a mouse: its drag is relative motion, in the counts a mouse sends (the game's mouse look turns
// the camera by them). A unit of drag (a tenth of the short side) is this many counts, 0.04 degrees each at the
// mouse's sensitivity setting: a swipe across the short side turns about a half turn
constexpr float kCountsPerUnit = 300.0f;
// events come in uneven bursts and the game reads once a frame, so the drag waits in a pool that Merge lets out as an
// exponential ease of this many seconds (a drag stops this long after the finger does)
constexpr float kLookEase = 0.035f;
float g_pool_x = 0, g_pool_y = 0;  // counts not let out yet
// gyro aiming (touch_gyro): the phone's turning, in the counts a mouse would send, while a weapon is aimed. The device's
// sensor is opened on first use
constexpr float kGyroCountsPerRad = 1432.0f;  // 0.04 degrees a count
SDL_Sensor* g_gyro = nullptr;
bool g_gyro_tried = false;
// the rates about the screen's own axes, right and up (rad/s), from the device's, which are for a portrait hold
// (turns about those axes: about up is a turn left or right, about right is a tilt up or down)
bool GyroRates(float& right, float& up) {
    if (!g_gyro_tried) {
        g_gyro_tried = true;
        if (SDL_InitSubSystem(SDL_INIT_SENSOR)) {
            int n = 0;
            if (SDL_SensorID* ids = SDL_GetSensors(&n)) {
                for (int i = 0; i < n && !g_gyro; i++)
                    if (SDL_GetSensorTypeForID(ids[i]) == SDL_SENSOR_GYRO) g_gyro = SDL_OpenSensor(ids[i]);
                SDL_free(ids);
            }
        }
    }
    float d[3] = {};
    if (!g_gyro || !SDL_GetSensorData(g_gyro, d, 3)) return false;
    switch (SDL_GetCurrentDisplayOrientation(SDL_GetPrimaryDisplay())) {
        case SDL_ORIENTATION_LANDSCAPE: right = -d[1], up = d[0]; break;
        case SDL_ORIENTATION_LANDSCAPE_FLIPPED: right = d[1], up = -d[0]; break;
        case SDL_ORIENTATION_PORTRAIT_FLIPPED: right = -d[0], up = -d[1]; break;
        default: right = d[0], up = d[1]; break;
    }
    return true;
}
float g_rest_x = 0, g_rest_y = 0;  // the fractions of a count let out so far
uint64_t g_pool_us = 0;            // when Merge last let some out

// a stick's deflection, -1 to 1 each way, y up
void Deflection(const Finger& f, float& x, float& y) {
    float range = f.control == kRightStick ? LookRange(Unit(g_w, g_h)) : Range(Unit(g_w, g_h));
    x = (f.x - f.x0) / range;
    y = (f.y0 - f.y) / range;
    float len = std::sqrt(x * x + y * y);
    if (len > 1) x /= len, y /= len;
    // the game reads each axis on its own, so a full diagonal of a round throw (0.71, 0.71) walks slower than straight:
    // the movement stick's circle is stretched onto a square, a diagonal reaching 1 on both axes
    if (f.control == kLeftStick) {
        const float m = std::max(std::fabs(x), std::fabs(y));
        if (m > 0) {
            const float l = std::sqrt(x * x + y * y), k = l / m;
            x = std::clamp(x * k, -1.0f, 1.0f);
            y = std::clamp(y * k, -1.0f, 1.0f);
        }
    }
}

int16_t Axis(float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767); }

}  // namespace

// the prompts follow the last input used, and with no controller that is the keyboard's: a finger is a pad's
void Init() {
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");
    input::Used(0, input::Source::Controller);
}

void SetMenuQuery(bool (*query)()) { g_menu_query = query; }
void SetHostMenuQuery(bool (*query)()) { g_host_menu_query = query; }
void SetBackQuery(bool (*query)()) { g_back_query = query; }
void SetMatchQuery(bool (*query)()) { g_match_query = query; }
void SetLookSink(void (*sink)(int, int)) { g_look_sink = sink; }
void SetMeleeQuery(bool (*query)()) { g_melee_query = query; }
void SetMeleeCombatQuery(bool (*query)()) { g_melee_combat_query = query; }
void SetGunQuery(bool (*query)()) { g_gun_query = query; }
void SetRangedQuery(bool (*query)()) { g_ranged_query = query; }
void SetPadQuery(bool (*query)()) { g_pad_query = query; }
void SetAimQuery(bool (*query)()) { g_aim_query = query; }
void SetToggleQuery(bool (*query)()) { g_toggle_query = query; }
void SetTankQuery(bool (*query)()) { g_tank_query = query; }
void SetAlienQuery(bool (*query)()) { g_alien_query = query; }
void SetRaceQuery(bool (*query)()) { g_race_query = query; }
void SetBarrelQuery(bool (*query)()) { g_barrel_query = query; }
void SetNoCombatQuery(bool (*query)()) { g_nocombat_query = query; }
void SetSwimQuery(int (*query)()) { g_swim_query = query; }
void SetAirQuery(bool (*query)()) { g_air_query = query; }
void SetScopeQuery(bool (*query)()) { g_scope_query = query; }
void SetVehicleQuery(int (*query)()) { g_vehicle_query = query; }
void SetPostureQuery(bool (*query)()) { g_posture_query = query; }
void SetZoomQuery(bool (*query)()) { g_zoom_query = query; }
void SetChuteQuery(int (*query)()) { g_chute_query = query; }
void SetEjectQuery(bool (*query)()) { g_eject_query = query; }
void SetWheelQuery(int (*count)(int, int&)) { g_wheel_count = count; }
void SetWheelSelect(void (*select)(int, int)) { g_wheel_select = select; }
void SetMatchControlsQuery(void (*query)(MatchControls&)) { g_controls_query = query; }
void SetPhotoQuery(int (*query)(), void (*toggle)()) { g_photo_query = query, g_photo_toggle = toggle; }

bool Active(int port) {
    if (port != 0) return false;
    std::lock_guard lock(g_lock);
    return g_shown || Shown();
}

// the game's rumble on the phone while the on-screen controller drives the port: the stronger motor sets the strength,
// and the game's zero stops it. The game thread; only a change reaches the vibrator, and the one-shot's length is a
// backstop should the game never send the zero
void Rumble(int port, uint16_t left, uint16_t right) {
    // The game sends its envelope's value every tick; a pad's motors are heavy and take a moment to spin up and down, which a
    // phone's don't (an abrupt on and off, "flat"). So each new level is played as the lagged path a console motor takes to it
    // (a first-order lag, quicker up than down), a waveform of 10 ms steps, and the end of a rumble spins down instead of
    // cutting. The two motors are one level here: most phones have one, so the light one adds to the heavy, capped at full
    static float played = 0;  // the level the waveform has reached (game thread)
    static float target = -1;
    const float l = float(left) / 65535.0f, r = float(right) / 65535.0f;
    const float level = !g_phone_vibration ? 0.0f : std::min(1.0f, std::max(l, r) + 0.5f * std::min(l, r));
    if (level > 0 && !Active(port)) return;
    if (std::fabs(level - target) < 1.0f / 255.0f) return;
    target = level;
    constexpr int kPhoneFloor = 40;  // the amplitude a phone's motor starts to turn at
    // the level to the amplitude: a phone's motor does not turn at all below a floor, and feels linear to the ear above it
    auto amplitude = [](float v) { return v < 0.02f ? 0 : int(std::lround(kPhoneFloor + (255 - kPhoneFloor) * std::pow(v, 0.7f))); };
    constexpr int kMaxSteps = 14;
    constexpr float kStepMs = 10.0f;
    long ms[kMaxSteps + 1];
    int amp[kMaxSteps + 1];
    int n = 0;
    const float tau = level > played ? 35.0f : 70.0f;  // up spins quicker than down
    const float k = 1.0f - std::exp(-kStepMs / tau);
    float v = played;
    while (n < kMaxSteps && std::fabs(level - v) > 0.03f) {
        v += (level - v) * k;
        ms[n] = long(kStepMs);
        amp[n++] = amplitude(v);
    }
    played = level;
    if (level > 0) {
        ms[n] = 1500;  // a backstop should the game never send the zero
        amp[n++] = amplitude(level);
    } else {
        ms[n] = 1;
        amp[n++] = 0;
    }
    VibrateWave(ms, amp, n);
}
void SetCoverQuery(int (*query)()) { g_cover_query = query; }
void ControllerUsed() { g_touched = false; }
void OtherUsed() { g_other = true; }

MenuDrag Drag() {
    std::lock_guard lock(g_lock);
    return g_drag;
}

bool Pointer(float& x, float& y, bool& down) {
    if (!g_tap_set.load()) return false;
    const int64_t age = int64_t(SDL_GetTicks()) - int64_t(g_tap_ms.load());  // negative: a second tap's click not yet due
    if (age > int64_t(kHoldMs)) return g_tap_set.store(false), false;
    x = g_tap_x.load(), y = g_tap_y.load();
    down = age >= 0 && age < int64_t(kClickMs);
    return true;
}

// Android's back button does what the top left button does now: Back (or the door) on a frontend screen, Pause in play
// and in a cutscene, nothing where it is not drawn. False while the controller is hidden, for the caller's own key
bool BackPressed() {
    int w = 0, h = 0;
    SDL_GetWindowSize(static_cast<SDL_Window*>(app::Window()), &w, &h);
    std::lock_guard lock(g_lock);
    g_w = float(w);
    g_h = float(h);
    if (!Shown()) return false;
    for (const Button& b : Layout(g_w, g_h)) {
        if (InPhoto()) {  // out of photo mode
            if (Ready(g_photo_toggle)) g_photo_toggle();
        } else if (b.control == kStart) g_start_ms = SDL_GetTicks();
        else if (b.control == kB && !*b.label) g_back_ms = SDL_GetTicks(), g_back_set = true;
        else continue;
        break;
    }
    return true;
}

// a fling: a stroke that keeps above kStrokeSpeed for kFlingRun units (nearly half the short side: more than an aim ever goes) and
// is above kFlingSpeed as it gets there (all units a second) starts the camera turning on its own, from the finger's own speed,
// so the turn carries on as the finger slows; the rate climbs from there to kSpinTop over kSpinRamp seconds (units of finger
// travel a second, as a drag would turn). It goes on until the finger lifts or comes back
constexpr float kFlingSpeed = 6.0f, kStrokeSpeed = 3.0f, kFlingRun = 4.0f, kSpinRate = 12.0f, kSpinTop = 40.0f, kSpinRamp = 0.8f;
constexpr float kSpinBreak = 0.3f;  // units: the way back from its furthest point that ends a spin

// a camera finger moved to (x, y): its sideways speed and stroke, the fling that starts a spin, the way back that ends one
void SpinTrack(Finger& f, float x, float y) {
    const float u = Unit(g_w, g_h);
    const uint64_t now = SDL_GetTicks(), since = std::max(f.last_ms, f.down_ms);
    const float dt = std::clamp(float(now - since) * 1e-3f, 0.004f, 0.1f), dx = (x - f.lx) / u;
    f.last_ms = now;
    f.vx += 0.5f * (dx / dt - f.vx);
    if (f.spin) {
        // the finger's furthest point the spin's way, and a way back from it is a new drag, not the spin's finger
        if (float(f.arm) * (x - f.rest_x) > 0) f.rest_x = x;
        else if (float(f.arm) * (x - f.rest_x) < -kSpinBreak * u) f.spin = false, f.arm = 0, f.run = 0;
        return;
    }
    if (std::fabs(f.vx) >= kStrokeSpeed && (f.run == 0 || f.run * f.vx > 0)) {
        // a stroke that dips in speed is still the stroke; a stall or a turn back is the end of it
        f.run += dx;
        if (std::fabs(f.run) >= kFlingRun && std::fabs(f.vx) >= kFlingSpeed) {
            f.arm = f.run < 0 ? -1 : 1, f.spin = true, f.spin_ms = now, f.rest_x = x;
            f.spin0 = std::max(std::fabs(f.vx), kSpinRate);
        }
    } else {
        f.run = 0;
    }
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
    if (e.type == SDL_EVENT_FINGER_DOWN) g_touched = true, g_other = false;  // a touch brings the controls back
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
    if (e.type == SDL_EVENT_FINGER_DOWN && g_column >= 0) {
        // a wheel's column is up: a touch on one of its buttons chooses it, a touch anywhere else puts the column away; either way the
        // touch is that and nothing more
        int selected = -1;
        const int n = Ready(g_wheel_count) ? g_wheel_count(g_column, selected) : 0;
        std::vector<ImVec2> cells;
        float half = 0;
        if (ColumnCells(g_column, n, g_w, g_h, cells, half))
            for (int i = 0; i < n; i++)
                if (std::fabs(x - cells[size_t(i)].x) <= half * 1.15f && std::fabs(y - cells[size_t(i)].y) <= half * 1.15f && Ready(g_wheel_select)) {
                    g_wheel_select(g_column, i);
                    break;
                }
        g_column = -1;
        return false;
    }
    if (e.type == SDL_EVENT_FINGER_DOWN) {
        Finger* f = std::find_if(std::begin(g_fingers), std::end(g_fingers), [](const Finger& f) { return f.control == -1; });
        if (f == std::end(g_fingers)) return false;
        const bool menu_screen = MenuScreen();
        *f = {e.tfinger.fingerID, menu_screen ? kSwipe : StickAt(x, y, g_w, g_h), x, y, x, y, false, false, SDL_GetTicks()};
        f->lx = x, f->ly = y;
        for (const Button& b : Layout(g_w, g_h)) {
            if (b.shape == 3) {  // a ring segment, a little wide all round
                Edge ea, eb;
                SegmentEdges(b, ea, eb);
                const float dx = x - b.sx, dy = y - b.sy, d = std::sqrt(dx * dx + dy * dy), slack = 0.3f * b.r;
                if (d >= b.r0 - slack && d <= b.r1 + slack && (x - ea.p.x) * ea.n.x + (y - ea.p.y) * ea.n.y >= -slack &&
                    (x - eb.p.x) * eb.n.x + (y - eb.p.y) * eb.n.y >= -slack)
                    f->control = b.control;
                continue;
            }
            if (b.shape == 4) {  // a half pill, a little wide all round; the gap goes to the nearer half
                const float dx = x - b.sx, dy = (y - b.sy) * b.side, slack = 0.3f * b.r;
                if (std::fabs(dx) <= b.r1 + slack && dy >= 0 && dy <= b.r0 + slack) f->control = b.control;
                continue;
            }
            // a little past the drawn circle: thumbs land wide
            float r = b.r * 1.25f;
            const float dx = std::max(std::fabs(x - b.x) - std::max(b.hw - b.r, 0.0f), 0.0f);
            if (dx * dx + (y - b.y) * (y - b.y) <= r * r) f->control = b.control;
        }
        if (f->control == kSwipe) DragDown(f->id, x, y);
        if (const Finger *a, *b; f->control == kSwipe && Pair(a, b)) {
            g_drag.down = g_drag.vertical = false;
            // the second finger: a pinch, not a drag or a tap
            for (Finger& g : g_fingers)
                if (g.control == kSwipe) g.moved = true;
            g_pinch_d0 = Apart(*a, *b), g_pinch_done = false;
        }
        // a match's Fire wedge with a weapon mode a tap fires once (g_aim_query, as the camera side's tap): the touch is the shot, no drag
        if (f->control == kTrigger && InMatch() && Ready(g_aim_query) && g_aim_query()) QueueFire();
        if (f->control == kRightStick) {  // the aim thumb is down already: this finger fires
            for (const Finger& g : g_fingers)
                if (&g != f && g.control == kRightStick) f->control = kFire, QueueFire();
            // tap, then touch again and stay: this thumb aims and holds RT, for a bat swing or an uzi
            if (f->control == kRightStick && !InTank() && !(InMatch() && Ready(g_aim_query) && g_aim_query()) && g_tap_up_ms && SDL_GetTicks() - g_tap_up_ms < kDoubleMs) f->fire = true;
            g_tap_up_ms = 0;
        }
        if (const Finger *a, *b; PlayFinger(*f) && PlayPair(a, b)) g_zoom_d0 = Apart(*a, *b), g_zoom_done = false;
        return false;  // Options, Back and Pause act on the lift (below)
    }
    Finger* f = Find(e.tfinger.fingerID);
    if (!f) return false;
    f->x = x;
    f->y = y;
    if (const Finger *a, *b; f->control == kSwipe && g_drag.down && f->id == g_drag_finger && !Pair(a, b))
        DragMove(x, y, e.type != SDL_EVENT_FINGER_MOTION, Unit(g_w, g_h), g_h);
    // Options, Back (a frontend screen's) and Pause act when the finger lifts over the button it landed on, not when it lands
    if (e.type == SDL_EVENT_FINGER_UP && (f->control == kMenu || f->control == kStart || f->control == kPhoto || f->control == kShutter || (f->control == kB && MenuScreen()))) {
        const int control = f->control;
        bool inside = false;
        for (const Button& b : Layout(g_w, g_h)) {
            if (b.control != control || b.shape >= 3) continue;
            const float r = b.r * 1.25f, dx = std::max(std::fabs(x - b.x) - std::max(b.hw - b.r, 0.0f), 0.0f);
            inside = dx * dx + (y - b.y) * (y - b.y) <= r * r;
        }
        f->control = -1;
        if (inside) {
            if (control == kStart) g_start_ms = SDL_GetTicks();
            else if (control == kB) g_back_ms = SDL_GetTicks(), g_back_set = true;
            else if (control == kPhoto && Ready(g_photo_toggle)) g_photo_toggle();
            else if (control == kShutter) screenshot::Request();
        }
        return inside && control == kMenu;
    }
    // dragged from the corner into the stick's area: the finger is the left stick from there (no movement before), and
    // keeps ducking until it lifts
    // the button rides the finger (Draw): once its centre is at the stick's centre it is crouch mode, and the button is gone
    if (f->control == kCrouch && e.type == SDL_EVENT_FINGER_MOTION) {
        const float u = Unit(g_w, g_h);
        if (-DuckRise(*f) >= DuckTravel(u)) {
            f->control = kLeftStick, f->latched = true;
            f->x0 = x, f->y0 = y;
            Tick();
        }
    }
    // the camera thumb: how far it moved since its last step, as mouse counts (the whole ones go on, the rest waits)
    // (the Fire wedge's finger is a camera thumb too: it holds RT and drags the view)
    if ((f->control == kRightStick || f->control == kTrigger) && e.type == SDL_EVENT_FINGER_MOTION && Ready(g_look_sink) && !Cutscene()) {
        if (!AnalogLook() || f->control == kTrigger) {
            SpinTrack(*f, x, y);
            const float k = kCountsPerUnit / Unit(g_w, g_h);
            // a spinning finger's own sideways drag the spin's way is not added: the spin's rate began at its speed
            float mx = x - f->lx;
            if (f->spin && float(f->arm) * mx > 0) mx = 0;
            g_pool_x += mx * k, g_pool_y += (y - f->ly) * k;
        }
        f->lx = x, f->ly = y;
    }
    // a camera thumb that strayed past a thumb-roll's reach at any point (even if it came back) was turning the view, not tapping
    if (f->control == kRightStick && e.type == SDL_EVENT_FINGER_MOTION && !f->moved) {
        const float r = 0.22f * Unit(g_w, g_h);
        if ((x - f->x0) * (x - f->x0) + (y - f->y0) * (y - f->y0) > r * r) f->moved = true;
    }
    // a pinch in play: spreading holds LT (zoom in) and must start with the fingers close together, closing lets it go
    if (const Finger *a, *b; e.type == SDL_EVENT_FINGER_MOTION && !g_zoom_done && !InMatch() && !InTank() && !InAlien() && PlayFinger(*f) && PlayPair(a, b)) {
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
            // a tap landing while the last one's click is still showing would leave the button down throughout, with no
            // new press to see (a short first tap makes that easy): its click starts after the last one's, with a gap
            uint64_t at = SDL_GetTicks();
            if (g_tap_set.load()) at = std::max(at, g_tap_ms.load() + kClickMs + kClickGapMs);
            g_tap_x = x, g_tap_y = y, g_tap_ms = at, g_tap_set = true;  // the flag last
        }
    }
    if (f->control == kRightStick && e.type == SDL_EVENT_FINGER_UP && !f->fire) {  // a short, still touch is a tap
        const float u = Unit(g_w, g_h);
        if (!f->moved && SDL_GetTicks() - f->down_ms < kDoubleMs && std::hypot(x - f->x0, y - f->y0) < 0.35f * u) {
            g_tap_up_ms = SDL_GetTicks();
            // with a melee weapon in hand, in the alien fight, or in a tank (a shot is a click, not a hold), the tap itself is the swing, on the lift: a look drag starts as a touch too
            // (a single-shot weapon fires on a tap that stayed put: a brief turn of the camera is not a shot)
            if ((Ready(g_melee_combat_query) && g_melee_combat_query()) || InTank() || InAlien() || (Ready(g_aim_query) && g_aim_query() && !f->moved)) QueueFire();
        }
    }
    // a double tap on the Zoom button toggles the pinch's LT (first person), the same as spreading or closing two fingers
    if (f->control == kRs && e.type == SDL_EVENT_FINGER_UP && !InMatch() && !InTank() && !InAlien() && !InPhoto()) {
        const uint64_t now = SDL_GetTicks();
        if (now - f->down_ms < kDoubleMs) {
            if (g_zoom_tap_ms && now - g_zoom_tap_ms < kDoubleMs * 2) g_zoom = !g_zoom, g_zoom_tap_ms = 0;
            else g_zoom_tap_ms = now;
        } else g_zoom_tap_ms = 0;
    }
    // a held shot lifting leaves the same short window: the next touch resumes it, so an odd tap count still fires
    // (not after half a second of steady fire: that was a burst, and the next touch is a new one)
    // (nor after a drag that turned the view: back to back drags would each fire the next)
    if (f->control == kRightStick && e.type == SDL_EVENT_FINGER_UP && f->fire && !f->moved && SDL_GetTicks() - f->down_ms < kBurstMs)
        g_tap_up_ms = SDL_GetTicks();
    // a wheel button touched briefly is a tap on its button (the game cycles on a short press): it is pressed for a tap's moment
    if (e.type == SDL_EVENT_FINGER_UP)
        if (const int wk = WheelKind(f->control); wk >= 0 && g_column < 0 && SDL_GetTicks() - f->down_ms < kWheelMs)
            g_pulse_ms[wk] = SDL_GetTicks();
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
        if (!Shown() || Cutscene() || !Ready(g_look_sink)) {
            g_pool_x = g_pool_y = g_rest_x = g_rest_y = 0;
        } else {
            // a fling turns the camera on its own: the rate ramps up from where the spin began
            const uint64_t ms = SDL_GetTicks();
            for (Finger& f : g_fingers) {
                if ((f.control != kRightStick || AnalogLook()) && f.control != kTrigger) {
                    f.spin = false;
                    continue;
                }
                if (!f.spin) continue;
                const float t = std::min(float(ms - f.spin_ms) * 1e-3f / kSpinRamp, 1.0f);
                g_pool_x += float(f.arm) * (f.spin0 + (kSpinTop - f.spin0) * t) * dt * kCountsPerUnit;
            }
        }
        // gyro aiming: only where a weapon is aimed (a gun in combat mode, a single-shot weapon's sight, a match's scope, a tank's aim button held:
        // the game's aim mode takes the look's motion there, and out of it the same motion would turn the driving camera)
        bool tank_aim = false;
        if (InTank())
            for (const Finger& f : g_fingers) tank_aim |= f.control == kRs;
        // a thumb on the camera holds the gyro still: the finger turns the camera alone, and lifting it takes the phone up
        // again from wherever it points (the way to recentre)
        bool thumb = false;
        for (const Finger& f : g_fingers) thumb |= f.control == kRightStick;
                const bool aimed = tank_aim || (Ready(g_aim_query) && g_aim_query()) || (!InMatch() && Ready(g_ranged_query) && g_ranged_query()) ||
                           (InMatch() && Ready(g_scope_query) && g_scope_query());
        if (!thumb && Shown() && !Cutscene() && Ready(g_look_sink) && (g_gyro_mode == 2 || (g_gyro_mode == 1 && aimed))) {
            float right = 0, up = 0;
            if (GyroRates(right, up)) {
                const float k = dt * kGyroCountsPerRad * float(g_gyro_sens) * 0.01f;
                g_pool_x -= up * k, g_pool_y -= right * k;
            }
        }
        if (g_pool_x != 0 || g_pool_y != 0) {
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
    if (g_column >= 0 && (!InMatch() || MenuScreen() || Cutscene())) g_column = -1;
    DropZoom();
    pad.connected = true;
    if (g_zoom) pad.analog[kLt - kA] = 0xFF;
    // photo mode reads the sticks and the pill's triggers alone: no tap, held or wheel press moves its camera
    const bool photo = InPhoto();
    if (photo) g_fire_n = 0;
    // Back (the arrow or a pinch): B, or the pad's Back where it asks to quit
    auto back = [&] {
        if (Ready(g_back_query) && g_back_query()) pad.buttons |= 1 << kBack;
        else pad.analog[kB - kA] = 0xFF;
    };
    // a tap over a movie is A, which skips it
    if (g_tap_set && SDL_GetTicks() >= g_tap_ms.load() && SDL_GetTicks() - g_tap_ms.load() < kClickMs && CoverKind() == 1) pad.analog[0] = 0xFF;
    while (g_fire_n && SDL_GetTicks() - g_fire_q[0] >= kClickMs && SDL_GetTicks() >= g_fire_q[0])  // a pulse that has run its course
        std::copy(g_fire_q + 1, g_fire_q + g_fire_n, g_fire_q), g_fire_n--;
    if (g_fire_n && SDL_GetTicks() >= g_fire_q[0]) pad.analog[kRt - kA] = 0xFF;
    if (g_back_set && SDL_GetTicks() - g_back_ms < kClickMs) back();
    if (g_start_ms && SDL_GetTicks() - g_start_ms < kClickMs) pad.buttons |= 1 << kStart;
    if (Cutscene()) {
        for (const Finger& f : g_fingers)
            if (f.control != -1 && f.control != kStart) pad.analog[kY - kA] = 0xFF;  // any other finger skips it: Y, which does nothing (A buffers into a jump)
        return;
    }
    // a match's scope: the camera thumb drags, and starts its stick afresh where it is when the scope lets go
    const bool analog_look = AnalogLook();
    if (!analog_look)
        for (Finger& f : g_fingers)
            if (f.control == kRightStick) f.x0 = f.x, f.y0 = f.y;
    for (int k = 0; k < 3; k++)
        if (g_pulse_ms[k] && SDL_GetTicks() - g_pulse_ms[k] < kClickMs && InMatch()) pad.analog[kWheelControl[k] - kA] = 0xFF;
    for (const Finger& f : g_fingers) {
        if (f.control == -1) continue;
        if (const int wk = WheelKind(f.control); wk >= 0) {
            // held: never the button (the game's wheel would open); past a moment, the column of its items
            // (not in a vehicle: the steed's mode button only cycles, its wheel is not the player's)
            if (g_column < 0 && SDL_GetTicks() - f.down_ms >= kWheelMs && !(Ready(g_vehicle_query) && g_vehicle_query())) {
                int selected = -1;
                if (Ready(g_wheel_count) && g_wheel_count(wk, selected) >= 2) g_column = wk;
            }
            continue;
        }
        if (Ducking(f)) pad.analog[kRt - kA] = 0xFF;
        if (f.control == kCrouch) continue;
        if (f.control == kStart) {
            // Pause: pressed on release (Handle)
        } else if (f.control < 8) {
            pad.buttons |= uint16_t(1 << f.control);
        } else if (f.control == kB && MenuScreen()) {
            // Back: pressed on release (Handle)
        } else if (f.control < kMenu) {
            pad.analog[f.control - kA] = 0xFF;
        } else if (f.control == kTrigger) {  // a match's Fire wedge: RT while held (a tap-fired weapon's shot is the landing's pulse)
            if (!(InMatch() && Ready(g_aim_query) && g_aim_query())) pad.analog[kRt - kA] = 0xFF;
        } else if (f.control == kFire && !photo) {
            pad.analog[kRt - kA] = 0xFF;
        } else if (f.control == kRightStick) {  // the camera thumb moves no stick: Handle sends its drag as mouse motion
            if (f.fire && !photo) pad.analog[kRt - kA] = 0xFF;
            if (analog_look) {  // the touch_analog_look setting, and a match's: it is the right stick, centred where the thumb landed
                float x, y;
                Deflection(f, x, y);
                pad.rx = Axis(x);
                pad.ry = Axis(y);
            }
        } else if (f.control == kLeftStick) {
            float x, y;
            Deflection(f, x, y);
            // not plain negation, as input::Poll has it: the console's range is -32768 to 32767
            pad.lx = Axis(x);
            pad.ly = Axis(y);
        }
    }
    // the southpaw schemes move on the right stick and look on the left
    if (InMatch() && Controls().southpaw) {
        std::swap(pad.lx, pad.rx);
        std::swap(pad.ly, pad.ry);
    }
}

// the icons' atlas (touch_icons/*.svg, tools/graphics/touch_icons.py): white shapes on clear, tinted where drawn; the order is the
// tool's
enum Icon : int { kIconJump, kIconCrouch, kIconReload, kIconSword, kIconCrosshair, kIconGear, kIconBack, kIconPause, kIconDoor, kIconLightbulb, kIconSwordOff, kIconCrosshairOff, kIconShield, kIconArrowUp, kIconArrowDown, kIconZoom, kIconLightbulbOff, kIconStance, kIconThrust, kIconParachute, kIconEject, kIconCamera, kIconCount };
constexpr int kAtlasCols = 4, kAtlasRows = 6;
ImTextureData* g_atlas = nullptr;

bool AtlasReady() {
    if (g_atlas) return true;
    SDL_Surface* png = SDL_LoadPNG_IO(SDL_IOFromConstMem(kIconAtlasPng, sizeof(kIconAtlasPng)), true);
    if (!png) return false;
    SDL_Surface* rgba = SDL_ConvertSurface(png, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(png);
    if (!rgba) return false;
    g_atlas = IM_NEW(ImTextureData)();
    g_atlas->Create(ImTextureFormat_RGBA32, rgba->w, rgba->h);
    for (int y = 0; y < rgba->h; y++)
        std::memcpy(g_atlas->GetPixelsAt(0, y), static_cast<const unsigned char*>(rgba->pixels) + size_t(y) * rgba->pitch, size_t(rgba->w) * 4);
    SDL_DestroySurface(rgba);
    ImGui::RegisterUserTexture(g_atlas);
    return true;
}

// an icon `side` wide about c
void DrawAtlasIcon(ImDrawList* dl, int icon, ImVec2 c, float side) {
    if (!AtlasReady()) return;
    const float cw = 1.0f / kAtlasCols, ch = 1.0f / kAtlasRows;
    const float u0 = float(icon % kAtlasCols) * cw, v0 = float(icon / kAtlasCols) * ch;
    const float h = side * 0.5f;
    dl->AddImage(g_atlas->GetTexRef(), ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), ImVec2(u0, v0), ImVec2(u0 + cw, v0 + ch), kText);
}

// a face button's picture instead of its word: Jump a leaping man, Duck a crouching one, Combat a sword (a melee
// weapon in hand) or a sight (a ranged one), Reload a circling arrow with a magazine
bool DrawIcon(ImDrawList* dl, const Button& b, ImVec2 c) {
    const std::string_view name = b.label;
    const float side = b.r * 1.15f;
    int icon;
    if (b.control == kInert) return true;  // nothing to show
    // the steed's Jump is its thrust; the sky jockey's, where a press opens the parachute, is a parachute
    if (name == "Jump") icon = InMatch() && Ready(g_vehicle_query) && g_vehicle_query() == 1 ? kIconThrust : InMatch() && Ready(g_chute_query) && g_chute_query() == 1 ? kIconParachute : kIconJump;
    else if (name == "Use") icon = Ready(g_vehicle_query) && g_vehicle_query() ? kIconArrowUp : kIconLightbulb;  // in a vehicle it leaves it
    else if (name == "Eject") icon = kIconEject;
    else if (name == "Weapon") icon = kIconCrosshair;
    else if (name == "Duck") icon = kIconCrouch;
    else if (name == "Reload") icon = kIconReload;
    else if (name == "Up") icon = kIconArrowUp;
    else if (name == "Down") icon = kIconArrowDown;
    else if (name == "Zoom") icon = kIconZoom;
    else if (name == "Crouch") icon = kIconStance;
    else if (name == "Fire") icon = kIconCrosshair;
    else if (name == "Combat") icon = InAlien() ? kIconShield : Swim() == 1 || Swim() == 3 ? kIconArrowDown : !InTank() && Ready(g_toggle_query) && g_toggle_query() ? kIconLightbulbOff : Ready(g_pad_query) && g_pad_query() ? kIconLightbulb : !InTank() && Ready(g_melee_combat_query) && g_melee_combat_query() ? kIconSwordOff : !InTank() && Ready(g_ranged_query) && g_ranged_query() ? kIconCrosshairOff : Ready(g_melee_query) && g_melee_query() && !InTank() ? kIconSword : kIconCrosshair;
    else return false;
    // a button whose picture changes: the old one shrinks away, then the new one grows in
    struct Swap { int cur = -1, prev = -1; float t = 1; };
    // by the button's word, not its control: Use and Reload are both A in some schemes
    static std::map<std::string_view, Swap> swaps;
    Swap& w = swaps[name];
    if (w.cur < 0) w.cur = icon;
    else if (w.cur != icon) w.prev = w.cur, w.cur = icon, w.t = 0;
    w.t = std::min(1.0f, w.t + std::min(ImGui::GetIO().DeltaTime, 0.1f) / 0.18f);
    if (w.t >= 1) DrawAtlasIcon(dl, w.cur, c, side);
    else if (w.t < 0.5f) DrawAtlasIcon(dl, w.prev, c, side * (1 - 2 * w.t));
    else DrawAtlasIcon(dl, w.cur, c, side * (2 * w.t - 1));
    return true;
}

// a button at s of its size, about its own centre: a circle about its middle, a segment or a half pill about the point its
// shape is cut about (its picture riding with it)
Button Shrunk(Button b, float s) {
    if (b.shape >= 3) {
        b.x = b.sx + (b.x - b.sx) * s, b.y = b.sy + (b.y - b.sy) * s;
        b.r0 *= s, b.r1 *= s, b.o0 *= s, b.o1 *= s, b.rho *= s;
    }
    b.r *= s, b.hw *= s;
    return b;
}

// a button at s of its size about the point p: its shape and picture shrink towards it
Button ShrunkAbout(Button b, float px, float py, float s) {
    b.sx = px + (b.sx - px) * s, b.sy = py + (b.sy - py) * s;
    b.r0 *= s, b.r1 *= s, b.o0 *= s, b.o1 *= s, b.rho *= s, b.r *= s;
    return b;
}

void Draw() {
    std::lock_guard lock(g_lock);
    g_shown = Shown();
    if (!g_shown) {
        gpu::g_hud_slots.store(false);
        gpu::g_hud_slot_steed.store(false);
        return;
    }
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    if (size.x <= 0 || size.y <= 0) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    float u = Unit(size.x, size.y);
    auto held = [&](int control) {
        return std::any_of(std::begin(g_fingers), std::end(g_fingers), [&](const Finger& f) { return f.control == control; });
    };
    const bool fire_held = std::any_of(std::begin(g_fingers), std::end(g_fingers), [](const Finger& f) { return f.control == kRightStick && f.fire; });
    float duck_dy = 0, ring = Range(u);  // ring: the resting stick's outer ring
    bool duck_latched = false;
    for (const Finger& f : g_fingers) {
        if (DuckDragged(f)) duck_dy = DuckRise(f);
        if (f.control == kLeftStick && f.latched) duck_latched = true;
    }
    // Jump and its ring give way to the underwater pair and back: the old buttons shrink away, then the new ones grow in
    static bool shown_under = false;
    static float grown = 1;
    const float dt_cluster = std::min(ImGui::GetIO().DeltaTime, 0.1f) / 0.12f;
    if (shown_under != (Swim() == 2)) {
        grown -= dt_cluster;
        if (grown <= 0) grown = 0, shown_under = !shown_under;
    } else {
        grown = std::min(1.0f, grown + dt_cluster);
    }
    const float cluster = grown * grown * (3 - 2 * grown);
    // the Duck corner goes the same way when the water takes it away and comes back with the land
    static float duck_grown = 1;
    duck_grown = CrouchCorner() ? std::min(1.0f, duck_grown + dt_cluster) : CrouchCorner(true) ? std::max(0.0f, duck_grown - dt_cluster) : 0.0f;
    const float duck_scale = duck_grown * duck_grown * (3 - 2 * duck_grown);
    // and Combat where he cannot dive, and in the air
    static float combat_grown = 1;
    combat_grown = Swim() != 3 && !Air() && !InRace() && !NoCombat() ? std::min(1.0f, combat_grown + dt_cluster) : std::max(0.0f, combat_grown - dt_cluster);
    const float combat_scale = combat_grown * combat_grown * (3 - 2 * combat_grown);
    bool placed[gpu::kHudSlots] = {};  // the squares that have a place this frame
    bool slots_on = InMatch();  // the squares' places (in a match, always: the game's panel pieces are left out where no square is), for the pictures the game draws into them (gpu::g_hud_slots)
    const std::vector<Button> layout = Layout(size.x, size.y, shown_under ? 1 : 0, CrouchCorner(true) && duck_grown > 0 ? 1 : 0, combat_grown > 0 ? 1 : 0);
    // a control two buttons share (Reload and Use are both A in some schemes) lights only the one the finger landed nearer to
    auto touched = [&](const Button& b) {
        for (const Finger& f : g_fingers) {
            if (f.control != b.control) continue;
            bool nearest = true;
            const float d = (f.x0 - b.x) * (f.x0 - b.x) + (f.y0 - b.y) * (f.y0 - b.y);
            for (const Button& o : layout)
                if (&o != &b && o.control == b.control && (f.x0 - o.x) * (f.x0 - o.x) + (f.y0 - o.y) * (f.y0 - o.y) < d) nearest = false;
            if (nearest) return true;
        }
        return false;
    };
    for (Button b : layout) {
        if (combat_scale < 1 && b.shape == 3 && std::string_view(b.label) == "Combat") b = ShrunkAbout(b, b.x, b.y, combat_scale);
        if (cluster < 1 && !InPhoto() && b.control != kStart && b.control != kMenu && b.control != kPhoto && b.control != kCrouch) b = Shrunk(b, cluster);
        if (b.control == kCrouch) {
            if (duck_latched) continue;  // crouch mode: the button is gone until the finger lifts
            // the wedge keeps its size (its middle line's length, its thickness) and rides the finger up, bending as it goes: the
            // centre it curves about comes down to the stick's centre, so it ends as a piece of the stick's ring, which has
            // grown by then to just hold it
            const float tr = DuckTravel(u), t = std::clamp(-duck_dy / tr, 0.0f, 1.0f);
            const float thick = b.r1 - b.r0, rm0 = (b.r0 + b.r1) / 2, rho = rm0 - t * tr, mid = (b.a0 + b.a1) / 2;
            const float half = (b.a1 - b.a0) / 2 * rm0 / rho;
            ring = Range(u) + (rho + thick / 2 + 0.1f * u - Range(u)) * t;
            ring = std::max(ring, Range(u));
            b.y += duck_dy, b.sy += duck_dy + t * tr;  // the centre: with the wedge, then down to the stick's
            b.r0 = rho - thick / 2, b.r1 = rho + thick / 2, b.a0 = mid - half, b.a1 = mid + half;
            if (b.control == kCrouch && duck_scale < 1) b = ShrunkAbout(b, b.x, b.y, duck_scale);
        }
        if (b.hw > 0 && b.shape == 0 && (b.control == kX || b.control == kLt || b.control == kY)) {
            const int slot = b.control == kX ? 0 : b.control == kLt ? 1 : 2;
            // as fractions of the picture, which the window shows at the frame's shape, as large as fits, centred
            const float inset = 0.2f * b.r;  // the picture a little inside its square
            const float aspect = app::FrameAspect(), fw = std::min(size.x, size.y * aspect), fh = fw / aspect;
            const float ox = (size.x - fw) / 2, oy = (size.y - fh) / 2;
            gpu::g_hud_slot_dest[slot][0].store((b.x - b.hw + inset - ox) / fw);
            gpu::g_hud_slot_dest[slot][1].store((b.y - b.r + inset - oy) / fh);
            gpu::g_hud_slot_dest[slot][2].store((b.x + b.hw - inset - ox) / fw);
            gpu::g_hud_slot_dest[slot][3].store((b.y + b.r - inset - oy) / fh);
            slots_on = true;
            placed[slot] = true;
        }
        ImVec2 c(b.x, b.y);
        const bool picture = b.hw > 0 && b.shape == 0 && (b.control == kX || b.control == kLt || b.control == kY);  // the game's picture shows through: filled only while pressed
        const bool pressed = touched(b) || (picture && g_column >= 0 && WheelKind(b.control) == g_column);
        const ImU32 fill = picture && !pressed ? IM_COL32(0, 0, 0, 0) : pressed || (b.control == kCrouch && std::any_of(std::begin(g_fingers), std::end(g_fingers), Ducking)) || (b.control == kRt && (held(kFire) || fire_held)) ? kPressed : kFill;
        if (b.hw > 0) {
            const float round = b.rho > 0 ? b.rho : b.r;  // a rounded square's corners, a pill's ends
            dl->AddRectFilled(ImVec2(c.x - b.hw, c.y - b.r), ImVec2(c.x + b.hw, c.y + b.r), fill, round);
            dl->AddRect(ImVec2(c.x - b.hw, c.y - b.r), ImVec2(c.x + b.hw, c.y + b.r), kLine, round, ImDrawFlags_RoundCornersAll, 2.0f);
        } else if (b.shape == 3 || b.shape == 4) {
            const auto path = b.shape == 3 ? SegmentPath : HalfPillPath;
            path(dl, b);
            dl->PathFillConcave(fill);
            path(dl, b);
            dl->PathStroke(kLine, ImDrawFlags_Closed, 2.0f);
        } else {
            dl->AddCircleFilled(c, b.r, fill);
            dl->AddCircle(c, b.r, kLine, 0, 2);
        }
        if (b.control == kMenu) {
            DrawAtlasIcon(dl, kIconGear, c, b.r * 1.2f);
            continue;
        }
        if (b.control == kB && !*b.label) {  // the back arrow, a door where Back asks to quit
            if (Ready(g_back_query) && g_back_query()) DrawAtlasIcon(dl, kIconDoor, c, b.r * 1.2f);
            else DrawAtlasIcon(dl, kIconBack, c, b.r * 1.4f);
            continue;
        }
        if (std::string_view(b.label) == "Exit") {
            DrawAtlasIcon(dl, kIconBack, c, b.r * 1.4f);
            continue;
        }
        if (b.control == kPhoto || b.control == kShutter) {
            DrawAtlasIcon(dl, kIconCamera, c, b.r * 1.2f);
            continue;
        }
        if (b.control == kStart) {  // the Pause circle, Options' size
            DrawAtlasIcon(dl, kIconPause, c, b.r * 1.2f);
            continue;
        }
        if (!*b.label) continue;
        if (DrawIcon(dl, b, c)) continue;
        float fs = b.r * (b.hw > 0 ? 1.0f : std::strlen(b.label) > 2 ? 0.55f : 0.8f);  // a pill's word is as big as Options
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, b.label);
        dl->AddText(ImGui::GetFont(), fs, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), kText, b.label);
    }
    // a square that is not drawn has no place, so the game's picture for it is left out
    for (int slot = 0; slot < gpu::kHudSlots; slot++)
        if (!placed[slot])
            for (int k = 0; k < 4; k++) gpu::g_hud_slot_dest[slot][k].store(0);
    gpu::g_hud_slot_steed.store(slots_on && placed[1] && InMatch() && Ready(g_vehicle_query) && g_vehicle_query() == 1);
    gpu::g_hud_slots.store(slots_on);
    // a wheel's column of buttons: the game draws the wheel it is asked for, and its items' pictures go into the buttons
    {
        int selected = -1, n = 0;
        std::vector<ImVec2> cells;
        float half = 0;
        if (g_column >= 0 && Ready(g_wheel_count)) n = std::min(g_wheel_count(g_column, selected), gpu::kHudColumnMax);
        if (n >= 2 && ColumnCells(g_column, n, size.x, size.y, cells, half)) {
            const float aspect = app::FrameAspect(), fw = std::min(size.x, size.y * aspect), fh = fw / aspect;
            const float ox = (size.x - fw) / 2, oy = (size.y - fh) / 2, inset = 0.2f * half;
            for (int i = 0; i < n; i++) {
                const ImVec2 c = cells[size_t(i)];
                dl->AddRect(ImVec2(c.x - half, c.y - half), ImVec2(c.x + half, c.y + half), kLine, 0.3f * half, 0, i == selected ? 5.0f : 2.0f);
                gpu::g_hud_column.dest[i][0].store((c.x - half + inset - ox) / fw);
                gpu::g_hud_column.dest[i][1].store((c.y - half + inset - oy) / fh);
                gpu::g_hud_column.dest[i][2].store((c.x + half - inset - ox) / fw);
                gpu::g_hud_column.dest[i][3].store((c.y + half - inset - oy) / fh);
            }
            gpu::g_hud_column.count.store(n);
            gpu::g_hud_column.kind.store(g_column);
        } else {
            gpu::g_hud_column.kind.store(-1);
            if (g_column >= 0 && n < 2) g_column = -1;
        }
    }
    // the sticks under their thumbs, and where the left one is when no thumb holds it
    // the left stick is drawn from an eased state, not from where the thumb is: its centre, ring, knob and brightness
    // glide to their targets (the thumb landing off the rest spot, the Duck button merging into it, a lift back to rest),
    // where the game's own stick (Deflection) stays exact
    static float sx = 0, sy = 0, sring = 0, sdx = 0, sdy = 0, spress = 0;
    static bool svalid = false;
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);
    if (Cutscene() || MenuScreen()) svalid = false;
    if (Cutscene()) return;  // a cutscene shows nothing, not even a stick a thumb still holds
    const Finger* lf = nullptr;
    const float rs_scale = 0.7f;
    const bool analog_look = AnalogLook();
    for (const Finger& f : g_fingers) {
        if (f.control == kRightStick && analog_look) {  // a stick: its ring where the thumb landed, the knob under the thumb
            float x, y;
            Deflection(f, x, y);
            const float r = LookRange(u) * (f.latched ? rs_scale : 1.0f);
            dl->AddCircleFilled(ImVec2(f.x0, f.y0), r, IM_COL32(255, 255, 255, 40));
            dl->AddCircle(ImVec2(f.x0, f.y0), r, kLine, 0, 2);
            dl->AddCircleFilled(ImVec2(f.x0 + x * r, f.y0 - y * r), u * 0.55f, IM_COL32(255, 255, 255, 110));
        } else if (f.control == kRightStick) {  // no stick: a ring under the thumb
            dl->AddCircleFilled(ImVec2(f.x, f.y), u * 0.55f, kFill);
            dl->AddCircle(ImVec2(f.x, f.y), u * 0.55f, kLine, 0, 2);
        } else if (f.control == kLeftStick) {
            lf = &f;
        }
    }
    float tx = Southpaw() ? size.x - 2.6f * u : 2.6f * u, ty = size.y - 2.6f * u, tring = ring, tdx = 0, tdy = 0, tpress = 0;
    if (lf) {
        float x, y;
        Deflection(*lf, x, y);
        tx = lf->x0, ty = lf->y0, tring = Range(u), tdx = x, tdy = y, tpress = 1;
    }
    if (!lf && MenuScreen()) return;
    if (!svalid) sx = tx, sy = ty, sring = tring, sdx = tdx, sdy = tdy, spress = tpress, svalid = true;
    else {
        const float k = 1.0f - std::exp(-dt / 0.05f);  // the ease: a time constant of 50 ms
        sx += (tx - sx) * k, sy += (ty - sy) * k, sring += (tring - sring) * k;
        spress += (tpress - spress) * k;
        // the knob's deflection follows the thumb closely (a faster ease), so it never trails the finger
        const float kd = 1.0f - std::exp(-dt / 0.02f);
        sdx += (tdx - sdx) * kd, sdy += (tdy - sdy) * kd;
    }
    const float srange = lf ? sring : Range(u);
    const float held_t = std::clamp(spress, 0.0f, 1.0f);
    if (held_t > 0.01f) dl->AddCircleFilled(ImVec2(sx, sy), sring, IM_COL32(255, 255, 255, int(40 * held_t)));
    dl->AddCircle(ImVec2(sx, sy), sring, kLine, 0, 2);
    dl->AddCircleFilled(ImVec2(sx + sdx * srange, sy - sdy * srange), u * 0.55f, IM_COL32(255, 255, 255, int(40 + 70 * held_t)));
}

}  // namespace touch

#else  // only Android shows one

namespace touch {

void Init() {}
bool Handle(const void*, int& wheel, bool& horizontal) { return wheel = 0, horizontal = false; }
void SetMenuQuery(bool (*)()) {}
void SetHostMenuQuery(bool (*)()) {}
MenuDrag Drag() { return {}; }
bool Pointer(float&, float&, bool&) { return false; }
bool BackPressed() { return false; }
void SetBackQuery(bool (*)()) {}
void SetCoverQuery(int (*)()) {}
void SetMatchQuery(bool (*)()) {}
void SetLookSink(void (*)(int, int)) {}
void SetMeleeQuery(bool (*)()) {}
void SetMeleeCombatQuery(bool (*)()) {}
void SetGunQuery(bool (*)()) {}
void SetRangedQuery(bool (*)()) {}
void SetPadQuery(bool (*)()) {}
void SetAimQuery(bool (*)()) {}
void SetToggleQuery(bool (*)()) {}
void SetTankQuery(bool (*)()) {}
void SetAlienQuery(bool (*)()) {}
void SetRaceQuery(bool (*)()) {}
void SetBarrelQuery(bool (*)()) {}
void SetNoCombatQuery(bool (*)()) {}
void SetSwimQuery(int (*)()) {}
void SetAirQuery(bool (*)()) {}
void SetScopeQuery(bool (*)()) {}
void SetVehicleQuery(int (*)()) {}
void SetPostureQuery(bool (*)()) {}
void SetZoomQuery(bool (*)()) {}
void SetChuteQuery(int (*)()) {}
void SetEjectQuery(bool (*)()) {}
void SetWheelQuery(int (*)(int, int&)) {}
void SetWheelSelect(void (*)(int, int)) {}
void SetMatchControlsQuery(void (*)(MatchControls&)) {}
void SetPhotoQuery(int (*)(), void (*)()) {}
bool Active(int) { return false; }
void Rumble(int, uint16_t, uint16_t) {}
void ControllerUsed() {}
void OtherUsed() {}
void Draw() {}
void Merge(int, input::Pad&) {}

}  // namespace touch

#endif

namespace touch {
static std::atomic<bool> g_finger_scroll{false};
void SetFingerScroll(bool on) { g_finger_scroll = on; }
bool FingerScrolling() { return g_finger_scroll; }
static std::atomic<bool> g_two_fingers{false};
void SetTwoFingers(bool on) { g_two_fingers = on; }
bool TwoFingers() { return g_two_fingers; }
static std::atomic<float> g_grab[4];
static std::atomic<uint64_t> g_grab_ms{0};
static uint64_t NowMs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void SetGrabRect(float x0, float y0, float x1, float y1) {
    g_grab[0] = x0, g_grab[1] = y0, g_grab[2] = x1, g_grab[3] = y1;
    g_grab_ms = NowMs();
}
bool InGrabRect(float x, float y) {
    return NowMs() - g_grab_ms.load() < 250 && x >= g_grab[0] && x <= g_grab[2] && y >= g_grab[1] && y <= g_grab[3];
}
}  // namespace touch
