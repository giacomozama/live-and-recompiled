// Conker hooks. The engine was built to squeeze the original Xbox, so it calls the D3D8 library's internals
// directly (LTCG inlining) and submits raw NV2A pushbuffers. The runtime already decodes those pushbuffers
// (d3d::Walk) and implements the D3D8 API at a high level, so the only internals that still need replacing
// are the ones that drive the hardware directly (the per-frame buffer clear, which reads the miniport).
//
// A strong X86_FUNC replaces the recompiled function at that address.
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <bit>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "xdk/hle.h"
#include "kernel/memory.h"
#include "cpu/x86_ops.h"
#include "core/diag.h"
#include "core/input.h"
#include "core/loadtrace.h"
#include "xdk/d3d8.h"
#include "xdk/dsound.h"
#include "app/app.h"
#include "audio/audio.h"

#include "common/characters.h"
#include "common/cutscenes.h"
#include "common/display.h"
#include "common/fur.h"
#include "common/grass.h"
#include "common/keyboard.h"
#include "common/loading.h"
#include "common/menus.h"
#include "common/ui.h"

namespace {

// device globals Conker's D3D8LTCG uses (see src/conker/game.toml [data])
constexpr uint32_t kD3D_pDevice = 0x5499E8;
constexpr uint32_t kDevBackBuffer = 0x1A14;  // CDevice_BackBuffer
constexpr uint32_t kDevAutoDepth = 0x1A20;   // CDevice_AutoDepth

}  // namespace

// 0x4E2801: the XMV movie decoder's per-frame update. The transition manager treats a negative return as a
// failed movie: its open loop (0x252470) leaves and its playing state (0x2529xx) closes and releases the
// decoder. With XBE_SKIP_FMV set it always reports that, so the intro FMVs never decode in real time.
X86_EXTERN_FUNC(__imp__sub_004E2801);
X86_FUNC(sub_004E2801) {
    if (diag::SkipFmv()) {
        kernel::Return(ctx, 0xFFFFFFFFu, 4);  // stdcall: the callee pops the 4 arguments
        return;
    }
    __imp__sub_004E2801(ctx, base);
}

// 0x601D0: one step of the hard disk cache copier. The first launch copies wavebanks, packages and textures to Z:
// (0x35950 and its kind queue them at priority 3), and the intro won't take a skip (0x1F6C50) until that queue is
// empty. The file pump (0x2A37B0, once a frame) polls the async I/O (0x1F1360), and with none in flight (0x775F50)
// picks the next job (0x5FFE0) and runs this step, which moves 128 KB between double buffers: one step a frame,
// about 6 MB/s, so the copy took most of the intro FMVs. Keep stepping within a slice of the frame, completing this
// thread's reads at once (they land a moment later otherwise), until a step finds nothing to do or I/O is still
// out. XBE_CONSOLE_CACHE_COPY keeps the one step a frame.
X86_EXTERN_FUNC(__imp__sub_000601D0);
X86_FUNC(sub_000601D0) {
    static const bool console = diag::Env("XBE_CONSOLE_CACHE_COPY") != nullptr;
    static thread_local bool inner = false;
    if (console || inner) {
        __imp__sub_000601D0(ctx, base);
        return;
    }
    using kernel::R32;
    using clock = std::chrono::steady_clock;
    constexpr uint32_t kPollFiles = 0x1F1360, kFilesInFlight = 0x775F50, kQueue = 0x5F5F0, kNextJob = 0x5FFE0;
    const auto end = clock::now() + std::chrono::milliseconds(2);
    const uint32_t step = ctx.eax;  // the copier: its 0x40000 double buffer at +0, freed when idle
    inner = true;
    kernel::CallGuest(ctx, 0x601D0, {});
    const uint32_t queue = kernel::CallGuest(ctx, kQueue, {});
    while (clock::now() < end) {
        kernel::FlushPendingIo();
        kernel::CallGuest(ctx, kPollFiles, {});
        if (R32(kFilesInFlight) || base[queue + 0xC]) break;  // a read still out, or the queue paused
        const bool idle = !R32(step);
        const uint32_t esi = ctx.esi, edi = ctx.edi;
        ctx.edi = R32(queue);
        ctx.esi = R32(queue + 8);
        kernel::CallGuest(ctx, kNextJob, {});
        ctx.eax = step;
        kernel::CallGuest(ctx, 0x601D0, {});
        ctx.esi = esi, ctx.edi = edi;
        if (idle && !R32(step)) break;  // nothing under way and nothing picked up
    }
    inner = false;
    kernel::Return(ctx, ctx.eax, 0);
}

// 0x1F6C50: the intro FMVs' update (eax the intro, [intro] its state, 1 while a movie plays). It runs the file pump
// and takes a skip (A, B or Start: 0x4110 in the pressed bits at +8 of the pad record 0x4E020 returns) only once the
// cache copy queue is empty, so a press while the first launch's copy runs was lost and the movies looked
// unskippable. Remember that press and hand it back each frame until the intro takes it, then put the pad as it was
// so nothing else reads it a second time. A left click (any player's mouse, the settings menu shut) skips as A does
// (0x100): the mouse's buttons are bound to actions, not to A. menus::SkipIntro (skip_intro_fmvs): the press is made
// for the player, so the movies end as a skip does, in the menu, not as failed movies do, in the bar cutscene.
namespace {
std::atomic<int64_t> g_cache_copy_seen{INT64_MIN};  // the intro's last update that found the cache copy queued
int64_t CopyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

bool cutscenes::InitializingData() {
    const int64_t seen = g_cache_copy_seen.load();
    return seen != INT64_MIN && CopyNowUs() - seen <= 250000;  // (INT64_MIN: never seen; the subtraction would wrap)
}

X86_EXTERN_FUNC(__imp__sub_001F6C50);
X86_FUNC(sub_001F6C50) {
    using kernel::R32;
    constexpr uint32_t kSkipButtons = 0x4110, kA = 0x100;
    constexpr int kMouse1 = 0x01;
    static uint32_t intro = 0, held = 0;
    static bool clicked = false;
    const uint32_t self = ctx.eax;
    if (self != intro) intro = self, held = 0;
    const uint32_t pad = kernel::CallGuest(ctx, 0x4E020, {1});
    const uint32_t pressed = R32(pad + 8);
    held |= pressed & kSkipButtons;
    if (menus::SkipIntro() && R32(self) == 1) held |= kA;  // skip_intro_fmvs: A pressed, which goes to the menu
    bool click = false;
    for (int p = 0; p < input::kPorts && !ui::Open(); p++) click |= input::KeyDown(p, kMouse1);
    click |= !ui::Open() && app::KeyDown(kMouse1);  // a tap, on a phone
    if (click && !clicked) held |= kA;  // pressed now, not held from before
    clicked = click;
    // the cache copy's bytes still queued (0x5FD30 of the queue's kind 3, as the movies' skip test reads it): the
    // overlay's "Initializing game data" while it runs, the movies' skip locked until it is done
    const uint32_t queue = kernel::CallGuest(ctx, 0x5F5F0, {3});  // the queue for kind 3, as the intro asks
    static bool copying = false;
    if (kernel::CallGuest(ctx, 0x5FD30, {queue, 3}) != 0) {
        g_cache_copy_seen.store(CopyNowUs());
        copying = true;
    } else if (copying) {
        // the first launch's copy has just finished: the movies are not played again unless the player turns them on
        copying = false;
        menus::g_skip_intro = true;
        app::SaveChanged();
    }
    kernel::W32(pad + 8, pressed | held);
    __imp__sub_001F6C50(ctx, base);
    kernel::W32(pad + 8, pressed);
    if (R32(self) != 1) held = 0;  // skipped, or the movies ended
}

// [[hook]] before 0x56AD4 in the cutscene speech command (0x569A0, ebx the command: +2 its text, +6 its flags). A
// line flagged 0x100 shows no speech bubble in English, which the next instruction tests eax (XGetLanguage) for:
// Conker's monologues on the throne, in the intro and the ending, whose text the English game has all the same.
// cutscenes::g_english_bubbles: not English, so they get their bubbles as in the other languages.
bool cutscenes::g_english_bubbles;

void ConkerEnglishBubble(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (cutscenes::g_english_bubbles) ctx.eax = 0;
}

// 0x4FF00: may LT end the playing in-engine cutscene (edi its slot)? The title allows it only for cutscenes the
// player has seen (0x4EBE0, a bit per cutscene at 0x765608), never for the intro's first one (mode 0x18, cutscene
// 1), in mode 0x1D (the intro's later scenes) only cutscene 5, and not in the last half second.
// cutscenes::g_skippable (or XBE_SKIPPABLE_CUTSCENES) replaces LT: any button held for a second (all but Start
// and Back on a controller, all but Escape, F1 and the pause and quit keys on the keyboard) skips any cutscene, seen or
// not, still not in the last half second. The widget the ImGui overlay draws (cutscenes::Hold) fills as it is held.
// Mode 0x21 skips on a button of its own and keeps its test.
bool cutscenes::g_skippable;

namespace {

constexpr double kSkipHold = 1.0;
std::atomic<float> g_hold_progress{0.0f};
std::atomic<int64_t> g_hold_seen{INT64_MIN};  // steady-clock microseconds of the hook's last test

int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// a button other than the pause and quit ones held on any port: a controller's buttons, triggers, d-pad and stick
// clicks, or any key or mouse button
bool SkipButtonHeld() {
    constexpr uint16_t kStartBack = 0x10 | 0x20;
    for (int p = 0; p < input::kPorts; p++) {
        const input::Pad pad = input::Raw(p);
        if (pad.connected) {
            if (pad.buttons & ~kStartBack) return true;
            for (uint8_t a : pad.analog)
                if (a > 64) return true;
        }
        // any key or mouse button (virtual-key codes 1 to 254) but Escape and F1, which open the menu, F10 while
        // it is the debug features' fast forward (display.cpp), and the ones bound to pause or quit
        const bool ff = display::FastForwardEnabled();
        for (int vk = 1; vk < 0xFF; vk++) {
            if (vk == 0x1B || vk == 0x70 || (ff && vk == 0x79)) continue;
            if (!input::KeyDown(p, vk)) continue;
            bool special = false;
            for (int a : {keyboard::kPause, keyboard::kQuit})
                for (int bound : keyboard::g_keys[p][a]) special |= bound == vk;
            if (!special) return true;
        }
    }
    return false;
}

// held for kSkipHold seconds? A button already down when the cutscene began (or the settings menu shut) does not
// count until it is let go
bool SkipHeld() {
    static bool armed = false, running = false;
    static int64_t since = 0;
    const int64_t now = NowUs();
    if (now - g_hold_seen.load() > 250000) armed = running = false;  // the last test was a different cutscene's
    g_hold_seen.store(now);
    const bool down = !ui::Open() && SkipButtonHeld();
    if (!down) {
        armed = !ui::Open();
        running = false;
        g_hold_progress.store(0.0f);
        return false;
    }
    if (!armed) return false;
    if (!running) running = true, since = now;
    const double held = double(now - since) / 1e6;
    g_hold_progress.store(float(std::min(held / kSkipHold, 1.0)));
    if (held < kSkipHold) return false;
    armed = running = false;  // the next cutscene wants a fresh press
    g_hold_progress.store(0.0f);
    return true;
}

}  // namespace

float cutscenes::Hold() {
    return NowUs() - g_hold_seen.load() <= 250000 ? g_hold_progress.load() : 0.0f;
}

X86_EXTERN_FUNC(__imp__sub_0004FF00);
X86_FUNC(sub_0004FF00) {
    static const bool env = diag::Env("XBE_SKIPPABLE_CUTSCENES") != nullptr;
    using kernel::R32;
    uint32_t mode = R32(0x7FA1F8);
    if ((env || cutscenes::g_skippable) && mode != 0x21) {
        // the "no skipping" flag; the last half second is not skippable
        float fps;
        std::memcpy(&fps, base + 0x7F9F5C, 4);
        int32_t now = int32_t(R32(0x76F0F8 + ctx.edi * 4)), end = int32_t(R32(0x76F0E8 + ctx.edi * 4));
        const bool allowed = !base[0x7655F7] && now + int32_t(fps) / 2 < end;
        kernel::Return(ctx, allowed && SkipHeld() ? 1 : 0, 0);
        return;
    }
    __imp__sub_0004FF00(ctx, base);
}

// 0x501F0 steps a cutscene slot's clock (esi the slot): [0x76F0F8] its frame, [0x76F0F0] the last, the commands
// between handed on (0x56050). A cutscene that starts part way in (its start frame [0x7655F4], Birdy's in the
// training level at 180) hands on what lies before its start on its first step: while [0x76F0D8] (set once its
// commands were first handed on) is clear and the last frame is the start, a clock that has left the start makes the
// last -1, so the first window (-1, now] holds them. Above 30 the first step is a frame of 1/60 s, and seconds * 60
// can land a hair under the next whole frame (3.0 + 0.01666 -> 180.9999 -> 180): the clock had not left the start,
// the window was empty, and Birdy's scene lost its voice stream (command 0xB at frame 175) and with it the lip sync.
// The last is made -1 then too.
//
// The clock's frame is trunc(fps [0x7F9F5C] * seconds [0x847118]), the seconds summing each frame's measured time
// ([0x7FA21C]). At 60 a frame is about one of the clock's, and the measured times jitter, so the frame stepped 1, 0, 2
// as the seconds landed either side of a whole frame: what the tracks move held still for a frame and caught up the
// next (Conker falling into the pit in the waterfall cave, captures 123844/123852: frames 1687, 1691, 1696, 1705,
// 1708 still). Above 30 the frame steps by the frame's ticks ([0x7FA20C], evened with their remainder carried,
// display.cpp) instead, at fps / 60 each, kept within a frame of the seconds' (past that it takes theirs again, as
// after a long frame). A clock held (a voice stream preparing: the seconds don't move) holds it too.
// XBE_CUT_CLOCK=0 leaves the game's; XBE_CUT_CLOCK_TRACE=1 logs each step
namespace {
struct EvenClock {
    bool on = false;
    double at = 0;  // the frame, with its fraction: half way between whole frames when taken from the seconds
};
EvenClock g_even_clock[2];

void StepEvenClock(uint32_t slot, float secs_before, uint8_t* base) {
    using kernel::R32;
    static const bool off = [] {
        const char* e = diag::Env("XBE_CUT_CLOCK");
        return e && *e == '0';
    }();
    static const bool trace = [] {
        const char* e = diag::Env("XBE_CUT_CLOCK_TRACE");
        return e && *e && *e != '0';
    }();
    EvenClock& c = g_even_clock[slot];
    // playing, its first commands handed on (the first step's window is the one above), the game at 60
    if (off || base[0x76F0E0 + slot] != 1 || !base[0x76F0D8 + slot] || display::GameRate() <= 30) {
        c.on = false;
        return;
    }
    float secs, fps;
    std::memcpy(&secs, base + 0x847118, 4);
    std::memcpy(&fps, base + 0x7F9F5C, 4);
    if (secs == secs_before) return;  // held
    const int32_t now = int32_t(R32(0x76F0F8 + slot * 4)), last = int32_t(R32(0x76F0F0 + slot * 4));
    const int32_t end = int32_t(R32(0x76F0E8 + slot * 4));
    if (!c.on || last < 0 || !(fps > 0.0f)) {
        c.on = last >= 0 && fps > 0.0f;
        c.at = now + 0.5;
        return;
    }
    const uint32_t ticks = R32(0x7FA20C);
    c.at += double(ticks) * double(fps) / 60.0;
    int32_t even = int32_t(std::floor(c.at));
    const bool resync = std::abs(even - now) > 1;
    if (resync) {
        c.at = now + 0.5;
        even = now;
    }
    even = std::min(std::max(even, last), end);
    if (trace)
        LOGR("cutscene clock: slot %u secs %.4f, game's frame %d, even %d (last %d, ticks %u)%s", slot, secs, now, even,
             last, ticks, resync ? ", taken from the seconds" : "");
    kernel::W32(0x76F0F8 + slot * 4, uint32_t(even));
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_000501F0);
X86_FUNC(sub_000501F0) {
    using kernel::R32;
    const uint32_t slot = ctx.esi;
    float secs_before;
    std::memcpy(&secs_before, base + 0x847118, 4);
    __imp__sub_000501F0(ctx, base);
    if (slot > 1) return;
    StepEvenClock(slot, secs_before, base);
    if (base[0x76F0E0 + slot] != 1 || base[0x76F0D8 + slot]) return;
    const uint32_t start = kernel::R16(0x7655F4);
    if (R32(0x76F0F0 + slot * 4) == start && R32(0x76F0F8 + slot * 4) == start)
        kernel::W32(0x76F0F0 + slot * 4, 0xFFFFFFFFu);
}

// 0x52B50 (the slot on the stack) hands the tracks to what they move; a level object (kind 3, its id the byte at
// [0x76EF2C + slot * 4] + entry * 8 + 2, matched against [obj+0xC6] by 0x6ADD0) gets its place cut to whole units,
// (short)(int) of x, y + [+0x38], z, and its matrix built (0x6AD30, the object in edx, the matrix at +0x20). The
// InsideSafe platform rose and sank in unit steps under its roll. Above 30 the part the cut dropped is kept per object
// and added to the matrix's translation whenever 0x6AD30 builds it at that place while the cutscene plays. (Its roll,
// angles the tracks read at whole frames of a jittery clock, looked smooth already: reading them at an even frame
// was tried and made no difference.)
namespace {
struct CutFraction {
    int16_t pos[3];
    float frac[3];
};
std::unordered_map<uint32_t, CutFraction> g_cut_fractions;
bool CutscenePlaying() { return kernel::g_base[0x76EC82] == 1 || kernel::g_base[0x76F0E0] == 1; }
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00052B50);
X86_FUNC(sub_00052B50) {
    using kernel::R32;
    const uint32_t slot = R32(ctx.esp + 4);
    __imp__sub_00052B50(ctx, base);
    if (display::GameRate() <= 30 || slot > 1) return;
    const uint32_t count = base[0x76EF28 + slot];
    const uint32_t entries = R32(0x76E884 + slot * 4), kinds = R32(0x76EF2C + slot * 4);
    const uint32_t objs = R32(0x8471B8), nobjs = std::min(R32(0x76FD10), 4096u);
    if (!entries || !kinds || !objs || count > 30) return;
    for (uint32_t i = 0; i < count; i++) {
        if (kernel::R16(kinds + i * 8) != 3) continue;
        const uint8_t id = base[kinds + i * 8 + 2];
        if (!id) continue;
        uint32_t o = 0;
        for (uint32_t k = 0; k < nobjs && !o; k++)
            if (base[objs + k * 0x150 + 0xC6] == id) o = objs + k * 0x150;
        if (!o) continue;
        float e[17];
        std::memcpy(e, base + entries + i * 0x44, sizeof e);
        const float exact[3] = {e[0], e[1] + e[14], e[2]};
        CutFraction f;
        bool placed = true;
        for (uint32_t k = 0; k < 3; k++) {
            f.pos[k] = int16_t(kernel::R16(o + 0x14 + 2 * k));
            f.frac[k] = exact[k] - float(f.pos[k]);
            if (!(std::fabs(f.frac[k]) < 1.0f)) placed = false;  // not this entry's place (its track not running)
        }
        if (placed) g_cut_fractions[o] = f;
    }
}

// The throne intro's last shot (ThroneRoom, level 24) looks at the castle doors as they close: level objects 1 and 2,
// hinged at (-256, -600, 950) and (216, -600, 950), their yaw [+8] swung by the cutscene from +-90 (open) to +-180
// (clock 7152..7400 of 7700). The shot was framed for 4:3: closed, the doors span some 1.125 of a 4:3 frame's width,
// so a wider frame shows the empty wall past their edges. Above that each door's matrix moves along the camera's
// view axis toward it, until the doors fill the frame's width (with a little to spare).
// Moving along the view axis rather than toward the camera keeps the two doors in one plane, meeting in the middle.
namespace {
void IntroDoors(uint32_t o, uint32_t m, uint8_t* base) {
    using kernel::R32;
    if (R32(0x7FA1F8) != 24 || !CutscenePlaying()) return;
    const uint32_t objs = R32(0x8471B8);
    if (!objs || (o != objs + 0x150 && o != objs + 2 * 0x150)) return;
    const int16_t x = int16_t(kernel::R16(o + 0x14)), y = int16_t(kernel::R16(o + 0x16)),
                  z = int16_t(kernel::R16(o + 0x18));
    if (y != -600 || z != 950 || (x != -256 && x != 216)) return;
    constexpr float kDoorsWide = 1.125f, kSpare = 1.08f;  // the closed doors' width over a 4:3 frame's; a margin
    const float s = app::FrameAspect() / (4.0f / 3.0f) / kDoorsWide * kSpare;
    if (!(s > 1.0f)) return;
    float yaw;
    std::memcpy(&yaw, base + o + 8, 4);
    const uint32_t camera = R32(0x84B868);  // its view at +0x10: 4x4, row vectors, view z in column 2
    if (!camera) return;
    float v[16], t[3];
    std::memcpy(v, base + camera + 0x10, sizeof v);
    std::memcpy(t, base + m + 0x30, sizeof t);
    const float axis[3] = {v[2], v[6], v[10]};
    const float len = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
    if (!(len > 1e-6f) || !std::isfinite(len)) return;
    // the hinge's depth in view space, unscaled; taking (1 - 1/s) of it off brings the door to 1/s the distance
    const float depth = (t[0] * axis[0] + t[1] * axis[1] + t[2] * axis[2] + v[14]) / len;
    // the whole shot, the doors open before they swing and the camera pulling back from about 300 to 373 units
    // (XBE_DOOR_TRACE): the camera looking at them square on (along -z), close, between them. Open, the doors moved
    // in stand at the frame's sides as walls; moved only as they swung, a 21:9 or 32:9 frame saw past the doorway's
    // frame until they had. A shot from down the hall is left as it is
    float eye[3];
    for (uint32_t r = 0; r < 3; r++) eye[r] = -(v[12] * v[r * 4] + v[13] * v[r * 4 + 1] + v[14] * v[r * 4 + 2]);
    if (!(axis[2] / len < -0.95f) || !(std::fabs(depth) < 450.0f) || !(std::fabs(eye[0] + 20.0f) < 150.0f)) return;
    const float move = depth * (1.0f - 1.0f / s);
    if (!std::isfinite(move)) return;
    // XBE_DOOR_TRACE=1: each move, with the camera's place (minus its offset through the view's rows) and its axis
    static const bool trace = diag::Env("XBE_DOOR_TRACE") != nullptr;
    if (trace) {
        LOGR("doors: clock %d obj %u yaw %.2f s %.3f depth %.1f move %.1f at %.1f %.1f %.1f eye %.1f %.1f %.1f "
             "axis %.3f %.3f %.3f (len %.3f) cam %08X",
             int32_t(R32(0x76F0F8)), (o - objs) / 0x150, double(yaw), double(s), double(depth),
             double(move), double(t[0]), double(t[1]), double(t[2]), double(eye[0]), double(eye[1]), double(eye[2]),
             double(axis[0] / len), double(axis[1] / len), double(axis[2] / len), double(len), camera);
    }
    for (uint32_t k = 0; k < 3; k++) t[k] -= axis[k] / len * move;
    std::memcpy(base + m + 0x30, t, sizeof t);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0006AD30);
X86_FUNC(sub_0006AD30) {
    const uint32_t o = ctx.edx, m = kernel::R32(ctx.esp + 4);
    __imp__sub_0006AD30(ctx, base);
    IntroDoors(o, m, base);
    if (g_cut_fractions.empty()) return;
    if (!CutscenePlaying()) {
        g_cut_fractions.clear();
        return;
    }
    const auto it = g_cut_fractions.find(o);
    if (it == g_cut_fractions.end()) return;
    for (uint32_t k = 0; k < 3; k++)
        if (int16_t(kernel::R16(o + 0x14 + 2 * k)) != it->second.pos[k]) return;  // moved since
    for (uint32_t k = 0; k < 3; k++) {
        float t;
        std::memcpy(&t, base + m + 0x30 + 4 * k, 4);
        t += it->second.frac[k];
        std::memcpy(base + m + 0x30 + 4 * k, &t, 4);
    }
}

// 0x1A9540: draws one grass patch (a node renderer, [patch+0x5C] its fade). A patch at full strength binds the wind
// program (handle at 0x6B89A4: blades bend with time and away from the player, by (1 - v)^2 up the blade); a fading
// one binds a plain transform (0x6B89DC) and fades it with the texture factor and a scaled alpha reference. The two
// declarations read the same stride 12 vertices, the texture coordinate as v7 or v2, and share their constants, so
// grass::g_wind (or XBE_GRASS_WIND=0 off) hands the fading patches the wind program too: only the handle the
// fading path reads changes, for this call, and the rest of its fade stays as it is.
bool grass::g_wind;

X86_EXTERN_FUNC(__imp__sub_001A9540);
X86_FUNC(sub_001A9540) {
    static const char* env = diag::Env("XBE_GRASS_WIND");
    constexpr uint32_t kWind = 0x6B89A4, kFade = 0x6B89DC;
    uint32_t wind = kernel::R32(kWind), fade = kernel::R32(kFade);
    if (!(env ? env[0] != '0' : grass::g_wind) || !wind) {
        __imp__sub_001A9540(ctx, base);
        return;
    }
    kernel::W32(kFade, wind);
    __imp__sub_001A9540(ctx, base);
    kernel::W32(kFade, fade);
}

// The patch's detail, in 0x1A9540: d its distance from the player ([esp+0x20] at 0x1A95DD), past 2500 it isn't drawn;
// to 800 it draws all [patch+0x60] blades at full strength; past that f = 1 - (d - 800) / 1700 is both its fade
// (alpha f * 255 at [patch+0x5C], with the plain program) and the share of its blades drawn ([patch+0x64], at least
// 1). grass::g_max_lod draws them all; without grass::g_fade a patch is solid (alpha 255) and drawn however far,
// its d held at the 2500 ([0x649234]) past which it would be culled; with both, every patch is drawn as a near one.
bool grass::g_max_lod;
bool grass::g_fade;

// [[hook]] at 0x1A95DD, before d is weighed
void ConkerGrassNear(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (grass::g_fade) return;
    if (grass::g_max_lod) {
        kernel::W32(ctx.esp + 0x20, 0);  // 0.0f
        return;
    }
    const uint32_t cull = kernel::R32(0x649234);
    if (std::bit_cast<float>(kernel::R32(ctx.esp + 0x20)) > std::bit_cast<float>(cull))
        kernel::W32(ctx.esp + 0x20, cull);
}

// [[hook]] at 0x1A968F, where the near and fading paths join with the count and alpha set
void ConkerGrassFull(X86Context& ctx, uint8_t* base) {
    (void)base;
    grass::Update();
    if (grass::g_max_lod) kernel::W32(ctx.ebx + 0x64, kernel::R32(ctx.ebx + 0x60));
    if (!grass::g_fade) kernel::G<uint8_t>(ctx.ebx + 0x5C) = 0xFF;
}

// 0x81FC0 (edi the object, its player's index, and where it writes the shells' length scale): how many fur shells an
// object draws ([0x750340], run by 0x3F0270). Most take R = 1000 (type 0x6D 3000) and at most 8; past 0.4 R the count
// falls linearly from that to 1, all but the skin gone by R plus a share for the model's own count. Closer, the full
// count, and the length scale grows from 0.5 at 100 to 1 at 0.4 R. A few types and levels return a fixed count first.
// fur::g_distant (or XBE_FUR_DISTANT=0 off) weighs a farther object as at 0.4 R: every shell, at full length.
bool fur::g_distant;

// A player's fur shells (0x80322 in 0x7FB00, Rodent and the others drawn as players) leave the alpha test to whatever
// drew before them: Rodent's material sets neither the compare nor the reference, so in the throne room's close-up of
// him a prop's "greater than 229" cut every strand down to its densest texels, spots on bare skin, while in the rain
// the "16 or more" left there drew the whole coat; the original does the same, hidden at 480p. An object's shells
// (0x78460) get a reference of 10; the furry materials that set their own (Conker's) use "10 or more". The player's
// get that too, through the game's own setter (0x537990: ecx the method, edx the value), before the shells' push
// buffer runs, so a material that sets its own still does.
X86_EXTERN_FUNC(sub_00537990);
// [[hook]] at 0x80358, after the shells' stencil enable
void ConkerFurAlphaTest(X86Context& ctx, uint8_t* base) {
    const uint32_t ecx = ctx.ecx, edx = ctx.edx, eax = ctx.eax;
    ctx.ecx = 0x4033C, ctx.edx = 0x206;  // NV097_SET_ALPHA_FUNC: greater or equal
    X86_PUSH32(0x80358u);
    sub_00537990(ctx, base);
    ctx.ecx = 0x40340, ctx.edx = 10;  // NV097_SET_ALPHA_REF
    X86_PUSH32(0x80358u);
    sub_00537990(ctx, base);
    ctx.ecx = ecx, ctx.edx = edx, ctx.eax = eax;
    fur::TagShells(ctx.ebx);  // ebx the player, as since 0x802F5
}

// An object's fur shells (0x78460, ebx the object, as 0x81FC0 took it in edi): who is drawn, before the shells' state
// and push buffer. The player's are tagged in ConkerFurAlphaTest
// [[hook]] at 0x78460, after the shell count
void ConkerFurTag(X86Context& ctx, uint8_t* base) {
    (void)base;
    fur::TagShells(ctx.ebx);
}

// not in a multiplayer match ([0x7819D5]): a match's players are all furry and all drawn with their full model
// (characters::g_max_lod), so every shell on every far player cost the render thread its 60 FPS in a busy fight
// (log 2026-11-23: some 3000 draws a frame). [0x76F0E0] is a cutscene playing, not a match: tested here, it left the
// Bull Paddock cow of cutscene 3 bare at 1197 (XBE_FUR_TRACE, 2026-12-01)
static bool FurDistant() {
    static const char* env = diag::Env("XBE_FUR_DISTANT");
    return env ? env[0] != '0' : fur::g_distant && !kernel::G<uint8_t>(0x7819D5);
}

// [[hook]] at 0x8210C, xmm0 the object's distance from the player and xmm3 R
void ConkerFurDistant(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (!FurDistant()) return;
    ctx.xmm[0].f[0] = std::min(ctx.xmm[0].f[0], ctx.xmm[3].f[0] * 0.4f);
}

// Beach Bloodbath (level 4, outside a cutscene [0x76F0E0]) draws its CombatSquirrels (type 0x58) with at most 4
// shells (esi, 16 elsewhere, then capped at 8) at half length ([esp+0xC], 0.5 for 1.0, multiplied into the length
// scale at 0x82248), so a beach full of them ran on an Xbox: thin cheeks, no fur on the eyebrows, where the same model
// in the bar (level 29) has its full coat. fur::g_distant gives them that back
// [[hook]] at 0x82071, after that case; ebx the level, edx the type
void ConkerFurBeach(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (!FurDistant() || kernel::G<uint8_t>(0x76F0E0) || ctx.ebx != 4 || ctx.edx != 0x58) return;
    ctx.esi = 0x10;
    kernel::W32(ctx.esp + 0xC, 0x3F800000u);  // 1.0f
}

// 0x7F1E0 (edi the player in [0x84A5F8], 0x6D0 each, the viewport's index at [esp+0x28]) picks the model a player
// or bot is drawn with, of the [player+0x510] in its list at [player+0x50C]: its distance from the viewport's camera,
// weighed by the field of view, under 1000 the full model (0), under 5300 the middle one, past that the far blob
// (500 and 730 outside multiplayer), then a few cases that force the full one. At 0x7F452 the pick in ebx is clamped
// to the list and stored at [player+0x3A8], which the draw (0x7FB00), its skeleton ([player+0x4EC]) and the effects
// that skip coarse models ([0x7819D5], 0x822B0) read. characters::g_max_lod picks the full model always.
bool characters::g_max_lod;

// characters::g_smooth_animation: the refresh pacing and animation skips below run every player every frame
bool characters::g_smooth_animation;

// The Heist's Berri (BeriMatrix, model id 151 at [player+0x68]): her face texture is two frames on the disc, the
// clean atlas and the one with her nose bleeding (every Bank level's package), and her material animates it: a
// ping-pong texture animation (record +0x54 mode 2, +0x44 two frames, +0x48 rate 2, +0x4C length 1, speed +0x1C 0.5),
// so the bleed showed for a second every other second. Through the bank's opening cutscene (BankEntrance via setup
// 175) the record is held: speed 0, its time +0xC at the value it was built with (+0x60, 0.25: frame 0). Entered any
// other way (176, after the cutscene, or a warp) nothing holds it, the original's bug too. A held record is what the
// cutscene leaves, so each such record of hers still running when first stepped in a level gets that state once;
// whatever the game does to it after is left alone.
// 0x2DEEF0 (ecx the player) steps a character's shader animations: per part ([player+0x511] of them, at least one)
// a list at [player+0x4D8 + part*4] of (count, lists), each list (count, records of 0x78 bytes, instance)
// [[hook]] at 0x2DEEF0
constexpr uint32_t kBeriMatrix = 151;
void ConkerBerriFaceHold(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t player = ctx.ecx;
    if (!player || kernel::R32(player + 0x68) != kBeriMatrix) return;
    static std::unordered_set<uint32_t> seen;  // records already looked at in this level
    static uint32_t level = ~0u;
    if (const uint32_t now = kernel::R32(0x7FA1F8); now != level) level = now, seen.clear();
    const uint32_t parts = std::max<uint32_t>(kernel::G<uint8_t>(player + 0x511), 1);
    for (uint32_t part = 0; part < parts && part < 8; part++) {
        const uint32_t outer = kernel::R32(player + 0x4D8 + part * 4);
        if (!outer) continue;
        const uint32_t lists = kernel::R32(outer), list_ptrs = kernel::R32(outer + 4);
        for (uint32_t l = 0; l < lists && l < 16; l++) {
            const uint32_t list = kernel::R32(list_ptrs + l * 4);
            if (!list) continue;
            const uint32_t count = kernel::R32(list), recs = kernel::R32(list + 4);
            for (uint32_t i = 0; i < count && i < 16; i++) {
                const uint32_t r = recs + i * 0x78;
                if (!seen.insert(r).second) continue;
                // the bleed's animation: two frames, ping-pong, running
                if (kernel::R32(r + 0x44) != 2 || kernel::R32(r + 0x54) != 2 || kernel::R32(r + 0x1C) == 0) continue;
                kernel::W32(r + 0x1C, 0);                      // speed
                kernel::W32(r + 0x0C, kernel::R32(r + 0x60));  // time as built
                kernel::W32(r + 0x50, 1);                      // direction
                kernel::W32(r + 0x5C, 0);                      // frame
                LOGI("characters: Berri's face animation %08X held on its clean frame", r);
            }
        }
    }
}

// [[hook]] at 0x7F452, before the clamp
void ConkerCharacterLod(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (characters::g_max_lod) ctx.ebx = 0;
}

// 0x80DA0 (ebp a character in [0x84A5F8], ebx the view) hides a character out of a view's sight: outside its frustum at
// once, and past the character's range, [+0xCA], by fading it out (its opacity in the view, [+0xC7 + view], 25 of 255
// a tick), and in again as it is back within it. The range is its model's own in the table 0x2B34D0 reads (3000 for
// most that have one), or its spawn's (0x2B4150), 2000 to 9000 in the story's levels, whose far plane is at 150000: a
// character walked up to popped in in plain view. 0 is no range at all, which the game itself takes through cutscenes
// ([0x76EC82], [0x76F0E0]). characters::g_draw_distance is times the range, 0 none. The menus (levels 29 and 70,
// where 0x2B4150 gives everyone 1000) keep theirs.
uint32_t characters::g_draw_distance = 1;

// [[hook]] at 0x80DD9, the range just read into ecx
void ConkerCharacterRange(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t level = kernel::R32(0x7FA1F8);
    if (level != 29 && level != 70) ctx.ecx *= characters::g_draw_distance;
}

// A weapon's locators (0x1A81B0: eax the player, ebx the place out, the locator's index in the names at 0x6B8CF8:
// the barrel, its base, the cartridge, its base, the laser sight) are its model's nodes placed by the weapon's bone
// matrices in the level's space ([[weapon+0xC4]]+0xC, 64 bytes a bone, rows x y z then the place; v' = v M), the
// weapon being the player's attachment [esp+0xC] (0x1A8720). With the far model ([player+0x3A8] 2 or more) the
// weapon isn't posed, so the game leaves them out ([esp+0x18] 0) and puts the locator by the player's own matrix (its
// record's first 64 bytes, at its feet): the sniper's laser started from the ground. While a player is drawn nearer,
// its weapon's matrices are kept here relative to the player's (M_bone inverse(M_player)); drawn far, they are made
// again from the player's matrix now and handed to the game in their place. A player never seen near with this
// weapon takes the last pose seen of its model on anyone; one never seen at all keeps the game's way.
namespace {
using Mat = std::array<float, 16>;
Mat ReadMat(uint32_t va) {
    Mat m;
    std::memcpy(m.data(), kernel::HostPtr(va), 64);
    return m;
}
Mat MulMat(const Mat& a, const Mat& b) {
    Mat r{};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            for (int k = 0; k < 4; k++) r[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
    return r;
}
// inverse of an affine matrix in this layout (rows x y z, then the place; last column 0 0 0 1); false if singular
bool InvertAffine(const Mat& m, Mat& r) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    const float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const float det = a * A + b * B + c * C;
    if (std::fabs(det) < 1e-12f) return false;
    const float k = 1.0f / det;
    r = {A * k, -(b * i - c * h) * k, (b * f - c * e) * k, 0,
         B * k, (a * i - c * g) * k, -(a * f - c * d) * k, 0,
         C * k, -(a * h - b * g) * k, (a * e - b * d) * k, 0,
         0, 0, 0, 1};
    const float tx = m[12], ty = m[13], tz = m[14];
    for (int j = 0; j < 3; j++) r[12 + j] = -(tx * r[j] + ty * r[4 + j] + tz * r[8 + j]);
    return true;
}
struct HeldWeapon {
    uint32_t weapon = 0, model = 0, bones = 0;
    std::vector<Mat> rel;  // each bone's matrix over the player's
};
std::unordered_map<uint32_t, HeldWeapon> g_held_weapons;  // by player record
std::unordered_map<uint32_t, HeldWeapon> g_held_models;   // by the weapon's model, whoever held it last
constexpr uint32_t kMaxWeaponBones = 32;
}  // namespace

// [[hook]] at 0x1A826A, the weapon's model ([esp+0x10]), bone matrices ([esp+0x18]) and skeleton (eax the node, 0
// none: [node+0x30] bones) found; edi the player
void ConkerFarWeaponLocator(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t player = ctx.edi, weapon = kernel::R32(ctx.esp + 0xC), node = ctx.eax;
    if (!player || !weapon || !node || !kernel::R32(player + 0x3C8)) return;
    const uint32_t model = kernel::R32(ctx.esp + 0x10), bones = std::min(kernel::R32(node + 0x30), kMaxWeaponBones);
    const uint32_t mats = kernel::R32(ctx.esp + 0x18);
    if (!bones) return;
    const uint8_t lod = kernel::G<uint8_t>(player + 0x3A8);
    const Mat pm = ReadMat(player);
    if (lod < 2) {
        Mat inv;
        if (!mats || !mem::IsCommitted(mats) || !mem::IsCommitted(mats + bones * 64 - 1) || !InvertAffine(pm, inv))
            return;
        HeldWeapon& h = g_held_weapons[player];
        h.weapon = weapon, h.model = model, h.bones = bones;
        h.rel.resize(bones);
        for (uint32_t b = 0; b < bones; b++) h.rel[b] = MulMat(ReadMat(mats + b * 64), inv);
        g_held_models[model] = h;
        return;
    }
    if (mats) return;
    const HeldWeapon* held = nullptr;
    if (const auto it = g_held_weapons.find(player);
        it != g_held_weapons.end() && it->second.weapon == weapon && it->second.model == model && it->second.bones == bones)
        held = &it->second;
    else if (const auto m = g_held_models.find(model); m != g_held_models.end() && m->second.bones == bones)
        held = &m->second;
    if (!held) return;
    static uint32_t buffer = 0;
    if (!buffer) buffer = mem::AllocHostSystem(kMaxWeaponBones * 64, 64);
    if (!buffer) return;
    for (uint32_t b = 0; b < bones; b++) {
        const Mat m = MulMat(held->rel[b], pm);
        std::memcpy(kernel::HostPtr(buffer + b * 64), m.data(), 64);
    }
    kernel::W32(ctx.esp + 0x18, buffer);
}

// The multiplayer classes' models, by id: four a class, registered by the frontend as it lists the classes (0x234840,
// names at 0x6A58F0): "Multi\<class>" the full one in a match, then "MultiFrontend\<class>" character select's,
// "MultiLOD\<class>" and "MultiLOD2\<class>", e.g. the WWII grunt's 0x1C5..0x1C8. A player's list ([player+0x50C])
// holds the full, middle and far ones. Character select's is finer for the squirrels, the only one with fur on the
// body and head (the match's only on the tail or hair), and for some Tediz (the Future ones, the WWII grunt).
// characters::g_menu_models draws a class's character select model in a match for its full one, either side's, the
// WWII classes' and the Future ones'.
bool characters::g_menu_models;

// a model's name, "" without one
static std::string ModelName(uint32_t id) {
    std::string out;
    if (id >= 0x205) return out;
    const uint32_t name = kernel::R32(0x6A58F0 + 4 * id);
    if (name < 0x10000) return out;
    for (uint32_t i = 0; i < 80; i++) {
        const char c = kernel::G<char>(name + i);
        if (!c) break;
        out += c;
    }
    return out;
}

// a class's full model (a squirrel's or a Tedi's), the one after it character select's
static bool HasMenuModel(uint32_t full) {
    return ModelName(full).rfind("Multi\\Combat", 0) == 0 && ModelName(full + 1).rfind("MultiFrontend\\", 0) == 0;
}

// the menu models asked for since the latest level change. Game thread
static std::vector<uint32_t> g_menu_requested;

// A match's level load takes a handle on each package it needs (0x63680, esi the handle, its name at +0xC: the
// level's, and its era's six classes of each side, aid\zpackage\Characters\Multi\<class>\default.rbm), then queues its
// load (0x5E5A0) on the loader the level load drains before players spawn. A class's character select model is in
// a package of its own (Characters\MultiFrontend\<class>), loaded by character select alone and released at each
// level change (0x863E0 releases the frontend's nodes, [0x84722C]): in a match it was gone, and a model whose package
// isn't in loads as an empty stand-in (0x99EF0's 0x75DB48), which the joint hits (0x2D06B0) read through, a crash.
// So as the match takes a class's package, its character select model is asked for as the frontend asks
// for a model (0x99CF0, eax the model: a node on the frontend's list, 0x99AD0, its load queued with 0x5E5A0), which
// the next level change releases with the rest of that list
X86_EXTERN_FUNC(sub_00099CF0);

// [[hook]] at 0x636AF, esi the handle, its resource found or made
void ConkerMenuPackages(X86Context& ctx, uint8_t* base) {
    if (!characters::g_menu_models) return;
    char name[160];
    uint32_t n = 0;
    for (; n + 1 < sizeof(name); n++) {
        const char c = kernel::G<char>(ctx.esi + 0xC + n);
        if (!c) break;
        name[n] = c;
    }
    name[n] = 0;
    static const char kPackage[] = "\\zpackage\\Characters\\Multi\\Combat";
    const char* at = strstr(name, kPackage);
    if (!at) return;
    const char* cls = at + sizeof("\\zpackage\\Characters\\Multi\\") - 1;
    const char* end = strchr(cls, '\\');
    const std::string want = "MultiFrontend\\" + std::string(cls, end ? size_t(end - cls) : strlen(cls));
    uint32_t model = 0;
    for (uint32_t id = 1; id < 0x205 && !model; id++)
        if (ModelName(id) == want && HasMenuModel(id - 1)) model = id;
    if (!model || std::find(g_menu_requested.begin(), g_menu_requested.end(), model) != g_menu_requested.end()) return;
    const X86Context saved = ctx;
    ctx.eax = model;
    X86_PUSH32(0x636AFu);
    sub_00099CF0(ctx, base);
    ctx = saved;
    g_menu_requested.push_back(model);
    LOGI("models: level %u loads %s (%u) too", kernel::R32(0x7FA1F8), want.c_str(), model);
}

// An actor's models (0x2B4250, ebx its type, a model: the names at 0x6A58F0) are asked for with 0x99CF0, then one
// instance each of its parts ([[ebp+0x50C]], 0x86440, edi the type) is made and its read awaited (0x9A490). A model
// the level's packages lack is read from aid\zpackage\Characters\<name>\default.rbm; with no such folder 0x99CF0
// returns 3 (path not found) and drops it. 0x99EF0 then gives an empty stand-in (0x75DB48) for a part that isn't the
// type, but builds the type's own model regardless, whose read failed, and 0x9A560 sends that to the missing-data
// screen 0x1F04F0, which never returns: It's War's falling Bomb (BeachRunup's Countdown, BeachEscape's script, type
// and model 77) froze the game (issue #15). The part goes without an instance, as 0x2B4250 allows: the actor and
// its script run on, unseen
static uint32_t g_absent_type = 0xFFFF;

// [[hook]] at 0x2B428E, 0x99CF0's status for the actor's type (ebx) in eax
void ConkerActorModelAsked(X86Context& ctx, uint8_t* base) {
    (void)base;
    constexpr uint32_t kPathNotFound = 3;
    g_absent_type = ctx.eax == kPathNotFound ? ctx.ebx : 0xFFFF;
    if (g_absent_type == 0xFFFF) return;
    static uint32_t logged = 0;
    if (logged++ < 8)
        LOGR("models: level %u has no %s (%u), its actor goes without it", kernel::R32(0x7FA1F8),
             ModelName(g_absent_type).c_str(), g_absent_type);
}

// 0x86440 (eax the model, edi the actor's type): an instance of the model, 0 without one
X86_EXTERN_FUNC(__imp__sub_00086440);
X86_FUNC(sub_00086440) {
    if (g_absent_type != 0xFFFF && ctx.eax == g_absent_type && ctx.edi == g_absent_type) {
        kernel::Return(ctx, 0, 0);
        return;
    }
    __imp__sub_00086440(ctx, base);
}

// A level's start (0x2A9852..0x2A986A) empties the instance list ([0x847230]) and the frontend's list ([0x847228] its
// head: +4 the first node, each node +0 the one before, +4 the one after) without releasing them. The match's level
// load has asked for the menu models by then (ConkerMenuPackages), so their nodes were dropped there, never released at
// the level change (0x863E0) and their packages never freed: some 3.6 MB of the 34 MB GPU heap a match, until a later
// level's Asset_GPUAlloc found too little and the game rebooted itself on the out of memory error (0x1F05D0, unless
// DontRebootOnException.txt is there; a Future map after a WWII one, 8.6 MB asked with 6.6 MB free). When every node
// on the list is a menu model's, the list is put back after it
static uint32_t g_kept_list[2];
static bool g_keep_list;

// [[hook]] at 0x2A9852, the level's start, before the lists are emptied
void ConkerMenuKeepList(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    g_keep_list = false;
    const uint32_t first = kernel::R32(0x84722C);
    if (!characters::g_menu_models || g_menu_requested.empty() || first < 0x10000) return;
    int n = 0;
    for (uint32_t node = first; node; node = kernel::R32(node + 4), n++) {
        if (node < 0x10000 || n > 64) return;
        if (std::find(g_menu_requested.begin(), g_menu_requested.end(), kernel::R32(node + 8)) == g_menu_requested.end()) {
            LOGR("models: the frontend's list holds %s (%u) at a level's start, the menu models' nodes dropped",
                 ModelName(kernel::R32(node + 8)).c_str(), kernel::R32(node + 8));
            return;
        }
    }
    g_kept_list[0] = kernel::R32(0x847228), g_kept_list[1] = first;
    g_keep_list = true;
}

// [[hook]] at 0x2A9870, after them
void ConkerMenuKeptList(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    if (!g_keep_list) return;
    g_keep_list = false;
    kernel::W32(0x847228, g_kept_list[0]);
    kernel::W32(0x84722C, g_kept_list[1]);
}

// The physical heap the game's GPU assets come from (Asset_GPUAlloc, 0x63230, by 0x2AF430): made at 0x2AED70, at
// [0x84A188], 0x2070000 bytes; a debug display (0x9B27B) shows 9 words of it from +0x28, +0x30 its used bytes and
// +0x34 its free ones. Logged with the game's count of live allocations ([0x7FA4B4])
static void LogGpuHeap(const char* when) {
    const uint32_t heap = kernel::R32(0x84A188);
    if (heap < 0x10000) return;
    char words[160];
    int n = 0;
    for (uint32_t i = 0; i < 9; i++)
        n += std::snprintf(words + n, sizeof(words) - size_t(n), " %08X", kernel::R32(heap + 0x28 + 4 * i));
    LOGR("gpu heap: %s, level %u, live allocations %u, stats%s", when, kernel::R32(0x7FA1F8), kernel::R32(0x7FA4B4),
         words);
}

// [[hook]] at 0x1F05D0, the game's out of memory error (cdecl: the size, the allocation's tag), which reboots it
void ConkerOutOfMemory(X86Context& ctx, uint8_t* base) {
    (void)base;
    const uint32_t tag = kernel::R32(ctx.esp + 8);
    std::string name;
    for (uint32_t i = 0; tag >= 0x10000 && i < 64; i++) {
        const char c = kernel::G<char>(tag + i);
        if (!c) break;
        name += c;
    }
    LOGR("out of memory: %u bytes for %s", kernel::R32(ctx.esp + 4), name.c_str());
    LogGpuHeap("out of memory");
}

// [[hook]] at 0x8643D, the end of 0x863E0, the frontend's nodes released: those asked for with them
void ConkerMenuReset(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    g_menu_requested.clear();
}

// A player's setup (0x2B3260..) makes a copy of each of its models' scene for the player ([player+0x4C4 + 4i],
// 0x3ED030's size, 0x2AF0E0, 0x865C0), then its animation controller from the first model's "ndSkeleton" node
// (0x36A60, [player+0x3C4], [player+0x3C8] its handle), and hands that to every model's skeleton (0x2B3510, ebx the
// handle). The animations take only on a controller made on the class's own full model: a menu model first in the
// list stood in its bind pose, as did the class's middle one (2026-11-09). So the list stays the game's, and once
// the controller is handed out the menu model gets its instance (0x86440, eax the model, edi the type), a copy of its
// scene for the player, and the same controller (handed out through slot 0, which then gets the match model back:
// the menu model takes it for the player's draws alone, see MenuDrawn)
X86_EXTERN_FUNC(sub_00086440);
X86_EXTERN_FUNC(sub_003ED030);
X86_EXTERN_FUNC(sub_002AF0E0);
X86_EXTERN_FUNC(sub_000865C0);
X86_EXTERN_FUNC(sub_002B3510);
// XBE_FUR_SURVEY=1 (with fur.cpp's, each furry model's first draw): each level's models, logged at its first player's
// setup, after the level's packages are in. A model is in when its data is in the registry by name, as 0x99EF0 finds
// it: characters\<name> made by 0x5E4E0 (eax 0: into the game's own buffer; cdecl 3, "characters" 0x5F04F4, the
// name), looked up by 0x61ED0 (eax the name, the registry 0x84D458 pushed, popped by it). For the soak test (LT + RT
// + Black on the main menu: every level back to back)
X86_EXTERN_FUNC(sub_0005E4E0);
X86_EXTERN_FUNC(sub_00061ED0);
static void SurveyLevelModels(X86Context& ctx, uint8_t* base) {
    static const bool on = [] {
        const char* e = diag::Env("XBE_FUR_SURVEY");
        return e && *e && *e != '0';
    }();
    static uint32_t last = ~0u;
    const uint32_t level = kernel::R32(0x7FA1F8);
    if (!on || level == last) return;
    last = level;
    const X86Context saved = ctx;
    std::string line;
    int count = 0;
    for (uint32_t id = 0; id < 0x205; id++) {
        const uint32_t name = kernel::R32(0x6A58F0 + 4 * id);
        if (name < 0x10000) continue;
        ctx.eax = 0;
        X86_PUSH32(name);
        X86_PUSH32(0x5F04F4u);
        X86_PUSH32(3u);
        X86_PUSH32(0x2B3368u);
        sub_0005E4E0(ctx, base);
        ctx.esp += 12;
        const uint32_t key = ctx.eax;
        if (key < 0x10000) continue;
        X86_PUSH32(0x84D458u);
        ctx.eax = key;
        X86_PUSH32(0x2B3368u);
        sub_00061ED0(ctx, base);
        if (!ctx.eax) continue;
        line += (count++ ? ", " : "") + std::to_string(id) + " " + ModelName(id);
    }
    ctx = saved;
    LOGR("fur survey: level %u has %d models: %s", level, count, line.c_str());
}

// the players drawn with a character select model: that model, its instance and scene copy, and the match model's
// that slot 0 keeps. Game thread
//
// The game reads slot 0 ([player+0x4B0] instance, [player+0x4C4] scene copy, [player+0x4EC] skeleton node) outside
// the draw too, and expects the class's match model there: the camera took its height from it once after a spawn (with
// the character select model the camera sat 21 units low, the model drawn high against it: F3 captures 164954 and
// 165030; an F10 toggle test, 2026-11-12, put it right for good by holding the match model in slot 0 a moment), and
// effects keep indexes into its locator table ([scene+0x10]: 121 entries for the squirrel grunt's match model, 51
// for its character select one), which read through the other model a joint out of range (a crash at 0xC9356 on a
// class change). So slot 0 keeps the match model, and each draw of the player (0x7FC6E to 0x805A6) has the character
// select model's instance, copy and skeleton node in its place, its parts' shown bits copied by name from the match
// copy first (MirrorParts)
struct MenuDrawn {
    uint32_t model, inst, copy, match_inst, match_copy;
    uint32_t skel, match_skel;  // skeleton nodes ([player+0x4EC])
    std::vector<std::pair<uint16_t, uint16_t>> follow;  // bones following their parents (FollowBones)
    uint32_t level;  // [0x7FA1F8] at the setup
};
static std::unordered_map<uint32_t, MenuDrawn> g_menu_drawn;

// A player's models are released by 0x2B4310 (eax the player, from its teardown at 0x2F58D2): for each of its five
// slots the scene copy ([player+0x4C4 + 4i], 0x75640 with the model's scene), the slot's [player+0x4D8 + 4i], then a
// reference on the instance ([player+0x4B0 + 4i], [inst+8]), the model's data freed with the last. The menu model's
// instance and copy are no slot's, and were never released: 16 copies and instance references a match. So the
// release runs once more for them, alone in slot 0, the player's own slots put back after
X86_EXTERN_FUNC(sub_002B4310);
static void ReleaseMenuModel(X86Context& ctx, uint8_t* base, uint32_t player, const MenuDrawn& d) {
    uint32_t slots[15];
    for (uint32_t i = 0; i < 15; i++) slots[i] = kernel::R32(player + 0x4B0 + 4 * i);
    for (uint32_t i = 0; i < 15; i++) kernel::W32(player + 0x4B0 + 4 * i, 0);
    kernel::W32(player + 0x4B0, d.inst);
    kernel::W32(player + 0x4C4, d.copy);
    const X86Context saved = ctx;
    ctx.eax = player;
    X86_PUSH32(0x2F58D7u);
    sub_002B4310(ctx, base);
    ctx = saved;
    for (uint32_t i = 0; i < 15; i++) kernel::W32(player + 0x4B0 + 4 * i, slots[i]);
    LOGI("models: player %08X releases %s (%u), instance %08X, copy %08X", player, ModelName(d.model).c_str(), d.model,
         d.inst, d.copy);
}

// [[hook]] at 0x2F58D2, a player's teardown about to release its models (0x2B4310); ebp the player
void ConkerMenuRelease(X86Context& ctx, uint8_t* base) {
    const auto it = g_menu_drawn.find(ctx.ebp);
    if (it == g_menu_drawn.end()) return;
    // the game's own release skips the frontend's players' instances (type 0xB, 0x48, none) and ends in the
    // frontend's (level 0x46) with 0x99E50; neither has a menu model
    const uint32_t type = kernel::R32(ctx.ebp + 0x68);
    if (type != 0xFFFF && type != 0x48 && type != 0xB && kernel::R32(0x7FA1F8) != 0x46)
        ReleaseMenuModel(ctx, base, ctx.ebp, it->second);
    g_menu_drawn.erase(it);
}

static std::vector<std::pair<uint16_t, uint16_t>> FollowBones(uint32_t skel, uint32_t match_skel);

// [[hook]] at 0x2B3368, after 0x2B3510; ebp the player
void ConkerMenuSkeleton(X86Context& ctx, uint8_t* base) {
    SurveyLevelModels(ctx, base);
    // set up again without a teardown (a class change in the same level): the menu model it had is released first;
    // one left from another level is dropped, that level's models gone with it
    if (const auto it = g_menu_drawn.find(ctx.ebp); it != g_menu_drawn.end()) {
        if (it->second.level == kernel::R32(0x7FA1F8) && kernel::R32(0x7FA1F8) != 0x46)
            ReleaseMenuModel(ctx, base, ctx.ebp, it->second);
        g_menu_drawn.erase(it);
    }
    if (!characters::g_menu_models) return;
    const uint32_t player = ctx.ebp, list = kernel::R32(player + 0x50C);
    if (list < 0x10000 || kernel::R32(player + 0x4B0) == 0) return;
    const uint32_t full = kernel::R32(list), model = full + 1, type = kernel::R32(player + 0x68);
    if (!HasMenuModel(full)) return;
    if (std::find(g_menu_requested.begin(), g_menu_requested.end(), model) == g_menu_requested.end()) {
        LOGI("models: %s keeps its match model: its character select one isn't loaded", ModelName(full).c_str());
        return;
    }
    const X86Context saved = ctx;
    ctx.eax = model, ctx.edi = type;
    X86_PUSH32(0x2B3368u);
    sub_00086440(ctx, base);
    const uint32_t inst = ctx.eax, data = inst >= 0x10000 ? kernel::R32(inst + 0x24) : 0;
    const uint32_t scene = data >= 0x10000 ? kernel::R32(data + 0x8) : 0;
    if (inst == 0x75DB48 || scene < 0x10000) {
        ctx = saved;
        LOGR("models: %s has no instance (%08X), the match model kept", ModelName(model).c_str(), inst);
        return;
    }
    ctx.ecx = scene;
    X86_PUSH32(0x2B3368u);
    sub_003ED030(ctx, base);
    const uint32_t size = ctx.eax;
    X86_PUSH32(0xFFFFFFFFu);
    X86_PUSH32(0x4B9u);
    X86_PUSH32(0x606AA8u);
    X86_PUSH32(size);
    X86_PUSH32(0x2B3368u);
    sub_002AF0E0(ctx, base);
    ctx.esp += 16;
    const uint32_t copy = ctx.eax;
    if (copy < 0x10000) {
        ctx = saved;
        LOGR("models: no memory for %s's scene (%u bytes), the match model kept", ModelName(model).c_str(), size);
        return;
    }
    X86_PUSH32(copy);
    X86_PUSH32(scene);
    X86_PUSH32(0x2B3368u);
    sub_000865C0(ctx, base);
    ctx.esp += 8;
    const uint32_t match_inst = kernel::R32(player + 0x4B0), match_copy = kernel::R32(player + 0x4C4);
    const uint32_t match_skel = kernel::R32(player + 0x4EC);
    kernel::W32(player + 0x4B0, inst);
    kernel::W32(player + 0x4C4, copy);
    ctx.ecx = player, ctx.ebx = kernel::R32(player + 0x3C8);
    X86_PUSH32(0x2B3368u);
    sub_002B3510(ctx, base);
    ctx = saved;
    const uint32_t skel = kernel::R32(player + 0x4EC);
    // slot 0 keeps the match model between draws
    kernel::W32(player + 0x4B0, match_inst);
    kernel::W32(player + 0x4C4, match_copy);
    kernel::W32(player + 0x4EC, match_skel);
    auto follow = FollowBones(skel, match_skel);
    std::string follows;
    for (const auto& [b, parent] : follow) follows += " " + std::to_string(b) + "<-" + std::to_string(parent);
    g_menu_drawn[player] = {model, inst, copy, match_inst, match_copy, skel, match_skel, std::move(follow), kernel::R32(0x7FA1F8)};
    LOGI("models: player %08X draws %s (%u), instance %08X, scene %08X, bones following their parents:%s", player,
         ModelName(model).c_str(), model, inst, scene, follows.empty() ? " none" : follows.c_str());
}

// A player's draw (0x7FB00, ebx the player) draws its model's scene twice through [0x81BD70]: its solid pieces
// (0x8004D, pass 1), then its see-through ones with no depth written (0x801AE, pass 2). The Tediz Poisoner's
// character select models, both eras', have the helmet see-through, its alpha the texture's (F3 capture 190904,
// draws 1413-1414): drawn in a match for the class's full model (characters::g_menu_models), their pass 2 is drawn
// solid (d3d::OpaqueDraws); the helmet is all that pass has
static bool OpaqueHelmet(uint32_t player) {
    const auto it = g_menu_drawn.find(player);
    if (it == g_menu_drawn.end() || kernel::R32(player + 0x3A8) != 0 || kernel::R32(player + 0x4B0) != it->second.inst)
        return false;
    const uint32_t model = it->second.model;
    static std::unordered_map<uint32_t, bool> poisoner;  // by model
    const auto p = poisoner.find(model);
    if (p != poisoner.end()) return p->second;
    const std::string name = ModelName(model);
    return poisoner[model] = name == "MultiFrontend\\CombatTedizMultiPoisoner" ||
                             name == "MultiFrontend\\CombatTedizMultiWWIIPoisoner";
}

// The draw's effect passes (0x7FC05..0x7FD43: flags at [esp+0xE..0x11] by the draw's kind [ebp+0x18]) each run only
// when the drawn model's data allows them (its word +0xC: bit 1 [esp+0xE], 2 [esp+0xF], 8 [esp+0x10], 0x20
// [esp+0x11]), and 0x82730 draws them with an effect's entries of that model's own tables ([data+0x10], [data+0x14],
// by its words +0x1C..+0x26), the effect picked by the player's state: cloaked when [[player+0x568]+0x624] is set
// (0x2C38A0; its draws are of kind 10), others in action states 0x3D and 0x3F ([player+0x64], 0x82A84). The
// Sneaker's shield is none of those: it is up while the byte at [[player+0x568]+0x5DD] is set, from the raise
// (animation 0x54E at +0x474) to the lower (0x54D), found by diffing the player's objects across two shields
// (2026-11-12); the match model draws it, the character select model has no shield. The character select models have
// none of the effects' entries, so a cloaked player lost only its fur and a shielded one showed nothing. A match draws each
// player four times a frame (kinds 3, 1, 9, 2), stencil passes over each other's pixels; kind 2 asks for pass 2
// every frame, and drawn with the match model under the menu model's other passes it left a shell on screen at all
// times (2026-11-12). So while a player is cloaked or shielded every draw of it is of its match model, the one slot 0
// holds between draws; otherwise its character select model is swapped in for the draw. The player swapped, 0 for
// none. Game thread
static uint32_t g_effect_player = 0;

// XBE_SHIELD_TRACE=1: a Sneaker's shield state, each time it changes: [[player+0x568]+0x6F8] (word and float),
// the byte at +0x5DD, the animations at [player+0x474] and [[player+0x568]+0x474], the player's action state
// [player+0x64] and state byte [player+0xA1]. To find what marks the shield up after a respawn or a class change
static void TraceShield(uint32_t player, uint32_t owner) {
    static const bool on = [] {
        const char* e = diag::Env("XBE_SHIELD_TRACE");
        return e && *e && *e != '0';
    }();
    if (!on || owner < 0x10000) return;
    const uint32_t w = kernel::R32(owner + 0x6F8);
    float f;
    std::memcpy(&f, &w, 4);
    char line[200];
    std::snprintf(line, sizeof(line), "6F8 %08X (%g) 5DD %u anim %X/%X act %02X state %u", w, f,
                  kernel::G<uint8_t>(owner + 0x5DD), kernel::R32(player + 0x474), kernel::R32(owner + 0x474),
                  kernel::R32(player + 0x64), kernel::G<uint8_t>(player + 0xA1));
    static std::unordered_map<uint32_t, std::string> last;  // by player
    if (last[player] == line) return;
    last[player] = line;
    LOGR("shield: player %08X owner %08X %s", player, owner, line);
}

// Infravision (the sniper's scope and the Poisoner's mask): 0x82730 asks 0x2C38C0 of the viewport's own player
// ([[0x8470dc] + viewport * 0x770 + 0x3E0]), on when the byte at +8 of [[[viewer+0x568]+0x444]+0x280] is set, and
// then draws every other player with its model's effect entry +0x1C through 0x82690: the global effect texture 0 (a
// 64x1 heat ramp) in stage 0 on generated coordinates, the living body glow (F3 captures 031301_0, 031304_0). The
// character select models have no such entry and drew as they are. 0x2C38C0 also turns it off for one target near
// its viewer (0x2C3DA0, 0x36E70); that player keeps the match model too, drawn plain
static bool Infravision(uint32_t viewport) {
    const uint32_t views = kernel::R32(0x8470dc);
    if (views < 0x10000 || viewport > 3) return false;
    const uint32_t viewer = kernel::R32(views + viewport * 0x770 + 0x3E0);
    if (viewer < 0x10000) return false;
    const uint32_t owner = kernel::R32(viewer + 0x568);
    if (owner < 0x10000) return false;
    const uint32_t item = kernel::R32(owner + 0x444);
    if (item < 0x10000) return false;
    const uint32_t state = kernel::R32(item + 0x280);
    return state >= 0x10000 && kernel::G<uint8_t>(state + 8) != 0;
}

static bool EffectOn(uint32_t player, uint32_t kind, uint32_t model, uint32_t viewport) {
    const uint32_t owner = kernel::R32(player + 0x568), act = kernel::R32(player + 0x64);
    if (kind == 10 || act == 0x3D || act == 0x3F) return true;
    if (Infravision(viewport)) return true;
    if (owner < 0x10000) return false;
    if (kernel::G<uint8_t>(owner + 0x624)) return true;
    static std::unordered_map<uint32_t, bool> sneaker;  // by model
    auto s = sneaker.find(model);
    if (s == sneaker.end()) s = sneaker.emplace(model, ModelName(model).find("Sneaker") != std::string::npos).first;
    if (s->second && kind == 1) TraceShield(player, owner);
    // the byte at +0x5DD alone: 1 from the raise (animation 0x54E at [owner+0x474]) to the lower (0x54D), on a first
    // life and after a respawn or a class change alike (XBE_SHIELD_TRACE, 2026-11-12); the word at +0x6F8 is 1 only
    // on a first life, floats (1.0f) and other values after, which drew a Sneaker with its match model at random
    return s->second && kernel::G<uint8_t>(owner + 0x5DD) != 0;
}

// XBE_MENU_EFFECT_TRACE=1: a player drawn with a menu model, each time a kind of its draws changes what it asks for:
// the kind [ebp+0x18], viewport [ebp+0xC] and alpha [ebp+0x14], the flags at [esp+0xE..0x11], the player's action
// state [player+0x64] and state [player+0xA1], the cloak's [[player+0x568]+0x624], and the model drawn; with the
// draws of that kind since the last line
static void TraceMenuEffects(X86Context& ctx, uint32_t player, bool swap) {
    static const bool on = [] {
        const char* e = diag::Env("XBE_MENU_EFFECT_TRACE");
        return e && *e && *e != '0';
    }();
    if (!on) return;
    char line[360];
    const uint32_t owner = kernel::R32(player + 0x568), kind = kernel::R32(ctx.ebp + 0x18);
    std::snprintf(line, sizeof(line),
                  "kind %u viewport %u alpha %u flags e%u f%u g%u h%u act %02X state %u cloak %u shield %u/%u: %s",
                  kind, kernel::R32(ctx.ebp + 0xC), kernel::R32(ctx.ebp + 0x14), kernel::G<uint8_t>(ctx.esp + 0xE),
                  kernel::G<uint8_t>(ctx.esp + 0xF), kernel::G<uint8_t>(ctx.esp + 0x10),
                  kernel::G<uint8_t>(ctx.esp + 0x11), kernel::R32(player + 0x64), kernel::G<uint8_t>(player + 0xA1),
                  owner >= 0x10000 ? kernel::G<uint8_t>(owner + 0x624) : 0u,
                  owner >= 0x10000 ? kernel::R32(owner + 0x6F8) : 0u,
                  owner >= 0x10000 ? kernel::G<uint8_t>(owner + 0x5DD) : 0u,
                  swap ? "match model" : "menu model");
    struct Seen {
        std::string line;
        uint32_t draws = 0;
    };
    static std::unordered_map<uint64_t, Seen> seen;  // by player, viewport and kind
    Seen& s = seen[uint64_t(player) << 16 | (kernel::R32(ctx.ebp + 0xC) & 0xFF) << 8 | (kind & 0xFF)];
    s.draws++;
    if (s.line == line) return;
    LOGR("menu effects: player %08X %s (after %u draws)", player, line, s.draws);
    s.line = line;
    s.draws = 0;
}

static bool GuestPtr(uint32_t p) { return p >= 0x10000 && mem::IsCommitted(p) && mem::IsCommitted(p + 0x5F); }

// A scene's parts ([scene+0x14]: a count, then 20-byte entries, the name's address at +0 and the bit at +8) are shown
// or hidden by name on the player's copy in slot 0 (0x2F7A50, 0x81E60: bit n of the bytes at [copy+0xC], 0x80 >> n %
// 8), the ears, head or tail shot off among them. The two models' parts are matched by name past the group (the first
// "|name" unless it is a part's), ignoring case: the match model's are "|CombatTedizMultiDemolisher_group1|_PART_HEAD"
// where character select's are "|group1|_PART_head", and so for the squirrel grunt's and the Tediz poisoner's and
// sneaker's (XBE_MENU_PARTS_TRACE, 2026-11-16). Character select's have no stump, no force field and, the squirrels,
// no tail: their LOWER holds the tail and its fur. So the pilot of a closed cockpit, its tail hidden (0x38BF7B: the
// part "TAIL" by 0x2F7A50), drew the menu model's tail fur through the hull. While a part character select's lack is
// out of its usual state (a stump or force field shown, any other hidden) the player keeps its match model
static std::string GuestString(uint32_t at) {
    std::string out;
    for (uint32_t i = 0; GuestPtr(at) && i < 64; i++) {
        const char c = kernel::G<char>(at + i);
        if (!c) break;
        out += c;
    }
    return out;
}

// XBE_MENU_PARTS_TRACE=1: each model pair's parts (name and bit) once, then the match copy's hidden parts by name each
// time they change
static std::string PartKey(std::string n) {
    for (char& c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (n.size() > 1 && n[0] == '|' && n.compare(1, 5, "_part") != 0) {
        const size_t next = n.find('|', 1);
        if (next != std::string::npos) n.erase(0, next);
    }
    return n;
}

static bool PartsTrace() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_MENU_PARTS_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

// the bits mirrored, false when the match model must stand in (a part character select's lack out of its usual state)
static bool MirrorParts(const MenuDrawn& d) {
    struct Map {
        std::vector<std::pair<uint32_t, uint32_t>> pairs;  // (match bit, character select bit)
        std::vector<std::pair<uint32_t, bool>> lone;        // the match parts character select's lack: bit, usually shown
    };
    static std::unordered_map<uint64_t, Map> maps;  // by both instances
    auto parts = [](uint32_t inst) -> uint32_t {
        const uint32_t data = GuestPtr(inst) ? kernel::R32(inst + 0x24) : 0;
        const uint32_t scene = GuestPtr(data) ? kernel::R32(data + 0x8) : 0;
        return GuestPtr(scene) ? kernel::R32(scene + 0x14) : 0;
    };
    const uint64_t key = uint64_t(d.match_inst) << 32 | d.inst;
    auto it = maps.find(key);
    if (it == maps.end()) {
        Map map;
        auto& pairs = map.pairs;
        const uint32_t a = parts(d.match_inst), b = parts(d.inst);
        if (GuestPtr(a) && GuestPtr(b)) {
            const uint32_t na = std::min(kernel::R32(a), 256u), nb = std::min(kernel::R32(b), 256u);
            const uint32_t ea = kernel::R32(a + 4), eb = kernel::R32(b + 4);
            std::unordered_map<std::string, uint32_t> menu_bits;
            for (uint32_t i = 0; i < nb && GuestPtr(eb + 20 * i); i++)
                menu_bits.emplace(PartKey(GuestString(kernel::R32(eb + 20 * i))), kernel::R32(eb + 20 * i + 8));
            for (uint32_t i = 0; i < na && GuestPtr(ea + 20 * i); i++) {
                const std::string name = PartKey(GuestString(kernel::R32(ea + 20 * i)));
                const uint32_t bit = kernel::R32(ea + 20 * i + 8);
                if (name.empty()) continue;
                const auto m = menu_bits.find(name);
                if (m != menu_bits.end())
                    pairs.emplace_back(bit, m->second);
                else
                    map.lone.emplace_back(bit, name.find("_part_stump") == std::string::npos &&
                                                   name.find("_part_forcefield") == std::string::npos);
            }
            if (PartsTrace()) {
                std::string la, lb;
                for (uint32_t i = 0; i < na && GuestPtr(ea + 20 * i); i++)
                    la += " " + GuestString(kernel::R32(ea + 20 * i)) + "=" + std::to_string(kernel::R32(ea + 20 * i + 8));
                for (uint32_t i = 0; i < nb && GuestPtr(eb + 20 * i); i++)
                    lb += " " + GuestString(kernel::R32(eb + 20 * i)) + "=" + std::to_string(kernel::R32(eb + 20 * i + 8));
                LOGR("menu parts: match model %08X has %u parts:%s", d.match_inst, na, la.c_str());
                LOGR("menu parts: %s has %u parts:%s", ModelName(d.model).c_str(), nb, lb.c_str());
            }
        }
        LOGI("models: %s shares %zu parts with its match model, lacks %zu", ModelName(d.model).c_str(), pairs.size(),
             map.lone.size());
        it = maps.emplace(key, std::move(map)).first;
    }
    const uint32_t from = kernel::R32(d.match_copy + 0xC), to = kernel::R32(d.copy + 0xC);
    if (!GuestPtr(from) || !GuestPtr(to)) return true;
    if (PartsTrace()) {
        // the match copy's hidden parts by name, each time they change
        std::string hidden;
        const uint32_t a = parts(d.match_inst);
        if (GuestPtr(a)) {
            const uint32_t na = std::min(kernel::R32(a), 256u), ea = kernel::R32(a + 4);
            for (uint32_t i = 0; i < na && GuestPtr(ea + 20 * i); i++) {
                const uint32_t bit = kernel::R32(ea + 20 * i + 8);
                if (bit <= 0x7FF && !(kernel::G<uint8_t>(from + (bit >> 3)) & (0x80 >> (bit & 7))))
                    hidden += " " + GuestString(kernel::R32(ea + 20 * i));
            }
        }
        static std::unordered_map<uint32_t, std::string> last;  // by match copy
        if (last[d.match_copy] != hidden) {
            last[d.match_copy] = hidden;
            LOGR("menu parts: match copy %08X (%s) hides:%s", d.match_copy, ModelName(d.model).c_str(),
                 hidden.empty() ? " none" : hidden.c_str());
        }
    }
    for (const auto& [bit, usual] : it->second.lone)
        if (bit <= 0x7FF && bool(kernel::G<uint8_t>(from + (bit >> 3)) & (0x80 >> (bit & 7))) != usual) return false;
    for (const auto& [mb, cb] : it->second.pairs) {
        if (mb > 0x7FF || cb > 0x7FF) continue;
        const bool on = kernel::G<uint8_t>(from + (mb >> 3)) & (0x80 >> (mb & 7));
        uint8_t& byte = kernel::G<uint8_t>(to + (cb >> 3));
        byte = on ? byte | (0x80 >> (cb & 7)) : byte & ~(0x80 >> (cb & 7));
    }
    return true;
}

// The character select model's skeleton is the match model's, bone for bone (29 for the WWII classes, the same
// hierarchy), but its pieces skin to a bone the match model's don't: the WWII sharpshooter squirrel's nose to bone
// 15, a child of the head (8). The match animations leave it some degrees off the head (the matrices logged
// 2026-11-15), and the nose cracked open from his face at times, the head piece and the nose meeting at vertices each
// side skins to its own bone. So each bone the character select model's palettes take and the match model's don't
// follows its parent: its matrix is the parent's, the bones all being the same matrix in the rest pose.
//
// A skeleton node ([node+0x30] bones, [node+0x34] a record of 36 bytes each, its parent the low word at +0x18, 0xFFFF
// for none) has its palette nodes, "ndMtxArray" (the registry entry at [node+0x10] begins with the type's name), in
// its subtree (first child +0x14, next sibling +0x18): [node+0x34] entries of 8 bytes at [node+0x30], the bone the
// first word
static void MtxArrayBones(uint32_t skel, std::vector<bool>& used) {
    std::vector<uint32_t> stack{GuestPtr(skel) ? kernel::R32(skel + 0x14) : 0};
    for (int seen = 0; !stack.empty() && seen < 512; seen++) {
        const uint32_t n = stack.back();
        stack.pop_back();
        if (!GuestPtr(n)) continue;
        stack.push_back(kernel::R32(n + 0x18));
        stack.push_back(kernel::R32(n + 0x14));
        if (GuestString(kernel::R32(n + 0x10)) != "ndMtxArray") continue;
        const uint32_t table = kernel::R32(n + 0x30), count = std::min(kernel::R32(n + 0x34), 256u);
        for (uint32_t i = 0; i < count && GuestPtr(table + 8 * i); i++) {
            const uint16_t b = kernel::G<uint16_t>(table + 8 * i);
            if (b < used.size()) used[b] = true;
        }
    }
}

// the (bone, parent) pairs of the character select skeleton whose bone the match model doesn't skin to, parents first
static std::vector<std::pair<uint16_t, uint16_t>> FollowBones(uint32_t skel, uint32_t match_skel) {
    std::vector<std::pair<uint16_t, uint16_t>> out;
    if (!GuestPtr(skel) || !GuestPtr(match_skel)) return out;
    const uint32_t count = kernel::R32(skel + 0x30), records = kernel::R32(skel + 0x34);
    if (count == 0 || count > 128 || kernel::R32(match_skel + 0x30) != count) return out;
    std::vector<bool> menu(count), match(count);
    MtxArrayBones(skel, menu);
    MtxArrayBones(match_skel, match);
    for (uint32_t b = 0; b < count; b++) {
        if (!menu[b] || match[b] || !GuestPtr(records + 36 * b)) continue;
        const uint16_t parent = kernel::G<uint16_t>(records + 36 * b + 0x18);
        if (parent < count) out.emplace_back(uint16_t(b), parent);
    }
    // a bone after its parent when both follow
    std::vector<std::pair<uint16_t, uint16_t>> ordered;
    std::vector<bool> done(count);
    for (size_t pass = 0; pass < out.size() && ordered.size() < out.size(); pass++)
        for (const auto& [b, parent] : out) {
            const bool parent_follows =
                std::any_of(out.begin(), out.end(), [&](const auto& o) { return o.first == parent; });
            if (!done[b] && (!parent_follows || done[parent])) {
                done[b] = true;
                ordered.emplace_back(b, parent);
            }
        }
    return ordered;
}

void characters::Skeleton(uint32_t node, uint32_t data) {
    if (!node || g_menu_drawn.empty()) return;
    for (const auto& [player, d] : g_menu_drawn) {
        if (node != d.skel || d.follow.empty()) continue;
        const uint32_t mats = kernel::R32(kernel::R32(node + 0xC) + data + 4);
        for (const auto& [b, parent] : d.follow) {
            if (!GuestPtr(mats + 64 * std::max(b, parent))) return;
            std::memmove(kernel::g_base + mats + 64 * b, kernel::g_base + mats + 64 * parent, 64);
        }
        return;
    }
}

// slot 0 between draws: the match model
static void SlotMatch(uint32_t player, const MenuDrawn& d) {
    kernel::W32(player + 0x4B0, d.match_inst);
    kernel::W32(player + 0x4C4, d.match_copy);
    kernel::W32(player + 0x4EC, d.match_skel);
}

// The character select model into slot 0 for one draw of the player (kind [ebp+0x18] of 0x7FB00's, 8 for the
// shine pass, viewport the one drawn into): unless cloaked, shielded or seen through infravision, its parts' bits
// mirrored first. True when swapped
static bool SwapInMenu(X86Context& ctx, uint32_t player, uint32_t kind, uint32_t viewport) {
    const auto it = g_menu_drawn.find(player);
    if (it == g_menu_drawn.end() || kernel::G<uint8_t>(player + 0x3A8) != 0) return false;
    const MenuDrawn& d = it->second;
    if (kernel::R32(player + 0x4B0) != d.match_inst || kernel::R32(player + 0x4C4) != d.match_copy) {
        static std::unordered_map<uint32_t, uint32_t> told;  // by player: the slot 0 instance last logged
        if (told[player] != kernel::R32(player + 0x4B0)) {
            told[player] = kernel::R32(player + 0x4B0);
            LOGR("models: player %08X slot 0 holds %08X/%08X, not its match model %08X/%08X (%s): drawn as it is",
                 player, kernel::R32(player + 0x4B0), kernel::R32(player + 0x4C4), d.match_inst, d.match_copy,
                 ModelName(d.model).c_str());
        }
        return false;
    }
    const bool effect = EffectOn(player, kind, d.model, viewport);
    if (kind != 8) TraceMenuEffects(ctx, player, effect);
    if (effect || !MirrorParts(d)) return false;
    kernel::W32(player + 0x4B0, d.inst);
    kernel::W32(player + 0x4C4, d.copy);
    kernel::W32(player + 0x4EC, d.skel);
    return true;
}

static void RestoreMatch(uint32_t& player) {
    if (!player) return;
    const auto it = g_menu_drawn.find(player);
    if (it != g_menu_drawn.end()) SlotMatch(player, it->second);
    player = 0;
}

// [[hook]] at 0x7FC6E, the effect flags set, before the model's own are read; ebx the player
void ConkerMenuEffects(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (SwapInMenu(ctx, ctx.ebx, kernel::R32(ctx.ebp + 0x18), kernel::R32(ctx.ebp + 0xC) & 0xFFFF))
        g_effect_player = ctx.ebx;
}

// [[hook]] at 0x805A6, the draw's end: the match model back in slot 0
void ConkerMenuEffectsEnd(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    RestoreMatch(g_effect_player);
}

// 0x7F4D0 (edi the player, esi the viewport) draws a player's kind 8 pass on its own, outside 0x7FB00: from 0x7F5AB
// it reads slot 0 ([player+0x4B0 + 4 lod], [player+0x4C4 + 4 lod]) and has 0x82730 draw that model's effect entries
// with mode 8, the shine on the player's own squirrel helmet; every way through reaches 0x7F709 before its tail call.
// With the match model there its helmet's shine flickered over the character select model's while moving
// (2026-11-12), so the pass gets the character select model as the draw does. The player swapped, 0 for none
static uint32_t g_shine_player = 0;

// [[hook]] at 0x7F5AB, edi the player
void ConkerMenuShine(X86Context& ctx, uint8_t* base) {
    (void)base;
    RestoreMatch(g_shine_player);
    if (SwapInMenu(ctx, ctx.edi, 8, ctx.esi & 0xFFFF)) g_shine_player = ctx.edi;
}

// [[hook]] at 0x7F709, the kind 8 pass's end
void ConkerMenuShineEnd(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    RestoreMatch(g_shine_player);
}

// [[hook]] at 0x801A2, before pass 2; ebx the player
void ConkerSolidHelmet(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (OpaqueHelmet(ctx.ebx)) d3d::OpaqueDraws(true);
}

// [[hook]] at 0x801B7, after pass 2
void ConkerSolidHelmetEnd(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    d3d::OpaqueDraws(false);
}

// 0x1310D0 paces a player's refresh in 0x7F96B's branch (the arg the player, esi its pacing: the frame last seen, the
// share built up): each frame its share grows by 0x978D0's, 1 when its size on screen ([player+0x67C]) isn't known
// yet, else that size / 100 (halved in split screen), and a whole share runs it, at most 4 players a frame (the
// count at 0x131129). A far one ran a few times a second. With characters::g_smooth_animation each runs every frame.
// [[hook]] at 0x1310EF, xmm0 the frame's share
void ConkerCharacterPace(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (characters::g_smooth_animation) ctx.xmm[0].f[0] = std::max(ctx.xmm[0].f[0], 1.0f);
}

// [[hook]] at 0x131129, ecx the players run this frame with this one
void ConkerCharacterPaceCount(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (characters::g_smooth_animation) ctx.ecx = std::min<uint32_t>(ctx.ecx, 1);
}

// 0x2C5260 (eax the player, kept at [0x7FAAB8]): whether a player's animation skips this frame, al 1 to hold its
// pose (0x2C53C0). In multiplayer it weighs the player's largest size on screen of the viewports ([player+0x67C]
// on): above [0x75E9E0] it animates every frame, above [0x75E9DC] every 2nd, above [0x75E9D8] every 4th, else every
// 8th, each player on its own frames ((frame [0x7F9F60] ^ [player+0x60]) & 1, 3 or 7). A far one moved at 15 FPS
// or less. With characters::g_smooth_animation none skips.
X86_EXTERN_FUNC(__imp__sub_002C5260);
X86_FUNC(sub_002C5260) {
    if (characters::g_smooth_animation) {
        kernel::W32(0x7FAAB8, ctx.eax);
        kernel::Return(ctx, ctx.eax & ~0xFFu, 0);
        return;
    }
    __imp__sub_002C5260(ctx, base);
}

// 0x4C950: the controller layer's init. It first opens the pads XGetDevices reports (0x3D19C0, which marks each
// one inserted at byte 0x13C of its 0x140-byte record in the table at [0x806FD8]), then replaces that table with a
// zeroed one. The stick filter (0x4CF80) zeroes both sticks of a pad not marked inserted, while buttons pass. On
// the console the pads enumerate later and arrive through XGetDeviceChanges into the new table; the runtime has
// them present from XInitDevices on, so mark the pads that were opened (handles at 0x806A48, record slot per port
// at 0x80692C) in the new table.
X86_EXTERN_FUNC(__imp__sub_0004C950);
X86_FUNC(sub_0004C950) {
    __imp__sub_0004C950(ctx, base);
    using kernel::R32;
    for (uint32_t port = 0; port < 4; port++)
        if (R32(0x806A48 + port * 4)) base[R32(0x806FD8) + base[0x80692C + port] * 0x140 + 0x13C] = 1;
}

// 0x538D50: begin a frame's render target and clear it. It called the library's pushbuffer submit/kickoff
// (0x53F0E0, 0x53F2F0) which read the miniport; do the same work through the host's D3D8 implementation.
// The library used SetRenderTarget(backbuffer, autoDepth) then Clear(target|depth, black, z=1).
X86_FUNC(sub_00538D50) {
    (void)base;
    uint32_t dev = kernel::R32(kD3D_pDevice);
    uint32_t rt = kernel::R32(dev + kDevBackBuffer);
    uint32_t zs = kernel::R32(dev + kDevAutoDepth);
    GUEST_CALL(D3DDevice_SetRenderTarget, ctx, {rt, zs});
    GUEST_CALL(D3DDevice_Clear, ctx, {0, 0, 3, 0, 0x3F800000u, 0});
    kernel::Return(ctx, 0, 0);
}

// 0x4C3F2F: a DSound buffer helper (buffer, flag). It reads a sub-object the library's buffer constructor
// allocates at [buffer+0x10] and sets or clears bit 0 of its byte 0xb. The runtime keeps DSound objects
// host-side (dsound.cpp's Voice map), so a buffer made by its HLE has no such sub-object, and the engine's
// XACT audio path calls this through library code the runtime does not replace. There is nothing to toggle.
X86_FUNC(sub_004C3F2F) {
    (void)base;
    kernel::Return(ctx, 0, 2);
}

// The library's two voice-descriptor setters, stream 0x4C5235 (stream, descriptor; it jumps to 0x4C4EF5) and buffer
// 0x4C51B8 (buffer, descriptor; it calls 0x4C4BCB). Their shared body 0x4C3DFE stores the descriptor through the
// console voice's [voice+0xb8], which the runtime's host objects do not build. XACT fills the descriptor from the
// 3D calculator below (0x4C4613 writes it): +4 distance and +8 cone volume, +0x1C the I3DL2 direct path (occlusion),
// in hundredths of a dB, +0x24 the Doppler pitch, +0x28 the azimuth in degrees. The fields keep their last values;
// the flags at +0 say which the voice takes. XACT (0x54F082) computes every field for both voices of a 3D sound
// played through a submix, then masks the flags: the submix keeps its pan and filters but not the distance and cone
// volumes (0xDC), the voice feeding it those volumes but not the pan (0x33), so the distance is heard once. Hand the
// voice its 3D attenuation and pan; without it every 3D sound played at full volume everywhere.
static void Voice3d(uint32_t obj, uint32_t d) {
    using kernel::R32;
    auto i = [&](uint32_t o) { return int32_t(R32(d + o)); };
    auto f = [&](uint32_t o) {
        float v;
        uint32_t u = R32(d + o);
        std::memcpy(&v, &u, 4);
        return v;
    };
    static const bool trace = diag::Env("XBE_TRACE_DSOUND") != nullptr;
    if (trace)
        LOGR("dsound3d: %08X flags %02X dist %d cone %d pairA %d %d pairB %d %d i3dl2 %d %d pitch %d ang %.1f %.2f "
             "filter %d %d",
             obj, R32(d), i(4), i(8), i(0xC), i(0x10), i(0x14), i(0x18), i(0x1C), i(0x20), i(0x24), f(0x28), f(0x2C),
             i(0x30), i(0x34));
    dsound::Voice3dTerms t{};
    t.dist = i(4);
    t.cone = i(8);
    t.pair_a[0] = i(0xC);
    t.pair_a[1] = i(0x10);
    t.pair_b[0] = i(0x14);
    t.pair_b[1] = i(0x18);
    t.direct = i(0x1C);
    t.room = i(0x20);
    t.pitch = i(0x24);
    t.azimuth = f(0x28);
    t.filter[0] = i(0x30);
    t.filter[1] = i(0x34);
    dsound::SetVoice3d(obj, R32(d), t);
}
// hooked at the entries the title calls (the recompiler folds 0x4C4EF5 into 0x4C5235's jump), both (object, descriptor)
X86_FUNC(sub_004C5235) {
    (void)base;
    Voice3d(kernel::R32(ctx.esp + 4), kernel::R32(ctx.esp + 8));
    kernel::Return(ctx, 0, 2);
}
X86_FUNC(sub_004C51B8) {
    (void)base;
    Voice3d(kernel::R32(ctx.esp + 4), kernel::R32(ctx.esp + 8));
    kernel::Return(ctx, 0, 2);
}
// any other way into the shared body would write the missing console voice: skip it
X86_FUNC(sub_004C3DFE) {
    (void)base;
    kernel::Return(ctx, 0, 2);
}

// 0x54EEA7: XACT keeps up with the console's speaker setting, at each of its calls: on surround or Dolby Digital it
// sets [0x555788], and every 3D sound made or playing gets the flag that lets the calculator above turn it to the
// back speakers (0x4C7234); without it they are held at -100 dB whatever the angle. It reads the setting not through
// GetSpeakerConfig but straight from the library's own copy, [0x4E1660], which DirectSoundCreate's constructor writes
// (0x4C60D8) and the runtime's doesn't: it stayed 0, stereo, so on 5.1 a voice behind the player came from the
// front. Written here, ahead of each look, so a save state from before or from the other setting is put right too.
X86_EXTERN_FUNC(__imp__sub_0054EEA7);
X86_FUNC(sub_0054EEA7) {
    kernel::W32(0x4E1660, audio::ConsoleFlags());
    __imp__sub_0054EEA7(ctx, base);
}

// The library's 3D calculator: 0x4C5D4C (reached directly, and through the 0x4C606D export thunk) works out a
// voice's 3D parameters against the listener, and the listener helpers (0x4C37C1.., reached from 0x4C4613 and
// 0x4C9C86) turn them into mix-bin volumes, filter and pitch. XACT runs them for every 3D sound and hands the result
// to 0x4C3DFE. They are math on the title's own structures, but go through the table of HRTF functions that
// DirectSoundUseFullHRTF (0x4C3976) installs at 0x4E1D1C..0x4E1D44 by calling 0x4C753A, and the runtime's HLE of
// it installs nothing. Install the table before they run.
static void EnsureHrtf(X86Context& ctx) {
    if (!kernel::R32(0x4E1D1C)) kernel::CallGuest(ctx, 0x4C753A, {});
}
#define HRTF_USER(addr)                 \
    X86_EXTERN_FUNC(__imp__sub_##addr); \
    X86_FUNC(sub_##addr) {              \
        EnsureHrtf(ctx);                \
        __imp__sub_##addr(ctx, base);   \
    }
HRTF_USER(004C5D4C)
HRTF_USER(004C37C1)
HRTF_USER(004C37EA)
HRTF_USER(004C3821)
HRTF_USER(004C3841)
HRTF_USER(004C3875)
HRTF_USER(004C3897)
HRTF_USER(004C9C86)

// 0x543170: the library's deferred state flush, which re-pushes hardware state for the dirty flags it finds.
// The runtime translates the D3D8 API directly and decodes the engine's own pushbuffer writes (d3d::Walk), so
// this path only reads guest texture/sampler structures the library would have kept. Skip it and leave the
// dirty bits it did not handle, exactly as its own tail did.
X86_FUNC(sub_00543170) {
    (void)base;
    // what the skipped sub-flushes would have pushed still has to win over the engine's raw writes (fog, the fixed
    // function combiner); the runtime models that from the dirty bits
    d3d::DeferredFlush(kernel::R32(0x5499F0));
    kernel::W32(0x5499F0, kernel::R32(0x5499F0) & 0xC0000070u);
    kernel::Return(ctx, 0, 0);
}

// 0x53AD90: the library applies the fixups queued for push buffers (RunPushBuffer with a D3DFixup): each copies
// bytes into a static push buffer, here jumps that pick one of a model's material blocks per pass. On the console
// the chip has run the earlier jumps into that buffer by then, but the runtime reads the command stream later
// (d3d::Walk), so every run of a model drawn twice in a frame read the last pass's patches and the other pass was
// lost. Read what is queued before the patches land.
X86_EXTERN_FUNC(__imp__sub_0053AD90);
X86_FUNC(sub_0053AD90) {
    d3d::FlushPending();
    __imp__sub_0053AD90(ctx, base);
}

// The fire imp's back (the main menu's fireplace): its model has no triangles over a kite of four vertices in the
// middle of its back, so the fire behind shows through, in the Xbox's data too. The model is one recorded push buffer
// (0x60F8 bytes) whose first body piece is a strip of 1084 indices from vertex 332; the kite's corners 121, 44, 251
// (top) and 38 (bottom) are in it. The BEGIN_END(0) that closes that strip becomes a jump to a block of ours that
// closes it, draws the two triangles (the same vertex arrays and bone constants, wound as their neighbours) and jumps
// back past the two words. Found by the strip's indices at each run (0x53AE30), so a buffer loaded anew is patched
// again. (After Conker: Live & Recompiled's fix.)
namespace {
constexpr uint32_t kImpSize = 0x60F8, kImpStrip = 1084, kImpHash = 0xE7E194F6u, kImpSlots = 16, kImpSlotBytes = 64;
uint32_t g_imp_block = 0, g_imp_next = 0;
uint32_t g_imp_ends[kImpSlots] = {};

// the BEGIN_END(0) closing the body strip, 0 when this is not the imp's buffer or it is patched already
uint32_t ImpStripEnd(uint32_t data, uint32_t size) {
    using kernel::R32;
    const uint32_t end = data + size - 4;
    uint32_t va = data, n = 0, h = 0, first = 0;
    bool in_strip = false;
    while (va < end) {
        const uint32_t w = R32(va);
        if ((w & 3u) == 1u) {  // a jump inside the buffer
            const uint32_t t = (w & 0x0FFFFFFCu) | (data & 0xF0000000u);
            if (t <= va || t > end) return 0;
            va = t;
            continue;
        }
        if ((w & 0x00030003u) != 0u) return 0;
        const uint32_t m = w & 0x1FFFu, cnt = (w >> 18) & 0x7FFu;
        if (m == 0x17FCu && cnt == 1u) {  // BEGIN_END
            const uint32_t prim = R32(va + 4);
            if (prim == 6u) {
                in_strip = true;
                n = 0;
                h = 2166136261u;
            } else if (prim == 0u && in_strip) {
                if (n == kImpStrip && first == 332u && h == kImpHash) return va;
                in_strip = false;
            }
        } else if (in_strip && (m == 0x1800u || m == 0x1808u)) {
            for (uint32_t i = 0; i < cnt; i++) {
                const uint32_t d = R32(va + 4 + i * 4u);
                uint32_t v[2] = {d & 0xFFFFu, d >> 16};
                const uint32_t per = m == 0x1800u ? 2u : 1u;
                if (m == 0x1808u) v[0] = d;
                for (uint32_t k = 0; k < per; k++) {
                    if (n == 0) first = v[k];
                    h = (h ^ v[k]) * 16777619u;
                    n++;
                }
            }
        }
        va += 4 + cnt * 4u;
    }
    return 0;
}
}  // namespace

void FillImpBack(uint32_t pb) {
    using kernel::R32;
    using kernel::W32;
    if (!pb || !mem::IsCommitted(pb) || R32(pb + 12) != kImpSize) return;
    uint32_t data = R32(pb + 4);
    if (data < 0x80000000u) {
        if (!mem::IsCommitted(data)) return;
        data = mem::PhysicalFromVirtual(data) | 0x80000000u;  // the view the walk jumps in
    }
    if (!mem::IsCommitted(data) || !mem::IsCommitted(data + kImpSize - 1)) return;
    const uint32_t e = ImpStripEnd(data, kImpSize);
    if (!e) return;  // not the imp, or done
    if (!g_imp_block) {
        g_imp_block = mem::AllocContiguous(kImpSlots * kImpSlotBytes, 0, 0xFFFFFFFF, 0x1000);
        if (!g_imp_block) return;
    }
    uint32_t slot = 0;
    while (slot < kImpSlots && g_imp_ends[slot] != e) slot++;
    if (slot == kImpSlots) slot = g_imp_next++ % kImpSlots;
    const uint32_t b = g_imp_block + slot * kImpSlotBytes;
    static const uint16_t tri[6] = {121, 44, 38, 44, 251, 38};
    W32(b + 0, 0x000417FCu);  // end the strip
    W32(b + 4, 0);
    W32(b + 8, 0x000417FCu);  // triangles
    W32(b + 12, 5);
    W32(b + 16, 0x400C1800u);  // ARRAY_ELEMENT16 x3, six indices
    for (uint32_t i = 0; i < 3; i++) W32(b + 20 + i * 4u, uint32_t(tri[2 * i]) | uint32_t(tri[2 * i + 1]) << 16);
    W32(b + 32, 0x000417FCu);
    W32(b + 36, 0);
    W32(b + 40, ((e + 8u) & 0x0FFFFFFFu) | 1u);  // back past the two words
    g_imp_ends[slot] = e;
    std::atomic_thread_fence(std::memory_order_release);
    W32(e, (mem::PhysicalFromVirtual(b) & 0x0FFFFFFFu) | 1u);
    LOGI("fire imp's back filled: push buffer %08X data %08X strip end %08X -> %08X", pb, data, e, b);
}

// 0x53AE30: RunPushBuffer(push buffer, fixup), stdcall; the D3DPushBuffer's data at +4. XBE_LOD_TRACE logs who first
// ran each buffer and which stop and start from frame to frame, to tie a model's detail switch (the walk's push
// buffer) to the code that picked it. From the model node renderer (0x3F3510, returning to 0x3F3602) esi is the node.
X86_EXTERN_FUNC(__imp__sub_0053AE30);
X86_FUNC(sub_0053AE30) {
    FillImpBack(kernel::R32(ctx.esp + 4));
    if (d3d::LodTrace())
        if (uint32_t pb = kernel::R32(ctx.esp + 4))
            d3d::LodTraceRun(ctx, kernel::R32(pb + 4), kernel::R32(ctx.esp) == 0x3F3602 ? ctx.esi : 0);
    __imp__sub_0053AE30(ctx, base);
}

// 0x2D5540 steps a character's timers each frame (edi the character, dl the frame's ticks [0x7FA250]), most by the
// ticks, but the byte [character+0x214] by one a frame (0x2D566C). The animation scripts set it (0x30DA30 sets the
// player's [0x84A5F8] to the command's argument) and branch when it is out (0x2C6A10, the script's jump on +0x214
// zero): the last boss's scripts time the window in which the alien takes Conker's punches with it. The console runs
// at 30 FPS, two ticks a frame, so at 60 the window was half as long, and after the second toss too short to land
// all four punches. It counts console frames here, one each two ticks, as at 30.
// [[hook]] before 0x2D5662, on_true past the decrement (0x2D5674)
bool ConkerScriptTimer(X86Context& ctx, uint8_t* base) {
    uint8_t& left = base[uint32_t(ctx.edi + 0x214)];
    if (left == 0) return true;
    const uint32_t now = display::Ticks(), ticks = ctx.edx & 0xFF;
    const uint32_t frames = now / 2 - (now - ticks) / 2;  // console frames this frame's ticks end
    left = uint8_t(left > frames ? left - frames : 0);
    return true;
}

// 0x2D45D0 (the character, its argument; ebp inside) keeps a swimmer at the surface: after his rise (0x2D46E3 toward
// the surface by [0x7FDB8C] x 8, 0x2D50E4 the velocity [[+0x568]+0x28] times [0x7FDB8C]) the part of him above the
// swimming height, the water's surface [+0x228] less [0x648E38] plus 14, is cut to 0.35 (0x2D5116 takes 0.65) once a
// frame, and the velocity zeroed. Swimming up a shore, the collision (0x2A3110 from 0x2E0640) then lifts him onto the
// bank by what he moved, and once he is above the ground under him he climbs out. The console cut it every two ticks;
// at 60 FPS every tick, so he rode some 4 units lower, the bank met him as a wall and he crept along it at y -106
// (deathwatch captures 104817..104850; an F9's hitch let him out), and he floated 2 units lower in open water.
//
// With R the rise and L the lift a tick, the console's height above the swimming height after the collision, x,
// goes x' = 0.35 (x + 2R) + 2L, settling at 1.08 R + 3.08 L. A frame of one tick here leaves 0.35 E + 0.325 x of the
// height E above it before the cut, x as the frame began: x' = 0.35 (x + R) + 0.325 x + L settles at the same
// 1.08 R + 3.08 L, in open water (L = 0) and up a bank. A plain share of two ticks' cut, 1 - 0.35^(1/2) a tick,
// matched only R: 1.45 L up a bank, still too low where it rises gently (capture 113055, pinned at y -108 while 30
// FPS crept up past it, 112849). Frames of two ticks or more cut it to 0.35^(t/2), the console's at two.
namespace {
uint32_t g_swimmer = 0;   // the character 0x2D45D0 runs for
float g_swimmer_y = 0;    // his y as it began
}  // namespace

X86_EXTERN_FUNC(__imp__sub_002D45D0);
X86_FUNC(sub_002D45D0) {
    const uint32_t who = kernel::R32(ctx.esp + 4);
    g_swimmer = who;
    if (who) std::memcpy(&g_swimmer_y, base + who + 0x7C, 4);
    __imp__sub_002D45D0(ctx, base);
    g_swimmer = 0;
}

// [[hook]] before 0x2D511E: ebp the character, xmm0 his y, xmm1 his height above the swimming height times 0.65
void ConkerSwimSurface(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (display::GameRate() <= 30) return;
    // the frame's ticks, [0x7FA20C]; not the byte [0x7FA250], which goes 0, 1, 0, 1, 1 at 60 (the pull flickered)
    const uint32_t ticks = std::min(kernel::R32(0x7FA20C), 60u);
    const float above = ctx.xmm[1].f[0] / 0.65f;  // E
    float left;
    if (ticks >= 2 || g_swimmer != ctx.ebp) {
        left = above * std::pow(0.35f, float(ticks) * 0.5f);
    } else {
        const float floor_y = ctx.xmm[0].f[0] - above;  // the swimming height
        const float began = std::max(g_swimmer_y - floor_y, 0.0f);
        left = std::min(0.35f * above + 0.325f * began, above);
    }
    ctx.xmm[1].f[0] = above - left;
}

// 0x2ED170 (esi the character) settles a character on the ground under it. On the ground, with the vertical speed
// [+0xD4] low, it takes the speed along the ground [+0x110] times 0.9 (0x2ED786) once a frame, while the push that walks
// it (0x2EB830, from the character's own update) adds an amount times the time scale [0x7FDB8C], which halves at 60
// FPS. A walker's speed goes to push / (1 - 0.9) against the drag, so at 60 it settled at half the console's: the
// Windmill beetles that leave their stumps for Conker ("Shoot The Beetles?") took 0.9 v + 2.25 a frame, topping out at
// 22.5 instead of 45 (the beetle's record logged at 30 and 60), too slow to get off the stump's lip, and walked into the
// stump until they gave up. Above 30 the drag is 0.9 a console frame of two ticks, 0.9^(ticks / 2) a frame.
// [[hook]] before 0x2ED78E: xmm0 the speed times 0.9, about to be stored back to [esi+0x110]
void ConkerGroundDrag(X86Context& ctx, uint8_t* base) {
    if (display::GameRate() <= 30) return;
    const uint32_t ticks = std::clamp(kernel::R32(0x7FA20C), 1u, 60u);
    if (ticks == 2) return;
    float speed;
    std::memcpy(&speed, base + ctx.esi + 0x110, 4);
    ctx.xmm[0].f[0] = speed * std::pow(0.9f, float(ticks) * 0.5f);
}

// 0x2A3110 (ebx the character), called from the move (0x2E8AC0) once a frame, sweeps the character from where the
// frame began (+0x84) to where its step left it (+0x78) and puts it where the collision ends (0x2A331F). Below a
// collision shape's top it is lifted out, and when that face leans, part of the lift goes sideways. The Windmill
// stumps' shape is a block whose top is the stump's top (y -2644): a beetle walking down a stump's side to get at
// Conker is 60 to 110 units inside it each frame, lifted to the top, and set back on the slope by the ground snap
// (0x2ED170). Where the top leans inward a little (z about 65 on the first beetle's stump), the lift also shoved it
// some 7 units back toward the stump's middle each frame (write breakpoints on its position). The console's frame
// stepped it forward some 7.5, enough to get past; at 60 the step is half and the shove the same, so the beetle walked
// in place inside the stump until it gave up. Above 30 a lift that is mostly upward (a floor's, not a wall's) moves the
// character sideways by ticks / 2 of its sideways part, as much a second as on the console; walls are as they were.
// [[hook]] before 0x2A331F: ecx, edx, eax the position the collision ends at (x, y, z), [ebx+0x78] still the old one
void ConkerCollisionLift(X86Context& ctx, uint8_t* base) {
    if (display::GameRate() <= 30) return;
    const uint32_t ticks = std::clamp(kernel::R32(0x7FA20C), 1u, 60u);
    if (ticks >= 2) return;
    auto f = [](uint32_t v) {
        float r;
        std::memcpy(&r, &v, 4);
        return r;
    };
    float old[3];
    std::memcpy(old, base + ctx.ebx + 0x78, 12);
    const float x = f(ctx.ecx), y = f(ctx.edx), z = f(ctx.eax);
    const float dx = x - old[0], dy = y - old[1], dz = z - old[2];
    const float side = std::sqrt(dx * dx + dz * dz);
    if (dy < 1.0f || dy < 3.0f * side) return;
    const float keep = float(ticks) * 0.5f;
    const float nx = old[0] + dx * keep, nz = old[2] + dz * keep;
    std::memcpy(&ctx.ecx, &nx, 4);
    std::memcpy(&ctx.eax, &nz, 4);
}

// 0x312F80 (eax the player, each frame from 0x2D87B9) works out how fast a weapon mode's walk really went: the distance
// from the frame's start (+0x84) to where it ended (+0x78), times 2, over the speed the stick asked for (+0x648, 34 a
// full axis), kept to 0..1, times that speed, into [[player+0x568]+0x390]. The 2 fits a frame of two ticks. At 60 FPS a
// frame moves half as far, so the speed read half: 0x3116E0 takes the run clips above 20 and plays a clip at 0.08 x the
// speed, so at full stick Conker walked, slowly, and ran only on a diagonal (each axis has its own 34, up to 47 in all).
// A frame of one tick counts its distance double, as two ticks' worth; longer frames were already past the clamp.
// [[hook]] before 0x312FAB: xmm0 the distance times 2
void ConkerWeaponWalkSpeed(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (display::GameRate() > 30 && kernel::R32(0x7FA20C) == 1) ctx.xmm[0].f[0] *= 2.0f;
}

// The cutscene censor box (0x2A442B, while the byte [0x8496FC] is set): a 100x100 rectangle of the frame pixelated
// in 7x7 blocks (0x1EB210) at the ints [0x849700] x, [0x849704] y, which the scene's command 0x93 (0x59002) sets
// with a velocity in pixels a frame, the ints [0x849708] and [0x84970C], added each drawn frame (0x2A4471) unless
// paused. Each value is in pixels a console frame of two ticks: at 60 FPS it was added twice as often and the box slid
// off the caveman boss as the camera panned (F3 captures 133631, 133632: y 260 to 400 in a second, x still). Above
// 30 a frame adds the velocity times its ticks over two, the odd half pixel carried to the next frame.
// [[hook]] before 0x2A4471: the add of the velocity to the position
void ConkerCensorMove(X86Context& ctx, uint8_t* base) {
    (void)ctx;
    if (display::GameRate() <= 30) return;
    static int32_t last[2] = {}, carry[2] = {};
    const uint32_t ticks = std::clamp(kernel::R32(0x7FA20C), 1u, 60u);
    for (int i = 0; i < 2; i++) {
        const uint32_t at = 0x849700 + 4 * i;
        int32_t pos, vel;
        std::memcpy(&pos, base + at, 4);
        std::memcpy(&vel, base + at + 8, 4);
        if (pos != last[i]) carry[i] = 0;  // placed again by the scene
        const int32_t sum = vel * int32_t(ticks) + carry[i];
        const int32_t step = sum >= 0 ? sum / 2 : -((1 - sum) / 2);  // floor
        carry[i] = sum - 2 * step;
        last[i] = pos + step;
        const int32_t before = last[i] - vel;  // the game adds vel next
        std::memcpy(base + at, &before, 4);
    }
}

// The chocolate pickup ("Choco", object handler 0x707F0, edi the object) spins and bobs on a phase [+0xD8] stepped by
// [0x7FA24C]: its angles are floats, but its height, the word [+0x16], is its first height [+0xDC] plus 10 plus 10 x
// cos(2 x phase) cut to a whole number, so it rose and fell in steps of a unit, every few frames at 60 FPS. The object's
// matrix (0x6AD30) adds the float [+0x1C] to that height, zero for the chocolate (level load, 0x6BA48), so the cut-off
// fraction goes there; the word, which the pickup's reach is measured from, stays as the game made it.
// [[hook]] before 0x708B2: cx the new height, about to go into [+0x16]
void ConkerChocoBob(X86Context& ctx, uint8_t* base) {
    float phase;
    std::memcpy(&phase, base + ctx.edi + 0xD8, 4);
    const int32_t first = int32_t(kernel::R32(ctx.edi + 0xDC));
    const float exact = float(first) + 10.0f + 10.0f * std::cos(2.0f * phase);
    const float frac = exact - float(int16_t(ctx.ecx & 0xFFFF));
    std::memcpy(base + ctx.edi + 0x1C, &frac, 4);
}

// Level object type 29, "Platform Move 3D" (0x6D1A0, the object on the stack): a platform that, once stood on (the
// byte [+0x9F] bit 4), moves from its first place (the int16s [+0xDA] x, [+0xD8] y, [+0xDC] z, kept at its first
// call) by the offsets in [+0x8C] (bytes: x, z, the frames to take, y; each x 64) and back. Its phase, the byte
// [+0xDF], goes 0..255 by 255 / frames a call, the place is the first place plus phase / 255 of the offsets cut to
// whole units, and the signed byte [+0xDE] counts the 100 calls it waits at the far end (then back) and the 100 it
// rests after coming home. All of it once a call, and 0x6A390 calls it once a frame whatever the ticks, so at 60 FPS
// it went twice as fast and waited half as long; the Bats Tower lift rose in 128 frames, 2.1 s, by 6, 7, 6, 7
// (XBE_OBJ_TRACE, 832 units at 2 phase a call). Above 30 the game's call runs once every two ticks, as on the
// console, from where its last one ended; the frames between show the platform part way along that move, its
// fraction of y in the float [+0x1C] that the matrix (0x6AD30) adds. The move is taken from the phase before the
// game's cut (ExactPos): part way along the cut 6, 7 it went 3.5, 3.5, 3, 3, and a generated picture, which blends
// the platform half a frame back but not the shadow's receiver the game builds on it, left the receiver 1.75 behind
// the planks on the long steps and Conker's shadow vanished there (capture 174001). Now 3.26 a frame, evenly. At
// rest at home it's called every frame, so a step onto it starts it at once. Riders are carried by the whole move
// [+0xAC/AE/B0] (0x6A720); the change of the fraction is added to them there.
namespace {
struct Mover {
    int16_t from[3] = {}, to[3] = {}, shown[3] = {};
    float from_at[3] = {}, to_at[3] = {};  // the same before the game cut them to whole units
    uint32_t ticks = 2;   // ticks of the game's last move shown, out of its 2
    float frac = 0;       // the fraction of y in [+0x1C]
    float carry = 0;      // the fraction's change this frame, for riders
    uint32_t frame = 0;   // g_object_frame when it moved
};
std::unordered_map<uint32_t, Mover> g_movers;
uint32_t g_object_frame = 0;  // 0x6A390's runs

void ReadPos(uint32_t o, int16_t* p) {
    for (uint32_t k = 0; k < 3; k++) p[k] = int16_t(kernel::R16(o + 0x14 + 2 * k));
}
void WritePos(uint8_t* base, uint32_t o, const int16_t* p) {
    std::memcpy(base + o + 0x14, p, 6);
}
// The place 0x6D1A0 works out from the phase [+0xDF] before it cuts it to whole units, as it does it: the offsets
// (bytes of [+0x8C]: x, z, -, y; each x 64) times phase x 1/255 ([0x648CEC]) plus the first place.
void ExactPos(uint8_t* base, uint32_t o, const int16_t* fallback, float* at) {
    if (kernel::R32(o + 0xD8) == 0) {
        for (uint32_t k = 0; k < 3; k++) at[k] = float(fallback[k]);
        return;
    }
    const int32_t first[3] = {int16_t(kernel::R16(o + 0xDA)), int16_t(kernel::R16(o + 0xD8)),
                              int16_t(kernel::R16(o + 0xDC))};
    const int32_t offset[3] = {int8_t(base[o + 0x8C]), int8_t(base[o + 0x8F]), int8_t(base[o + 0x8D])};
    float step;
    std::memcpy(&step, base + 0x648CEC, 4);
    const float part = float(base[o + 0xDF]) * step;
    for (uint32_t k = 0; k < 3; k++) at[k] = float(offset[k] * 64) * part + float(first[k]);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0006D1A0);
X86_FUNC(sub_0006D1A0) {
    const uint32_t o = kernel::R32(ctx.esp + 4);
    if (display::GameRate() <= 30) {
        g_movers.erase(o);
        __imp__sub_0006D1A0(ctx, base);
        return;
    }
    const uint32_t esp = ctx.esp;
    // The game's ret pops the return address; put it back for the next call. The handler also uses its argument's
    // slot as scratch ([esp+0x50] = 0 at 0x6D1F8 clears its low byte), so the object goes back in before each call:
    // a second call in one frame (a long frame after an F4 capture) got 00E1AB00 for 00E1AB70 and wrote 0x70 bytes
    // early, its [+0xD8] over the lift's list pointer [+0x68], which 0x68C70 then crashed on.
    auto call = [&] {
        std::memcpy(base + esp + 4, &o, 4);
        __imp__sub_0006D1A0(ctx, base);
        ctx.esp = esp;
    };
    int16_t entry[3];
    ReadPos(o, entry);
    Mover& m = g_movers[o];
    if (kernel::R32(o + 0xD8) == 0 || std::memcmp(entry, m.shown, 6) != 0) {
        // first call, or placed by someone else: start from where it is, the last move done
        m = Mover{};
        std::memcpy(m.from, entry, 6);
        std::memcpy(m.to, entry, 6);
        std::memcpy(m.shown, entry, 6);
        ExactPos(base, o, entry, m.to_at);
        std::memcpy(m.from_at, m.to_at, sizeof m.to_at);
        float f1c;
        std::memcpy(&f1c, base + o + 0x1C, 4);
        m.frac = f1c;
    }
    const float frac_entry = m.frac;
    const uint32_t ticks = std::clamp(kernel::R32(0x7FA20C), 1u, 8u);
    for (uint32_t t = 0; t < ticks; t++) {
        const bool still = std::memcmp(m.from, m.to, 6) == 0 && *(base + o + 0xDE) == 0;
        if (m.ticks >= 2 || still) {
            WritePos(base, o, m.to);
            std::memcpy(m.from, m.to, 6);
            call();
            ReadPos(o, m.to);
            std::memcpy(m.from_at, m.to_at, sizeof m.to_at);
            ExactPos(base, o, m.to, m.to_at);
            m.ticks = 0;
        }
        m.ticks++;
    }
    const float part = float(m.ticks) * 0.5f;
    float at[3];
    int16_t now[3];
    for (uint32_t k = 0; k < 3; k++) {
        at[k] = m.from_at[k] + (m.to_at[k] - m.from_at[k]) * part;
        now[k] = int16_t(k == 1 ? std::floor(at[k]) : std::lround(at[k]));
    }
    WritePos(base, o, now);
    std::memcpy(m.shown, now, 6);
    m.frac = at[1] - float(now[1]);
    std::memcpy(base + o + 0x1C, &m.frac, 4);
    m.carry = m.frac - frac_entry;
    m.frame = g_object_frame;
    for (uint32_t k = 0; k < 3; k++) {
        const int16_t move = int16_t(now[k] - entry[k]);
        std::memcpy(base + o + 0xAC + 2 * k, &move, 2);
    }
    std::memcpy(base + esp + 4, &o, 4);
    ctx.esp = esp + 4;  // the return address, as the game's ret pops it
}

// 0x6A720 carries a rider by a level object's move (eax the object's number, ebx the rider's y): the fraction a
// "Platform Move 3D" platform moved in [+0x1C] goes with it.
X86_EXTERN_FUNC(__imp__sub_0006A720);
X86_FUNC(sub_0006A720) {
    const uint32_t o = kernel::R32(0x8471B8) + ctx.eax * 0x150;
    const uint32_t y_at = ctx.ebx;
    __imp__sub_0006A720(ctx, base);
    if (g_movers.empty()) return;
    const auto it = g_movers.find(o);
    if (it == g_movers.end() || it->second.carry == 0 || it->second.frame != g_object_frame) return;
    float y;
    std::memcpy(&y, base + y_at, 4);
    y += it->second.carry;
    std::memcpy(base + y_at, &y, 4);
}

// 0x6A390 runs every level object's handler ([obj+0x88]) once a frame: the array [0x8471B8], [0x76FD10] of them,
// 0x150 apiece, the position int16s at +0x14/16/18, the float [+0x1C] added to y by the matrix (0x6AD30), the frame's
// move at +0xAC/AE/B0 (what riders are carried by). XBE_OBJ_TRACE=1 logs each object whose position, angles or scale changed in a
// frame, with its type's name from the table 0x58C1F0 (0x24 apiece: handler, ..., name pointer at +0x10), to tell
// which type moves a platform.
X86_EXTERN_FUNC(__imp__sub_0006A390);
X86_FUNC(sub_0006A390) {
    g_object_frame++;
    static const bool trace = diag::Env("XBE_OBJ_TRACE") != nullptr;
    if (!trace) {
        __imp__sub_0006A390(ctx, base);
        return;
    }
    static std::vector<uint8_t> before;
    static uint32_t frame = 0;
    frame++;
    const uint32_t objs = kernel::R32(0x8471B8);
    const uint32_t count = std::min(kernel::R32(0x76FD10), 4096u);
    before.resize(size_t(count) * 0x150);
    // changes since the last frame's handlers ran: the cutscene player (0x52B50, track kind 3) places objects, angles
    // and scale too, outside this loop
    static std::vector<uint8_t> after;
    static uint32_t after_objs = 0;
    const bool cutscene = base[0x76EC82] == 1 || base[0x76F0E0] == 1;
    if (cutscene)
        LOGR("objtrace: frame %u ticks %u cutscene clock %d end %d", frame, kernel::R32(0x7FA20C),
             int32_t(kernel::R32(0x76F0F8)), int32_t(kernel::R32(0x76F0E8)));
    if (after_objs == objs && after.size() == size_t(count) * 0x150) {
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* was = after.data() + size_t(i) * 0x150;
            const uint8_t* now = base + objs + i * 0x150;
            if (std::memcmp(was, now, 0x20) == 0 && std::memcmp(was + 0x7C, now + 0x7C, 0xC) == 0) continue;
            float a[6], m[3];
            std::memcpy(a, now + 4, 12);
            std::memcpy(a + 3, was + 4, 12);
            std::memcpy(m, now + 0x20 + 0x30, 12);  // the matrix's translation (0x6AD30 builds it at +0x20)
            LOGR("objtrace: frame %u outside obj %u pos %d %d %d ang %.3f %.3f %.3f (was %.3f %.3f %.3f) mtx t %.2f %.2f %.2f",
                 frame, i, int(int16_t(kernel::R16(objs + i * 0x150 + 0x14))),
                 int(int16_t(kernel::R16(objs + i * 0x150 + 0x16))), int(int16_t(kernel::R16(objs + i * 0x150 + 0x18))),
                 double(a[0]), double(a[1]), double(a[2]), double(a[3]), double(a[4]), double(a[5]), double(m[0]),
                 double(m[1]), double(m[2]));
        }
    }
    if (count) std::memcpy(before.data(), base + objs, size_t(count) * 0x150);
    __imp__sub_0006A390(ctx, base);
    after_objs = objs;
    after.assign(base + objs, base + objs + size_t(count) * 0x150);
    auto type_name = [&](uint32_t handler, uint32_t& index) -> const char* {
        for (index = 1; index < 90; index++) {
            const uint32_t e = 0x58C1F0 + index * 0x24;
            if (kernel::R32(e) == handler && kernel::R32(e + 0x10)) return reinterpret_cast<const char*>(base + kernel::R32(e + 0x10));
        }
        index = 0;
        return "?";
    };
    auto f32 = [&](const uint8_t* p) {
        float f;
        std::memcpy(&f, p, 4);
        return double(f);
    };
    auto s16 = [&](const uint8_t* p) {
        int16_t v;
        std::memcpy(&v, p, 2);
        return int(v);
    };
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t o = objs + i * 0x150;
        const uint8_t* was = before.data() + size_t(i) * 0x150;
        const uint8_t* now = base + o;
        // the angles [+4..+0xC] (radians x [0x648E18], 0x6AC90), the place +0x14..+0x1C and the scale +0x7C..+0x84
        if (std::memcmp(was, now, 0x20) == 0 && std::memcmp(was + 0x7C, now + 0x7C, 0xC) == 0) continue;
        const uint32_t handler = kernel::R32(o + 0x88);
        uint32_t index;
        const char* name = type_name(handler, index);
        LOGR("objtrace: frame %u ticks %u obj %u (%08X) type %u '%s' handler %06X pos %d %d %d step %d %d %d move %d %d %d "
             "f1c %.3f ang %.3f %.3f %.3f (was %.3f %.3f %.3f) scale %.3f %.3f %.3f p8c %08X d8 %08X dc %08X e0 %08X",
             frame, kernel::R32(0x7FA20C), i, o, index, name, handler, s16(now + 0x14), s16(now + 0x16), s16(now + 0x18),
             s16(now + 0x14) - s16(was + 0x14), s16(now + 0x16) - s16(was + 0x16), s16(now + 0x18) - s16(was + 0x18),
             s16(now + 0xAC), s16(now + 0xAE), s16(now + 0xB0), f32(now + 0x1C), f32(now + 4), f32(now + 8),
             f32(now + 0xC), f32(was + 4), f32(was + 8), f32(was + 0xC), f32(now + 0x7C), f32(now + 0x80),
             f32(now + 0x84), kernel::R32(o + 0x8C), kernel::R32(o + 0xD8), kernel::R32(o + 0xDC), kernel::R32(o + 0xE0));
    }
}

// 0x2EBAD0 (esi the character) moves an airborne character up and down in fixed substeps: as many as the time scale
// [0x7FDB8C] (the slow motion factor times ticks / 2) times 10, truncated (0x2EBB32), each taking [+0xD4] x 0.1 off the
// vertical speed [+0xD0] and adding the speed x 0.05 to y [+0x7C]. Heist's slow motion dive across the bank hall
// runs at a factor of 0.2: the console's frame, two ticks, has the scale 0x3E4CCC00 (0.1999998), one substep. At 60 a
// frame of one tick has 0x3DCCCC00 (0.0999999), no substep, so Conker hung at his take-off height through the slow
// part (deathwatch captures 133807, 133825) and rose and fell all at once when the dive sped up again, and flew on
// into the wall. Out of slow motion it's 10 a console frame, 5 a tick, so the loss was only in slow motion and the
// ramps. Above 30 each console frame gets the console's count (the scale of two ticks, times 10, truncated). An even
// count is split evenly over its ticks. An odd one (the dive's 1) would leave a tick without a substep, and Conker shook
// a pixel up and down each frame, so it runs as twice as many half substeps instead, a tick each: half the speed's
// loss, half the speed into y. A pair of those adds a quarter of a substep's own drop, 0.25 x 0.05 x [+0xD4] x 0.1,
// more to y than the console's one; y takes that off first, so two ticks end where the console's frame does.
// [[hook]] before 0x2EBB36: eax the substeps, xmm3 the speed's loss a substep, xmm4 0.05 (the speed's share into y)
void ConkerAirSubsteps(X86Context& ctx, uint8_t* base) {
    if (display::GameRate() <= 30) return;
    const uint32_t ticks = std::clamp(kernel::R32(0x7FA20C), 1u, 60u);
    float scale;
    std::memcpy(&scale, base + 0x7FDB8C, 4);
    const int32_t per = int32_t(scale * 2.0f / float(ticks) * 10.0f);  // a console frame's substeps (x2 exact at 1 tick)
    if (per <= 0) {
        ctx.eax = 0;
        return;
    }
    if (per % 2 == 0) {
        ctx.eax = uint32_t(per / 2) * ticks;
        return;
    }
    const uint32_t halves = uint32_t(per) * ticks;
    const uint32_t at = ctx.esi + 0x7C;
    float y;
    std::memcpy(&y, base + at, 4);
    y -= float(halves) * 0.125f * ctx.xmm[4].f[0] * ctx.xmm[3].f[0];
    std::memcpy(base + at, &y, 4);
    ctx.xmm[3].f[0] *= 0.5f;
    ctx.xmm[4].f[0] *= 0.5f;
    ctx.eax = halves;
}

// 0x2D9FD0 (edi the player): eases the signed word [player+0x1D4] toward [player+0x1D6] once a frame, by a twelfth
// of the gap and one more, never past it. The target comes from the ground Conker stands on (0x2D5340: the material
// [player+0x298] & 0x1F in the table at 0x59D820, against [player+0x110]): on BarnOutside's thatched roof it drops
// to about -172 on landing and climbs back to 0 by some 6 a 60th of a second. Right after the ease 0x2E34D0 kills
// the player outright, health [player+0x3AE] to 0, once the value is under -93. The console eased it 30 times a
// second, and against that climbing target it bottomed out near -72; at 60 FPS, eased twice as often, it chased the
// target down to -94 or -95 (deathwatch captures 135519, 135938), and Conker dropped dead on the roof. Above 30 it
// eases once a console frame (two ticks), as on the console.
X86_EXTERN_FUNC(__imp__sub_002D9FD0);
X86_FUNC(sub_002D9FD0) {
    static const bool every = diag::Env("XBE_EASE_EVERY_FRAME") != nullptr;
    if (every || display::GameRate() <= 30) {
        __imp__sub_002D9FD0(ctx, base);
        return;
    }
    const uint32_t now = display::Ticks(), ticks = base[0x7FA250];
    uint32_t frames = now / 2 - (now - std::min(now, ticks)) / 2;  // console frames this frame's ticks end
    int16_t cur, target;
    std::memcpy(&cur, base + ctx.edi + 0x1D4, 2);
    std::memcpy(&target, base + ctx.edi + 0x1D6, 2);
    for (; frames && cur != target; frames--) {
        const int32_t step = (int32_t(target) - int32_t(cur)) / 12;  // the function's divide, toward zero
        const int16_t next = int16_t(cur < target ? cur + step + 1 : cur + step - 1);
        cur = cur < target ? std::min(next, target) : std::max(next, target);
    }
    std::memcpy(base + ctx.edi + 0x1D4, &cur, 2);
    kernel::Return(ctx, ctx.eax, 0);
}

// 0x1A510 (emitter, flag; stdcall): a sound emitter's state machine, run once a frame for each (0x2D440). It counts
// two timers down by the frame's step ([0x7FA218]): +0xE8 to its next cue, which plays the cue (0x1A4C0) when it
// runs out, and +0x168 to its stop. XACT starts a 3D cue's stream once the cue is played and positioned, so the cue
// is heard from the frame its timer runs out. At 30 FPS the timers run out on a 33 ms grid: Harbour's battery, four
// emitters a few tens of ms apart playing the one cannonade, starts in two pairs of sample aligned copies, one wide
// volley. At 60 the grid is 16.7 ms and the four start apart, copies of one wave that comb into a hollow, metallic
// volley. Above 30 the timers move only on a console frame (two ticks), by the steps since the last one, so emitters
// start on the console's grid. XBE_EMITTER_EVERY_FRAME counts them every frame again.
X86_EXTERN_FUNC(__imp__sub_0001A510);
X86_FUNC(sub_0001A510) {
    static const bool every = diag::Env("XBE_EMITTER_EVERY_FRAME") != nullptr;
    if (every || display::GameRate() <= 30) {
        __imp__sub_0001A510(ctx, base);
        return;
    }
    using kernel::R32;
    auto rf = [&](uint32_t a) {
        float v;
        std::memcpy(&v, base + a, 4);
        return v;
    };
    auto wf = [&](uint32_t a, float v) { std::memcpy(base + a, &v, 4); };
    // the frame's place on the console's grid: the game thread runs every emitter in a frame, so one frame's state
    // serves them all
    static uint32_t frame = ~0u, half = ~0u;
    static float pending = 0, apply = 0;
    static bool boundary = true;
    const uint32_t now = display::Ticks();
    const float step = rf(0x7FA218);
    if (now != frame) {
        frame = now;
        boundary = now / 2 != half;
        if (boundary) {
            half = now / 2;
            apply = pending;  // the steps of the frames between, which this frame's count takes as well
            pending = 0;
        } else {
            pending += step;
            apply = 0;
        }
    }
    const uint32_t e = R32(ctx.esp + 4);
    // the function takes the step off each timer it counts: off a frame between console frames, give it back first;
    // on one, take the frames between off as well
    const float add = boundary ? -apply : step;
    if (rf(e + 0xE8) > 0) wf(e + 0xE8, std::max(rf(e + 0xE8) + add, boundary ? 0.0f : step));
    if (base[e + 5] && rf(e + 0x168) > 0) wf(e + 0x168, std::max(rf(e + 0x168) + add, boundary ? 0.0f : step));
    __imp__sub_0001A510(ctx, base);
}

// 0x2AD3B0, the loader's progress step between the files it loads, puts the front buffer up as the target
// (0x2ACA70), draws the loading screen into it (0x2ACB20, stdcall, the screen), puts the old target back, which shows
// it (d3d8.cpp ShowFront), and waits for the GPU. Each shown was a Present the loader waited on, ~45 ms, and most of a
// load; drawn but unshown, the thousands of a load cost the GPU seconds in the first frame after. The loading is quick
// here, so with loading::g_fade no screen is drawn: d3d::LoadingScreenWanted fades to black instead, the frames after
// fading back in. Off: every screen drawn and shown, as on the console.
bool loading::g_fade;

namespace {
std::atomic<int64_t> g_loading_ms{INT64_MIN / 2};  // when the loader's progress step last ran (steady clock)
int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

bool loading::Active() { return SteadyMs() - g_loading_ms.load(std::memory_order_relaxed) < 250; }

X86_EXTERN_FUNC(__imp__sub_002ACB20);
X86_FUNC(sub_002ACB20) {
    loadtrace::Scope trace(loadtrace::kScreen);
    g_loading_ms.store(SteadyMs(), std::memory_order_relaxed);
    if (loading::g_fade && !d3d::LoadingScreenWanted()) {
        kernel::Return(ctx, ctx.eax, 1);
        return;
    }
    __imp__sub_002ACB20(ctx, base);
}

// 0x2AD450, called by the same progress step before the screen when the loading screen is of kind 8 ([0x84A170]),
// draws the progress bar's new piece (from [0x84A164], what is drawn, to [0x84A168], how far the load is) as a
// blended quad pushed raw into the back buffer, then takes [0x84A168] as drawn. Unshown with loading::g_fade, those
// ~11,000 quads a load all went to the GPU in the first frame after it: a half second hitch in the level's opening
// circle reveal. Skipped with the screen, the bar kept up to date.
X86_EXTERN_FUNC(__imp__sub_002AD450);
X86_FUNC(sub_002AD450) {
    if (loading::g_fade && !d3d::LoadingScreenWanted()) {
        kernel::W32(0x84A164, kernel::R32(0x84A168));
        kernel::Return(ctx, ctx.eax, 0);
        return;
    }
    __imp__sub_002AD450(ctx, base);
}

// 0x352320 (esi the profile, [0x862CD0]) works out the multiplayer cheats the player has earned: Potty Mouth from the
// campaign, Chapter X on every difficulty or the class medals (byte +0x1439), Flame Fire's gold bullets from the
// MOD#YellowBullets stat, 1,500 kills online (+0x143B), and Purple Streak from MOD#PurpleBullets, 3,000 (+0x143D).
// Each sits after its on/off byte (+0x1438, +0x143A, +0x143C), which is left to the player. With no Xbox Live stats to
// earn them from, all three are unlocked here.
X86_EXTERN_FUNC(__imp__sub_00352320);
X86_FUNC(sub_00352320) {
    const uint32_t profile = ctx.esi;
    __imp__sub_00352320(ctx, base);
    base[profile + 0x1439] = 1;
    base[profile + 0x143B] = 1;
    base[profile + 0x143D] = 1;
}

// XBE_TRACE_FILTER: where XACT's DLS2 cutoffs come from (a muffled music stream in BrontoThroat asked for 100 Hz).
// 0x551846 (esi an XACT track, [esi+4] its voice) builds the track's DSFILTERDESC: cutoff in Hz = [esi+0x22] (set by
// the sequence's events, 0x554E61, maybe ramped by 0x55526D) + [esi+0x2A] (runtime parameter curves, 0x5515FB),
// clamped to 0..8192, Hz through 0x550B94 (4096 log2(2 sin(pi Hz / 48000)), 0 above 8000); resonance [esi+0x24] +
// [esi+0x2C]. 0x55152C (eax the curve's variable mapping, edx the variable's value) maps a variable through a curve
// of up to five points. 0x54BE03 (esi a ramp, when called from the list at 0x54BD99) steps a variable ramp: step [esi+0x1C] of [esi+0x26], value step *
// [esi+0x28] + [esi+0x2C], name [esi+0x18]. Each logs when what it saw changes.
namespace {
bool TraceFilter() {
    static const bool on = diag::Env("XBE_TRACE_FILTER") != nullptr;
    return on;
}
std::mutex g_filter_mu;
float GuestF32(const uint8_t* base, uint32_t va) {
    float f;
    std::memcpy(&f, base + va, 4);
    return f;
}
// a guest pointer whose next 32 bytes are committed (XACT's sounds live high in user space, at 0x7FFAxxxx)
bool GuestRam(uint32_t va) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + 31); }
std::string GuestName(const uint8_t* base, uint32_t va) {
    if (!GuestRam(va)) return "-";
    std::string s;
    for (uint32_t i = 0; i < 16 && base[va + i]; i++)
        s += base[va + i] >= 32 && base[va + i] < 127 ? char(base[va + i]) : '?';
    return s;
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00551846);
X86_FUNC(sub_00551846) {
    if (TraceFilter() && GuestRam(ctx.esi)) {
        const uint32_t t = ctx.esi;
        int16_t w[8];
        std::memcpy(w, base + t + 0x20, sizeof w);
        std::string key(reinterpret_cast<const char*>(w), sizeof w);
        std::lock_guard<std::mutex> lock(g_filter_mu);
        static std::unordered_map<uint32_t, std::string> seen;
        if (seen[t] != key) {
            seen[t] = key;
            const uint32_t from = kernel::R32(ctx.esp);
            // edx the sound: its curves' variables, 0x18 bytes each from [sound+0x14], [sound+0x18] of them, the
            // name at +8 and the number of curves at +3
            std::string rpcs;
            const uint32_t snd = ctx.edx, table = GuestRam(snd) ? kernel::R32(snd + 0x14) : 0;
            const uint32_t n = table ? std::min<uint32_t>(kernel::R32(snd + 0x18), 8) : 0;
            for (uint32_t i = 0; i < n && GuestRam(table + i * 0x18); i++)
                rpcs += " '" + GuestName(base, table + i * 0x18 + 8) + "'x" + std::to_string(base[table + i * 0x18 + 3]);
            // a sequence event (0x554E61, its instance at the caller's [ebp+0xC], its data at [instance+0x14]): the
            // data's first 16 bytes, type at +0, flags at +5, count +6, values +8/+0xA, duration +0xC
            std::string ev;
            if (from == 0x554E9D) {
                const uint32_t inst = kernel::R32(ctx.ebp + 0xC), data = GuestRam(inst) ? kernel::R32(inst + 0x14) : 0;
                if (GuestRam(data)) {
                    char b[96];
                    int k = std::snprintf(b, sizeof b, " event %08X step %u:", data, kernel::R16(inst + 0xA));
                    for (int i = 0; i < 16 && k < int(sizeof b) - 4; i++)
                        k += std::snprintf(b + k, sizeof b - k, " %02X", base[data + i]);
                    ev = b;
                }
            }
            LOGR("xactfilter: track %08X voice %08X sound %08X from %08X arg %u cutoff %d+%d res %d+%d (vol %d pitch "
                 "%d, +20..2E %d %d %d %d %d %d %d %d) curves%s%s",
                 t, kernel::R32(t + 4), snd, from, kernel::R32(ctx.esp + 4), w[1], w[5], w[2], w[6], w[0],
                 int16_t(kernel::R16(t + 0x1E)), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
                 rpcs.empty() ? " none" : rpcs.c_str(), ev.c_str());
        }
    }
    __imp__sub_00551846(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0055152C);
X86_FUNC(sub_0055152C) {
    if (TraceFilter() && GuestRam(ctx.eax) && GuestRam(kernel::R32(ctx.esp + 4))) {
        const uint32_t m = ctx.eax, curve = kernel::R32(ctx.esp + 4);
        int16_t pts[10];
        std::memcpy(pts, base + curve, sizeof pts);
        char b[256];
        std::snprintf(b, sizeof b, "map %08X value %u (x %g + %g) curve %08X: kind %u target %u, %u=%d %u=%d %u=%d %u=%d",
                      m, ctx.edx, GuestF32(base, m + 8), GuestF32(base, m + 0xC), curve, uint16_t(pts[0]),
                      uint16_t(pts[1]), uint16_t(pts[2]), pts[3], uint16_t(pts[4]), pts[5], uint16_t(pts[6]), pts[7],
                      uint16_t(pts[8]), pts[9]);
        std::lock_guard<std::mutex> lock(g_filter_mu);
        static std::unordered_map<uint32_t, std::string> seen;
        if (seen[curve] != b) {
            seen[curve] = b;
            LOGR("xactrpc: %s from %08X track index %u", b, kernel::R32(ctx.esp), kernel::R32(ctx.esp + 8));
        }
    }
    __imp__sub_0055152C(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0054BE03);
X86_FUNC(sub_0054BE03) {
    // only the ramp list's stepper (0x54BD99); 0x54C6B7 calls it with something else in esi
    if (TraceFilter() && kernel::R32(ctx.esp) == 0x54BD9E && GuestRam(ctx.esi)) {
        const uint32_t r = ctx.esi, step = kernel::R32(r + 0x1C), count = kernel::R16(r + 0x26);
        if (step == 0 || step >= count) {
            std::lock_guard<std::mutex> lock(g_filter_mu);
            LOGR("xactramp: %08X '%s' kind %u cue %08X step %u of %u: %g a step from %g (now %g)", r,
                 GuestName(base, kernel::R32(r + 0x18)).c_str(), kernel::R16(r + 0x20), kernel::R32(r + 0x30), step,
                 count, GuestF32(base, r + 0x28), GuestF32(base, r + 0x2C),
                 float(step) * GuestF32(base, r + 0x28) + GuestF32(base, r + 0x2C));
        }
    }
    __imp__sub_0054BE03(ctx, base);
}

// 0x55144B (esi the sound, args: the variable, its value): a cue's variable set (0x55041E, from a sequence's ramp at
// 0x54BE6A or the title); the name at [variable+0x14], logged when the value changes
X86_EXTERN_FUNC(__imp__sub_0055144B);
X86_FUNC(sub_0055144B) {
    const uint32_t var = kernel::R32(ctx.esp + 4);
    if (TraceFilter() && GuestRam(var)) {
        const std::string name = GuestName(base, kernel::R32(var + 0x14));
        const uint32_t value = kernel::R32(ctx.esp + 8);
        std::lock_guard<std::mutex> lock(g_filter_mu);
        static std::unordered_map<std::string, uint32_t> seen;
        const std::string key = std::to_string(ctx.esi) + name;
        auto it = seen.find(key);
        if (it == seen.end() || it->second != value) {
            seen[key] = value;
            LOGR("xactvar: sound %08X '%s' = %u (%08X, default %08X) from %08X", ctx.esi, name.c_str(), value, value,
                 kernel::R32(var + 0xC), kernel::R32(ctx.esp));
        }
    }
    __imp__sub_0055144B(ctx, base);
}

// Sound emitters that end after a set number of 60 Hz ticks, a looped one (0x30730, ecx the emitter, its countdown
// at [[+0x48]+4]) and a timed one (0x30BC0, its own +0x48), count down by the frame's ticks [0x7FA208] in the pause
// menu too, where the game's time stands still: a long sound (the It's War boss missile's 37 s beep) ended early
// after a few pauses. While paused ([0x7FA275]) the countdown is given back this frame's ticks before the update
// takes them, so it holds. The looped update skips its subtraction only on paths that free the countdown and end the
// emitter, so the extra ticks cannot pile up. (After Conker: Live & Recompiled's fix.)
X86_EXTERN_FUNC(__imp__sub_00030730);
X86_FUNC(sub_00030730) {
    if (base[0x7FA275]) {
        const uint32_t desc = kernel::R32(ctx.ecx + 0x48);
        if (desc > 0x10000 && mem::IsCommitted(desc) && int32_t(kernel::R32(desc + 4)) >= 1)
            kernel::W32(desc + 4, kernel::R32(desc + 4) + kernel::R32(0x7FA208));
    }
    __imp__sub_00030730(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_00030BC0);
X86_FUNC(sub_00030BC0) {
    if (base[0x7FA275] && int32_t(kernel::R32(ctx.ecx + 0x48)) >= 1)
        kernel::W32(ctx.ecx + 0x48, kernel::R32(ctx.ecx + 0x48) + kernel::R32(0x7FA208));
    __imp__sub_00030BC0(ctx, base);
}

// The UI page draw (0x24D170, eax the page) moves its clock [0x849C40] and every element's animation by dt [0x7FA21C],
// or by a fixed 1/30 s when dt is 0, which it is while paused: the pause screen's animations (the Quit? box's Yes / No
// flash) ran one 30 FPS frame per frame, four times real time at 120. Paused, dt is this frame's step [0x7FA24C] / 30
// for the call (1/30 at 30 FPS as before), then 0 again. Nothing else in the UI code reads dt. (After Conker: Live &
// Recompiled's fix.)
X86_EXTERN_FUNC(__imp__sub_0024D170);
X86_FUNC(sub_0024D170) {
    float step, dt;
    std::memcpy(&step, base + 0x7FA24C, 4);
    std::memcpy(&dt, base + 0x7FA21C, 4);
    if (!base[0x7FA275] || dt != 0.0f || !(step > 0.0f)) {
        __imp__sub_0024D170(ctx, base);
        return;
    }
    const float scaled = step / 30.0f, zero = 0.0f;
    std::memcpy(base + 0x7FA21C, &scaled, 4);
    __imp__sub_0024D170(ctx, base);
    std::memcpy(base + 0x7FA21C, &zero, 4);
}

// A UI list's input (0x249ED0, eax the list) turns the pad's state into four answers: up and down move the cursor
// [list+0x24], left and right set the item's toggle. A sideways list (the byte [list+0x29], the pause screen's Quit?
// Yes / No) swaps the stick's axes, so stick left goes to Yes and right to No, but not the D-pad's bits (the input
// record [[0x8470FC + pad*4] + 8], 1 up, 2 down, 4 left, 8 right; pad [0x776558], the record 0x75A0B4 for 2 and up):
// the D-pad and the arrow keys moved it only with down (Yes) and up (No). In such a list the D-pad's bits are swapped
// for the call as the stick's axes are: left counts as down, right as up, up as right and down as left. Not while
// [0x862D08] holds. (After Conker: Live & Recompiled's fix.)
//
// The mouse chooses a dialog's word by the answers, not by the pad (menus::ListSelect): after the call, the one for
// the next item (the first argument's byte) or the one before (the second's) is set, and 0x249D00 moves the cursor and
// plays its sound as for a press.
X86_EXTERN_FUNC(__imp__sub_00249ED0);
X86_FUNC(sub_00249ED0) {
    const uint32_t list = ctx.eax, next = kernel::R32(ctx.esp + 4), prev = kernel::R32(ctx.esp + 8);
    auto select = [&] {
        if (const int step = menus::ListSelect(list)) base[step > 0 ? next : prev] = 1;
    };
    const uint32_t pad = base[0x776558];
    uint32_t rec = 0;
    if (base[ctx.eax + 0x29] && !base[0x862D08]) {
        if (pad < 2) {
            const uint32_t input = kernel::R32(0x8470FC + pad * 4);
            if (input > 0x10000 && mem::IsCommitted(input + 8)) rec = kernel::R32(input + 8);
        } else {
            rec = 0x75A0B4;
        }
    }
    if (!rec || !mem::IsCommitted(rec + 8)) {
        __imp__sub_00249ED0(ctx, base);
        select();
        return;
    }
    const uint8_t was = base[rec + 8];
    base[rec + 8] = uint8_t((was & ~0x0Fu) | (was & 1u ? 8u : 0u) | (was & 2u ? 4u : 0u) | (was & 4u ? 2u : 0u) |
                            (was & 8u ? 1u : 0u));
    __imp__sub_00249ED0(ctx, base);
    base[rec + 8] = was;
    select();
}

// A character's world matrix is built before each draw (0x808F0, the character's index on the stack) from three
// angles in degrees: x [+0x1C0], y [+0x114], z [+0x1CC]. The final arena's cutscene lays Berri's body down by playing
// "stance" with x = -90, the standing pose tipped flat, then switches her to "deadpose2", already lying, and leaves x
// at -90 through "Right, squirrel, I think you're coming vit me": the lying pose tipped again, head down through the
// floor, feet up (the Xbox's own, as in its gameplay videos). While her animation is a "deadpose", x = -90 is drawn
// as 0. The animation's name: entry [+0xA4] of her table [[char+0x74]+0x50], 12 bytes each, the name first.
// (After Conker: Live & Recompiled's fix.)
X86_EXTERN_FUNC(__imp__sub_000808F0);
X86_FUNC(sub_000808F0) {
    const uint32_t list = kernel::R32(0x84A5F8), idx = kernel::R32(ctx.esp + 4);
    if (idx <= 0x80 && GuestRam(list)) {
        const uint32_t c = list + idx * 0x6D0;
        if (kernel::R32(c + 0x68) == 0x97 && kernel::R32(c + 0x1C0) == 0xC2B40000u) {  // -90.0f
            const uint32_t anim = kernel::R32(c + 0xA4), kind = kernel::R32(c + 0x74);
            if (anim < 0x100 && GuestRam(kind) && GuestRam(kernel::R32(kind + 0x50))) {
                const uint32_t tbl = kernel::R32(kind + 0x50);
                const uint32_t name = kernel::R32(tbl + anim * 12);
                char text[64] = {};  // GuestName stops at 16 characters, short of "berimatrix\\deadpose"
                if (GuestRam(name))
                    for (uint32_t i = 0; i + 1 < sizeof text && base[name + i]; i++) text[i] = char(base[name + i]);
                if (std::strstr(text, "berimatrix\\deadpose")) kernel::W32(c + 0x1C0, 0);  // set again every frame
            }
        }
    }
    __imp__sub_000808F0(ctx, base);
}

// The main menu's boards Game 1 to 3 are titled by callbacks (0x204E80, 0x204EE0, 0x204F40, cdecl: the element, the
// address of the text buffer's pointer, the colour) that copy their slot's found save's name ([[0x84B120 + 4 slot]+8]),
// else the slot's name in the current language ([record+0x2C4], what an empty slot shows). A save is named in the
// language it was made in, so one made in English still said "Game 1" in German. After the game's copy the title is
// the language's name always; the save keeps its own (0x352EB0 finds slot and language by it, the folders follow
// it). In Japanese ([0x7FA1DC] 2) the slot's own name is "Game 1" too: ゲーム 1 to 3, the game's word. (After Conker: Live &
// Recompiled's fix.)
namespace {
void SlotTitle(uint32_t slot, uint32_t pbuf, uint8_t* base) {
    using kernel::R32;
    const uint32_t dst = GuestRam(pbuf) ? R32(pbuf) : 0, rec = R32(0x84B120 + 4 * slot);
    if (!GuestRam(dst) || !GuestRam(rec)) return;
    auto put = [&](uint32_t i, uint16_t c) { std::memcpy(base + dst + 2 * i, &c, 2); };
    if (R32(0x7FA1DC) == 2) {
        static const uint16_t jp[] = {0x30B2, 0x30FC, 0x30E0, ' '};  // ゲーム
        for (uint32_t i = 0; i < 4; i++) put(i, jp[i]);
        put(4, uint16_t('1' + slot));
        put(5, 0);
        return;
    }
    const uint32_t src = R32(rec + 0x2C4);
    if (!GuestRam(src) || !kernel::R16(src)) return;
    for (uint32_t i = 0; i < 31; i++) {
        const uint16_t c = kernel::R16(src + 2 * i);
        put(i, c);
        if (!c) return;
    }
    put(31, 0);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00204E80);
X86_FUNC(sub_00204E80) {
    const uint32_t pbuf = kernel::R32(ctx.esp + 8);
    __imp__sub_00204E80(ctx, base);
    SlotTitle(0, pbuf, base);
}
X86_EXTERN_FUNC(__imp__sub_00204EE0);
X86_FUNC(sub_00204EE0) {
    const uint32_t pbuf = kernel::R32(ctx.esp + 8);
    __imp__sub_00204EE0(ctx, base);
    SlotTitle(1, pbuf, base);
}
X86_EXTERN_FUNC(__imp__sub_00204F40);
X86_FUNC(sub_00204F40) {
    const uint32_t pbuf = kernel::R32(ctx.esp + 8);
    __imp__sub_00204F40(ctx, base);
    SlotTitle(2, pbuf, base);
}

// Two bullet effect makers (0xBEB70, 0xBF3B0) start the bullet's fly-by sound with 0x22D90 and keep its emitter's slot
// (what CAudioSoundEmitterContainer_Add, 0x2E4F0, returns) at effect +0xF8; the effect's clean-up (0xBEB00, run by the
// effect free 0x13D1C0) removes that slot (0x2E660). When the fly-by ended first the container had already dropped the
// emitter and given the slot to the next sound, and the clean-up cut that sound off: Conker's "This isn't fun
// anymore" at the It's War boat jump, three runs in eight at 120 FPS. The owner of each slot of the container the
// clean-up uses ([[[0x847024]+0x40]+4], 0x80 slots) is noted: every Add there clears the slot's owner and one made by
// 0x22D90 for the two makers (its returns 0xBF39D and 0xBF9C9, [esp+0x10] the effect's +0x60) sets it. The clean-up
// removes the slot only while its owner is still the effect; otherwise +0xF8 is made -1, the makers' own "no sound",
// first. (After Conker: Live & Recompiled's fix.)
namespace {
constexpr uint32_t kEmitSlots = 0x80;
uint32_t g_emit_owner[kEmitSlots] = {};
uint32_t g_emit_pending = 0;

uint32_t EmitContainer() {
    uint32_t m = kernel::R32(0x847024);
    if (!m || !GuestRam(m) || !(m = kernel::R32(m + 0x40)) || !GuestRam(m)) return 0;
    return kernel::R32(m + 4);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00022D90);
X86_FUNC(sub_00022D90) {
    const uint32_t ret = kernel::R32(ctx.esp);
    g_emit_pending = (ret == 0xBF39D || ret == 0xBF9C9) ? kernel::R32(ctx.esp + 0x10) - 0x60 : 0;
    __imp__sub_00022D90(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0002E4F0);
X86_FUNC(sub_0002E4F0) {  // stdcall (container, emitter), returns the slot
    const uint32_t cont = kernel::R32(ctx.esp + 4);
    const uint32_t own = kernel::R32(ctx.esp) == 0x22F7C ? g_emit_pending : 0;
    g_emit_pending = 0;
    __imp__sub_0002E4F0(ctx, base);
    if (ctx.eax < kEmitSlots && cont == EmitContainer()) g_emit_owner[ctx.eax] = own;
}

X86_EXTERN_FUNC(__imp__sub_000BEB00);
X86_FUNC(sub_000BEB00) {  // cdecl (effect)
    const uint32_t fx = kernel::R32(ctx.esp + 4);
    if (fx && GuestRam(fx)) {
        const uint32_t slot = kernel::R32(fx + 0xF8);
        if (slot < kEmitSlots) {
            if (g_emit_owner[slot] == fx)
                g_emit_owner[slot] = 0;
            else
                kernel::W32(fx + 0xF8, 0xFFFFFFFFu);
        }
    }
    __imp__sub_000BEB00(ctx, base);
}
