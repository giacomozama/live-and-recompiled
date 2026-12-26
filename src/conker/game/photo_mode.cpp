// Photo mode: the Photo mode key (keyboard::kPhotoMode) freezes the game, hides the HUD and flies the camera.
//
// The freeze is the game's own pause without its menu. The pause is a request [0x7FA274] and its taking [0x7FA275],
// copied after the frame's Swap (0x2A4610); taken, the frame skips the game's update (0x2A56A0) and still draws the
// whole scene each frame (0x2A3FD0), sounds paused by the taking. A request of 2 is the pause the game asks for
// itself while [0x862D08] holds (0x1F77F9): the in-game menu handler 0x204970 returns at once on it, so no pause menu
// comes up and Start is not read there. 0x1F77F9 clears a 2 it did not set when [0x776148] is 0, so it is put back
// each frame before the end of the frame compares the two.
//
// The camera. A view's camera C = [0x84A13C] + i*0x2B0 holds its view object V = [C+0x144]: V+0x10 the view matrix
// (world to camera, D3D rows: right, up and forward in its columns, as 0x29BCA0 builds it from an eye and a target
// with up (0,1,0)), V+0x50 its inverse (the camera's axes in rows, the eye in the last), V+0x90 the projection (the
// only one put in the device, 0x3FB250). 0x3FB030 (ecx V) builds the projection and the world's frustum planes from
// V+0x50 for the culling. Unpaused, the player's camera (0x418F0, after 0x46490 built the view into
// [0x762E44 + parity*4] + i*0x40) copies the view to V+0x10 and C+0x40, its transpose to C+0x100, the inverse to
// V+0x50 and C+0x80, calls 0x3FB030 and copies the planes V+0x114 (0xA8 bytes) to C+0x148; 0x646A0 copies the view to
// 0x76F8C0 and view times projection to 0x76F7C0. 0x29BCA0 also left right and up in [0x76F738 + parity*0x30]. The
// frame's drawing reads V+0x10 (into 0x81BD30 for each view's scenes) and the rest. Paused, nothing writes them, so
// photo mode writes all of them before the frame's scenes, and puts back what it found when it ends.
//
// Collision: 0x2A20B0 is the game camera's sweep (0x3EAA0, 0x3F21F): a sphere from eax (a point) along the vector of
// its first argument with the radius of its second, against the level, the props and the characters, the third an
// ignore list (0x49F30 fills it: the character the camera follows, prop types 0x5E and 0x0C). Hit, it returns 1 and
// puts where the sphere stopped in esi, the face's normal in edi. 0x49F30 sets four globals around the call
// (0x74FA2C 0x10000 among them, cleared by 0x4A030); done the same here.
//
// A match pauses by the same flags when it is local (split screen, Dumbots); one over system link ([0x863D11]) never
// does, so photo mode stays out of it, and out of split screen too. In a match the asking player's camera flies
// (their record [0x8470DC] + port*0x770, its view the byte +0x2A8) by their devices alone.
#include "common/photo.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/keyboard.h"
#include "common/mouse.h"
#include "common/warp.h"
#include "core/diag.h"
#include "core/input.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

constexpr uint32_t kPauseAsked = 0x7FA274, kPaused = 0x7FA275;
constexpr uint8_t kPauseNoMenu = 2;
constexpr uint32_t kLoading = 0x7819D6;    // a level load runs
constexpr uint32_t kViewsLess1 = 0x84A144;  // the views on screen, less one
constexpr uint32_t kCameras = 0x84A13C, kCameraView = 0x144;
constexpr uint32_t kViewMatrices = 0x762E44;  // two pointers, one a frame parity, each to the views' matrices
constexpr uint32_t kViewCopy = 0x76F8C0, kViewProj = 0x76F7C0, kAxes = 0x76F738;
constexpr uint32_t kPlayerCameras = 0x8470DC;  // the players' camera records, 0x770 each, a port's in a match
constexpr uint32_t kRecordSize = 0x770, kRecordView = 0x2A8;  // byte: the camera (view) the record draws to
constexpr uint32_t kNetworked = 0x863D11;  // byte: a system link session, whose matches never pause
constexpr uint32_t kBuildFrustum = 0x3FB030, kSweep = 0x2A20B0;
// the level's visibility for a view (eax its index), from the update's 0x64B00 while a level is in ([0x76FE00]) and
// [0x76F79C] clear: through the level kind's table (0x8281C8 + kind*0x28, kind [[0x76FE60]]) it clears the parts'
// visible marks (0x3FC640) and walks the sectors from the camera's place, [[0x84B868]+0x50] last row (0x3FDCA0): the
// first time from a search for the sector it is in, then along the camera's move from where it was (+0x20 to +0x14
// of the view's record [[0x76FE64]+8] + [[0x76FE60]+0x4C]); 0x64970 puts that record's +0x10 back to 0 (search again)
// when the player's camera left the sector's box. Paused, it never runs, so the level stayed culled for the game's
// camera
constexpr uint32_t kLevelIn = 0x76FE00, kVisibilityOff = 0x76F79C, kLevel = 0x76FE60, kLevelViews = 0x76FE64;
constexpr uint32_t kLevelVisibility = 0x64A10;

struct V3 {
    float x = 0, y = 0, z = 0;
    V3 operator+(V3 o) const { return {x + o.x, y + o.y, z + o.z}; }
    V3 operator-(V3 o) const { return {x - o.x, y - o.y, z - o.z}; }
    V3 operator*(float s) const { return {x * s, y * s, z * s}; }
};
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float Len(V3 a) { return std::sqrt(Dot(a, a)); }

float Env(const char* name, float fallback) {
    const char* e = diag::Env(name);
    if (!e || !*e) return fallback;
    const float v = std::strtof(e, nullptr);
    return v > 0 ? v : fallback;
}

// how far past the camera's distance from Conker it may go (g_reach), how fast it flies (a second) and the sphere
// kept out of walls, in the game's units; XBE_PHOTO_RANGE, XBE_PHOTO_SPEED and XBE_PHOTO_RADIUS for tuning
float Range() {
    static const float v = Env("XBE_PHOTO_RANGE", 400.0f);
    return v;
}
float Speed() {
    static const float v = Env("XBE_PHOTO_SPEED", 200.0f);
    return v;
}
float Radius() {
    static const float v = Env("XBE_PHOTO_RADIUS", 10.0f);
    return v;
}
bool Trace() {
    static const bool on = diag::Env("XBE_PHOTO_TRACE") != nullptr;
    return on;
}

constexpr float kPi = 3.14159265358979f, kDeg = kPi / 180.0f;
constexpr float kStickTurn = 120.0f, kKeyTurn = 90.0f;  // degrees a second, a stick full over and a look key
constexpr float kMaxPitch = 89.0f;
constexpr float kFast = 3.0f, kSlow = 0.3f;

std::atomic<bool> g_asked{false};  // a toggle not taken yet
int g_settle = 0;                  // frames after leaving that the pause screen's closing is cut short
std::atomic<bool> g_on{false};     // photo mode has the game
std::atomic<uint32_t> g_refusals{0};

// what photo mode found in the frame's view when it began, put back when it ends
struct Saved {
    uint32_t va;
    std::vector<uint8_t> bytes;
};
std::vector<Saved> g_saved;

V3 g_origin, g_pos;
// the space the camera may fly in: a ball round what the player's camera looks at (Conker), wide enough to go round
// him at the camera's distance and Range() further; round the camera itself when there is no such point
V3 g_center;
float g_reach = 0;
float g_yaw = 0, g_pitch = 0;
float g_origin_yaw = 0, g_origin_pitch = 0;
std::chrono::steady_clock::time_point g_last;
bool g_reset_held = false;
uint32_t g_scratch = 0;  // guest memory for the sweep's points and ignore list
// whose camera flies: the camera (view) index, the player camera record it follows, and the port whose devices fly
// it (-1 every port's: single player, whichever pad the player has)
uint32_t g_view = 0, g_record = 0;
int g_port = -1;

float RF(uint32_t va) {
    float f;
    std::memcpy(&f, mem::Base() + va, 4);
    return f;
}
void WF(uint32_t va, float f) { std::memcpy(mem::Base() + va, &f, 4); }
V3 R3(uint32_t va) { return {RF(va), RF(va + 4), RF(va + 8)}; }
void W3(uint32_t va, V3 v) { WF(va, v.x), WF(va + 4, v.y), WF(va + 8, v.z); }

bool Readable(uint32_t va, uint32_t size) {
    return va >= mem::kUserLow && mem::IsCommitted(va) && mem::IsCommitted(va + size - 1);
}

// a view's camera, 0 when unreadable
uint32_t Camera(uint32_t index) {
    const uint32_t cam = kernel::R32(kCameras) + index * 0x2B0;
    return Readable(cam, 0x2B0) ? cam : 0;
}
// its view object
uint32_t View(uint32_t index) {
    const uint32_t cam = Camera(index);
    if (!cam) return 0;
    const uint32_t v = kernel::R32(cam + kCameraView);
    return Readable(v, 0x1C0) ? v : 0;
}
uint32_t Views() { return kernel::R32(kViewsLess1) + 1; }

void Save(uint32_t va, uint32_t size) {
    if (!Readable(va, size)) return;
    g_saved.push_back({va, std::vector<uint8_t>(mem::Base() + va, mem::Base() + va + size)});
}

void PutBack() {
    for (const Saved& s : g_saved)
        if (Readable(s.va, uint32_t(s.bytes.size()))) std::memcpy(mem::Base() + s.va, s.bytes.data(), s.bytes.size());
    g_saved.clear();
}

V3 Forward(float yaw, float pitch) {
    return {std::sin(yaw * kDeg) * std::cos(pitch * kDeg), std::sin(pitch * kDeg),
            std::cos(yaw * kDeg) * std::cos(pitch * kDeg)};
}

// a stick's axis past a radial dead zone, rescaled to 0..1
void Stick(int16_t x, int16_t y, float& ox, float& oy) {
    constexpr float kDead = 0.24f;
    float fx = float(x) / 32767.0f, fy = float(y) / 32767.0f;
    const float len = std::hypot(fx, fy);
    if (len < kDead) {
        ox = oy = 0;
        return;
    }
    const float s = std::min(1.0f, (len - kDead) / (1.0f - kDead)) / len;
    ox = fx * s, oy = fy * s;
}

struct Controls {
    float right = 0, up = 0, forward = 0;  // -1..1 each
    float turn = 0, tilt = 0;              // degrees this frame
    bool fast = false, slow = false, reset = false;
};

Controls Read(float dt) {
    Controls c;
    for (int port = 0; port < input::kPorts; port++) {
        if (g_port >= 0 && port != g_port) continue;
        const input::Pad pad = input::Raw(port);
        if (pad.connected) {
            float lx, ly, rx, ry;
            Stick(pad.lx, pad.ly, lx, ly);
            Stick(pad.rx, pad.ry, rx, ry);
            c.right += lx, c.forward += ly;
            // squared, for fine aim near the middle
            c.turn += rx * std::abs(rx) * kStickTurn * dt;
            c.tilt += ry * std::abs(ry) * kStickTurn * dt;
            c.up += float(pad.analog[7]) / 255.0f - float(pad.analog[6]) / 255.0f;  // RT up, LT down
            c.fast |= pad.analog[0] > 128;                                          // A
            c.slow |= pad.analog[1] > 128;                                          // B
            c.reset |= pad.analog[2] > 128;                                         // X
        }
        auto held = [&](int action) {
            for (int vk : keyboard::g_keys[port][action])
                if (vk && input::KeyDown(port, vk)) return true;
            return false;
        };
        using namespace keyboard;
        c.forward += float(held(kMoveUp)) - float(held(kMoveDown));
        c.right += float(held(kMoveRight)) - float(held(kMoveLeft));
        c.up += float(held(kJump)) - float(held(kCrouch));
        c.turn += (float(held(kLookRight)) - float(held(kLookLeft))) * kKeyTurn * dt;
        c.tilt += (float(held(kLookUp)) - float(held(kLookDown))) * kKeyTurn * dt;
        c.fast |= held(kWalk);
        c.slow |= held(kCreep);
        c.reset |= held(kReload);
    }
    float yaw = 0, pitch = 0;
    mouse::PhotoLook(g_port, yaw, pitch);
    c.turn += yaw, c.tilt += pitch;
    c.right = std::clamp(c.right, -1.0f, 1.0f);
    c.up = std::clamp(c.up, -1.0f, 1.0f);
    c.forward = std::clamp(c.forward, -1.0f, 1.0f);
    return c;
}

// 0x2A20B0: a sphere of the radius from `from` along `delta`; true on a hit, `out` where it stopped and `normal` the
// face's (zero when the game gave none)
bool Sweep(X86Context& ctx, V3 from, V3 delta, float radius, V3& out, V3& normal) {
    if (!g_scratch) g_scratch = mem::AllocHostSystem(0x100);
    if (!g_scratch) return false;
    const uint32_t start = g_scratch, vec = g_scratch + 0x10, stop = g_scratch + 0x20, face = g_scratch + 0x30,
                   ignore = g_scratch + 0x40;
    W3(start, from), W3(vec, delta), W3(stop, from), W3(face, {});
    // the ignore list as 0x49F30 makes it: a vtable, 16-byte entries (kind, mode, value, object) from +4, the count
    // at +0x54. Kind 1 an object, kind 4 a prop type
    std::memset(mem::Base() + ignore, 0, 0x58);
    kernel::W32(ignore, 0x5D4C44);
    uint32_t n = 0;
    auto add = [&](uint32_t kind, uint32_t value, uint32_t object) {
        const uint32_t e = ignore + 4 + n++ * 16;
        kernel::W32(e, kind), kernel::W32(e + 4, 0), kernel::W32(e + 8, value), kernel::W32(e + 12, object);
    };
    const uint32_t record = g_record;
    if (Readable(record, kRecordSize)) {
        const uint32_t cam = kernel::R32(record + 4);
        if (Readable(cam + 0x8BC, 4) && kernel::R32(cam + 0x8BC)) add(1, 0, kernel::R32(cam + 0x8BC));
        if (kernel::R32(record + 0x3E0)) add(1, 0, kernel::R32(record + 0x3E0));  // the player
    }
    add(4, 0x5E, 0);
    add(4, 0x0C, 0);
    kernel::W32(ignore + 0x54, n);
    kernel::W32(0x780AB0, 0x5D508C);  // the camera source's name and line, for the game's own reports
    kernel::W32(0x6C0210, 0x318);
    kernel::W32(0x84B538, 1);
    kernel::W32(0x74FA2C, 0x10000);
    ctx.eax = start, ctx.esi = stop, ctx.edi = face;
    uint32_t bits;
    std::memcpy(&bits, &radius, 4);
    const uint32_t hit = kernel::CallGuest(ctx, kSweep, {vec, bits, ignore, 0, 0}) & 0xFF;
    kernel::W32(0x780AB0, 0);
    kernel::W32(0x6C0210, 0xFFFFFFFF);
    kernel::W32(0x84B538, 0);
    kernel::W32(0x74FA2C, 0);
    out = R3(stop);
    normal = R3(face);
    return hit != 0;
}

// moves the camera toward `want`, stopped by walls and slid along the one it meets
void Move(X86Context& ctx, V3 want) {
    const V3 delta = want - g_pos;
    if (Len(delta) < 1e-3f) return;
    V3 out, n;
    if (!Sweep(ctx, g_pos, delta, Radius(), out, n)) {
        g_pos = want;
        return;
    }
    if (Trace()) LOGR("photo: hit at %.1f %.1f %.1f normal %.2f %.2f %.2f", out.x, out.y, out.z, n.x, n.y, n.z);
    g_pos = out;
    const float nl = Len(n);
    if (nl < 0.5f || nl > 1.5f) return;
    n = n * (1.0f / nl);
    V3 rest = want - g_pos;
    rest = rest - n * Dot(rest, n);
    if (Len(rest) < 1e-3f) return;
    if (!Sweep(ctx, g_pos, rest, Radius(), out, n)) {
        g_pos = g_pos + rest;
    } else {
        g_pos = out;
    }
}

// the frame's view from the camera's place and angles, as the player's camera writes it (0x418F0)
void Place(X86Context& ctx) {
    const uint32_t cams = Camera(g_view);
    const uint32_t v = View(g_view);
    if (!cams || !v) return;
    const uint32_t row64 = g_view * 0x40;  // the view's matrix in the tables of one a view
    const V3 f = Forward(g_yaw, g_pitch);
    V3 r = {f.z, 0.0f, -f.x};  // up (0,1,0) across the forward
    const float rl = Len(r);
    r = rl > 1e-5f ? r * (1.0f / rl) : V3{1, 0, 0};
    const V3 u = {f.y * r.z - f.z * r.y, f.z * r.x - f.x * r.z, f.x * r.y - f.y * r.x};  // forward across right
    const V3 e = g_pos;
    float m[16] = {r.x, u.x, f.x, 0, r.y, u.y, f.y, 0, r.z, u.z, f.z, 0, -Dot(r, e), -Dot(u, e), -Dot(f, e), 1};
    float w[16] = {r.x, r.y, r.z, 0, u.x, u.y, u.z, 0, f.x, f.y, f.z, 0, e.x, e.y, e.z, 1};
    uint8_t* b = mem::Base();
    std::memcpy(b + v + 0x10, m, 64);
    std::memcpy(b + v + 0x50, w, 64);
    std::memcpy(b + cams + 0x40, m, 64);
    std::memcpy(b + cams + 0x80, w, 64);
    for (int row = 0; row < 4; row++)
        for (int col = 0; col < 4; col++) WF(cams + 0x100 + uint32_t(row * 16 + col * 4), m[col * 4 + row]);
    for (int p = 0; p < 2; p++) {
        const uint32_t views = kernel::R32(kViewMatrices + uint32_t(p) * 4);
        if (Readable(views + row64, 0x40)) std::memcpy(b + views + row64, m, 64);
        // one for all views, left as the last camera built it: only a single view's is this camera's
        if (Views() == 1) {
            const float axes[12] = {0, 0, 0, r.x, r.y, r.z, 0, 0, 0, u.x, u.y, u.z};
            std::memcpy(b + kAxes + uint32_t(p) * 0x30, axes, sizeof axes);
        }
    }
    std::memcpy(b + kViewCopy + row64, m, 64);
    // the projection and the frustum's planes from the new inverse, then their copy in the camera
    ctx.ecx = v;
    kernel::CallGuest(ctx, kBuildFrustum, nullptr, 0);
    std::memcpy(b + cams + 0x148, b + v + 0x114, 0xA8);
    float proj[16], vp[16];
    std::memcpy(proj, b + v + 0x90, 64);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += m[i * 4 + k] * proj[k * 4 + j];
            vp[i * 4 + j] = s;
        }
    std::memcpy(b + kViewProj + row64, vp, 64);
    // the level's sectors seen from here (the update's job, which the pause skips)
    if (kernel::R32(kLevelIn) && !kernel::R32(kVisibilityOff) && Readable(kernel::R32(kLevel), 0x50)) {
        ctx.eax = g_view;
        kernel::CallGuest(ctx, kLevelVisibility, nullptr, 0);
    }
}

// the port that asked: the one whose Photo mode key is still down, else the first with a keyboard, else the first
int AskingPort() {
    for (int port = 0; port < input::kPorts; port++)
        for (int vk : keyboard::g_keys[port][keyboard::kPhotoMode])
            if (vk && input::KeyDown(port, vk)) return port;
    for (int port = 0; port < input::kPorts; port++)
        if (input::Has(port, input::Kind::Keyboard)) return port;
    return 0;
}

// single player, or a local match with one view (Dumbots), not split screen nor system link; picks whose camera
bool CanStart(const uint8_t* base) {
    if (warp::Frontend() || (warp::Multiplayer() && base[kNetworked])) return false;
    if (base[kLoading] || base[kPauseAsked] || base[kPaused]) return false;
    if (Views() > 1) return false;  // split screen (the user's call)
    const uint32_t records = kernel::R32(kPlayerCameras);
    g_port = -1, g_view = 0, g_record = records;
    if (warp::Multiplayer()) {
        // a match: the asking player's camera and only their devices
        g_port = AskingPort();
        g_record = records + uint32_t(g_port) * kRecordSize;
        const uint32_t view = Readable(g_record, kRecordSize) ? base[g_record + kRecordView] : 0;
        g_view = view < Views() ? view : 0;
    }
    return View(g_view) != 0;
}

bool Start(const uint8_t* base) {
    if (!CanStart(base)) {
        if (Trace()) LOGR("photo: not now (frontend, split screen, system link, a load or paused)");
        g_refusals.fetch_add(1);
        return false;
    }
    const uint32_t cams = Camera(g_view);
    const uint32_t v = View(g_view);
    // where the game has the camera: the inverse view's last row, its forward the third
    const V3 eye = R3(v + 0x50 + 48);
    V3 f = R3(v + 0x50 + 32);
    const float fl = Len(f);
    if (!(fl > 0.5f && fl < 1.5f) || !std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z)) {
        if (Trace()) LOGR("photo: the camera's matrix looks wrong, not started");
        g_refusals.fetch_add(1);
        return false;
    }
    f = f * (1.0f / fl);
    g_saved.clear();
    Save(v + 0x10, 0x1AC);
    Save(cams + 0x40, 0x1B0);
    for (int p = 0; p < 2; p++) Save(kernel::R32(kViewMatrices + uint32_t(p) * 4) + g_view * 0x40, 0x40);
    Save(kViewCopy + g_view * 0x40, 0x40);
    Save(kViewProj + g_view * 0x40, 0x40);
    Save(kAxes, 0x60);
    g_origin = g_pos = eye;
    g_center = eye, g_reach = Range();
    if (Readable(g_record, kRecordSize)) {
        const V3 look = R3(g_record + 0x2F4);
        const float away = Len(look - eye);
        if (std::isfinite(away) && away < 3.0f * Range()) g_center = look, g_reach = Range() + away;
    }
    g_yaw = g_origin_yaw = std::atan2(f.x, f.z) / kDeg;
    g_pitch = g_origin_pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f)) / kDeg;
    g_last = std::chrono::steady_clock::now();
    g_reset_held = true;  // a reset key held on the way in waits for its release
    float discard_yaw, discard_pitch;
    mouse::PhotoLook(g_port, discard_yaw, discard_pitch);  // motion from before
    if (Trace()) {
        // the distance to what the player's camera looks at, for a sense of the units (XBE_PHOTO_RANGE and the rest)
        const float aim = Readable(g_record, kRecordSize) ? Len(R3(g_record + 0x2F4) - eye) : 0.0f;
        LOGR("photo: on at %.1f %.1f %.1f, yaw %.1f pitch %.1f, %.1f from the player camera's target, reach %.1f "
             "(view %u of %u, port %d)",
             eye.x, eye.y, eye.z, g_yaw, g_pitch, aim, g_reach, g_view, Views(), g_port);
    } else {
        LOGI("photo: on");
    }
    return true;
}

// the level's sector walk searches afresh at its next run, rather than following a straight line from where the photo
// camera was to the game's camera, which may cross walls (a level of kind 0, the one 0x64970 resets)
// The view's record: the kind's +0x14 (0x3FE140) puts data + [level+4] + [level+8]*view at data+8 before each walk
void ForgetSector() {
    const uint32_t level = kernel::R32(kLevel), data = kernel::R32(kLevelViews);
    if (!kernel::R32(kLevelIn) || !Readable(level, 0x50) || !Readable(data, 0x10) || kernel::R32(level) != 0) return;
    const uint32_t at = data + kernel::R32(level + 4) + kernel::R32(level + 8) * g_view;
    const uint32_t record = kernel::R32(level + 0x4C) + at;
    if (Readable(record, 0x14)) kernel::W32(record + 0x10, 0);
}

void Stop(uint8_t* base, bool put_back) {
    if (put_back) PutBack();
    ForgetSector();
    g_saved.clear();
    if (base[kPauseAsked] == kPauseNoMenu) base[kPauseAsked] = 0;
    g_on.store(false);
    g_settle = 2;
    if (Trace()) LOGR("photo: off%s", put_back ? "" : " (the pause ended elsewhere)");
}

}  // namespace

namespace photo {

void Toggle() { g_asked.store(true); }

// [[hook]] at 0x20499F in 0x204970, its test of the request for 2. Leaving, the game's own unpause keeps the pause taken
// while 0x204060 draws the pause screen closing, timed from [0x7FA26C] (set after the Swap that took the request away)
// and ending it itself. There was no pause screen to close: the start time is put far back, and the first call ends it
// without drawing.
bool SettleMenu(uint8_t* base) {
    if (g_settle <= 0 || !base[kPaused]) return false;
    // the frame that ends it: the pause is still the one photo mode took (its request of 2 copied), the request gone
    // since the draw. The logic would open the pause screen (the opening flag [0x7FA271] photo mode left set) and draw it
    // before the Swap: stepped over as for a request of 2
    if (base[kPaused] == kPauseNoMenu) return true;
    if (!base[0x7FA270]) return false;
    const uint32_t clock = kernel::R32(0x561018);
    if (clock) kernel::W32(0x7FA26C, kernel::R32(clock) - 100000);
    return false;
}

// [[hook]] at 0x204A1D, past the menu fade's rise for a pause taken (0x849820, up 0x20 a frame): held at nothing, or the
// frame darkened by it shows for the frame the closing ends in
void SettleFade() {
    if (g_settle > 0) kernel::W16(0x849820, 0);
}

bool Active() { return g_on.load(std::memory_order_relaxed); }

uint32_t Refusals() { return g_refusals.load(std::memory_order_relaxed); }

bool Frame(X86Context& ctx, uint8_t* base) {
    const bool asked = g_asked.exchange(false);
    if (!g_on.load()) {
        if (g_settle > 0) {
            --g_settle;
        }
        if (!asked || !Start(base)) return false;
        g_on.store(true);
        base[kPauseAsked] = kPauseNoMenu;  // taken after this frame's Swap; this frame is still the game's
        return true;
    }
    // something else ended the pause (a save state loaded, a level change) or the game left the level
    if (warp::Frontend() || base[kLoading] || (!base[kPaused] && base[kPauseAsked] != kPauseNoMenu)) {
        Stop(base, false);
        return false;
    }
    if (asked) {
        Stop(base, true);  // this frame draws the game's camera again; the pause ends after its Swap
        return true;
    }
    base[kPauseAsked] = kPauseNoMenu;  // 0x1F77F9 may have cleared it
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - g_last).count(), 0.0f, 0.1f);
    g_last = now;
    const Controls c = Read(dt);
    if (c.reset && !g_reset_held) {
        g_pos = g_origin, g_yaw = g_origin_yaw, g_pitch = g_origin_pitch;
    }
    g_reset_held = c.reset;
    // the camera's third axis (yaw and pitch here) points back out of the screen, not where it looks (user-tested):
    // the look is the other way round to it, and so is moving forward; its right axis is the screen's right
    g_yaw = std::fmod(g_yaw - c.turn, 360.0f);
    g_pitch = std::clamp(g_pitch - c.tilt, -kMaxPitch, kMaxPitch);
    // forward along the view, sideways level, up straight up
    const V3 f = Forward(g_yaw, g_pitch);
    const V3 r = {std::cos(g_yaw * kDeg), 0.0f, -std::sin(g_yaw * kDeg)};
    const float speed = Speed() * (c.fast ? kFast : 1.0f) * (c.slow ? kSlow : 1.0f) * dt;
    V3 want = g_pos + (f * -c.forward + r * c.right + V3{0, 1, 0} * c.up) * speed;
    // within reach of what the camera looked at (g_center)
    const V3 off = want - g_center;
    const float d = Len(off);
    if (d > g_reach) want = g_center + off * (g_reach / d);
    Move(ctx, want);
    Place(ctx);
    if (Trace())
        LOGR("photo: at %.1f %.1f %.1f yaw %.1f pitch %.1f (%.1f from the middle)", g_pos.x, g_pos.y, g_pos.z, g_yaw,
             g_pitch, Len(g_pos - g_center));
    return true;
}

}  // namespace photo
