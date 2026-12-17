// Mouse look: each player's mouse turns their camera where the game turns it by the right stick.
//
// The window thread adds raw mouse motion (app::kMsgMouseMotion, SDL's relative motion) up for the player whose mouse it came from (input::Owner). The third
// person, first person and weapon cameras all turn by the stick in 0x2F99A0 (hooked at the end of the file): Turn
// adds the motion, in degrees, to the turn it works out each frame, so each camera takes the mouse as it takes the
// stick, inside its own limits. A match's aircraft and the Sneeker's drone take the mouse as right stick (see Turn).
//
// A tank's aim mode goes by the driver's camera instead, which TankAim turns (hooked on 0x3F4E0 at the end of the
// file).
//
// A match's weapon or items wheel, held open, picks with the left stick: there the mouse points the left stick round its rim
// instead of turning the camera (Wheel, hooked on the HUD 0x1C7C60, and Pad).
//
// A camera that does not go through 0x2F99A0 gets the mouse as right stick instead, once Turn has not run for
// kTurnedUs. A stick sets a turn rate and a mouse a distance, so there the motion is kept as a debt that keyboard::Pad
// pays off a game frame at a time, pushing the stick as far as turns this frame's share. The game reads the stick in
// 64 steps past its dead zone (0x4CF80, then 0x4D110), so motion slower than the first step turns it on some frames
// and not others, and motion faster than the stick's full turn is carried into the next frames (up to kMaxYawDebt)
// instead of lost. The pad is polled more than once a frame; the first poll of a frame takes the step and the rest
// repeat it, and the device scan (xapi.cpp) leaves it alone.
//
// kYawRate and kPitchRate are the game's turn at each step, and FastRate its fast turn, which speeds up while it is
// held. With XBE_MOUSE_CALIBRATE set, F9 steps the stick through them while logging how fast the player camera
// turns (see Calibrate and Probe).
//
// While mouse look is on (the default) for a player who has a mouse, the game window has the focus, the menu is shut
// and the game shows no menu of its own (the frontend, a pause menu), the cursor is hidden and held inside the window (SDL's relative mode, app::HoldMouse), its motion sent as
// app::kMsgMouseMotion. Alt-tab or Esc (the menu) lets it go.
//
// On the headless harness there is no window and no mouse, so everything but the option globals compiles out.
#include "common/mouse.h"
#include "common/touch_wheel.h"
#include "app/touch.h"
#include "common/photo.h"
#include "core/diag.h"

#include "common/display.h"
#include "common/menus.h"
#include "cpu/x86_ops.h"

#include <cstring>

#if !defined(XBE_HEADLESS)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>

#include "app/app.h"
#include "common/display.h"
#include "common/gamepad.h"
#include "common/menus.h"
#include "common/ui.h"
#include "common/warp.h"
#include "core/input.h"
#include "core/log.h"
#include "kernel/memory.h"

namespace mouse {

bool g_look[input::kPorts] = {true, true, true, true};
uint32_t g_sensitivity[input::kPorts] = {kDefaultSensitivity, kDefaultSensitivity, kDefaultSensitivity,
                                         kDefaultSensitivity};
uint32_t g_sensitivity_y[input::kPorts] = {kDefaultSensitivity, kDefaultSensitivity, kDefaultSensitivity,
                                           kDefaultSensitivity};
bool g_invert_y[input::kPorts] = {};

namespace {

constexpr int kPorts = input::kPorts;

// degrees a count turns the camera at 100% sensitivity: 800 counts (an inch at 800 dpi) is 32 degrees
constexpr float kDegreesPerCount = 0.04f;
// the game's stick dead zone (0x4CF80): a stick inside 0.3 of full reads as still, and past it the rest is spread
// evenly, so a stick of 0.3 + 0.7 t reads as t; 0x4D110 then truncates t * 32767 / 512 to a step of 0..63
constexpr float kDeadZone = 0.3f;
constexpr int kSteps = 64;

// The player camera's turn at each step, in degrees a second, measured with XBE_MOUSE_CALIBRATE at 60 fps in third
// person; the steps between are read off the line through their neighbours. Yaw goes up in three straight runs
// (0.45 a step to 20, 0.89 to 30, 2.68 from 32 to 40), and from kFastStep it is the fast turn below. Pitch (the view's,
// 1.22 times the angle the stick sums at +0x970, a little behind it) goes up the same way, later and slower.
struct Point {
    int step;
    float rate;
};
constexpr Point kYawPoints[] = {{0, 0},         {1, 0.45f},    {2, 0.89f},     {3, 1.34f},     {4, 1.79f},
                                {5, 2.23f},     {6, 2.68f},    {8, 3.57f},     {10, 4.46f},    {12, 5.36f},
                                {16, 7.14f},    {20, 8.93f},   {22, 10.64f},   {24, 12.43f},   {26, 14.21f},
                                {28, 16.00f},   {30, 17.78f},  {32, 22.71f},   {36, 33.43f},   {40, 44.15f},
                                {63, 44.15f}};
constexpr float kViewPerSum = 1.22f;
constexpr Point kPitchPoints[] = {{0, 0},       {1, 0.12f},    {4, 0.50f},     {8, 1.00f},     {12, 1.50f},
                                  {16, 2.00f},  {20, 2.49f},   {22, 2.74f},    {24, 2.99f},    {26, 3.34f},
                                  {28, 3.84f},  {30, 4.34f},   {32, 4.84f},    {36, 5.84f},    {40, 7.93f},
                                  {44, 10.92f}, {48, 13.92f},  {52, 20.99f},   {56, 34.16f},   {60, 50.29f},
                                  {63, 62.4f}};
template <size_t N>
constexpr std::array<float, kSteps> Table(const Point (&p)[N], float scale) {
    std::array<float, kSteps> r{};
    for (size_t i = 0; i + 1 < N; i++)
        for (int k = p[i].step; k <= p[i + 1].step; k++)
            r[k] = scale * (p[i].rate + (p[i + 1].rate - p[i].rate) * float(k - p[i].step) /
                                            float(p[i + 1].step - p[i].step));
    return r;
}
constexpr auto kYawRate = Table(kYawPoints, 1.0f);
constexpr auto kPitchRate = Table(kPitchPoints, kViewPerSum);

// The fast turn (yaw only): from step 41 the camera starts at kFastStart a second, the same from step 46 on, and
// speeds up by 1/61 of that every frame (a second at 60 fps) to about twice it, 209 a second; a single frame below
// step 41 starts it over.
constexpr int kFastStep = 41;
constexpr float kFastStart[] = {54.0f, 66.0f, 78.0f, 90.0f, 102.0f, 106.1f};
constexpr float kFastRampS = 61.3f / 60.0f;  // seconds to add the start again
constexpr float kFastMax = 1.967f;

float FastRate(int k, float fast_s) {
    const float start = kFastStart[std::min(k - kFastStep, int(std::size(kFastStart)) - 1)];
    return start * std::min(1.0f + fast_s / kFastRampS, kFastMax);
}

// the most turn carried into later frames, in degrees: a fast flick keeps turning after the mouse stops until it
// is paid, and the pitch, which stops at the view's limits, keeps less so it does not hold on at one
constexpr float kMaxYawDebt = 60.0f, kMaxPitchDebt = 8.0f;
// motion too slow for even the first step is let go once the mouse has rested this long
constexpr int64_t kRestUs = 100000;

std::atomic<bool> g_held{false};

// the game shows a menu of its own, so the cursor goes free: the frontend (level 29, every menu before a game), a
// match's pause menu ([0x862D90] set while it is up, 0x1F77C0) or any other (InMenu, within kMenuUs). Kept by
// the game thread (Pad), which posts kRefresh when it turns
constexpr int kFrontend = 29;
constexpr uint32_t kMatchPaused = 0x862D90;
constexpr int64_t kMenuUs = 200000;
std::atomic<int64_t> g_menu_us{0};
std::atomic<bool> g_game_menu{false};

int64_t Now() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// each player's motion the window thread has not handed over yet, under g_lock
std::mutex g_lock;
struct Motion {
    int64_t dx = 0, dy = 0;
    int64_t moved_us = 0;  // the last motion
};
Motion g_motion[kPorts];

// the scroll wheel's turn a match has not stepped the weapons by yet (120 a notch), the player's whose mouse looks
// (the wheel's messages name no mouse); Wheel takes it, at most kMaxScroll notches kept
std::atomic<int> g_scroll[kPorts] = {};
constexpr int kNotch = 120, kMaxScroll = 3 * kNotch;

void Clear(int port) {
    std::lock_guard lock(g_lock);
    g_motion[port].dx = g_motion[port].dy = 0;
}

void Clear() {
    for (int p = 0; p < kPorts; p++) Clear(p);
}

void Record(int port, int32_t dx, int32_t dy) {
    if (!dx && !dy) return;
    std::lock_guard lock(g_lock);
    Motion& m = g_motion[port];
    m.dx += dx, m.dy += dy;
    m.moved_us = Now();
}

// a player looks with a mouse they have
bool AnyLook() {
    for (int p = 0; p < kPorts; p++)
        if (g_look[p] && input::Has(p, input::Kind::Mouse)) return true;
    return false;
}

void Release() { app::HoldMouse(false); }

// the first player's finger on the touch controller drives the camera as a mouse would (touch.cpp sends its drag as
// motion): no cursor to hold. Turn, the aim modes and the aim assist take it as they take a held mouse's
bool Looks(int port) { return g_look[port] && (g_held.load() || touch::Active(port)); }

[[maybe_unused]] const bool g_touch_look = (touch::SetLookSink([](int dx, int dy) { Record(0, dx, dy); }), true);

}  // namespace

void InMenu() { g_menu_us.store(Now(), std::memory_order_relaxed); }

bool GameMenu() { return g_game_menu.load(std::memory_order_relaxed); }


void Refresh(void* window) {
    (void)window;
    const bool want = AnyLook() && !ui::Open() && !g_game_menu.load() && app::Focused();
    if (want || g_held.load()) app::HoldMouse(want);
    if (want != g_held.exchange(want)) {
        Clear();
        LOGI("mouse: look %s", want ? "holds the cursor" : "lets the cursor go");
    }
}

void Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
    switch (msg) {
        case app::kMsgMouseMotion: {
            const int port = input::Owner(input::Kind::Mouse, uint64_t(lp));
            const int32_t dx = int32_t(uint32_t(wp)), dy = int32_t(uint32_t(uint64_t(wp) >> 32));
            // more than a nudge of the desk: the player took the mouse up (the prompts show keys)
            if (std::abs(dx) + std::abs(dy) >= 4) input::Used(port, input::Source::Keyboard);
            if (!g_held.load()) break;
            if (port >= 0 && g_look[port]) Record(port, dx, dy);
            break;
        }
        case app::kMsgActivate:
            if ((wp & 0xFFFF) == 0) {  // WA_INACTIVE
                if (g_held.exchange(false)) Release(), Clear();
                break;
            }
            Refresh(hwnd);
            break;
        case app::kMsgSize:
        case app::kMsgMouseWheel:
            menus::Wheel(int16_t(uint16_t(wp >> 16)), msg == app::kMsgMouseWheel ? int(lp) : 0);
            // in a match, while the mouse looks (no menu up), the wheel steps the weapons (Wheel)
            if (msg == app::kMsgMouseWheel && g_held.load() && warp::Multiplayer()) {
                            for (int p = 0; p < kPorts; p++) {
                    if (!g_look[p] || !input::Has(p, input::Kind::Mouse)) continue;
                    const int turn = int16_t(uint16_t(wp >> 16));
                    int was = g_scroll[p].load();
                    while (!g_scroll[p].compare_exchange_weak(was, std::clamp(was + turn, -kMaxScroll, kMaxScroll))) {
                    }
                    break;
                }
            }
            break;
        case app::kMsgMove:
        case kRefresh:
            Refresh(hwnd);
            break;
        default:
            break;
    }
}

namespace {

// the guest's side, under g_pad_lock, per player: the debt in seconds of the stick's full turn, and this frame's step
std::mutex g_pad_lock;
struct Axis {
    const std::array<float, kSteps>& rate;
    bool fast;  // has the fast turn past kFastStep
    float max_debt;
    float debt = 0;  // degrees
    int step = 0;  // signed
    float fast_s = 0;  // how long the fast turn has run
    void Reset() { debt = 0, step = 0, fast_s = 0; }
};
struct Look {
    Axis x{kYawRate, true, kMaxYawDebt}, y{kPitchRate, false, kMaxPitchDebt};
    int64_t frame_us = 0;  // when this frame's first poll came
    float frame = 1.0f / 30.0f;  // seconds a frame lasts, smoothed
};
Look g_looks[kPorts];

// a step on each axis as a right stick, aimed at the middle of the step so the game's truncations land on it
void Stick(input::Pad& pad, int x, int y, bool left = false) {
    const float px = x ? std::copysign((float(std::abs(x)) + 0.5f) * 512.0f / 32767.0f, float(x)) : 0.0f;
    const float py = y ? std::copysign((float(std::abs(y)) + 0.5f) * 512.0f / 32767.0f, float(y)) : 0.0f;
    const float len = std::hypot(px, py);
    if (len == 0.0f) return;
    const float out = (kDeadZone + (1.0f - kDeadZone) * len) / len;
    (left ? pad.lx : pad.rx) = int16_t(std::clamp(px * out, -1.0f, 1.0f) * 32767.0f);
    (left ? pad.ly : pad.ry) = int16_t(std::clamp(py * out, -1.0f, 1.0f) * 32767.0f);
}

// the step whose turn this frame comes nearest the debt, and the debt it leaves
void Pay(Axis& a, float frame, bool resting) {
    const float want = std::fabs(a.debt) / frame;
    auto rate = [&](int k) { return a.fast && k >= kFastStep ? FastRate(k, a.fast_s) : a.rate[k]; };
    int k = 0;
    for (int i = 1; i < kSteps; i++)
        if (std::fabs(want - rate(i)) < std::fabs(want - rate(k))) k = i;
    const float turn = rate(k);
    a.fast_s = a.fast && k >= kFastStep ? a.fast_s + frame : 0.0f;
    if (k == 0) {
        a.step = 0;
        if (resting) a.debt = 0;
        return;
    }
    a.step = a.debt < 0 ? -k : k;
    a.debt -= std::copysign(turn * frame, a.debt);
}

// XBE_MOUSE_CALIBRATE and F9: holds the stick at a run of steps, x and then y, kHoldUs each with kGapUs between,
// and logs how far the player camera turns: its yaw (+0x60) for x; for y the pitch the stick sums (+0x970) and the
// view's pitch (+0x34). Each step logs the rate over the hold's first tenth of a second (how the turn ramps up) and
// over its second half (its steady speed), in degrees a second, and the coast, how far it turned after the stick
// let go. y alternates up and down so the pitch stays inside its limits. Stand still in third person and leave the
// mouse and the stick alone; F9 again stops. Under g_pad_lock.
constexpr uint32_t kPlayer = 0x8470DC, kPlayerCamera = 0x4;
constexpr uint32_t kYaw = 0x60, kYawCopy = 0x5C, kPitch = 0x970, kPitchCopy = 0x980, kView = 0x34;
constexpr int kLevels[] = {1, 4, 8, 12, 16, 20, 22, 24, 26, 28, 30, 32, 36, 40, 44, 48, 52, 56, 60, 63};
constexpr int kLevelCount = int(std::size(kLevels));
constexpr int64_t kHoldUs = 1000000, kGapUs = 700000;

bool Readable(uint32_t va, uint32_t size) { return va && mem::IsCommitted(va) && mem::IsCommitted(va + size - 1); }

uint32_t R32(uint32_t va) {
    uint32_t v;
    std::memcpy(&v, mem::Base() + va, 4);
    return v;
}

float RF(uint32_t va) {
    float f;
    std::memcpy(&f, mem::Base() + va, 4);
    return f;
}

// the player camera, or 0 when it is not there or does not look like one: each angle sane and next to its copy
uint32_t Camera() {
    if (!Readable(kPlayer, 4)) return 0;
    const uint32_t player = R32(kPlayer);
    if (!Readable(player + kPlayerCamera, 4)) return 0;
    const uint32_t cam = R32(player + kPlayerCamera);
    if (!Readable(cam, kPitchCopy + 4)) return 0;
    const float yaw = RF(cam + kYaw), yaw_copy = RF(cam + kYawCopy);
    const float pitch = RF(cam + kPitch), pitch_copy = RF(cam + kPitchCopy), view = RF(cam + kView);
    if (!std::isfinite(yaw) || !std::isfinite(pitch) || !std::isfinite(view) || std::fabs(yaw) > 1e5f ||
        std::fabs(pitch) > 90.0f || std::fabs(view) > 90.0f)
        return 0;
    const float yaw_apart = std::remainder(yaw - yaw_copy, 360.0f);  // the copy may be on the other side of a wrap
    if (std::fabs(yaw_apart) > 30.0f || std::fabs(pitch - pitch_copy) > 30.0f) return 0;
    return cam;
}

struct Sweep {
    int index = -1;  // into x's levels then y's; -1 not sweeping
    int64_t start = 0;  // the hold's start
    float last[3] = {};  // yaw, summed pitch, view as last read
    double turned[3] = {};  // each since the hold's start, unwrapped
    // the turn at a tenth of a second, half the hold, its end and the gap's end, and when each was taken
    double mark[4][3] = {};
    int64_t mark_us[4] = {};
    int frames = 0;  // polls a frame apart during the hold
    int64_t frame_us = 0;
    int64_t seen_us = 0;  // the camera last read
};
Sweep g_sweep;

void Read(uint32_t cam, float (&a)[3]) { a[0] = RF(cam + kYaw), a[1] = RF(cam + kPitch), a[2] = RF(cam + kView); }

void Begin(uint32_t cam, int index, int64_t now) {
    g_sweep = {};
    g_sweep.index = index;
    g_sweep.start = g_sweep.seen_us = now;
    Read(cam, g_sweep.last);
}

// XBE_MOUSE_CALIBRATE=2 and F9: the stick's fast turn past step ~42, frame by frame. Holds each kProbe segment and
// logs every frame's yaw change; the last runs drop out of the fast turn for a frame or a few to see what resets it.
struct Segment {
    const char* tag;
    int step;
    int64_t us;
};
constexpr Segment kProbe[] = {
    {"41", 41, 800000},        {"rest", 0, 500000}, {"42", 42, 800000},        {"rest", 0, 500000},
    {"43", 43, 800000},        {"rest", 0, 500000}, {"44", 44, 800000},        {"rest", 0, 500000},
    {"46", 46, 800000},        {"rest", 0, 500000}, {"63", 63, 1200000},       {"rest", 0, 500000},
    {"63", 63, 800000},        {"dip 40 x1", 40, 10000}, {"63 after", 63, 400000}, {"rest", 0, 500000},
    {"63", 63, 800000},        {"dip 0 x1", 0, 10000},   {"63 after", 63, 400000}, {"rest", 0, 500000},
    {"63", 63, 800000},        {"dip 40 x4", 40, 60000}, {"63 after", 63, 400000}, {"rest", 0, 500000},
    {"40", 40, 500000},        {"63 from 40", 63, 600000}, {"rest", 0, 500000},
};

struct ProbeState {
    int index = -1;
    int64_t start = 0, frame_us = 0;
    bool hold = false;  // the segment's one-frame dip has had its frame
    float last = 0;
};
ProbeState g_probe;

bool Probe(input::Pad& pad, int64_t now, uint32_t cam, bool pressed) {
    ProbeState& p = g_probe;
    if (pressed) {
        if (p.index >= 0) {
            p.index = -1;
            LOGR("mouse: probe stopped");
            return false;
        }
        if (!cam) {
            LOGR("mouse: probe needs the player camera (stand in a level, third person)");
            return false;
        }
        LOGR("mouse: probing the fast turn at %u fps; leave the mouse and the stick alone (F9 stops)",
             display::GameRate());
        p = {0, now, 0, false, RF(cam + kYaw)};
    }
    if (p.index < 0) return false;
    if (!cam) return true;
    // a poll at least 4 ms after the last is a new frame (the game polls more than once a frame)
    if (now - p.frame_us >= 4000) {
        if (now - p.start >= kProbe[p.index].us && (kProbe[p.index].us > 20000 || p.hold)) {
            if (++p.index == int(std::size(kProbe))) {
                p.index = -1;
                LOGR("mouse: probe done");
                return false;
            }
            p.start = now, p.hold = false;
        }
        const float yaw = RF(cam + kYaw);
        const float d = std::remainder(yaw - p.last, 360.0f);
        p.last = yaw;
        if (p.frame_us)
            LOGR("mouse: probe %-10s t %5.3f step %2d  yaw/frame %8.3f", kProbe[p.index].tag,
                 double(now - p.start) * 1e-6, kProbe[p.index].step, d);
        p.frame_us = now;
        if (kProbe[p.index].us <= 20000) p.hold = true;  // a dip lasts exactly one frame
    }
    const int step = kProbe[p.index].step;
    pad.rx = pad.ry = 0;
    Stick(pad, step, 0);
    return true;
}

bool Calibrate(input::Pad& pad, int64_t now) {
    static const char* env = diag::Env("XBE_MOUSE_CALIBRATE");
    if (!env) return false;
    static bool f9 = false;
    const bool down = app::KeyDown(0x78);  // F9
    const bool pressed = down && !f9;
    f9 = down;
    Sweep& s = g_sweep;
    const uint32_t cam = Camera();
    if (env[0] == '2') return Probe(pad, now, cam, pressed);
    if (pressed && s.index >= 0) {
        s.index = -1;
        LOGR("mouse: calibration stopped");
        return false;
    }
    if (pressed) {
        if (!cam) {
            LOGR("mouse: calibration needs the player camera (stand in a level, third person)");
            return false;
        }
        LOGR("mouse: calibrating at %u fps; leave the mouse and the stick alone (F9 stops)", display::GameRate());
        Begin(cam, 0, now);
    }
    if (s.index < 0) return false;
    if (!cam) {  // a frame or two without it is let pass
        if (now - s.seen_us < 500000) return true;
        s.index = -1;
        LOGR("mouse: calibration lost the player camera");
        return false;
    }
    s.seen_us = now;

    float cur[3];
    Read(cam, cur);
    for (int i = 0; i < 3; i++) {
        float d = cur[i] - s.last[i];
        d -= 360.0f * std::round(d / 360.0f);  // the yaw may wrap
        s.turned[i] += d;
        s.last[i] = cur[i];
    }
    const int64_t t = now - s.start;
    constexpr int64_t kMarks[4] = {100000, kHoldUs / 2, kHoldUs, kHoldUs + kGapUs};
    for (int m = 0; m < 4; m++)
        if (t >= kMarks[m] && !s.mark_us[m]) {
            s.mark_us[m] = t;
            for (int i = 0; i < 3; i++) s.mark[m][i] = s.turned[i];
        }
    if (t < kHoldUs && now - s.frame_us >= 4000) s.frames++, s.frame_us = now;

    const bool y = s.index >= kLevelCount;
    const int level = kLevels[s.index % kLevelCount];
    if (s.mark_us[3]) {
        const double ramp = 1e6 / double(s.mark_us[0]), steady = 1e6 / double(s.mark_us[2] - s.mark_us[1]);
        auto rate0 = [&](int i) { return s.mark[0][i] * ramp; };
        auto rate1 = [&](int i) { return (s.mark[2][i] - s.mark[1][i]) * steady; };
        auto coast = [&](int i) { return s.mark[3][i] - s.mark[2][i]; };
        if (!y)
            LOGR("mouse: calibrate x step %2d  yaw %8.2f deg/s (first 0.1 s %8.2f)  coast %7.2f  frames %d", level,
                 rate1(0), rate0(0), coast(0), s.frames);
        else
            LOGR("mouse: calibrate y step %+3d  sum %8.2f deg/s (first 0.1 s %8.2f) coast %7.2f  view %8.2f deg/s "
                 "(first 0.1 s %8.2f) coast %7.2f  view now %7.2f  frames %d",
                 s.index % 2 ? -level : level, rate1(1), rate0(1), coast(1), rate1(2), rate0(2), coast(2), cur[2],
                 s.frames);
        if (s.index + 1 == 2 * kLevelCount) {
            s.index = -1;
            LOGR("mouse: calibration done");
            return false;
        }
        Begin(cam, s.index + 1, now);
        return true;
    }
    if (t < kHoldUs) {
        const int step = y && s.index % 2 ? -level : level;
        Stick(pad, y ? 0 : step, y ? step : 0);
    } else {
        pad.rx = pad.ry = 0;
    }
    return true;
}


void WF(uint32_t va, float f) { std::memcpy(mem::Base() + va, &f, 4); }

// when Turn last turned a player's camera; while it does, Pad leaves their stick alone
std::atomic<int64_t> g_turned_us[kPorts] = {};
constexpr int64_t kTurnedUs = 250000;
// the return address of the last turn that took a player's motion (XBE_MOUSE_TRACE)
std::atomic<uint32_t> g_turned_ret[kPorts] = {};
// when the tank (0x2BAEC0, which calls 0x2F99A0 from 0x2BBB4F) last ran for a player, and when TankAim last saw
// them aiming it; while they aim, the cameras' turns leave the motion alone and TankAim turns the aim (the driver
// aims it, see there). Out of aim mode the mouse turns the cameras in the tank as anywhere.
constexpr uint32_t kTankTurnReturn = 0x2BBB54, kWeaponTurnReturn = 0x2FBC10;
std::atomic<int64_t> g_tank_us[kPorts] = {}, g_aim_us[kPorts] = {};
constexpr int64_t kAimUs = 100000;

// a match's weapon camera, turned by the mouse (scoped or not): the game keeps where its scope looks for the next
// time it comes up only while it sees the right stick move, so while the mouse turns it Pad holds the stick at its
// first step in the mouse's direction (0.45 degrees a second, a turn too small to see) for kNudgeUs, and the
// game keeps up
std::atomic<int64_t> g_nudge_us[kPorts] = {};
std::atomic<int> g_nudge_x[kPorts] = {};
constexpr int64_t kNudgeUs = 60000;

// when Turn last saw a player in an aircraft (their weapon camera's turn, an aircraft state): the plane steers by the
// stick, so while they fly no camera's turn takes the motion (another camera turned in the same frame refreshed
// g_turned_us and Pad never pushed the stick)
std::atomic<int64_t> g_fly_us[kPorts] = {};
constexpr int64_t kFlyUs = 150000;
bool Flying(int port, int64_t now) { return now - g_fly_us[port].load(std::memory_order_relaxed) < kFlyUs; }

// XBE_MOUSE_TRACE=1: while a player flies, the turns Turn sees and what Pad does with the motion
bool Trace() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_MOUSE_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

// A match's weapon or items wheel, held open: it picks the slot the left stick points at, so the mouse points the left
// stick instead of turning the camera. The HUD (0x1C7C60, its object hud) keeps three wheels, each a state at
// [hud+0x48] (the weapons, Y held, the slot at [[hud+0x38]+0x34]), [hud+0x4C] (the chosen slot's own choices, the one
// at actions+0xE4) and [hud+0x3C] (the items, X held, drawn in the weapons' place, the item at [[hud+0x38]+0x3C]),
// all pointed by the same arrow ([hud+0x2C]), whose first dword is 1 while it is held open (it fades for a while
// after, still drawn). The player is
// [[hud+0x38]+0x0C], whose actions struct (their port) is the word at +0x60. Wheel notes when it last saw a player's
// open; the HUD is drawn every frame, so a wheel not seen for kWheelUs has shut.
std::atomic<int64_t> g_wheel_us[kPorts] = {};
constexpr int64_t kWheelUs = 100000;
bool WheelOpen(int port, int64_t now) { return now - g_wheel_us[port].load(std::memory_order_relaxed) < kWheelUs; }

// the stick the mouse points while the wheel is open, under g_pad_lock: the motion since it opened, a point that
// stays inside the stick's rim (motion past it slides round it, so circling the mouse turns the stick round), the
// stick pushed full in its direction once it is kWheelPush out
struct WheelStick {
    float x = 0, y = 0;  // up positive
    bool moved = false;  // the mouse moved since the wheel opened; until then the keys and pads drive it
    int item = -1;  // the item the scroll wheel pointed at (Scroll), -1 once the mouse moves
};
WheelStick g_wheel[kPorts];
constexpr float kWheelCounts = 150.0f;  // counts from the middle to the rim at 100% sensitivity
constexpr float kWheelPush = 0.35f;

bool InTank(int port, int64_t now) { return now - g_tank_us[port].load(std::memory_order_relaxed) < kTurnedUs; }
bool Aiming(int port, int64_t now) {
    return now - g_aim_us[port].load(std::memory_order_relaxed) < kAimUs;
}

// the mouse's own turn (Turn, TankAim) inverted: single player's by its setting, a match's by the player's profile,
// as the game inverts the stick there
bool InvertTurn(int port) { return warp::Multiplayer() ? gamepad::MatchInvert(port) : g_invert_y[port]; }

}  // namespace

bool InTank(int port) { return port >= 0 && port < kPorts && InTank(port, Now()); }

namespace {

// the wheel held open: the weapons', the items' or the chosen slot's own
enum class WheelKind { Weapons, Items, Other };

// The scroll wheel steps a player's weapon. The inventory's slot is at +0x34, each slot 0x38 bytes from +0x40 and in
// use while its first byte is set.
// - The wheel shut: as the game's own switch does (0x330060, which goes round the eight slots for one of a kind), the
//   next slot in use round from it taken, and [[player+0x568]+0x530] cleared as it changes.
// - The weapons' wheel open: the wheel picks by the angle its arrow ([hud+0x2C], degrees) eases to from the left stick,
//   so a slot written there is pulled back; the mouse's stick (WheelStick) points at the next item instead. The wheel
//   shows the slots in use in order on an arc round the top (0x1CB060 puts its arrow on one): one item straight up,
//   two across 180 degrees, more across 240, the first at the left, item k of n at 90 + span/2 - k span/(n - 1).
//   The item pointed at is kept, so notches quicker than the arrow go on from it.
// - The items' wheel open ([hud+0x3C], X held): the same, over its items: four of 0x20 bytes from +0x200, in use while
//   the first byte is 1 and the dword at +0x14 is not 10, the chosen one at +0x3C.
// Away from the player steps back (left on the wheel), toward them on. Not while the inventory holds an item of its
// own ([inventory+0x30], which takes the slots' place), nor with a single slot in use, nor on the chosen slot's own
// wheel ([hud+0x4C]).
void Scroll(int port, uint32_t inventory, uint32_t player, bool open, WheelKind kind) {
    constexpr uint32_t kSlot = 0x34, kHeld = 0x30, kSlots = 0x40, kSlotSize = 0x38, kCount = 8;
    constexpr uint32_t kItem = 0x3C, kItems = 0x200, kItemSize = 0x20, kItemCount = 4, kItemKind = 0x14, kNoItem = 10;
    constexpr uint32_t kState = 0x568, kSwitch = 0x530;
    int turn = g_scroll[port].load(std::memory_order_relaxed);
    const int notches = turn / kNotch;
    while (!g_scroll[port].compare_exchange_weak(turn, turn - (turn / kNotch) * kNotch)) {
    }
    if (!notches || (open && kind == WheelKind::Other) || !Readable(inventory, kItems + kItemCount * kItemSize))
        return;
    const bool on_items = open && kind == WheelKind::Items;
    if (!on_items && R32(inventory + kHeld)) return;
    const uint32_t was = R32(inventory + (on_items ? kItem : kSlot));
    if (was >= (on_items ? kItemCount : kCount)) return;
    int items[kCount], n = 0, at = -1;
    if (on_items) {
        for (uint32_t i = 0; i < kItemCount; i++) {
            const uint32_t item = inventory + kItems + i * kItemSize;
            if (mem::Base()[item] == 1 && R32(item + kItemKind) != kNoItem) {
                if (i == was) at = n;
                items[n++] = int(i);
            }
        }
    } else {
        for (uint32_t i = 0; i < kCount; i++)
            if (mem::Base()[inventory + kSlots + i * kSlotSize]) {
                if (i == was) at = n;
                items[n++] = int(i);
            }
    }
    if (n < 2 || at < 0) return;
    const int step = notches > 0 ? -1 : 1;

    if (open) {
        std::lock_guard lock(g_pad_lock);
        WheelStick& w = g_wheel[port];
        int k = w.item >= 0 && w.item < n ? w.item : at;
        k = ((k + step * std::abs(notches)) % n + n) % n;
        const float span = n == 2 ? 180.0f : 240.0f;
        const float degrees = 90.0f + span / 2 - float(k) * span / float(n - 1);
        const float r = degrees * 3.14159265f / 180.0f;
        w.x = std::cos(r), w.y = std::sin(r);
        w.moved = true;
        w.item = k;
        LOG_FIRST(1, "mouse: the scroll wheel points the weapon wheel");
        return;
    }

    const int k = ((at + step * std::abs(notches)) % n + n) % n;
    const uint32_t slot = uint32_t(items[k]);
    if (slot == was) return;
    std::memcpy(mem::Base() + inventory + kSlot, &slot, 4);
    if (Readable(player + kState, 4)) {
        const uint32_t state = R32(player + kState);
        if (Readable(state + kSwitch, 4)) std::memset(mem::Base() + state + kSwitch, 0, 4);
    }
    LOG_FIRST(1, "mouse: the scroll wheel steps the weapons");
}

}  // namespace

// 0x1C7C60, before it draws a match's HUD (the object at hud): notes the player whose weapon wheel is held open
void Wheel(uint32_t hud) {
    constexpr uint32_t kInventory = 0x38, kWheels[] = {0x48, 0x4C, 0x3C}, kOwner = 0x0C, kActionsIndex = 0x60;
    if (!warp::Multiplayer() || !Readable(hud + kInventory, 0x18)) return;
    bool held[3] = {};
    for (int i = 0; i < 3; i++) {
        const uint32_t state = R32(hud + kWheels[i]);
        held[i] = Readable(state, 4) && R32(state) == 1;
    }
    const bool open = held[0] || held[1] || held[2];
    // the HUD draws the items' wheel in the weapons' place while it is held
    const WheelKind kind = held[2] ? WheelKind::Items : held[0] ? WheelKind::Weapons : WheelKind::Other;
    const uint32_t inventory = R32(hud + kInventory);
    if (!Readable(inventory + kOwner, 4)) return;
    const uint32_t player = R32(inventory + kOwner);
    if (!Readable(player + kActionsIndex, 2)) return;
    uint16_t port;
    std::memcpy(&port, mem::Base() + player + kActionsIndex, 2);
    if (port >= kPorts) return;
    if (open) g_wheel_us[port].store(Now(), std::memory_order_relaxed);
    if (std::abs(g_scroll[port].load(std::memory_order_relaxed)) >= kNotch) Scroll(port, inventory, player, open, kind);
}

namespace {

// The view a weapon camera's aim is drawn through: the player camera's springs. Each player's camera struct
// ([0x8470DC], kPlayerSize apart, the game player at +0x3E0) has its view's springs at [+4] + 4 (0x48510 eases them
// each frame), one an axis: the pitch's from +0x2C (current +0x30, target +0x34, velocity +0x38) and the yaw's from
// +0x54 (current +0x58, target +0x5C, velocity +0x60). After the turn the weapon camera's aim becomes their targets
// (0x3A3A5, 0x3A3F1). An axis whose flag is set (+0x90 the pitch's, +0x91 the yaw's) locks (+0x8D, +0x8E) once it
// comes within a small step of its target and follows it exactly from then on; in weapon mode those flags are set only
// while the yaw is that close (0x39E70), and 0x48510 clears the locks while they are not. A weapon taken out while the
// camera still moved starts the springs behind their targets, and a mouse turning all the while kept them from ever
// catching up: the aim stayed eased, slow and short, until the mouse rested. While the mouse turns a weapon camera
// (Turn notes its player's springs, kSnapUs), the hook on 0x48510 puts each unlocked axis on its target, as the game
// has set it, with no velocity before the update runs: the view is on the aim at once, whatever limits the game held
// the target to, and once the mouse rests the springs lock as the game has them.
constexpr uint32_t kPlayerSize = 0x770, kPlayerGame = 0x3E0;
constexpr uint32_t kSprings = 0x04, kFrozen = 0x92;
struct SpringAxis {
    uint32_t locked, current, target, velocity;
};
constexpr SpringAxis kSpringPitch{0x8D, 0x30, 0x34, 0x38}, kSpringYaw{0x8E, 0x58, 0x5C, 0x60};
constexpr int64_t kSnapUs = 50000;
std::atomic<uint32_t> g_snap_springs[kPorts] = {};
std::atomic<int64_t> g_snap_us[kPorts] = {};

// the springs the player's weapon camera aim is drawn through, or 0
uint32_t WeaponSprings(uint32_t player) {
    if (!Readable(kPlayer, 4)) return 0;
    const uint32_t first = R32(kPlayer);
    for (int p = 0; p < kPorts; p++) {
        const uint32_t pc = first + uint32_t(p) * kPlayerSize;
        if (!Readable(pc + kPlayerGame, 4) || R32(pc + kPlayerGame) != player) continue;
        const uint32_t cam = R32(pc + kPlayerCamera);
        return Readable(cam + kSprings, kFrozen + 1) ? cam + kSprings : 0;
    }
    return 0;
}

// A match's drone (the Sneeker's): its tick (0x3ABA60) steers it by its pilot's sticks (actions +0x12C/+0x130 the
// left, +0x138/+0x140 the right, as the control scheme 0x4D6E0 fills them) while the pilot's short at +0x3AE is set,
// which it clears once their state ([player+0xA4]) is none of 0x50F, 0x510 and 0x752. Their weapon camera still turns
// all the while, so Turn would take the motion there: while they pilot it, Pad drives the right stick as for an
// aircraft.
bool Piloting(int port) {
    constexpr uint32_t kState = 0xA4, kPiloting = 0x3AE;
    if (!Readable(kPlayer, 4)) return false;
    const uint32_t pc = R32(kPlayer) + uint32_t(port) * kPlayerSize;
    if (!Readable(pc + kPlayerGame, 4)) return false;
    const uint32_t player = R32(pc + kPlayerGame);
    if (!Readable(player + kState, 4) || !Readable(player + kPiloting, 2)) return false;
    const uint32_t state = R32(player + kState);
    uint16_t piloting;
    std::memcpy(&piloting, mem::Base() + player + kPiloting, 2);
    return piloting && (state == 0x50F || state == 0x510 || state == 0x752);
}

}  // namespace

// 0x48510 (the springs in esi), before it runs: springs the mouse turns a weapon camera through go onto their targets
void SnapSprings(uint32_t springs) {
    const int64_t now = Now();
    for (int p = 0; p < kPorts; p++) {
        if (g_snap_springs[p].load(std::memory_order_relaxed) != springs ||
            now - g_snap_us[p].load(std::memory_order_relaxed) >= kSnapUs)
            continue;
        if (!Readable(springs, kFrozen + 1)) return;
        const uint8_t* m = mem::Base();
        if (m[springs + kFrozen]) return;
        for (const SpringAxis& a : {kSpringPitch, kSpringYaw}) {
            if (m[springs + a.locked]) continue;
            const float to = RF(springs + a.target);
            if (!std::isfinite(to)) continue;
            WF(springs + a.current, to);
            WF(springs + a.velocity, 0.0f);
            LOG_FIRST(1, "mouse: the mouse puts the weapon view on the aim");
        }
        return;
    }
}

// Strafe mode (touch: the strafe wedge dragged to the stick, in a match): the camera keeps looking at the point it looked at when
// the mode began, a spot kStrafeReach ahead of the camera's eye on its heading. Each frame the point's heading from the
// eye is compared with last frame's and the camera turned by the
// change, so moving past it turns the camera round it. The camera thumb still turns the camera, and the point goes with it: the
// turn moves the point round the eye. The camera's heading is its view's forward row (as grenade_alert.cpp reads it).
// The yaw runs against the heading by a sign (the guess below, which the turns seen correct): each turn of the yaw is set
// against the turn of the camera's heading it brought.
constexpr uint32_t kRecord = 0x8470DC, kRecordSize = 0x770, kRecordView = 0x2A8;
constexpr uint32_t kViews = 0x84A13C, kViewSize = 0x2B0, kViewMatrix = 0x100, kProjection = 0xC0, kInverse = 0x80;
constexpr float kStrafeReach = 600.0f, kRadToDeg = 57.29578f;
struct Strafe {
    bool on = false;
    float tx = 0, tz = 0;       // the point
    float bearing = 0;          // its heading from the player last frame, degrees
    float sign = -1.0f;         // heading change per degree of yaw (the guess: right lowers the yaw, and is clockwise)
    float vote = 0;             // sum of (yaw change * heading change) seen
    bool seen = false;
    float yaw = 0, heading = 0;  // last frame's
};
Strafe g_strafe[kPorts];
// how far the camera has been turned to hold the point since strafe began, in degrees of heading: the movement stick is turned back
// by it (touch::Merge), so strafing runs along a line instead of circling the point as the camera swings
std::atomic<float> g_strafe_spin[kPorts] = {};

float Wrap180(float d) {
    while (d > 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return d;
}

// the camera's heading and its eye's place (the last row of the inverse view matrix at +0x80, as photo_mode.cpp has it), if there
bool StrafeView(int port, float& heading, float& px, float& pz) {
    if (!Readable(R32(kRecord), 4)) return false;
    const uint32_t rec = R32(kRecord) + uint32_t(port) * kRecordSize;
    if (!Readable(rec, kRecordView + 1)) return false;
    const uint32_t views = R32(kViews);
    if (!Readable(views, 4)) return false;
    const uint32_t view = views + uint32_t(mem::Base()[rec + kRecordView]) * kViewSize;
    if (!Readable(view, kViewMatrix + 0x40)) return false;
    // the view's forward row's sign: a left-handed view looks down +z (the projection's w row says which)
    const float sz = RF(view + kProjection + 3 * 16 + 2 * 4) < 0 ? -1.0f : 1.0f;
    const float fx = sz * RF(view + kViewMatrix + 2 * 16), fz = sz * RF(view + kViewMatrix + 2 * 16 + 8);
    px = RF(view + kInverse + 3 * 16), pz = RF(view + kInverse + 3 * 16 + 8);
    if (!std::isfinite(fx) || !std::isfinite(fz) || !std::isfinite(px) || !std::isfinite(pz) || std::hypot(fx, fz) < 0.01f) return false;
    heading = std::atan2(fx, fz) * kRadToDeg;
    return true;
}

// the yaw, in the turn's own sense (positive is a turn to the right, as Turn's mouse yaw), the camera needs this frame to hold
// the point; also learns the sign. yaw_now is the turn's angle (+0x04). Once a frame per port, under Turn's frame lock
float StrafeStep(int port, bool want, float yaw_now) {
    Strafe& s = g_strafe[port];
    float heading, px, pz;
    const bool view = StrafeView(port, heading, px, pz);
    if (view && s.seen) {
        const float dy = Wrap180(yaw_now - s.yaw), dh = Wrap180(heading - s.heading);
        if (std::fabs(dy) > 0.2f && std::fabs(dy) < 20.0f) s.vote = std::clamp(s.vote * 0.98f + dy * dh, -1e6f, 1e6f);
        if (std::fabs(s.vote) > 1.0f) s.sign = s.vote > 0 ? 1.0f : -1.0f;
    }
    s.seen = view, s.yaw = yaw_now, s.heading = heading;
    if (!want || !view) {
        s.on = false;
        g_strafe_spin[port].store(0.0f, std::memory_order_relaxed);
        return 0.0f;
    }
    const float dist = kStrafeReach;
    if (!s.on) {
        s.on = true;
        s.tx = px + std::sin(heading / kRadToDeg) * dist, s.tz = pz + std::cos(heading / kRadToDeg) * dist;
        s.bearing = heading;
        g_strafe_spin[port].store(0.0f, std::memory_order_relaxed);
        if (Trace()) LOGR("mouse trace: p%d strafe on, heading %.1f from %.0f %.0f, point %.0f %.0f, sign %.0f", port, heading, px, pz, s.tx, s.tz, s.sign);
        return 0.0f;
    }
    const float now = std::atan2(s.tx - px, s.tz - pz) * kRadToDeg, turn = Wrap180(now - s.bearing);
    s.bearing = now;
    g_strafe_spin[port].store(g_strafe_spin[port].load(std::memory_order_relaxed) + turn, std::memory_order_relaxed);
    return -s.sign * turn;  // a heading change dh takes a yaw change dh / sign, which is yaw (right positive) -dh / sign
}

// the camera thumb's turn, in degrees of right-positive yaw, moves the point round the eye
void StrafeRedirect(int port, float yaw) {
    Strafe& s = g_strafe[port];
    if (!s.on || yaw == 0.0f) return;
    float heading, px, pz;
    if (!StrafeView(port, heading, px, pz)) return;
    const float dh = -s.sign * yaw, c = std::cos(dh / kRadToDeg), n = std::sin(dh / kRadToDeg);
    // heading h has (sin h, cos h): a turn of dh adds to h
    const float vx = s.tx - px, vz = s.tz - pz;
    s.tx = px + vx * c + vz * n, s.tz = pz + vz * c - vx * n;
    s.bearing = std::atan2(s.tx - px, s.tz - pz) * kRadToDeg;
}

[[maybe_unused]] const bool g_touch_pilot = (touch::SetPilotQuery([]() { return Piloting(0); }), true);
[[maybe_unused]] const bool g_touch_spin = (touch::SetStrafeSpin([]() -> float { return g_strafe_spin[0].load(std::memory_order_relaxed); }), true);

// 0x2F99A0, the camera's turn by the stick (see the hook at the end of the file), after it has run: this frame's
// motion of the player whose actions they are (the first four of the actions structs, one a port), added to the turn
// it worked out. The callers take that turn two ways. Most apply
// the frame's turns, the yaw's at +0x08 (taken off their yaw) and the pitch's at +0x44, to angles of their own (the
// third person camera at [player+4]+0x5C, and others with their own limits); the mouse is added there, in degrees.
// The rest keep the angles 0x2F99A0 turns, the yaw at +0x04 and the pitch at +0x40 (the weapon camera's pitch): the
// mouse moves those too, the pitch only as far as the camera's limits allow, and the eased values the view follows
// (+0x10, +0x4C) as far, so the mouse turns at once while the stick's turn eases as the game has it. A caller takes
// one or the other, never both. The motion is taken once a frame, and every camera turned in that frame gets it.
//
// The weapon camera (0x2FB960, which calls it from 0x2FBC0B; aiming, a sniper's scope, zoomed or not) takes the
// mouse's own turn too, single player and matches alike. Not a match's aircraft (the same camera, the player in esi,
// their state an aircraft's), which flies by the stick: there the mouse drives the right stick (Pad).
void Turn(uint32_t actions, uint32_t turn, uint32_t ret, uint32_t player) {
    constexpr uint32_t kPlayer1Actions = 0x763260, kActionsSize = 0x1B0;
    constexpr uint32_t kYaw = 0x04, kYawTurn = 0x08, kYawEased = 0x10;
    constexpr uint32_t kPitch = 0x40, kPitchTurn = 0x44, kPitchEased = 0x4C;
    constexpr uint32_t kPitchMin = 0x18, kPitchMax = 0x1C;  // in the camera's settings, [turn]
    if (actions < kPlayer1Actions || (actions - kPlayer1Actions) % kActionsSize) return;
    const uint32_t port = (actions - kPlayer1Actions) / kActionsSize;
    if (port < uint32_t(kPorts) && ret == kTankTurnReturn) g_tank_us[port].store(Now(), std::memory_order_relaxed);  // touch too
    if (port >= uint32_t(kPorts) || !Looks(int(port)) || !Readable(turn, kPitchEased + 4)) return;
    if (WheelOpen(int(port), Now())) return;  // the mouse points the weapon wheel (Pad)
    if (ret == kWeaponTurnReturn && warp::Multiplayer()) {
        // a match's aircraft (the player's state at +0xA4 is in kAircraftFirst..
        // kAircraftLast from getting in to getting out: 0x429 flying straight, others on the ground, taking off,
        // banking, hovering, all seen in XBE_MOUSE_TRACE's state lines; only 0x429 used to count, so a flight that
        // stayed in the others never steered by the mouse; aiming on foot shares some of them, so the player must
        // also be in a vehicle: the byte at +0x135, 0 on foot, else 1 + the vehicle's index in the table at
        // [0x84A5F8], 0x6D0 each, its type at +0x64, as 0x3F4E0 reads it), and the plane steers by the stick: Pad
        // turns them by the stick
        constexpr uint32_t kPlayerState = 0xA4, kAircraftFirst = 0x40F, kAircraftLast = 0x438, kVehicle = 0x135;
        constexpr uint32_t kVehicles = 0x84A5F8, kVehicleSize = 0x6D0, kVehicleType = 0x64;
        const float fov = display::CameraFov();
        const uint32_t state = Readable(player + kPlayerState, 4) ? R32(player + kPlayerState) : 0u;
        const uint32_t vehicle = Readable(player + kVehicle, 1) ? mem::Base()[player + kVehicle] : 0u;
        const bool flying = vehicle && state >= kAircraftFirst && state <= kAircraftLast;
        if (Trace()) {
            // every state the weapon camera's player goes through (getting in, flying, getting out)
            static std::atomic<uint32_t> seen[kPorts] = {};
            if (seen[port].exchange(state | vehicle << 16) != (state | vehicle << 16)) {
                const uint32_t v = vehicle ? R32(kVehicles) + (vehicle - 1) * kVehicleSize : 0u;
                LOGR("mouse trace: p%u weapon camera's player %06X state %X, vehicle %u type %X (fov %.1f)", port,
                     player, state, vehicle, v && Readable(v + kVehicleType, 4) ? R32(v + kVehicleType) : 0u, fov);
            }
        }
        if (Trace()) {
            static std::atomic<int> was[kPorts] = {};
            if (int(flying) != was[port].exchange(int(flying)))
                LOGR("mouse trace: p%u weapon camera %s (fov %.1f, state %X)", port,
                     flying ? "aircraft, stick" : "mouse turn", fov, state);
        }
        if (flying) {
            g_fly_us[port].store(Now(), std::memory_order_relaxed);
            return;
        }
    }
    // the Sneeker's drone steers by the sticks while its pilot's weapon camera still turns each frame
    const bool piloting = warp::Multiplayer() && Piloting(int(port));
    if (Trace() && warp::Multiplayer()) {
        static std::atomic<int> was[kPorts] = {};
        if (int(piloting) != was[port].exchange(int(piloting)))
            LOGR("mouse trace: p%u %s the drone", port, piloting ? "pilots" : "stops piloting");
    }
    if (piloting) {
        g_fly_us[port].store(Now(), std::memory_order_relaxed);
        return;
    }
    if (warp::Multiplayer() && Flying(int(port), Now())) {
        if (Trace()) {
            static std::atomic<uint32_t> seen[kPorts] = {};
            if (seen[port].exchange(ret) != ret)
                LOGR("mouse trace: p%u flying, left the turn from %06X to the stick", port, ret);
        }
        return;
    }
    if (Trace() && warp::Multiplayer()) {
        // out of the aircraft: the turn that takes the motion (a gap in flying shows as one of these)
        static std::atomic<uint32_t> took[kPorts] = {};
        if (took[port].exchange(ret) != ret)
            LOGR("mouse trace: p%u not flying, the turn from %06X takes the motion", port, ret);
    }
    if (ret == kTankTurnReturn) g_tank_us[port].store(Now(), std::memory_order_relaxed);
    if (Aiming(int(port), Now())) return;
    const uint32_t settings = R32(turn);
    if (!Readable(settings, kPitchMax + 4)) return;

    // a new frame takes the motion since the last; the cameras turned within it share it
    static std::mutex frame_lock;
    struct Frame {
        int64_t us = 0;
        int64_t dx = 0, dy = 0;
        float strafe = 0;  // the yaw strafe mode adds, in the mouse's sense
        uint32_t served[8] = {};
        int served_count = 0;
    };
    static Frame frames[kPorts];
    int64_t dx, dy;
    float strafe;
    {
        std::lock_guard frame_guard(frame_lock);
        Frame& f = frames[port];
        const int64_t now = Now();
        g_turned_us[port].store(now, std::memory_order_relaxed);
        g_turned_ret[port].store(ret, std::memory_order_relaxed);
        if (now - f.us >= 4000) {
            // asked before g_lock: touch's lock is held while its look sink takes g_lock, so the other order deadlocks
            const bool strafing = touch::Strafing(int(port));
            std::lock_guard motion(g_lock);
            f.dx = g_motion[port].dx, f.dy = g_motion[port].dy;
            g_motion[port].dx = g_motion[port].dy = 0;
            f.us = now;
            f.served_count = 0;
            // strafe mode holds the camera on its point; what else turns it (the stick, the mouse) moves the point
            f.strafe = StrafeStep(int(port), strafing, RF(turn + kYaw));
            StrafeRedirect(int(port), RF(turn + kYawTurn) + float(f.dx) * kDegreesPerCount * float(g_sensitivity[port]) / 100.0f);
        }
        for (int i = 0; i < f.served_count; i++)
            if (f.served[i] == turn) return;
        if (f.served_count < int(std::size(f.served))) f.served[f.served_count++] = turn;
        dx = f.dx, dy = f.dy;
        strafe = f.strafe;
    }
    if (!dx && !dy && strafe == 0.0f) return;
    LOG_FIRST(1, "mouse: look turns the camera");
    if (ret == kWeaponTurnReturn && dx) {
        g_nudge_x[port].store(dx > 0 ? 1 : -1, std::memory_order_relaxed);
        g_nudge_us[port].store(Now(), std::memory_order_relaxed);
    }

    // counts into degrees: right lowers the yaw, up raises the pitch (as the stick does); raw y grows downward
    const float yaw = float(dx) * kDegreesPerCount * float(g_sensitivity[port]) / 100.0f + strafe;
    float pitch = float(-dy) * kDegreesPerCount * float(g_sensitivity_y[port]) / 100.0f;
    if (InvertTurn(int(port))) pitch = -pitch;
    // the frame's turns, which come off the yaw and the pitch
    WF(turn + kYawTurn, RF(turn + kYawTurn) + yaw);
    WF(turn + kPitchTurn, RF(turn + kPitchTurn) - pitch);
    // the angles kept here, and their eased values
    float y = RF(turn + kYaw) - yaw;
    while (y < 0.0f) y += 360.0f;
    while (y >= 360.0f) y -= 360.0f;
    WF(turn + kYaw, y);
    WF(turn + kYawEased, RF(turn + kYawEased) - yaw);
    const float lo = RF(settings + kPitchMin), hi = RF(settings + kPitchMax), was = RF(turn + kPitch);
    const float now = lo <= hi ? std::clamp(was + pitch, std::min(lo, was), std::max(hi, was)) : was + pitch;
    WF(turn + kPitch, now);
    WF(turn + kPitchEased, RF(turn + kPitchEased) + (now - was));
    // the weapon camera's aim is drawn through the player camera's springs, which may not have locked on it yet
    if (ret == kWeaponTurnReturn) {
        if (const uint32_t springs = WeaponSprings(player)) {
            g_snap_springs[port].store(springs, std::memory_order_relaxed);
            g_snap_us[port].store(Now(), std::memory_order_relaxed);
        }
    }
}

// 0x2F9FC0 (the turn's aim assist at turn+0x84 in esi), after it has run, called by 0x2F99A0 only. In a match (it
// runs while [0x7819D5] is set) it looks for a target in a cone ahead with a clear line to it and sets the turn's
// friction at +0x34 (0x2F99A0 scales both of the frame's turns by 1 minus it), a strength at +0x38 and the yaw's and
// pitch's pull at +0x3C/+0x40 (the yaw's pull times the strength is added to the yaw's turn, unless turning fast).
// A player looking with the mouse gets none of it, nor one who turned it off (gamepad::g_aim_assist): the values the
// game leaves when it sees no target. The target itself (+0x0C) stays, for whatever else follows it.
void AimAssist(uint32_t actions, uint32_t assist) {
    constexpr uint32_t kPlayer1Actions = 0x763260, kActionsSize = 0x1B0;
    constexpr uint32_t kFriction = 0x34, kPullPitch = 0x40;
    if (actions < kPlayer1Actions || (actions - kPlayer1Actions) % kActionsSize) return;
    const uint32_t port = (actions - kPlayer1Actions) / kActionsSize;
    if (port >= uint32_t(kPorts)) return;
    const bool mouse = Looks(int(port)) && (g_held.load() ? input::Has(int(port), input::Kind::Mouse) : true);
    if (!mouse && gamepad::g_aim_assist[port]) return;
    if (!Readable(assist + kFriction, kPullPitch + 4 - kFriction)) return;
    for (uint32_t at = kFriction; at <= kPullPitch; at += 4) WF(assist + at, 0.0f);
    LOG_FIRST(1, "mouse: no aim assist (%s)", mouse ? "the mouse" : "turned off");
}

// 0x3F4E0 (the player in eax), before it runs. In a tank the driver aims it: their camera, [player+0x3E4], keeps
// the aim's yaw at +0x260 and pitch at +0x264 in degrees, and 0x3F4E0 turns them by the right stick (x squared
// times a rate, at most 3 degrees a frame; the stick's y turns the pitch the other way round to on foot), wraps the
// yaw, holds the pitch in the vehicle's limits and copies both to +0x258/+0x25C. The tank (0x2BAEC0) then takes its
// turret's yaw from +0x258. That is aim mode, while [[player+0x04]+0x8CF] is set (0x3F4E0 sets it in a vehicle while
// the aim button, actions+0x54, is held); out of it the tank's cameras turn by 0x2F99A0 and Turn. The mouse is added
// before, so the game's wrap and limits hold it; right lowers the yaw, and up lowers the pitch (the tank's view
// rises as it falls). On foot the zoomed aim (a sniper's scope, the zoomed shoulder aim) is the same mode: the flag
// set, [camera+0x2B0] 2 while it holds, and the weapon camera (0x2FB960) aims from +0x258 then rather than calling
// 0x2F99A0, so Turn never sees it and the stick's capped, squared turn was all it had; the mouse turns it here too.
void TankAim(uint32_t player) {
    constexpr uint32_t kView = 0x04, kAimMode = 0x8CF;
    constexpr uint32_t kActions = 0x3B4, kCamera = 0x3E4, kYaw = 0x260, kPitch = 0x264, kAiming = 0x2B0;
    constexpr uint32_t kAimingOn = 2;
    constexpr uint32_t kPlayer1Actions = 0x763260, kActionsSize = 0x1B0;
    if (!Readable(player + kActions, 4) || !Readable(player + kCamera, 4)) return;
    const uint32_t actions = R32(player + kActions);
    if (actions < kPlayer1Actions || (actions - kPlayer1Actions) % kActionsSize) return;
    const uint32_t port = (actions - kPlayer1Actions) / kActionsSize;
    const int64_t now = Now();
    if (port >= uint32_t(kPorts) || !Looks(int(port)) || WheelOpen(int(port), now)) return;
    if (!Readable(player + kView, 4)) return;
    const uint32_t view = R32(player + kView);
    if (!Readable(view + kAimMode, 1) || !mem::Base()[view + kAimMode]) return;
    const uint32_t cam = R32(player + kCamera);
    if (!Readable(cam, kAiming + 4)) return;
    // in a tank, or on foot while the zoomed aim holds (+0x2B0 is 2 from the frame 0x3F4E0 takes it up)
    const bool tank = InTank(int(port), now);
    if (!tank && R32(cam + kAiming) != kAimingOn) return;
    if (Trace() && now - g_aim_us[port].load(std::memory_order_relaxed) >= kAimUs)
        LOGR("mouse trace: p%u %s aim mode takes the mouse (yaw %.2f pitch %.2f)", port, tank ? "tank" : "on foot",
             RF(cam + kYaw), RF(cam + kPitch));
    g_aim_us[port].store(now, std::memory_order_relaxed);
    int64_t dx, dy;
    {
        std::lock_guard motion(g_lock);
        dx = g_motion[port].dx, dy = g_motion[port].dy;
        g_motion[port].dx = g_motion[port].dy = 0;
    }
    if (!dx && !dy) return;
    LOG_FIRST(1, "mouse: look turns the aim mode (a tank, a zoomed aim)");
    // a zoomed aim turns slower the more the view is zoomed in: the view's height (display::CameraFov, 50 degrees
    // unzoomed) against the unzoomed one, as the tangents of their halves, would move the picture as far at any zoom,
    // which felt sluggish zoomed far in; taken to kZoomPower it slows less
    float zoom = 1.0f;
    if (!tank) {
        constexpr float kUnzoomedFov = 50.0f, kHalfRadians = 3.14159265f / 360.0f, kZoomPower = 0.7f;
        const float fov = display::CameraFov();
        if (fov > 0.0f && fov < kUnzoomedFov)
            zoom = std::pow(std::tan(fov * kHalfRadians) / std::tan(kUnzoomedFov * kHalfRadians), kZoomPower);
    }
    const float yaw = float(dx) * kDegreesPerCount * float(g_sensitivity[port]) / 100.0f * zoom;
    float pitch = float(-dy) * kDegreesPerCount * float(g_sensitivity_y[port]) / 100.0f * zoom;
    if (InvertTurn(int(port))) pitch = -pitch;
    WF(cam + kYaw, RF(cam + kYaw) - yaw);
    WF(cam + kPitch, RF(cam + kPitch) - pitch);
}

void Pad(int port, input::Pad& pad) {
    if (input::t_presence || port < 0 || port >= kPorts) return;
    const int64_t now = Now();
    const bool menu = warp::CurrentLevel() == kFrontend || (warp::Multiplayer() && mem::Base()[kMatchPaused]) ||
                      now - g_menu_us.load(std::memory_order_relaxed) < kMenuUs;
    if (menu != g_game_menu.exchange(menu)) app::Post(kRefresh);
    std::lock_guard lock(g_pad_lock);
    Look& l = g_looks[port];
    // the camera's stick is the left one in a southpaw scheme, and the stick that moves (pointing the weapon wheel)
    // the right
    const bool southpaw = keyboard::Southpaw(keyboard::Scheme(port));
    const bool calibrating = port == 0 && Calibrate(pad, now);
    if (calibrating || !g_look[port] || !g_held.load()) {
        l.x.Reset(), l.y.Reset();
        // a finger's drag waits there for Turn, which takes it
        if (!calibrating && !(g_look[port] && touch::Active(port))) Clear(port);
        g_wheel[port] = {};
        return;
    }
    // photo mode flies the camera with the motion (PhotoLook); the paused game gets no stick from it
    if (photo::Active()) {
        l.x.Reset(), l.y.Reset();
        return;
    }
    // a match's weapon wheel held open: the motion moves a point round the left stick (see WheelStick)
    if (WheelOpen(port, now)) {
        l.x.Reset(), l.y.Reset();
        WheelStick& w = g_wheel[port];
        int64_t dx, dy;
        {
            std::lock_guard motion(g_lock);
            dx = g_motion[port].dx, dy = g_motion[port].dy;
            g_motion[port].dx = g_motion[port].dy = 0;
        }
        if (dx || dy) {
            const float scale = float(g_sensitivity[port]) / 100.0f / kWheelCounts;
            w.x += float(dx) * scale;
            w.y -= float(dy) * scale;  // raw y grows downward
            const float len = std::hypot(w.x, w.y);
            if (len > 1.0f) w.x /= len, w.y /= len;
            w.moved = true;
            w.item = -1;
        }
        const float len = std::hypot(w.x, w.y);
        if (w.moved && len >= kWheelPush) {
            (southpaw ? pad.rx : pad.lx) = int16_t(std::clamp(w.x / len, -1.0f, 1.0f) * 32767.0f);
            (southpaw ? pad.ry : pad.ly) = int16_t(std::clamp(w.y / len, -1.0f, 1.0f) * 32767.0f);
            LOG_FIRST(1, "mouse: the mouse points the weapon wheel");
        }
        return;
    }
    g_wheel[port] = {};
    const bool flying = warp::Multiplayer() && Flying(port, now);
    if (Trace() && warp::Multiplayer()) {
        static bool was[kPorts] = {};
        if (flying != was[port]) {
            was[port] = flying;
            LOGR("mouse trace: p%d pad %s flying (weapon camera's flying turn %lld ms ago, a turn %lld ms ago)", port,
                 flying ? "starts" : "stops",
                 (long long)((now - g_fly_us[port].load(std::memory_order_relaxed)) / 1000),
                 (long long)((now - g_turned_us[port].load(std::memory_order_relaxed)) / 1000));
        }
    }
    if (flying && Trace()) {
        static int64_t last[kPorts] = {};
        if (now - last[port] >= 250000) {
            last[port] = now;
            LOGR("mouse trace: p%d pad flying: turned %lld ms ago, aiming %d, debt %.2f/%.2f, step %d/%d", port,
                 (long long)((now - g_turned_us[port].load(std::memory_order_relaxed)) / 1000), int(Aiming(port, now)),
                 l.x.debt, l.y.debt, l.x.step, l.y.step);
        }
    }
    if (Trace() && warp::Multiplayer()) {
        // who takes this player's motion (a turn, the aim mode, the stick), with their game player's state and vehicle
        const bool turned = now - g_turned_us[port].load(std::memory_order_relaxed) < kTurnedUs;
        const int mode = flying ? 3 : Aiming(port, now) ? 2 : turned ? 1 : 0;
        const uint32_t ret = turned ? g_turned_ret[port].load(std::memory_order_relaxed) : 0u;
        uint32_t player = 0, state = 0, vehicle = 0;
        if (Readable(kPlayer, 4)) {
            const uint32_t pc = R32(kPlayer) + uint32_t(port) * kPlayerSize;
            if (Readable(pc + kPlayerGame, 4)) player = R32(pc + kPlayerGame);
            if (Readable(player + 0xA4, 4)) state = R32(player + 0xA4);
            if (Readable(player + 0x135, 1)) vehicle = mem::Base()[player + 0x135];
        }
        static uint64_t was[kPorts] = {};
        const uint64_t key = uint64_t(mode) | uint64_t(ret) << 2 | uint64_t(state) << 32 | uint64_t(vehicle) << 56;
        if (key != was[port]) {
            was[port] = key;
            static const char* const kModes[] = {"the stick", "a turn", "the aim mode", "the stick (flying)"};
            LOGR("mouse trace: p%d motion to %s (turn from %06X), player %06X state %X vehicle %u", port,
                 kModes[mode], ret, player, state, vehicle);
        }
    }
    // a camera Turn reaches takes the motion itself, the tank's aim TankAim; the stick is for the rest (an aircraft's
    // too, whatever turned before it)
    if (!flying && (Aiming(port, now) || now - g_turned_us[port].load(std::memory_order_relaxed) < kTurnedUs)) {
        l.x.Reset(), l.y.Reset();
        if (warp::Multiplayer() && now - g_nudge_us[port].load(std::memory_order_relaxed) < kNudgeUs)
            Stick(pad, g_nudge_x[port].load(std::memory_order_relaxed), 0, southpaw);
        return;
    }

    // the first poll of a frame: hand this frame's motion over and take its steps
    const float expect = 1.0f / float(display::GameRate());
    if (now - l.frame_us >= int64_t(expect * 0.5e6f)) {
        if (l.frame_us) l.frame += (std::clamp(float(now - l.frame_us) * 1e-6f, expect * 0.5f, 0.1f) - l.frame) * 0.1f;
        l.frame_us = now;
        int64_t dx, dy;
        bool resting;
        {
            std::lock_guard motion(g_lock);
            Motion& m = g_motion[port];
            dx = m.dx, dy = m.dy;
            m.dx = m.dy = 0;
            resting = now - m.moved_us > kRestUs;
        }
        // counts into degrees; raw y grows downward
        float y = float(-dy) * kDegreesPerCount * float(g_sensitivity_y[port]) / 100.0f;
        if (!warp::Multiplayer() && g_invert_y[port]) y = -y;  // a match's stick takes the profile's invert
        l.x.debt = std::clamp(l.x.debt + float(dx) * kDegreesPerCount * float(g_sensitivity[port]) / 100.0f,
                              -l.x.max_debt, l.x.max_debt);
        l.y.debt = std::clamp(l.y.debt + y, -l.y.max_debt, l.y.max_debt);
        Pay(l.x, l.frame, resting);
        Pay(l.y, l.frame, resting);
    }
    if (!l.x.step && !l.y.step) return;  // still: the keyboard's or a gamepad's right stick stands
    Stick(pad, l.x.step, l.y.step, southpaw);
    LOG_FIRST(1, "mouse: look drives the right stick");
}

void PhotoLook(int only, float& yaw, float& pitch) {
    yaw = pitch = 0;
    if (!g_held.load()) return;
    std::lock_guard lock(g_lock);
    for (int port = 0; port < kPorts; port++) {
        Motion& m = g_motion[port];
        if (g_look[port] && (only < 0 || port == only)) {
            yaw += float(m.dx) * kDegreesPerCount * float(g_sensitivity[port]) / 100.0f;
            // raw y grows downward
            const float y = float(-m.dy) * kDegreesPerCount * float(g_sensitivity_y[port]) / 100.0f;
            pitch += g_invert_y[port] ? -y : y;
        }
        m.dx = m.dy = 0;
    }
}

}  // namespace mouse

#else  // no window or mouse here (the headless harness)

namespace mouse {

bool g_look[input::kPorts] = {};
uint32_t g_sensitivity[input::kPorts] = {kDefaultSensitivity, kDefaultSensitivity, kDefaultSensitivity,
                                         kDefaultSensitivity};
uint32_t g_sensitivity_y[input::kPorts] = {kDefaultSensitivity, kDefaultSensitivity, kDefaultSensitivity,
                                           kDefaultSensitivity};
bool g_invert_y[input::kPorts] = {};

void Message(void*, uint32_t, uintptr_t, intptr_t) {}

void InMenu() {}

bool GameMenu() { return false; }

bool InTank(int) { return false; }

void Refresh(void*) {}

void Pad(int, input::Pad&) {}

void PhotoLook(int, float& yaw, float& pitch) { yaw = pitch = 0; }

void Turn(uint32_t, uint32_t, uint32_t, uint32_t) {}

void AimAssist(uint32_t, uint32_t) {}

void TankAim(uint32_t) {}

void Wheel(uint32_t) {}

void SnapSprings(uint32_t) {}

}  // namespace mouse

#endif

// 0x1C7C60 (the HUD object at [esp+4]): draws a match's HUD for a player, the weapon wheel among it; notes whose
// wheel is open (mouse::Wheel) and whose keys its button icons show (menus::HudPlayer)
X86_EXTERN_FUNC(__imp__sub_001C7C60);
X86_FUNC(sub_001C7C60) {
    uint32_t hud;
    std::memcpy(&hud, base + ctx.esp + 4, 4);
    mouse::Wheel(hud);
    touch_wheel::Before(ctx, hud);
    menus::HudPlayer(hud);
    __imp__sub_001C7C60(ctx, base);
    menus::HudPlayer(0);
    touch_wheel::After(hud);
}

// 0x2F99A0 (actions in eax, the camera's turn in ecx, the frame's time on the stack): turns a camera by the right
// stick, for the third person, first person and weapon cameras. The stick, through the curve at 0x747798, sets a rate
// (faster past 0.8 of full, up to config+0x10 times as the stick is held), and the frame's turn comes off the yaw at
// +0x04 (wrapped to 0..360) and the pitch at +0x40 (held inside config+0x18..+0x1C); springs at +0x0C and +0x48 ease
// the view after them (+0x10, +0x4C). The frame's turns stay at +0x08 and +0x44 for the callers. The mouse is added
// to what it worked out (mouse::Turn). Its aim assist (0x2F9FC0) learns whose actions they are here.
namespace {
thread_local uint32_t g_turn_actions = 0;
}
X86_EXTERN_FUNC(__imp__sub_002F99A0);
X86_FUNC(sub_002F99A0) {
    const uint32_t actions = ctx.eax, turn = ctx.ecx, player = ctx.esi;
    uint32_t ret;
    std::memcpy(&ret, base + ctx.esp, 4);
    float pitch_was = 0.0f;  // the pitch as the call begins, for the stick's speed (gamepad::Turn)
    if (mem::IsCommitted(turn + 0x40) && mem::IsCommitted(turn + 0x43)) std::memcpy(&pitch_was, base + turn + 0x40, 4);
    g_turn_actions = actions;
    __imp__sub_002F99A0(ctx, base);
    g_turn_actions = 0;
    gamepad::Turn(actions, turn, pitch_was);  // the stick's turn at the player's camera speed, before the mouse's
    mouse::Turn(actions, turn, ret, player);
}

// 0x2F9FC0 (the turn's aim assist in esi, from 0x2F99A0 only): a match's aim assist, none for the mouse or a player
// who turned it off (mouse::AimAssist)
X86_EXTERN_FUNC(__imp__sub_002F9FC0);
X86_FUNC(sub_002F9FC0) {
    const uint32_t assist = ctx.esi;
    __imp__sub_002F9FC0(ctx, base);
    mouse::AimAssist(g_turn_actions, assist);
}

// 0x3F4E0 (the player in eax): the player's camera in a vehicle, among much else; the aim mode, a tank's or a zoomed
// aim's (mouse::TankAim); a zoomed aim's camera eased to the scope (display::ScopeCameraBefore)
X86_EXTERN_FUNC(__imp__sub_0003F4E0);
X86_FUNC(sub_0003F4E0) {
    const uint32_t pc = ctx.eax;
    mouse::TankAim(pc);
    display::ScopeCameraBefore(pc);
    __imp__sub_0003F4E0(ctx, base);
    display::ScopeCameraAfter(pc);
}

// 0x48510 (the springs in esi, the frame's time on the stack): eases a camera's view springs to their targets, or
// holds a locked axis on its target; a weapon camera the mouse turns gets its springs on the targets first
// (mouse::SnapSprings)
namespace mouse {
void SnapSprings(uint32_t springs);
}
X86_EXTERN_FUNC(__imp__sub_00048510);
X86_FUNC(sub_00048510) {
    mouse::SnapSprings(ctx.esi);
    __imp__sub_00048510(ctx, base);
}
