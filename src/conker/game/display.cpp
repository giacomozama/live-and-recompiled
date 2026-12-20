// Frame rate and aspect. Both follow the community XBE patches for the console game (widescreen, and theboy181's
// work in progress 60 FPS), which the Xbox One backward compatibility patcher in 60fps/ carries over; here they are
// hooks into the recompiled code, so they apply live from the settings menu.
//
// Frame rate. The frame loop (0x2A4800..) presents with D3DPRESENT_INTERVAL_TWO: 0x2A78D0 builds the present
// parameters from edx (2, or 3 in a three or four player split screen), and keeps it in the byte 0x6C0268. The frame
// timer 0x2A7B60 then hands the game two clocks each frame:
//   - [0x7FA21C] dt, seconds: measured on the time stamp counter, or ticks / 60 in fixed step mode ([0x7819D5],
//     set by the multiplayer setup), clamped to 1 s; [0x7FA214] is 1 / dt
//   - [0x7FA20C] ticks, the 60 Hz blanks the frame took: the interval byte plus the blanks the swap callback
//     (0x2A8020, D3DSWAPDATA.MissedVBlanks) reports missed, at most 60
// About 400 places step by ticks (counters, fades, integer motion), so the XBE patch's interval ONE (60 FPS) is one
// tick a frame. Here ticks come from the time the frame took instead, rounded with the remainder carried, so they
// stay right when a frame runs long, at least one a frame. The game runs no faster than 60: the ticks would alternate
// one and none, and what steps by them (Conker's jump and fall, weapon mode's walk, the pad's presses) would move or
// read only on every second frame, so jitter and drop half the presses. 120, 180 and 240 keep the game at 60 and have
// the runtime draw each frame again for the pictures between it and the one before (frame generation).
//
// Aspect. 0x64468 builds a camera's projection from its aspect ([camera+0x260], 4:3) and vertical field of view
// ([camera+0x264]). The widescreen patch multiplied the aspect by 4/3 there for a 16:9 TV; scaling it by the display
// over 4:3 widens the view to any shape with the same vertical view (Hor+). The frame stays the console's 640x480 and
// the window shows it at the display's shape, so 2D (the HUD, menus) stretches across it as with the XBE patch.
//
// Field of view. The same function then tail calls 0x645C0 with the vertical field of view in xmm0 (0x64468 loads
// it) and the horizontal one in xmm1 ([camera+0x260], widened above), which keeps the first and xmm1 / xmm0, the
// aspect, in the camera's view object ([camera+0x144] +0x104, +0x108) for the projection, as a scope's zoom does
// through [camera+0x264]. Scaling both there by display::g_fov over 50 widens every camera alike and leaves
// [camera+0x264] the game's, so a zoom keeps easing from where it was. [camera+0x210], which 0x64330 works out from
// the unscaled value before, stays as it was: the detail the game picks by distance does not drop for a wider view.
// The game rebuilds a camera's projection as it moves (0x3FA56 and its like, each frame in play) and again when a
// cutscene ends (0x50953, 0x509B2), so the setting and the end of a cutscene take effect at the next rebuild. Not in
// the frontend's levels, nor while a cutscene plays: [0x76F0E0 + slot], its state per slot (1 playing, 2 ending).
//
// HUD. In a multiplayer match the HUD is drawn unstretched (gpu::g_hud_split): each of its elements, as the game draws
// them (the scopes at the end of this file), at the frame's shape against the display's left edge, its middle or its
// right edge, by which third of the frame the element lies in (the clock and radar left, the scores middle, the weapon
// and bars right), or where it is (the crosshair and what follows it, the weapon wheel over its 3D models). Not in the frontend, nor under a menu (a match's
// pause menu, the class and spawn choice: the mouse picks their items where the game drew them), nor in a three or
// four player split screen, whose quarters each have a HUD of their own (the present interval byte 0x6C0268, 3 there).
// The setting hud_split (display::g_hud_split) turns it off, as does XBE_HUD_SPLIT=0.
#include "common/explosions.h"
#include "common/display.h"
#include "common/photo.h"
#include "core/diag.h"

#include <algorithm>
#include <bit>
#include <array>
#include <utility>
#include <iterator>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <cstdarg>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "kernel/memory.h"
#include "cpu/x86_ops.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

#include "common/achievements.h"
#include "common/menus.h"
#include "common/mouse.h"
#include "common/hud_art.h"
#include "common/warp.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"

namespace display {

uint32_t g_frame_rate;

namespace {

constexpr uint32_t kPresentInterval = 0x549BF4;    // D3DRS_PRESENTATIONINTERVAL in the render state shadow
constexpr uint32_t kFrameGrab = 0x847194;          // the 256x256 screen grab texture (gpu::g_frame_grab)
constexpr uint32_t kIntervalImmediate = 0x80000000u;

constexpr uint32_t kGameMost = 60;     // the ticks are 60ths of a second: the game runs no faster
constexpr uint32_t kShownMost = 240;   // four pictures a frame, the most the runtime draws

// 30, or a multiple of 60 up to kShownMost. 0 is the old "Highest" setting, gone: a settings file that still has it
// is moved to HighestFrameRate on the first frame, once the monitor's refresh rate is known (the level loop below)
uint32_t Clamp(uint32_t r) { return r == 0 ? 0 :  r <= 30 ? 30 : std::min((r + kGameMost / 2) / kGameMost * kGameMost, kShownMost); }

// what the setting asks for: the pictures shown a second
uint32_t Shown() {
    static const uint32_t env = [] {
        const char* e = diag::Env("XBE_FRAME_RATE");
        return e ? uint32_t(std::atoi(e)) : 0u;
    }();
    uint32_t r = Clamp(env ? env : g_frame_rate);
    if (r) return env ? r : std::min(r, MostFrameRate());
    return HighestFrameRate();  // a file's old "Highest", until the first frame moves it
}

// Online sessions. Copies in a system link session must tick alike (link.cpp: a join is refused at another rate), so
// while this copy shares one with another machine the game's rate stays what it was as the other came in: the frame
// rate setting does not change (SetFrameRate), nor does a new monitor's refresh rate bring it down. Out of a session
// (split screen, Dumbots, the story) or alone in one, the rate is free: a host alone advertises its current rate to
// each search. The game's net state [0x863D08]: 0 none, 1 joining, 2 waiting room, 3 playing, 4 leaving, 5 creating
// (its writes store no other); the byte [0x864EC1] the machines in the session, this one included. Game thread sets it
constexpr uint32_t kNetState = 0x863D08;
constexpr uint32_t kMachineCount = 0x864EC1;
std::atomic<uint32_t> g_pinned{0};  // the game's rate while in a session, 0 outside one

// the game's: 30 (the console's) or 60, past which the runtime draws the frames between
uint32_t Rate() {
    if (const uint32_t pinned = g_pinned.load(std::memory_order_relaxed)) return pinned;
    return std::min(Shown(), kGameMost);
}

// gpu::g_hud_split for the frame about to be drawn
constexpr uint32_t kSplitInterval = 0x6C0268;  // the game's present interval, 3 in a three or four player split screen
bool HudSplit() {
    static const bool off = [] {
        const char* e = diag::Env("XBE_HUD_SPLIT");
        return e && *e == '0';
    }();
    return !off && display::g_hud_split && warp::Multiplayer() && !warp::Frontend() && !mouse::GameMenu() &&
           (kernel::R32(kSplitInterval) & 0xFF) != 3;
}

}  // namespace

void SetFrameRate(uint32_t rate) {
    if (FrameRateLocked() && Clamp(rate) != g_frame_rate) return;  // in a session: the setting stays
    g_frame_rate = Clamp(rate);
    app::Get().fps_cap = Rate();
    app::Get().frame_generation = std::max(Shown() / Rate(), 1u);
}

bool FrameRateLocked() { return g_pinned.load(std::memory_order_relaxed) != 0; }

// the first rate to reach the monitor's refresh, up to the most the runtime draws
uint32_t MostFrameRate() {
    const double hz = app::MonitorHz();
    for (uint32_t c : {60u, 120u, 180u}) if (double(c) >= hz - 0.5) return c;
    return kShownMost;
}

uint32_t HighestFrameRate() {
    uint32_t hz = app::MonitorRefresh(), best = 30;
    for (uint32_t c : {60u, 120u, 180u, 240u})
        if (c <= hz + 1) best = c;
    return std::min(best, MostFrameRate());
}

uint32_t GameRate() { return Rate(); }

std::atomic<uint32_t> g_ticks{0};
uint32_t Ticks() { return g_ticks.load(std::memory_order_relaxed); }

uint32_t g_fov;
uint32_t g_look_up;
bool g_hud_split;

namespace {
std::atomic<bool> g_hud_hidden{false};
}
void ToggleHud() {
    const bool hidden = !g_hud_hidden.load();
    g_hud_hidden.store(hidden);
    LOGI("display: HUD %s", hidden ? "hidden" : "shown");
}
// in a level, not the frontend: its menus are drawn through some of the same routines
// (photo mode hides it too)
bool HudHidden() {
    return (g_hud_hidden.load(std::memory_order_relaxed) || photo::Active()) && !warp::Frontend();
}
bool MatchPauseCentred() {
    constexpr uint32_t kMatchPauseUp = 0x862D90;  // set while a match's pause menu is up (0x1F77C0)
    // the match's cylinder menu (the pause menu's, the spawn point choice's, the results'): 0x204770 draws it while
    // all three are set, from the frontend's state 0 in a match (0x204970) and from its state 14 for the results
    // after one (0x207B70, the cylinder alone)
    constexpr uint32_t kCylinderOn = 0x849AC0, kCylinder = 0x849AA4, kCylinderPage = 0x849ACC;
    constexpr uint32_t kFrontendState = 0x776574, kResultsState = 14;
    static const bool off = [] {
        const char* e = diag::Env("XBE_HUD_SPLIT");
        return e && *e == '0';
    }();
    if (off || !g_hud_split) return false;
    const uint8_t* b = kernel::g_base;
    const bool match = warp::Multiplayer() && !warp::Frontend();
    const bool results = b[kFrontendState] == kResultsState;
    const bool cylinder = b[kCylinderOn] && kernel::R32(kCylinder) && kernel::R32(kCylinderPage);
    const bool on = (match && (b[kMatchPauseUp] || cylinder)) || (results && cylinder);
    // XBE_HUD_TRACE=1: what it found, each time it changes
    static const bool trace = diag::Env("XBE_HUD_TRACE") != nullptr;
    if (trace) {
        static uint64_t last = ~0ull;
        const uint64_t key = uint64_t(uint32_t(warp::CurrentLevel())) << 32 | uint32_t(b[kFrontendState]) << 16 |
                             uint32_t(b[kMatchPauseUp]) << 8 | uint32_t(b[kCylinderOn]) << 4 |
                             uint32_t(kernel::R32(kCylinderPage) & 0xF) << 1 | (kernel::R32(kCylinder) != 0);
        if (key != std::exchange(last, key))
            LOGR("hud: menu centred %d, level %d, frontend state %u, pause %u, cylinder %u model %08X page %u", on,
                 warp::CurrentLevel(), b[kFrontendState], b[kMatchPauseUp], b[kCylinderOn], kernel::R32(kCylinder),
                 kernel::R32(kCylinderPage));
    }
    return on;
}
bool g_sharp_drone;

std::atomic<float> g_camera_fov{50.0f};
float CameraFov() { return g_camera_fov.load(std::memory_order_relaxed); }

void Init() { SetFrameRate(g_frame_rate); }

// the view at [camera+0x10] is 4x4, row vectors (as menus.cpp multiplies it): view space's axis c is column c, its
// rows 0..2 the level's x y z and row 3 the offset
void SendCamera() {
    constexpr uint32_t kCamera = 0x84B868, kCameraView = 0x10;
    // the motion blur's, the explosions' (explosions.cpp) and stereoscopic 3D's (gpu/stereo.h)
    if (!app::Get().motion_blur && !explosions::g_on && app::Get().stereo_output == "off") return;
    const uint32_t camera = kernel::R32(kCamera);
    if (!camera) return;
    std::array<std::array<float, 4>, 3> rows;
    for (uint32_t c = 0; c < 3; c++)
        for (uint32_t r = 0; r < 4; r++) {
            const uint32_t bits = kernel::R32(camera + kCameraView + (r * 4 + c) * 4);
            std::memcpy(&rows[c][r], &bits, 4);
        }
    static std::array<std::array<float, 4>, 3> sent{};
    static uint32_t sent_frame = ~0u;
    const uint32_t frame = d3d::Presents();
    if (frame == sent_frame && rows == sent) return;
    for (const auto& row : rows)
        for (float v : row)
            if (!std::isfinite(v)) return;
    sent = rows;
    sent_frame = frame;
    for (uint32_t c = 0; c < 3; c++) d3d::SetVertexConstant(kCameraRegister + c, rows[c]);
    // the frame as a float: whole up to 2^24, some 77 hours at 60
    d3d::SetVertexConstant(kCameraRegister + 3, {float(frame & 0xFFFFFF), 0.0f, 0.0f, 1.0f});
}

float Aspect(float d) {
    static const float env = [] {
        float w = 0, h = 0;
        const char* e = diag::Env("XBE_ASPECT");
        return e && std::sscanf(e, "%f:%f", &w, &h) == 2 && w > 0 && h > 0 ? w / h : 0.0f;
    }();
    if (env) return env;
#if !defined(XBE_HEADLESS)
    return d;
#else
    (void)d;
    return 4.0f / 3.0f;  // the harness keeps the console's frame, which its captures are compared against
#endif
}

// A zoomed aim on foot (a sniper's scope; [view+0x8CF] set, the weapon camera aim's +0x2B0 2) looks from the head,
// but only once the view's distance (view+0x24C, P+4 the view, eased by 0x4A680 from the third person camera's some
// 230 to 1 over about 13 frames) is exactly 1: until then 0x3F4E0 leaves the camera where the unzoomed view had it
// (P+0x2F4 the eye, P+0x330 the target, copied to the aim's +0x234 and +0x228, and their difference to +0x21C, which
// the weapon camera looks along), then puts it at the scope in one frame (0x40D71), well after the field of view has
// eased in (6 frames): the jump reads as a sudden zoom. While the distance is on its way, 0x3F4E0 runs as if it had
// arrived (the head's eye and target, the view springs onto the aim, the player hidden as at the scope), the distance
// put back after, and the aim's eye and target are the frozen view's moved toward the scope's by the distance's share
// of its way in, so the camera eases there with the distance and ends where the game puts it. Not on the frame the
// aim starts (0x3F4E0 takes it up then and may set the distance itself), nor in a vehicle. XBE_ZOOM_TRACE=1 logs it
namespace {
constexpr uint32_t kPcView = 0x04, kPcPlayer = 0x3E0, kPcAim = 0x3E4;
constexpr uint32_t kViewDistance = 0x24C, kViewAimMode = 0x8CF;
constexpr uint32_t kAimMode = 0x2B0, kAimDir = 0x21C, kAimTarget = 0x228, kAimEye = 0x234;
constexpr uint32_t kPlayerVehicle = 0x135;

struct ScopeBlend {
    uint32_t pc = 0;    // the player camera blended
    float from = 0;     // the distance when it began
    float eye[3] = {}, target[3] = {};  // the frozen view's
    float distance = 0;  // the distance put back after the call, while forced
    bool forced = false;
};
thread_local ScopeBlend g_scope;

bool GuestPtr(uint32_t va) { return va >= 0x10000 && va < 0x4000000; }

float GuestF(uint32_t va) {
    float f;
    std::memcpy(&f, mem::Base() + va, 4);
    return f;
}

void PutF(uint32_t va, float f) { std::memcpy(mem::Base() + va, &f, 4); }

bool ZoomTrace() {
    static const bool on = diag::Env("XBE_ZOOM_TRACE") != nullptr;
    return on;
}
}  // namespace

void ScopeCameraBefore(uint32_t pc) {
    g_scope.forced = false;
    if (!GuestPtr(pc)) return;
    const uint32_t view = kernel::R32(pc + kPcView), aim = kernel::R32(pc + kPcAim);
    const uint32_t player = kernel::R32(pc + kPcPlayer);
    const uint8_t* m = mem::Base();
    const bool on = GuestPtr(view) && GuestPtr(aim) && GuestPtr(player) && m[view + kViewAimMode] &&
                    kernel::R32(aim + kAimMode) == 2 && !m[player + kPlayerVehicle];
    const float d = on ? GuestF(view + kViewDistance) : 1.0f;
    if (!on || !std::isfinite(d) || d == 1.0f) {
        g_scope.pc = 0;
        return;
    }
    if (g_scope.pc != pc) {
        // the view as it is frozen: what the aim had last frame
        g_scope.pc = pc;
        g_scope.from = d;
        for (int i = 0; i < 3; i++) {
            g_scope.eye[i] = GuestF(aim + kAimEye + 4 * i);
            g_scope.target[i] = GuestF(aim + kAimTarget + 4 * i);
        }
        if (ZoomTrace()) LOGR("zoom: scope camera eases in from distance %.2f", d);
    }
    g_scope.distance = d;
    g_scope.forced = true;
    PutF(view + kViewDistance, 1.0f);
}

void ScopeCameraAfter(uint32_t pc) {
    if (!g_scope.forced || g_scope.pc != pc) return;
    g_scope.forced = false;
    const uint32_t view = kernel::R32(pc + kPcView), aim = kernel::R32(pc + kPcAim);
    if (!GuestPtr(view) || !GuestPtr(aim)) return;
    PutF(view + kViewDistance, g_scope.distance);
    const float span = g_scope.from - 1.0f;
    const float s = span > 0.0f ? std::clamp((g_scope.from - g_scope.distance) / span, 0.0f, 1.0f) : 1.0f;
    float eye[3], target[3];
    for (int i = 0; i < 3; i++) {
        const float he = GuestF(aim + kAimEye + 4 * i), ht = GuestF(aim + kAimTarget + 4 * i);
        if (!std::isfinite(he) || !std::isfinite(ht)) return;
        eye[i] = g_scope.eye[i] + (he - g_scope.eye[i]) * s;
        target[i] = g_scope.target[i] + (ht - g_scope.target[i]) * s;
    }
    for (int i = 0; i < 3; i++) {
        PutF(aim + kAimEye + 4 * i, eye[i]);
        PutF(aim + kAimTarget + 4 * i, target[i]);
        PutF(aim + kAimDir + 4 * i, eye[i] - target[i]);
    }
    if (ZoomTrace())
        LOGR("zoom: t%u distance %.2f, %.0f%% to the scope, eye %.2f %.2f %.2f", Ticks(), g_scope.distance, s * 100.0f,
             eye[0], eye[1], eye[2]);
}

}  // namespace display

using display::Rate;

namespace {
// The camera settings (fov, look_up) are the story's alone: a multiplayer match keeps the console's view and pitch
// limits, alike for every player
uint32_t LookUp() { return warp::Multiplayer() ? 0 : std::min(display::g_look_up, display::kLookUpMax); }
}  // namespace

// 0x47DC0 (the player in ecx, the pitch's floor out at [esi], its ceiling at [edx]): the third person camera's pitch
// limits, which 0x47730 holds its pitch ([camera+0x8EC], degrees, the stick's turn taken off it) inside. The near
// camera -45..-2, the far one (player+0x220 == 3) -30..-5, some cameras -65..65; nothing written while player+0xC0
// has 0x100. look_up raises the near and far ceilings (display::g_look_up); the far camera's distance keeps the
// console's ceiling (ConkerFarCameraCeiling)
X86_EXTERN_FUNC(__imp__sub_00047DC0);
X86_FUNC(sub_00047DC0) {
    const uint32_t floor_at = ctx.esi, ceiling_at = ctx.edx;
    __imp__sub_00047DC0(ctx, base);
    const uint32_t up = LookUp();
    if (!up) return;
    float lo, hi;
    std::memcpy(&lo, base + floor_at, 4);
    std::memcpy(&hi, base + ceiling_at, 4);
    if (!(lo == -45.0f && hi == -2.0f) && !(lo == -30.0f && hi == -5.0f)) return;  // not near or far (or not written)
    hi += float(up);
    std::memcpy(base + ceiling_at, &hi, 4);
}

// [[hook]] before 0x4793E in 0x47730, the far camera's distance (xmm0 the pitch's ceiling, xmm5 its floor): the
// pitch's share of the way from ceiling to floor, held to 0..1, sets how far back the camera sits. Given the console's
// ceiling again, a pitch look_up let above it keeps the top's distance, and the rest keep theirs
void ConkerFarCameraCeiling(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t up = LookUp();
    if (up && ctx.xmm[5].f[0] == -30.0f && ctx.xmm[0].f[0] == -5.0f + float(up)) ctx.xmm[0].f[0] = -5.0f;
}

// The 256x256 screen grab (0x3EB67B shrinks the frame into it; the MP Sneeker drone lays it over its whole view,
// 0x1D6F80, water and heat refract it, the pause screen shows it): at the frame's size, its blur gone, with
// sharp_drone_view (display::g_sharp_drone), only while a drone screen was in a view in the last two frames. Every view
// grabs the frame through 0x64B60, some (glass, water) up to three times: at the frame's size (the upscaler's output
// under DLSS, from a smaller picture) those cost 8 ms of the GPU's frame (capture 160439, a glass shell under the
// player). XBE_FRAME_GRAB=0: at its own, as on the console, whatever the setting
namespace {
uint32_t g_drone_view = 0;  // d3d::Presents() + 1 as 0x2A3FD0 last grabbed a view with a drone screen in it, 0 never

bool DroneGrabWanted() {
    static const bool grab_off = [] {
        const char* e = diag::Env("XBE_FRAME_GRAB");
        return e && *e == '0';
    }();
    return !grab_off && display::g_sharp_drone && g_drone_view && d3d::Presents() + 1 - g_drone_view <= 2;
}
}  // namespace

// 0x2A7B60: the frame timer, called once a frame by the frame loop before it renders and presents. Above 30 the game
// paces itself: the runtime still paces Swap to the fps cap, and to 30 for the console's interval, so the render
// state the runtime reads each Swap asks for no blank wait. The time this waits is the time the timer then measures,
// as the blank wait was on the console.
X86_EXTERN_FUNC(__imp__sub_002A7B60);
X86_FUNC(sub_002A7B60) {
    warp::Poll(ctx);  // a frame of the level loop: the Debug tab's warps can run
    achievements::Poll(ctx);
    hud_art::Poll();  // the redrawn HUD art's textures, by name
    gpu::g_hud_split.store(display::HudSplit(), std::memory_order_relaxed);
    // XBE_SILHOUETTE: the players painted white and the rest black (gpu::g_silhouette), in any mode
    static const bool silhouette = diag::Env("XBE_SILHOUETTE") != nullptr;
    gpu::g_silhouette.store(silhouette, std::memory_order_relaxed);
    gpu::g_outlines.store(silhouette || (display::g_player_outlines && warp::Multiplayer() && !warp::Frontend()),
                          std::memory_order_relaxed);
    gpu::g_team_colors.store(display::g_team_colors, std::memory_order_relaxed);
    gpu::g_frame_grab.store(DroneGrabWanted() ? kernel::R32(display::kFrameGrab) : 0, std::memory_order_relaxed);
    gpu::g_grab_texture.store(kernel::R32(display::kFrameGrab), std::memory_order_relaxed);
    using clock = std::chrono::steady_clock;
    static bool owned = false;
    static uint32_t shown = 0;
    static clock::time_point next = clock::now();
    // sharing a system link session with another machine or not: the game's rate pinned as it is, or let go
    const uint32_t net = kernel::R32(display::kNetState);
    if (const bool session = net >= 1 && net <= 5 && kernel::G<uint8_t>(display::kMachineCount) > 1;
        session != display::FrameRateLocked()) {
        const uint32_t was = Rate();
        display::g_pinned.store(session ? was : 0, std::memory_order_relaxed);
        LOGR("display: %s a shared system link session, the game at %u FPS%s", display::g_pinned.load() ? "in" : "out of", was,
             display::g_pinned.load() ? " until it ends" : "");
        display::SetFrameRate(display::g_frame_rate);
    }
    // a settings file's old "Highest" (0): the rate it picked, saved, now the window shows on its monitor
    if (display::g_frame_rate == 0 && !display::FrameRateLocked()) {
        display::SetFrameRate(display::HighestFrameRate());
        LOGR("display: the Highest frame rate setting is now %u", display::g_frame_rate);
        app::SaveChanged();
    }
    // DLSS frame generation makes only so many pictures between the game's frames on this GPU (known once NGX has been
    // asked, gpu::g_dlssg_between): a rate past that comes down to the most it makes, the setting shown as it runs
    if (!display::FrameRateLocked() && app::Get().frame_generator == "dlss") {
        const uint32_t between = uint32_t(gpu::g_dlssg_between.load());
        if (between && display::g_frame_rate > (between + 1) * 60) {
            display::SetFrameRate((between + 1) * 60);
            LOGR("display: DLSS frame generation makes up to %u pictures between, the frame rate is now %u", between,
                 display::g_frame_rate);
            app::SaveChanged();
        }
    }
    uint32_t rate = Rate();
    // the monitor changed: a setting past its most comes down to that (or back up)
    if (display::Shown() / rate != app::Get().frame_generation) display::SetFrameRate(display::g_frame_rate);
    if (rate != shown) {
        LOGI("display: %u FPS%s", rate, rate > 30 ? ", ticks from the frame time" : " (the console's)");
        shown = rate;
    }
    if (rate > 30) {
        kernel::W32(display::kPresentInterval, display::kIntervalImmediate);
        owned = true;
        auto period = std::chrono::nanoseconds(1000000000ull / rate);
        auto now = clock::now();
        next += period;
        if (next < now - period) next = now;
        while (clock::now() + std::chrono::milliseconds(2) < next) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        while (clock::now() < next) std::this_thread::yield();
    } else if (owned) {
        kernel::W32(display::kPresentInterval, 0);  // the device's own interval again
        owned = false;
        next = clock::now();
    }
    __imp__sub_002A7B60(ctx, base);
}

// Fast forward (debug features, display.h): while it is on the game's clock runs g_fast_forward_speed times as fast as
// the wall's: the frame timer is handed that many times the frame's microseconds and ticks, so dt and every count,
// fade and cutscene clock from them step alike, as if the frame had taken that long, and the sound plays as fast
// (audio::g_speed). Frames come as often as before; what steps once a frame keeps its pace. Not in a shared system
// link session
bool display::g_fast_forward_enabled;
bool display::FastForwardEnabled() {
    static const bool env = diag::Env("XBE_FAST_FORWARD") != nullptr;
    return diag::kDebugFeatures && (g_fast_forward_enabled || env);
}
std::atomic<uint32_t> display::g_fast_forward_speed{[] {
    const char* e = diag::Env("XBE_FAST_FORWARD");
    return e ? std::clamp(uint32_t(std::strtoul(e, nullptr, 10)), display::kFastForwardMin, display::kFastForwardMax)
             : 4u;
}()};

namespace {
uint32_t FastForward() {
    if constexpr (!diag::kDebugFeatures) return 1;
    const bool on = display::FastForwardEnabled() && app::KeyDown(0x79);  // F10
    const uint32_t k = on && !display::FrameRateLocked()
                           ? std::clamp(display::g_fast_forward_speed.load(std::memory_order_relaxed),
                                        display::kFastForwardMin, display::kFastForwardMax)
                           : 1;
    static uint32_t was = 1;
    if (k != was) LOGI("display: fast forward %s", k > 1 ? "on" : "off");
    was = k;
    audio::g_speed.store(k, std::memory_order_relaxed);  // the sound keeps up
    return k;
}
}  // namespace

// [[hook]] before 0x2A7CBC in the frame timer: ecx holds the frame's ticks, [esp+0x10] the microseconds it took
void ConkerFrameTicks(X86Context& ctx, uint8_t* base) {
    (void)base;
    static double carry = 0;
    uint64_t us = uint64_t(kernel::R32(ctx.esp + 0x10)) | uint64_t(kernel::R32(ctx.esp + 0x14)) << 32;
    if (const uint32_t k = FastForward(); k > 1) {
        us *= k;
        kernel::W32(ctx.esp + 0x10, uint32_t(us));
        kernel::W32(ctx.esp + 0x14, uint32_t(us >> 32));
        if (Rate() <= 30) ctx.ecx = std::min(ctx.ecx * k, 60u);
    }
    if (Rate() <= 30) {
        carry = 0;
        display::g_ticks += ctx.ecx;
        return;
    }
    double t = carry + double(int64_t(us)) * 60e-6;
    // a frame is a tick at least: the console never sees a frame of none, and a short frame after a long one rounded
    // to none (carry -0.5 + 0.9) made the step 0x2D37F4 stores zero, which 0x2DA316 divides by
    int32_t ticks = int32_t(std::min(std::max(t + 0.5, 1.0), 60.0));
    carry = std::clamp(t - ticks, -0.5, 0.5);
    static const bool trace = diag::Env("XBE_TRACE_TICKS") != nullptr;
    if (trace) LOGR("display: frame %llu us, %d ticks (console's %u), carry %.2f", (unsigned long long)us, ticks, ctx.ecx, carry);
    ctx.ecx = uint32_t(ticks);
    display::g_ticks += ctx.ecx;
}

// the widening (the frame's aspect * 3/4) projections were built with, by the aspect they came out with (0x645C0 keeps
// it in the view object's +0x108, horizontal over vertical degrees, which the text setup reads): a cutscene doesn't
// build its camera again, so after the aspect setting changes in one the two differ until it ends
namespace {
struct Widening {
    float aspect, by;
};
std::mutex g_widened_lock;
std::vector<Widening> g_widened;
float Widened(float aspect) {
    std::lock_guard lock(g_widened_lock);
    for (const Widening& w : g_widened)
        if (std::fabs(w.aspect - aspect) <= 1e-4f * std::fabs(aspect)) return w.by;
    return app::FrameAspect() * 0.75f;  // not seen: as the frame is
}
}  // namespace

// [[hook]] before 0x64468 in the camera projection: xmm1 holds the camera's aspect
void ConkerCameraAspect(X86Context& ctx, uint8_t* base) {
    static float shown = 0;
    float frame = app::FrameAspect();
    uint32_t v = kernel::R32(ctx.ecx + ctx.eax + 0x264);
    float vfov;
    std::memcpy(&vfov, &v, 4);
    if (std::isfinite(vfov) && vfov > 0.0f) display::g_camera_fov.store(vfov, std::memory_order_relaxed);
    if (frame != shown) {
        LOGI("display: camera fov %.2f x %.2f degrees, drawn %.2f wide", ctx.xmm[1].f[0], vfov,
             ctx.xmm[1].f[0] * frame * 0.75f);
        shown = frame;
    }
    // XBE_ASPECT_TRACE=1: each camera's aspect as it comes in, once per camera and value
    static const bool trace = diag::Env("XBE_ASPECT_TRACE") != nullptr;
    if (trace) {
        static std::unordered_map<uint32_t, float> seen;
        const uint32_t cam = ctx.ecx + ctx.eax;
        if (auto it = seen.find(cam); it == seen.end() || it->second != ctx.xmm[1].f[0]) {
            seen[cam] = ctx.xmm[1].f[0];
            LOGR("display: camera %08X aspect %.4f fov %.2f, level %u, cutscene %u, caller %08X", cam, ctx.xmm[1].f[0],
                 vfov, kernel::R32(0x7FA1F8), unsigned(base[0x76F0E0]), kernel::R32(ctx.esp));
        }
    }
    ctx.xmm[1].f[0] *= frame * 0.75f;
    // the widening as built, by the aspect it makes (what 0x645C0 keeps: the horizontal over the vertical degrees)
    if (std::isfinite(vfov) && vfov > 0.0f) {
        const float aspect = ctx.xmm[1].f[0] / vfov;
        std::lock_guard lock(g_widened_lock);
        std::erase_if(g_widened, [&](const Widening& w) { return std::fabs(w.aspect - aspect) <= 1e-4f * aspect; });
        g_widened.push_back({aspect, frame * 0.75f});
        if (g_widened.size() > 32) g_widened.erase(g_widened.begin());
    }
}

// [[hook]] before 0x202B6B in 0x202AC0, the camera the frontend's picture frame (pausePubPicFrameFrontend, around a
// game's picture) is drawn with, 3D after the menu's 2D: it puts 4:3 in the view's aspect ([view+0x108], width over
// height here, the projection's x scale its y over it) instead of building it through 0x64468, so the frame came out
// 4:3 in the frame and stretched across a wide display with the 2D. Widened as the scene's camera is, the frame keeps
// its shape and lands around the picture, which the scene's camera draws (capture 003345: x scale 1.299 against
// 1.732, the corridor's 0.489 against 1.612 at 32:9). The pause menu in a level draws its scene (the cloth behind its
// frame, made to fill a 4:3 view) with this camera too: widened, it shows the dark past the cloth's edge, so there it
// stays 4:3 and stretched. XBE_FRAME_ASPECT=0 leaves it 4:3 in the frontend too, for an A/B.
void ConkerFrontendFrameAspect(X86Context& ctx, uint8_t*) {
    static const bool off = [] {
        const char* e = diag::Env("XBE_FRAME_ASPECT");
        return e && e[0] == '0';
    }();
    if (off || !warp::Frontend()) return;
    ctx.xmm[0].f[0] *= app::FrameAspect() * 0.75f;
}

// 0x3D2A40, the text drawing's setup. Set up for the scene's perspective (its branch at 0x3D2B5B: [0x8086C6], a
// current camera), the glyphs' horizontal scale [0x8076B4] comes from the camera's aspect, C / ([[0x84B868]+0x108] * K)
// (0x3D2C43): the one ConkerCameraAspect widened. Most text set up so is drawn flat on the frame after (the end
// credits, from 0x1F3247 and 0x1F2E4A, the HUD's words), where that keeps its shape as the window stretches the frame.
// The throne intro's titles, the text list's (0x1F2BC0, its setup returning to 0x1F2C50) while a cutscene plays, are
// drawn into the scene, which the projection already narrows, so they came out narrowed twice (at 32:9 some 35% of
// their width: the glyphs' x 0.37 of 4:3's, the projection's 0.375): there the widening the camera was built with is
// taken out. A cutscene doesn't build its camera again, so after the aspect setting changes in one the rest is moved
// from the widening its camera was built with to the frame's. XBE_ASPECT_TRACE=1 logs each caller once a level and
// cutscene state (the titles and credits were told so). Not while the credits' drawer has run in the last half second,
// in case they draw text list lines in their cutscene too. The Frontend's menu words, the text list's out of a cutscene,
// stand in its scene as the titles do. Only in ThroneRoom: 0x1F3247 is 0x1F31B0, the one-string drawer speech bubbles
// use too, and the text list's lines in other cutscenes (the $1,000,000, F3 captures 155143/155144) came out some 1.3x
// too wide until a bubble opened and took the widening back out
namespace {
float ViewAspect(uint32_t view) {
    float a;
    std::memcpy(&a, kernel::g_base + view + 0x108, 4);
    return a;
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_003D2A40);
X86_FUNC(sub_003D2A40) {
    constexpr uint32_t kTextList = 0x1F2C50, kCredits = 0x1F3247;  // the end credits' drawer runs only while they roll
    static std::chrono::steady_clock::time_point credits{};
    const uint32_t from = kernel::R32(ctx.esp);
    const uint32_t view = kernel::R32(0x84B868);
    const bool branch = base[0x8086C6] && !kernel::R32(0x8072F0) && view && !(base[view + 8] & 3);  // the aspect's
    __imp__sub_003D2A40(ctx, base);
    static const bool trace = diag::Env("XBE_ASPECT_TRACE") != nullptr;
    if (trace) {
        static std::unordered_map<uint64_t, bool> seen;  // once a caller, branch, level and cutscene state
        const uint64_t key = uint64_t(from) << 17 | uint64_t(branch) << 16 | (kernel::R32(0x7FA1F8) & 0xFF) << 8 |
                             base[0x76F0E0];
        if (seen.emplace(key, true).second)
            LOGR("display: text setup from %06X, aspect branch %d, widened %.3f, level %u, cutscene %u", from,
                 int(branch), double(branch ? Widened(ViewAspect(view)) : 0.0f), kernel::R32(0x7FA1F8),
                 unsigned(base[0x76F0E0]));
    }
    if (!branch) return;
    const auto now = std::chrono::steady_clock::now();
    if (from == kCredits) credits = now;
    constexpr int kFrontend = 29;  // the main menu's words (Multi, ...) stand in its scene, out of a cutscene
    constexpr int kThroneRoom = 24;
    const int level = warp::CurrentLevel();
    const bool titles = from == kTextList && now - credits > std::chrono::milliseconds(500) &&
                        ((base[0x76F0E0] == 1 && level == kThroneRoom) || level == kFrontend);
    const float built = Widened(ViewAspect(view));
    float k;
    std::memcpy(&k, base + 0x8076B4, 4);
    k *= titles ? built : built / (app::FrameAspect() * 0.75f);
    if (std::isfinite(k)) std::memcpy(base + 0x8076B4, &k, 4);
}

// [[hook]] before 0x64471 in the camera projection, its tail jump to 0x645C0: xmm0 holds the vertical field of view
void ConkerCameraFov(X86Context& ctx, uint8_t* base) {
    constexpr uint32_t kCutsceneState = 0x76F0E0, kCutsceneSlots = 4;
    const uint32_t fov = std::clamp(display::g_fov, display::kFovMin, display::kFovMax);
    if (fov == display::kFov || warp::Frontend() || warp::Multiplayer()) return;
    for (uint32_t i = 0; i < kCutsceneSlots; i++)
        if (base[kCutsceneState + i]) return;
    // 0x645C0 keeps xmm1 / xmm0 as the view's aspect: both scale alike, or a taller view would come out squeezed
    const float h = ctx.xmm[0].f[0], w = ctx.xmm[1].f[0];
    if (!std::isfinite(h) || !std::isfinite(w) || h <= 0.0f || w <= 0.0f) return;
    const float k = std::min(float(fov) / float(display::kFov), 170.0f / h);
    ctx.xmm[0].f[0] = h * k;
    ctx.xmm[1].f[0] = w * k;
}

// The HUD's elements, for gpu::g_hud_split, each a scope (d3d::HudScope) whose draws are placed by its gpu::HudMode.
// The game draws its 2D in three ways (traced in a match: captures 153041..153049):
// - Scene graph nodes, 0x37E230 (ecx the node: its own position and scale at +0x20, its children's draw methods at
//   +0x3C, +0x1D of them). The HUD's tree has containers at 0 0 and its widgets under them at their own positions (the
//   radar at -243 147): an element is the outermost node with a position of its own, kept to its edge.
// - The effect layers' objects: 0x0D9950 calls each layer's draw routine for each of its objects at 0x0D9AAF (ebx the
//   layer, esi the object, ebp the routine). The HUD's layers, each one element: 122 the crosshair (five objects,
//   unstretched in place: it is carried onto a target; the sniper's scope over the frame is one of its draws, with
//   black at the sides; the markers over players are each in place on their own), 127 the HUD (0x1C7C60), 130 the clock and the kill messages, 131 a banner, 134 the bars at the
//   right (made again each frame); the rest (112 the drops on the lens, particles, smoke) is 3D or lies over the 3D,
//   and stays as drawn.
//   0x1C7C60 draws several widgets, each through a call of its own (HudCall): the scores 0x1CB330, the weapon panel
//   0x1CC030, the weapon wheel 0x1CA190 (its pieces unstretched each in place, over the weapons' models, which the
//   frame draws in 3D), the weapon icons 0x1CC770 and 0x1CAAA0, the meters by the crosshair 0x1CB0E0 (in place), the
//   button icons 0x1CB1A0 and 0x330AB0 (through a pointer); what it draws outside them (the bar at the top right) is
//   the object's.
// - The text list ([0x849794], entries of 0x102C bytes made by 0x1F27B0 through 0x1F25F0 or 0x1F26E0, drawn by
//   0x1F2BC0: +0 an object it is drawn over, +8 and +0xA its x and y, the string at +0x28, the next at +0x24). An
//   entry goes with the element whose scope made it (the clock's digits and kill messages, the scores'), or, made in one
//   placed in place, is placed in place itself (the wheel's names); one centred on its x (flag 1 at +0xC) is a line of
//   its own, kept to its edge (the clock's spree message, centred on the frame); one over an object (projected from the
//   world) stays as drawn; the rest are their maker's (the call site), kept to its edge, but for the ammo under the
//   crosshair (0x1C8813), which follows it in place.
// Draws in no scope (the names over players, drawn with the characters) stay as drawn. XBE_HUD_TRACE=1 notes each scope
// in the frame capture.
namespace {

bool HudTrace() {
    static const bool on = diag::Env("XBE_HUD_TRACE") != nullptr;
    return on;
}

bool g_pause_scoped = false;  // the match's pause menu's scope is open: none opens inside it

bool HudScopes() {
    return !g_pause_scoped && (gpu::g_hud_split.load(std::memory_order_relaxed) || gpu::g_hud_slots.load(std::memory_order_relaxed) ||
                               gpu::g_hud_column.kind.load(std::memory_order_relaxed) >= 0);
}

float HudF(uint32_t va) {
    const uint32_t v = kernel::R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

constexpr uint32_t kHudLayerCrosshair = 122, kHudLayerHud = 127;
constexpr uint32_t kHudLayers[] = {kHudLayerCrosshair, kHudLayerHud, 130, 131, 134};
// a HUD layer's objects as one element (the crosshair's five), but 127's: some layers make theirs again each frame
constexpr uint32_t kHudLayerId = 0xFF000000u;
// A layer object's kind (+0x17C, set by its maker). 0x1D3CB0 makes one kPlayerMarker a frame in the crosshair's layer
// for each other player (the viewer at +0x180, the player at +0x184), at the player's place on screen: the hexagons
// over enemies (a sniper's infravision shows them through walls). In the crosshair's element they were placed about its
// middle, and moved it: the sniper's scope jumped sideways as markers came and went
constexpr uint32_t kLayerObjectKind = 0x17C;
constexpr uint8_t kKindPlayerMarker = 0x1A;
constexpr uint32_t kHudAmmoText = 0x1C8813;  // its text under the crosshair (0x1F25F0's return address)
constexpr uint8_t kTextCentred = 0x01;  // a text entry's flags (+0xC): centred on its x

// the scopes this file opened, so each end closes its own: game thread
bool g_layer_scoped = false;     // a layer object's scope is open
uint32_t g_hud_object = 0;       // the layer object 0x1C7C60 is drawing, 0 none
uint32_t g_hud_call = 0;         // the call of 0x1C7C60's whose scope is open, 0 none
uint32_t g_node_element = 0;     // the node element open, 0 none
uint32_t g_text_site = 0;        // the call that is adding a text entry (0x1F25F0's or 0x1F26E0's return address)
bool g_text_scope = false;       // the text list's drawing has a scope open for its entry

// how a text entry is placed, as its maker left it: by entry address (an address made again is a new entry)
struct TextMade {
    uint32_t id = 0;
    uint8_t mode = 0;
    uint32_t site = 0;  // the call that made it
};
std::unordered_map<uint32_t, TextMade> g_text_made;

// An entry placed in place about its own box is an element of its own, placed about its box of the frame before. The
// list is made again each frame, so its addresses go to other strings from frame to frame (or to none the frame
// before), and an element by address took another string's box, or in its first frame a box growing draw by draw,
// each glyph and its shadow placed about a different middle: the wheel's names shook. So such an entry is the n-th
// one its maker made, in the list's order (TextPlace), counted again each time the list is drawn (0x1F2BC0).
std::unordered_map<uint32_t, uint32_t> g_text_drawn;  // maker -> its entries in place drawn so far
uint32_t TextPlace(uint32_t site) {
    const uint32_t n = g_text_drawn[site]++;
    return 0xF0000000u | ((site & 0x00FFFFFFu) << 4) | (n & 0xFu);
}

void HudNoteF(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void HudNoteF(const char* fmt, ...) {
    char text[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    d3d::HudNote(text);
}

// The HUD hidden (display::ToggleHud): its draws left out (d3d::HideDraws) while the game makes them, so all it does
// besides drawing (the weapon wheel's state, the text it lists) goes on as ever. Game thread
int g_hide_depth = 0;            // the hidden spans open, nested (the scene graph's text made inside a layer object)
int g_hud_depth = 0;             // the HUD's spans open, hidden or not
bool g_layer_hud = false;        // the layer object being drawn is the HUD's
bool g_layer_hidden = false;     // the layer object being drawn is hidden
bool g_text_hidden = false;      // the text entry being drawn is hidden
// text entries the HUD made, by address, whether hidden then or not: drawn later in the frame (0x1F2BC0), outside the
// span that made them, and some are made once and kept, their words changed in place (a match's clock)
std::unordered_set<uint32_t> g_hud_text;

// a span of the HUD's own drawing, at the screen's depth in stereoscopic 3D (the air meter's head is a model)
int g_flat_depth = 0;
void FlatBegin() {
    if (g_flat_depth++ == 0) d3d::FlatDraws(true);
}
void FlatEnd() {
    if (g_flat_depth > 0 && --g_flat_depth == 0) d3d::FlatDraws(false);
}

void HideBegin() {
    if (g_hide_depth++ == 0) d3d::HideDraws(true);
}
void HideEnd() {
    if (g_hide_depth > 0 && --g_hide_depth == 0) d3d::HideDraws(false);
}
// the HUD's and the menus' draws tagged (d3d::HudSpan), nested
int g_span_depth = 0;
void SpanBegin() {
    if (g_span_depth++ == 0) d3d::HudSpan(true);
}
void SpanEnd() {
    if (g_span_depth > 0 && --g_span_depth == 0) d3d::HudSpan(false);
}

}  // namespace

void display::HideHudBegin() { HideBegin(); }
void display::HideHudEnd() { HideEnd(); }

// 0x2A60B0, the frame's menus drawn over the game (0x201E20 and the text list's first pass): with a match's pause menu
// or its cylinder up (the spawn point choice, the results after it: 0x204770 from 0x204970 or 0x207B70, the cylinder
// and its pages by 0x216DB0), all of
// it (the scoreboard, the cylinder's models, the words) in one scope, 4:3 in the middle of the display
// (gpu::kHudCentred). Its menus' camera is a fixed 4:3 one, so it stretched with the frame
X86_EXTERN_FUNC(__imp__sub_002A60B0);
X86_FUNC(sub_002A60B0) {
    if (!display::MatchPauseCentred()) {
        SpanBegin();
        __imp__sub_002A60B0(ctx, base);
        SpanEnd();
        return;
    }
    constexpr uint32_t kPauseElement = 0xFD000001u;
    d3d::HudScope(kPauseElement, gpu::kHudCentred);
    g_pause_scoped = true;
    SpanBegin();
    __imp__sub_002A60B0(ctx, base);
    SpanEnd();
    g_pause_scoped = false;
    d3d::HudScopeEnd();
}

// 0x2A6EA0, main_init_DrawSplashScreen: the boot logo, the game's first frames (a 640x480 picture in the corner of a
// 1024x512 texture, quad over the whole frame), stretched to the display. In one scope it is drawn at its own size,
// 640x480 host pixels, in the middle of the display (gpu::kHudNative), the frame's clear black around it
X86_EXTERN_FUNC(__imp__sub_002A6EA0);
X86_FUNC(sub_002A6EA0) {
    constexpr uint32_t kSplashElement = 0xFD000003u;
    d3d::HudScope(kSplashElement, gpu::kHudNative);
    __imp__sub_002A6EA0(ctx, base);
    d3d::HudScopeEnd();
}

// 0x37C020, a view's HUD: its scene graph (the widgets, 0x37E230 each node) and the radar's markers. From the frame's
// drawing 0x2A3FD0, once a view, before the effect layers' 2D pass
X86_EXTERN_FUNC(__imp__sub_0037C020);
X86_FUNC(sub_0037C020) {
    const bool hide = display::HudHidden();
    if (hide) HideBegin();
    g_hud_depth++;
    SpanBegin();
    FlatBegin();
    __imp__sub_0037C020(ctx, base);
    FlatEnd();
    SpanEnd();
    g_hud_depth--;
    if (hide) HideEnd();
}

// 0x317780, the HUD's models drawn over the finished picture, the depth cleared, through a camera of their own (from
// 0x2A5DB0 in the frame's drawing): Conker's head over the air left under water
X86_EXTERN_FUNC(__imp__sub_00317780);
X86_FUNC(sub_00317780) {
    FlatBegin();
    __imp__sub_00317780(ctx, base);
    FlatEnd();
}

// 0x347330, a match's tags over the players for a view (from 0x2A5CDA): names or markers, rank emblems, team icons and
// the health bars (0x346C90 from its end, player_tags.cpp), hidden with the HUD
X86_EXTERN_FUNC(__imp__sub_00347330);
X86_FUNC(sub_00347330) {
    const bool hide = display::HudHidden();
    if (hide) HideBegin();
    g_hud_depth++;
    SpanBegin();
    __imp__sub_00347330(ctx, base);
    SpanEnd();
    g_hud_depth--;
    if (hide) HideEnd();
}

X86_EXTERN_FUNC(__imp__sub_0037E230);
X86_FUNC(sub_0037E230) {
    const uint32_t node = ctx.ecx;
    bool scoped = false;
    if (HudScopes()) {
        if (HudTrace())
            HudNoteF("hud node %08X class %08X flags %02X %02X kids %u local %.1f %.1f %.1f | %.3f %.3f %.3f %.3f from %06X",
                     node, kernel::R32(node), base[node + 0x14], base[node + 0x1C], base[node + 0x1D], HudF(node + 0x20),
                     HudF(node + 0x24), HudF(node + 0x28), HudF(node + 0x2C), HudF(node + 0x30), HudF(node + 0x34),
                     HudF(node + 0x38), kernel::R32(ctx.esp));
        // the outermost node with a position of its own: a widget
        if (!g_node_element && (HudF(node + 0x20) != 0.0f || HudF(node + 0x24) != 0.0f)) {
            d3d::HudScope(node, gpu::kHudEdge);
            g_node_element = node;
            scoped = true;
        }
    }
    __imp__sub_0037E230(ctx, base);
    if (scoped) {
        d3d::HudScopeEnd();
        g_node_element = 0;
    }
}

// [[hook]] before 0x0D9AAF, an effect layer's object drawn: ebx the layer, esi the object, ebp its draw routine
void ConkerHudLayerObject(X86Context& ctx, uint8_t* base) {
    const bool hud = std::find(std::begin(kHudLayers), std::end(kHudLayers), ctx.ebx) != std::end(kHudLayers);
    if (hud) {
        g_hud_depth++;
        g_layer_hud = true;
        FlatBegin();
        if (display::HudHidden()) {
            HideBegin();
            g_layer_hidden = true;
        }
    }
    if (!HudScopes()) return;
    g_layer_scoped = true;
    if (HudTrace())
        HudNoteF("hud layer %u object %08X kind %02X draw %06X", ctx.ebx, ctx.esi, base[ctx.esi + kLayerObjectKind],
                 ctx.ebp);
    if (!hud) {
        d3d::HudScope(ctx.esi, gpu::kHudStretched);
    } else if (ctx.ebx == kHudLayerCrosshair && base[ctx.esi + kLayerObjectKind] == kKindPlayerMarker) {
        d3d::HudScope(ctx.esi, gpu::kHudInPlaceEach);  // over its player, wherever the crosshair is
    } else if (ctx.ebx == kHudLayerCrosshair) {
        d3d::HudScope(kHudLayerId | ctx.ebx, gpu::kHudInPlaceBars);  // the sniper's scope covers the frame
    } else if (ctx.ebx == kHudLayerHud) {
        d3d::HudScope(ctx.esi, gpu::kHudEdge);
        g_hud_object = ctx.esi;
    } else {
        d3d::HudScope(kHudLayerId | ctx.ebx, gpu::kHudEdge);  // its objects are made again each frame (the bars)
    }
}

// [[hook]] before 0x0D9AB1, after it
void ConkerHudLayerObjectEnd(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    if (std::exchange(g_layer_hidden, false)) HideEnd();
    if (std::exchange(g_layer_hud, false)) {
        if (g_hud_depth > 0) g_hud_depth--;
        FlatEnd();
    }
    if (!std::exchange(g_layer_scoped, false)) return;
    d3d::HudScopeEnd();
    g_hud_object = 0;
}

// 0x1C7C60's widgets: a call of its, made while it draws, is a scope by its return address
namespace {
// an element's id, for one drawn by several calls (0 for each call its own, by its return address)
constexpr uint32_t kHudScores = 0xFE000001u, kHudWeapon = 0xFE000002u, kHudPrompt = 0xFE000003u,
                   kHudMeters = 0xFE000004u;

template <void (*Imp)(X86Context&, uint8_t*), uint8_t Mode, uint32_t Element>
void HudCall(X86Context& ctx, uint8_t* base) {
    const uint32_t site = kernel::R32(ctx.esp);
    const bool open = g_hud_object && !g_hud_call && HudScopes();
    if (open) {
        if (HudTrace()) HudNoteF("hud call %06X", site);
        // the weapon panel's pictures go into the touch controller's buttons while it shows them (gpu::kHudSlot)
        const bool slots = Element == kHudWeapon && gpu::g_hud_slots.load(std::memory_order_relaxed);
        // and the weapon wheel's (0x1CA190, the only one in a scope of its own: the touch controller's column of items has it up)
        // go into the column's buttons (gpu::kHudColumn)
        const bool column = Mode == gpu::kHudInPlaceEach && Element == 0 && gpu::g_hud_column.kind.load(std::memory_order_relaxed) >= 0;
        d3d::HudScope(Element ? Element : site, slots ? uint8_t(gpu::kHudSlot) : column ? uint8_t(gpu::kHudColumn) : Mode);
        g_hud_call = site;
    }
    Imp(ctx, base);
    if (open) {
        d3d::HudScopeEnd();
        g_hud_call = 0;
    }
}
}  // namespace

// A match's weapon panel (bottom right: 0x1CC030's neighbours, captured 2026-12-16): the pictures of the ability (Q, X), the weapon
// mode (Z, LT) and the weapon cycle (Tab, Y), each a shadow and a picture 64x64 as the scene's nodes draw them (the boxes below,
// on the 640x480 frame); the rest of the corner (panels, key glyphs, the bracket) is left out when they are carried into
// the touch controller's buttons (gpu::g_hud_slots)
[[maybe_unused]] const bool g_weapon_slots = [] {
    const float src[gpu::kHudSlots][4] = {{432, 394, 476, 438}, {505, 410, 538.5f, 443.5f}, {526, 369, 588, 430}};
    std::memcpy(gpu::g_hud_slot_src, src, sizeof(src));
    const float hide[4] = {330, 330, 640, 480};
    std::memcpy(gpu::g_hud_slot_hide, hide, sizeof(hide));
    // the steed's weapon picture, a shadow and a picture 64x64 by the crosshair (captured 2026-12-17: 384 216 424 256)
    const float steed[4] = {384, 216, 424, 256};
    std::memcpy(gpu::g_hud_slot_steed_src, steed, sizeof(steed));
    return true;
}();

// the weapon panel's pieces are one element: its button icon (406..414) alone lies in the middle third
#define CONKER_HUD_CALL(addr, mode, element)                                    \
    X86_EXTERN_FUNC(__imp__sub_##addr);                                         \
    X86_FUNC(sub_##addr) { HudCall<__imp__sub_##addr, gpu::mode, element>(ctx, base); }
CONKER_HUD_CALL(001CB330, kHudEdge, kHudScores)  // the scores
CONKER_HUD_CALL(001CC030, kHudEdge, kHudWeapon)  // the weapon panel
CONKER_HUD_CALL(001CA190, kHudInPlaceEach, 0)    // the weapon wheel
CONKER_HUD_CALL(001CC770, kHudEdge, kHudWeapon)  // a weapon icon, the bar at the top right
CONKER_HUD_CALL(001CAAA0, kHudEdge, kHudWeapon)  // a weapon picture
CONKER_HUD_CALL(001CB1A0, kHudEdge, kHudWeapon)  // the panel's button icon
CONKER_HUD_CALL(00330AB0, kHudEdge, kHudWeapon)  // another, through a pointer
// a meter by the crosshair (the Thermophile's two fuel bars either side of it, 0x1C8BF1 and 0x1C8C25), drawn through
// 0x1CAAA0: one element in place, about the pair's box, so they keep to the crosshair. Called from 0x1CC770 (the bar
// at the top right) it stays that call's
CONKER_HUD_CALL(001CB0E0, kHudInPlace, kHudMeters)
#undef CONKER_HUD_CALL

// a prompt of A ("exit" on a vehicle): its icon (0x1CAAA0) and label one element, centred (menus::ActionPrompt)
X86_EXTERN_FUNC(__imp__sub_001C9DF0);
X86_FUNC(sub_001C9DF0) { menus::ActionPrompt(ctx, base, HudCall<__imp__sub_001C9DF0, gpu::kHudEdge, kHudPrompt>); }

// 0x37A9F0, the radar's markers (up to two objects of kind '4', each a 0x1CAAA0 quad about the radar's middle): drawn by
// 0x37C020 after the HUD's scene graph, so in no scope of the radar's node, and they stayed stretched off the radar,
// kept to the left edge (capture 110448 draw 0265). Their own element, kept to the left edge as the radar is: by its
// box a marker right of the radar's middle (x 200 of 640) is nearer the frame's middle
X86_EXTERN_FUNC(__imp__sub_0037A9F0);
X86_FUNC(sub_0037A9F0) {
    if (!HudScopes() || g_hud_object) return __imp__sub_0037A9F0(ctx, base);
    constexpr uint32_t kHudRadarMarkers = 0xFE000005u;
    d3d::HudScope(kHudRadarMarkers, gpu::kHudLeftEdge);
    __imp__sub_0037A9F0(ctx, base);
    d3d::HudScopeEnd();
}

// 0x1F2BC0, the text list drawn: its entries in place are counted from the start (TextPlace)
X86_EXTERN_FUNC(__imp__sub_001F2BC0);
X86_FUNC(sub_001F2BC0) {
    g_text_drawn.clear();
    __imp__sub_001F2BC0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_001F25F0);
X86_FUNC(sub_001F25F0) {
    const uint32_t was = std::exchange(g_text_site, kernel::R32(ctx.esp));
    const display::TeamText team = display::TeamTextBegin(g_text_site);
    __imp__sub_001F25F0(ctx, base);
    display::TeamTextEnd(team);
    g_text_site = was;
}

X86_EXTERN_FUNC(__imp__sub_001F26E0);
X86_FUNC(sub_001F26E0) {
    const uint32_t was = std::exchange(g_text_site, kernel::R32(ctx.esp));
    __imp__sub_001F26E0(ctx, base);
    g_text_site = was;
}

// [[hook]] before 0x1F2835 in 0x1F27B0, a text entry made and linked: edx the entry
void ConkerHudTextMade(X86Context& ctx, uint8_t* base) {
    (void)base;
    menus::HudTextMade(ctx.edx);
    // HUD text a game's logic lists itself, outside the HUD's drawing (0x1F25F0's return address): a match's countdown
    // in the middle at the top, "0:26" (0x3674B0, a mode's routine, "m:ss" centred; capture 103048)
    constexpr uint32_t kHudTextSites[] = {0x368785};
    const bool hud_site = std::find(std::begin(kHudTextSites), std::end(kHudTextSites), g_text_site) !=
                          std::end(kHudTextSites);
    if (g_hud_depth > 0 || hud_site) {
        // the list's entries come from a pool, so this stays small; the cap only guards against a leak
        if (g_hud_text.size() > 65536) g_hud_text.clear();
        g_hud_text.insert(ctx.edx);
    } else if (!g_hud_text.empty()) {
        g_hud_text.erase(ctx.edx);  // the address made again by something else
    }
    if (!HudScopes()) return;
    const uint32_t e = ctx.edx;
    const auto [scope, mode] = d3d::HudScopeNow();
    TextMade made;
    if (g_text_site == kHudAmmoText || mode == gpu::kHudInPlace || mode == gpu::kHudInPlaceEach ||
        mode == gpu::kHudInPlaceBars) {
        made = {e, gpu::kHudInPlace, g_text_site};  // about its own box (TextPlace)
    } else if (mode == gpu::kHudEdge && !(g_hud_object && scope == g_hud_object)) {
        made = {scope, gpu::kHudEdge};  // with the widget that made it
    } else if (mode == gpu::kHudStretched) {
        made = {scope, gpu::kHudStretched};
    } else {
        made = {g_text_site ? g_text_site : e, gpu::kHudEdge};  // its maker's
    }
    g_text_made[e] = made;
    if (g_text_made.size() > 4096) g_text_made.clear();  // entries come and go; a stale one is only placed by its maker
    if (HudTrace()) HudNoteF("hud text made %08X by %06X in %08X: %08X mode %u", e, g_text_site, scope, made.id, made.mode);
}

// [[hook]] before 0x1F2F7B in 0x1F2BC0, a text entry about to be drawn: esi the entry
void ConkerHudTextEntry(X86Context& ctx, uint8_t* base) {
    menus::HudTextDrawing(ctx.esi);
    if (display::HudHidden() && g_hud_text.count(ctx.esi)) {
        HideBegin();
        g_text_hidden = true;
    }
    if (!HudScopes()) return;
    const uint32_t e = ctx.esi;
    TextMade made{e, gpu::kHudEdge};
    if (auto it = g_text_made.find(e); it != g_text_made.end()) made = it->second;
    if (kernel::R32(e)) {
        made = {e, gpu::kHudStretched};  // over an object in the world
    } else if ((base[e + 0xC] & kTextCentred) && made.mode == gpu::kHudEdge) {
        made = {e, gpu::kHudEdge};  // centred on its x, a line of its own (the clock's spree message, at 320)
    } else if (made.mode == gpu::kHudInPlace && made.id == e) {
        made.id = TextPlace(made.site);  // the same element from frame to frame
    }
    if (HudTrace()) {
        char str[40] = {};
        for (uint32_t i = 0; i + 1 < sizeof(str); i++) {
            const uint16_t c = kernel::R16(e + 0x28 + i * 2);
            if (!c) break;
            str[i] = c < 0x80 && c >= 0x20 ? char(c) : '?';
        }
        HudNoteF("hud text entry %08X over %08X at %d %d flags %02X \"%s\": %08X mode %u", e, kernel::R32(e),
                 int16_t(kernel::R16(e + 8)), int16_t(kernel::R16(e + 0xA)), base[e + 0xC], str, made.id, made.mode);
    }
    d3d::HudScope(made.id, made.mode);
    g_text_scope = true;
}

// [[hook]] before 0x1F2FC3 in 0x1F2BC0, an entry done (drawn or skipped)
void ConkerHudTextEntryEnd(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    menus::HudTextDrawn();
    if (std::exchange(g_text_hidden, false)) HideEnd();
    if (std::exchange(g_text_scope, false)) d3d::HudScopeEnd();
}

// 0x231050 (the popup at esi): draws one of the menus' popups at its slot's place in the table at 0x6BD708 ([esi+0x34],
// 16 bytes each: x, y, then the width and height in hundredths), a model of the menus' UI with its words drawn at its
// nodes. The UI's camera looks along z at x 0 (0x21F9C0) and a popup's frame is even about its origin, so x is how far
// its middle is from the screen's. A match's quit prompt is slot 10 (227, 3054, 84 by 66.6), about 28 of 640 pixels
// right of the middle; it and the two of the same box (21, 22, at 227 lower down) are drawn at x 0 in a match. The rest
// keep their places (the four players' corners).
// The frontend draws the same boxes (the MP profile's "Delete this profile?", capture 183320: its box 85..610 of 640,
// about 28 pixels right of the middle) and the on-screen keyboard's (menus.cpp, its keys moved to the middle too):
// those slots, and any popup while the keyboard is up, are drawn at x 0 there as well. So are the frontend's popups at
// x 318 (13, 15, 16; about 39 pixels right of the middle): the mission brief with its video (13 or 16, capture 193601,
// its box's model at x 318, scale 0.69). The UI's camera is a fixed 4:3
// one, so those boxes (not the keyboard's: its keys' words are drawn outside 0x231050) are also drawn 4:3 in the
// middle of the display (gpu::kHudCentred, hud_split on), all of their draws in one scope, and the bar over their
// buttons is centred on the box (sub_00224520). XBE_HUD_TRACE=1 logs each frontend popup's slot and x once.
// The buttons and bar of a popup (0x224630, the popups' draw: 0x224170, 0x224520) are laid out the same way in the
// frontend and in a match's centred boxes (the match's "Quit?", capture 215731: its bar ran 135..560 of 640 past the
// box's right side, Yes at the left and No in the middle); not in the other match popups (the four players' corners)
namespace {
bool g_popup_bar = false;  // a frontend popup or a match's centred one is drawn: its buttons and bar laid out
}  // namespace

namespace {
float ReadF32(const uint8_t* base, uint32_t va) {
    float f;
    std::memcpy(&f, base + va, 4);
    return f;
}
void WriteF32(uint8_t* base, uint32_t va, float f) { std::memcpy(base + va, &f, 4); }
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00231050);
X86_FUNC(sub_00231050) {
    constexpr uint32_t kPlaces = 0x6BD708, kPlaceSize = 16;
    const uint32_t slot = kernel::R32(ctx.esi + 0x34);
    const bool frontend = warp::Frontend();
    // in the frontend also the x-318 popups (13, 15, 16): the mission brief's (13 or 16, 69 by 69, capture 193601)
    const bool boxes = slot == 10 || slot == 21 || slot == 22 || (frontend && (slot == 13 || slot == 15 || slot == 16));
    if (frontend && HudTrace()) {
        static std::unordered_map<uint32_t, bool> seen;
        if (seen.emplace(slot << 1 | uint32_t(menus::Typing()), true).second) {
            float px;
            std::memcpy(&px, base + kPlaces + slot * kPlaceSize, 4);
            LOGR("hud: frontend popup slot %u x %.1f, keyboard %d", slot, px, int(menus::Typing()));
        }
    }
    // only on a display wider than 4:3, where the UI's 4:3 picture is stretched: at 4:3 every popup keeps the console's place
    const bool centre = slot < 23 && app::Widescreen() &&
                        (frontend ? boxes || menus::Typing() : boxes && warp::Multiplayer());
    if (!centre) return __imp__sub_00231050(ctx, base);
    const uint32_t at = kPlaces + slot * kPlaceSize;
    float x;
    std::memcpy(&x, base + at, 4);
    const float middle = 0.0f;
    std::memcpy(base + at, &middle, 4);
    static const bool split_off = [] {
        const char* e = diag::Env("XBE_HUD_SPLIT");
        return e && *e == '0';
    }();
    const bool scope = frontend && boxes && !menus::Typing() && !g_pause_scoped && display::g_hud_split && !split_off;
    if (scope) {
        constexpr uint32_t kPopupElement = 0xFD000002u;
        d3d::HudScope(kPopupElement, gpu::kHudCentred);
        g_pause_scoped = true;
    }
    // The mission brief's video and subtitle area are fixed places (0x252CB0, from 0x230700), laid out for the box at
    // x 318: moved by the box's move while it is drawn at x 0. The box's model is 3150.06 from the UI's camera, the
    // video 7190.06 (both by the projection's 1.44074 across 320 pixels a side)
    constexpr uint32_t kVideoX[] = {0x75E4C0, 0x75E4C8}, kSubtitleX[] = {0x75E83C, 0x75E844};
    constexpr float kBoxZ = 3150.06f, kVideoZ = 7190.06f, kProjection = 1.44074f;
    const bool brief = boxes && frontend && (slot == 13 || slot == 15 || slot == 16);
    const float video_dx = x * kVideoZ / kBoxZ, subtitle_dx = x * kProjection * 320.0f / kBoxZ;
    auto move = [&](float sign) {
        for (const uint32_t a : kVideoX) WriteF32(base, a, ReadF32(base, a) - sign * video_dx);
        for (const uint32_t a : kSubtitleX) WriteF32(base, a, ReadF32(base, a) - sign * subtitle_dx);
    };
    if (brief) move(1);
    g_popup_bar = true;
    __imp__sub_00231050(ctx, base);
    g_popup_bar = false;
    if (brief) move(-1);
    if (scope) {
        g_pause_scoped = false;
        d3d::HudScopeEnd();
    }
    std::memcpy(base + at, &x, 4);
}

// 0x251420 (from 0x251CE0): the mission brief's subtitle, its line of text (the UTF-16 string at [esp+0x1C]) drawn
// by 0x3D3E60 from x [esp+8] (0x807650), wrapping at 540 or 600 times [esp+0x10] past it, over a rectangle 0x3585F0
// draws from x - 10 [esp+0x10], 640 [esp+0x10] wide (all in 640 by 480 pixels). The game starts each line at the
// rectangle's left, 40 of its 640 parts in; here each line is centred in it: the glyphs (0x3D3981, their quad at
// 0x807230) are moved by the line's width as the frame before measured it (the shadow's pass and the text's together). On the
// first frame of a new text its glyphs are kept off the screen while they are measured
// The full-screen brief's ([esp+0x24] 0, from 0x251E70: its area -10..640) rectangle ran 20..670, 30 pixels past the
// screen's right side (the rectangle starts 30 of the 640 parts into the area and is the area's width; the dialog's
// lands on its box's middle): there it is drawn across the area clipped to the screen, 0..640, the lines centred in it
namespace {
struct BriefLine {
    float top = 0, x0 = 1e9f, x1 = -1e9f;
};
struct BriefText {
    uint32_t str = 0;
    std::u16string text;
    std::vector<BriefLine> lines;
};
bool g_brief_drawing = false;
float g_brief_middle = 0;
BriefText g_brief_last, g_brief_now;  // as the frame before measured it, and this frame's
bool g_brief_known = false;           // the text is the one measured
int g_brief_run = -1;                 // the line the run of glyphs being drawn is in, -1 before the first
float g_brief_run_x = 0;              // the run's last glyph's left
bool g_brief_rect = false;            // the full-screen brief's rectangle is next drawn, over g_brief_rect_x0..x1
float g_brief_rect_x0 = 0, g_brief_rect_x1 = 0;
}  // namespace

// 0x3585F0 (x, y, w, h, ...): a filled rectangle; the full-screen brief's subtitle one placed over its area on the screen
X86_EXTERN_FUNC(__imp__sub_003585F0);
X86_FUNC(sub_003585F0) {
    if (g_brief_rect) {
        g_brief_rect = false;
        kernel::W32(ctx.esp + 4, std::bit_cast<uint32_t>(g_brief_rect_x0));
        kernel::W32(ctx.esp + 0xC, std::bit_cast<uint32_t>(g_brief_rect_x1 - g_brief_rect_x0));
    }
    __imp__sub_003585F0(ctx, base);
}

void display::BriefSubtitleGlyph() {
    if (!g_brief_drawing) return;
    constexpr uint32_t kQuad = 0x807230, kStride = 28;
    // a run of glyphs restarts where x goes back to the left (a wrapped line, or the text pass after the shadow's), and
    // goes to the line within kSameLine of its first glyph's top: the shadow, drawn a pixel off, shares the text's line,
    // and punctuation (a full stop's top 7 pixels under the letters') stays in its run's
    constexpr float kBack = 20.0f, kSameLine = 8.0f;
    float x0 = 1e9f, x1 = -1e9f, top = 1e9f;
    for (uint32_t i = 0; i < 4; i++) {
        const float x = std::bit_cast<float>(kernel::R32(kQuad + i * kStride));
        x0 = std::min(x0, x), x1 = std::max(x1, x);
        top = std::min(top, std::bit_cast<float>(kernel::R32(kQuad + i * kStride + 4)));
    }
    auto& lines = g_brief_now.lines;
    if (g_brief_run < 0 || x0 < g_brief_run_x - kBack) {
        g_brief_run = -1;
        for (size_t i = 0; i < lines.size(); i++)
            if (std::fabs(top - lines[i].top) < kSameLine) g_brief_run = int(i);
        if (g_brief_run < 0) {
            g_brief_run = int(lines.size());
            lines.push_back({top});
        }
    }
    g_brief_run_x = x0;
    BriefLine& line = lines[size_t(g_brief_run)];
    line.x0 = std::min(line.x0, x0), line.x1 = std::max(line.x1, x1);
    float dx = 1e5f;  // off the screen until measured
    if (g_brief_known && size_t(g_brief_run) < g_brief_last.lines.size()) {
        const BriefLine& was = g_brief_last.lines[size_t(g_brief_run)];
        if (was.x1 > was.x0) dx = g_brief_middle - (was.x0 + was.x1) * 0.5f;
    }
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t at = kQuad + i * kStride;
        kernel::W32(at, std::bit_cast<uint32_t>(std::bit_cast<float>(kernel::R32(at)) + dx));
    }
}

X86_EXTERN_FUNC(__imp__sub_00251420);
X86_FUNC(sub_00251420) {
    const float x = std::bit_cast<float>(kernel::R32(ctx.esp + 8));
    const float part = std::bit_cast<float>(kernel::R32(ctx.esp + 0x10));
    const uint32_t str = kernel::R32(ctx.esp + 0x1C);
    g_brief_now = {};
    g_brief_now.str = str;
    for (uint32_t i = 0; str && i < 512; i++) {
        const uint16_t c = kernel::R16(str + i * 2);
        if (!c) break;
        g_brief_now.text.push_back(char16_t(c));
    }
    g_brief_known = str == g_brief_last.str && g_brief_now.text == g_brief_last.text;
    g_brief_middle = x - 10.0f * part + 320.0f * part;
    const bool full = (kernel::R32(ctx.esp + 0x24) & 0xFF) == 0;
    if (full) {
        // the area: the text starts 40 of its 640 parts in
        g_brief_rect_x0 = std::max(x - 40.0f * part, 0.0f);
        g_brief_rect_x1 = std::min(x + 600.0f * part, 640.0f);
        g_brief_rect = g_brief_rect_x1 > g_brief_rect_x0;
        if (g_brief_rect) g_brief_middle = (g_brief_rect_x0 + g_brief_rect_x1) * 0.5f;
    }
    g_brief_run = -1;
    g_brief_drawing = true;
    __imp__sub_00251420(ctx, base);
    g_brief_drawing = false;
    g_brief_rect = false;
    // the lines as the game placed them (measured before each glyph's move)
    g_brief_last = std::move(g_brief_now);
}

// 0x290BF0: the mission brief's B, each frame it is up: closes it, releasing the video (0x253B60 by way of 0x28C8F0).
// Opening it (0x290A80) sets a window of the frontend's clock ([0x7F9F4C], 0 while 0x7FA23C), from [0x86EEE8] to
// [0x86EEE4] 4 seconds on, in which it can't be opened again, and B was ignored in it too: the brief couldn't be closed
// for its first 4 seconds, and a close set it anew, so it couldn't be opened again for 4 seconds either. The window is
// kept empty: B closes it at once, and it opens again as soon as it is asked
X86_EXTERN_FUNC(__imp__sub_00290BF0);
X86_FUNC(sub_00290BF0) {
    constexpr uint32_t kWindowEnd = 0x86EEE4;
    constexpr float kEmpty = -1e30f;  // the clock is never before it
    kernel::W32(kWindowEnd, std::bit_cast<uint32_t>(kEmpty));
    __imp__sub_00290BF0(ctx, base);
    kernel::W32(kWindowEnd, std::bit_cast<uint32_t>(kEmpty));
}

// 0x224170 (entries, x, y, w, h): a popup's buttons, each an icon (0x2237B0) and a label (0x223370) for the up to four
// strings at entries + 0x10 (8 bytes apart). The game lays them out from x across 0.85 w by their characters, so Yes
// sat at the left and No in the middle (capture 185345), and the label's letters stood 4 pixels above the key's middle
// (rows 337..349 against 337..357). In a popup laid out (g_popup_bar) the groups (icon and label) are spaced around
// across the words' width, x to x + w, as CSS flex's space-around (each with the same space either side), and the labels are
// moved down to the keys' middle. A group's extent, measured in that capture (units of x, h 3508, w 7100): its icon
// shows from its x + 0.05 h (the game's icon x is the group's x - 0.2104 h), its label from the group's x + 0.08 w,
// about 8.5 of the label texture's 256 columns a character, the texture 0.85 w wide at a glyph scale of 0.85 (less
// when the game shrinks the labels). Not with the entries' alternate layout (+0x40) nor 0x42C91F's mode 2
namespace {
constexpr float kIconX = 0.21037867f;  // the game's icon x behind its group's x, in h
constexpr float kIconShows = 0.05f;    // the icon's left, past the group's x, in h
constexpr float kLabelX = 0.08f;       // the label's x past the group's, in w
constexpr float kLabelDown = 0.018f;   // the label moved down, in h (4 of 480 pixels at h 3508)
constexpr float kLabelGap = 0.025f;    // more space between the icon and its label, in h (about 4 pixels)
struct ButtonPlan {
    bool on = false;
    int count = 0, next = 0;  // the groups, the next one's icon to draw
    float group[4] = {};      // each group's x
    float shift = 0;          // the last icon's move, for its label
    float down = 0;
    float gap = 0;            // the label's extra move right
};
ButtonPlan g_buttons;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00224170);
X86_FUNC(sub_00224170) {
    struct Clickable {
        Clickable() { menus::PopupButtons(true, g_pause_scoped); }
        ~Clickable() { menus::PopupButtons(false); }
    } clickable;
    const uint32_t entries = kernel::R32(ctx.esp + 4);
    if (!g_popup_bar || base[entries + 0x40]) return __imp__sub_00224170(ctx, base);
    constexpr uint32_t kMode = 0x42C91F, kNudgeX = 0x8756CC;
    const uint32_t eax = ctx.eax;
    kernel::CallGuest(ctx, kMode, {});
    const bool mode2 = ctx.eax == 2;
    ctx.eax = eax;
    if (mode2) return __imp__sub_00224170(ctx, base);
    const float x = std::bit_cast<float>(kernel::R32(ctx.esp + 8)) + std::bit_cast<float>(kernel::R32(kNudgeX));
    const float w = std::bit_cast<float>(kernel::R32(ctx.esp + 0x10));
    const float h = std::bit_cast<float>(kernel::R32(ctx.esp + 0x14));
    // the labels' characters, as the game counts them
    uint32_t chars[4] = {};
    int count = 0, total = 0;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t str = kernel::R32(entries + 0x10 + i * 8);
        if (!str || !kernel::R16(str)) continue;
        uint32_t n = 0;
        while (n < 256 && kernel::R16(str + n * 2)) n++;
        chars[count++] = n;
        total += int(n);
    }
    if (!count) return __imp__sub_00224170(ctx, base);
    const float span = 0.85f * w;
    const float per = total ? ((span - float(count) * 50.0f) - (w * kLabelX + 100.0f)) / float(total) : 1.0f;
    const float glyph = per < 180.0f ? per * 0.0047222222f : 0.85f;  // the labels' scale, as the game takes it
    constexpr float kColumnsPerChar = 8.5f, kGameGlyph = 0.85f;
    float width[4] = {}, sum = 0;
    for (int i = 0; i < count; i++) {
        const float label = float(chars[i]) * kColumnsPerChar * (glyph / kGameGlyph) * span / 256.0f;
        width[i] = w * kLabelX + h * kLabelGap + label - h * kIconShows;  // the icon's left to the label's right
        sum += width[i];
    }
    const float space = std::max(0.0f, w - sum) / float(count);  // each group's share, half either side
    float at = x;
    for (int i = 0; i < count; i++) {
        g_buttons.group[i] = at + space * 0.5f - h * kIconShows;
        at += space + width[i];
    }
    g_buttons.count = count;
    g_buttons.next = 0;
    g_buttons.down = kLabelDown * h;
    g_buttons.gap = kLabelGap * h;
    g_buttons.on = true;
    __imp__sub_00224170(ctx, base);
    g_buttons.on = false;
}

// 0x2237B0 (x, y, ...): a button's icon; in a planned layout its group moved to its place
X86_EXTERN_FUNC(__imp__sub_002237B0);
X86_FUNC(sub_002237B0) {
    if (!g_buttons.on || g_buttons.next >= g_buttons.count) return __imp__sub_002237B0(ctx, base);
    const uint32_t raw = kernel::R32(ctx.esp + 4);
    const float h = g_buttons.down / kLabelDown;
    const float game = std::bit_cast<float>(raw) + kIconX * h;  // the group's x as the game placed it
    g_buttons.shift = g_buttons.group[g_buttons.next++] - game;
    kernel::W32(ctx.esp + 4, std::bit_cast<uint32_t>(std::bit_cast<float>(raw) + g_buttons.shift));
    __imp__sub_002237B0(ctx, base);
    kernel::W32(ctx.esp + 4, raw);
}

// 0x223370 (x, y, string, ...): a button's label, after its icon: moved with it, a little further from it
// (kLabelGap), and down to the key's middle
X86_EXTERN_FUNC(__imp__sub_00223370);
X86_FUNC(sub_00223370) {
    if (!g_buttons.on || !g_buttons.next) return __imp__sub_00223370(ctx, base);
    const uint32_t rx = kernel::R32(ctx.esp + 4), ry = kernel::R32(ctx.esp + 8);
    kernel::W32(ctx.esp + 4, std::bit_cast<uint32_t>(std::bit_cast<float>(rx) + g_buttons.shift + g_buttons.gap));
    kernel::W32(ctx.esp + 8, std::bit_cast<uint32_t>(std::bit_cast<float>(ry) - g_buttons.down));
    __imp__sub_00223370(ctx, base);
    kernel::W32(ctx.esp + 4, rx);
    kernel::W32(ctx.esp + 8, ry);
}

// 0x224520 (x, y, w, h, colour): the bar over a popup's buttons (from 0x224170, x the left of the popup's words, w their
// width). 0x223020 draws its glyph into a 256 wide texture, where the line takes columns 42 to 247 (capture 185345
// 0595_810FC180), and lays that over the frame from x - 1550 (850 when 0x42C91F gives 2) at 1.5 w wide: the line ran
// from the words' left to 0.2 w past their right, over the box's right side (draw 0595). In a popup laid out
// (g_popup_bar) it is made as wide as the words and laid over them
X86_EXTERN_FUNC(__imp__sub_00224520);
X86_FUNC(sub_00224520) {
    if (!g_popup_bar) return __imp__sub_00224520(ctx, base);
    constexpr uint32_t kMode = 0x42C91F;
    constexpr float kLineOn = 42.0f / 256, kLineOff = 248.0f / 256, kWide = 1.5f;
    const uint32_t eax = ctx.eax;
    kernel::CallGuest(ctx, kMode, {});
    const float lead = ctx.eax == 2 ? 850.0f : 1550.0f;
    ctx.eax = eax;
    const uint32_t x_raw = kernel::R32(ctx.esp + 4), w_raw = kernel::R32(ctx.esp + 0xC);
    const float x = std::bit_cast<float>(x_raw), w = std::bit_cast<float>(w_raw);
    const float bar = w / (kWide * (kLineOff - kLineOn));  // the w that makes the line w long
    kernel::W32(ctx.esp + 4, std::bit_cast<uint32_t>(x + lead - kLineOn * kWide * bar));
    kernel::W32(ctx.esp + 0xC, std::bit_cast<uint32_t>(bar));
    __imp__sub_00224520(ctx, base);
    kernel::W32(ctx.esp + 4, x_raw);
    kernel::W32(ctx.esp + 0xC, w_raw);
}

// The MP Sneeker drone's view: 0x2A3FD0 shrinks each view with a drone screen up (objects 0x7B/0x7A found) into the
// 256x256 grab (0x64B60, before the drone's overlay 0x1D6F80 lays it over the view), and before that, for all views,
// 0x1D9790 hazes the frame on top: the frame shrunk into a 128x128 target and added back over it at alpha 50/255
// (captures 042731 0457/0458), a loss of focus that pulses (a cosine of the time) while the drone flies. Skipped while
// the drone's grab ran in the last two frames (0x1D9790 comes before 0x64B60 in the frame: the first drone frame keeps
// it). Only with sharp_drone_view (display::g_sharp_drone); XBE_DRONE_HAZE=1: the haze kept, as on the console
namespace {
uint32_t g_drone_grab = 0;  // d3d::Presents() + 1 as 0x64B60 last ran, 0 never
bool g_in_grab = false;     // inside 0x64B60: 0x3EAFB0 shrinking the frame into the grab
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00064B60);
X86_FUNC(sub_00064B60) {
    if (warp::Multiplayer()) g_drone_grab = d3d::Presents() + 1;
    // 0x2A3FD0's call (returning to 0x2A41D6), made with a drone screen (objects 0x7B/0x7A) in the view: the grab at
    // the frame's size from this one on, the first drone frame's too (set before the shrink is recorded)
    if (kernel::R32(ctx.esp) == 0x2A41D6u) {
        g_drone_view = d3d::Presents() + 1;
        if (DroneGrabWanted())
            gpu::g_frame_grab.store(kernel::R32(display::kFrameGrab), std::memory_order_relaxed);
    }
    g_in_grab = true;
    __imp__sub_00064B60(ctx, base);
    g_in_grab = false;
}

// The grab's shrink (0x3EAFB0 at 0x3EB67B) is a 4 tap filter: its vertex program (0x750070) puts the taps at v9 -c0,
// -c1, +c0, +c1, c0 (2 0) and c1 (0 2) in its doubled texel units, a console texel left, up, right and down of each
// pixel, averaged. Into the 256x256 grab that smoothed the shrink; with the grab at the frame's size (gpu::g_frame_grab)
// the four taps land on pixels of their own, the view four times over a console texel apart (capture 110448 0255). The
// two offsets are 0 then (sharp_drone_view on, the grab at the frame's size): each pixel copied. XBE_GRAB_TAPS=1 keeps
// them
// [[hook]] at 0x3EB365, c0 at [esp+0x44] and c1 at [esp+0x34] made, before they are set (0x536AA0, 0x60 and 0x61)
void ConkerGrabTaps(X86Context& ctx, uint8_t*) {
    static const bool keep = diag::Env("XBE_GRAB_TAPS") != nullptr;
    if (keep || !g_in_grab || !gpu::g_frame_grab.load(std::memory_order_relaxed)) return;
    for (uint32_t at : {0x34u, 0x44u})
        for (uint32_t k = 0; k < 16; k += 4) kernel::W32(ctx.esp + at + k, 0);
}

X86_EXTERN_FUNC(__imp__sub_001D9790);
X86_FUNC(sub_001D9790) {
    static const bool keep = diag::Env("XBE_DRONE_HAZE") != nullptr;
    if (!keep && display::g_sharp_drone && g_drone_grab && d3d::Presents() + 1 - g_drone_grab <= 2 &&
        warp::Multiplayer()) {
        ctx.esp += 4;  // its return address: no arguments
        return;
    }
    __imp__sub_001D9790(ctx, base);
}

// The drone's overlay (0x1D6F80) lays the grab over the whole view after the effects, the player outlines under it,
// and greys it (dot of the grab and its pixel shader constant 0): the outlines drawn again over it after
// (d3d::OutlinesAgain, before the next draw), in their colours
X86_EXTERN_FUNC(__imp__sub_001D6F80);
X86_FUNC(sub_001D6F80) {
    __imp__sub_001D6F80(ctx, base);
    if (warp::Multiplayer()) d3d::OutlinesAgain();
}
