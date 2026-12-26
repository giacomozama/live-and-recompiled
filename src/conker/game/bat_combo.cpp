// The baseball bat's three-hit combo, made easier to time (settings.toml bat_combo, bat_combo::Mode). Single player only:
// in a match every press reaches the game as it is.
//
// The combo, in 0x329E80 (esi the player, ecx the control's mode, which takes presses only at 0x53 and 0x54; stack:
// the player's state record, whose +0x38 points to the player's actions; called once a tick from the bat's state
// 0x32A300). Its fields are in the player's weapon record W = [player+0x568]:
//   +0x548  the combo's table group, 1 while a combo runs, 0 none
//   +0x54C  the swing to come, 1 to 3
//   +0x558  a byte that blocks the judging (seen 0)
//   +0x55C  a lockout in seconds: 0.5 after a miss, no swing starts until it runs out
//   +0x560  T, seconds left to press for the next swing
//   +0x564  the window: a press counts while T is under it
//   +0x568  a press taken, its swing queued: it starts once the swing playing ([player+0xA4], the clip) passes a frame
// The timers count down by the frame's seconds ([0x7FA21C], 0x2D57E3), so they hold at any frame rate. The first press
// starts swing 1 at once and sets T = (a + b) / 60 and the window b / 60 from the swing's row of the table at 0x74A3B8
// (0x60 bytes a row: the clips, their rates, then a at +0x50, b at +0x54 and the queued swing's start frame at +0x58).
// The next press is judged by T: while T is at the window or over it (the first a ticks) it is too early, and the
// combo ends with the 0.5 s lockout; under it the press is taken and T is set again from the next row. Pressing too
// late lets T run out, which ends it with the lockout too. A press while a swing is queued starts the combo over from
// swing 1. Rows: swing 1 a 15 b 20 (16), swing 2 a 12 b 13 (17), swing 3 a 0 (the end). The actions' +0x24 is the
// attack's press this tick, +0x28 the attack held (0x4D470: the pad's buttons 0x8000, RT in single player).
//
// The modes work on what 0x329E80 sees, put back after it returns:
//   kHold       attack held: a press each time the window opens, so one press and holding swings all three
//   kMash       a press that would be too early, or come while a swing is queued, never reaches the game
//   kIndicator  the game's timing, shown by a ring at the centre of the screen (Draw), which collapses into the
//               centre once the press for swing 3 is taken
//
// The Sneeker's katana and saber in a match have the same combo, with the same weapon record fields and timing (15 20,
// 12 13, then the end); ecx the state record, stack: the player, eax the control's mode, the press the actions' +0x24:
//   katana  0x321990, mode 0x12 the combo's; its clips' table 0x74A158, rows from 0x74A1A8
//   saber   0x322BF0, any mode but 9; table 0x74A290, rows from 0x74A2E0. A press standing still ([W+0x390], the measured
//           walk speed, 0) plays one swing (0x322A50); moving it starts the combo; with a target in reach (0x3227E0) a
//           special (clip 0x5C6). The clip names Conker's table (0x71F930) gives its ids, the Demolisher's HandsOut
//           and Berserk ones, are not a match's: the katana's ids name knife jumps there too
// Only the ring applies there, its own setting (g_sneeker, the Multiplayer tab), for a player on a local pad (actions
// slots 0 to 3; bots and system link peers have others) with one view on screen: the modes that change presses stay
// out of matches.
//
// XBE_BAT_TRACE=1 logs every press the combo sees, before and after, and what the mode did to it.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>

#include "common/bat_combo.h"
#include "common/feel.h"
#include "core/diag.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

uint32_t bat_combo::g_mode;
bool bat_combo::g_sneeker;

namespace {

using kernel::G;

constexpr uint32_t kMatchFlag = 0x7819D5;
constexpr uint32_t kViewsLess1 = 0x84A144;  // the views on screen, less one
constexpr uint32_t kActions = 0x763260, kActionsSize = 0x1B0, kActionSlots = 21;
constexpr uint32_t kPress = 0x24, kHeld = 0x28, kAttack = 0x8000;
constexpr uint32_t kWeapon = 0x568, kClip = 0xA4, kMode = 0xA0;
constexpr uint32_t kGroup = 0x548, kSwing = 0x54C, kBlock = 0x558, kLockout = 0x55C, kLeft = 0x560, kWindow = 0x564,
                   kQueued = 0x568;

// when the first player's combo function last ran, host seconds
std::atomic<double> g_melee_at{-1};
std::atomic<double> g_reload_at{-1};
std::atomic<double> g_combat_at{-1};
std::atomic<uint32_t> g_combat_code{0};
// the weapon in hand's state key, as the game derives it (0x32FDA0 finds the list entry whose weapon id [[entry+0x1C]] maps
// through the table at 0x74B2F0 (8 bytes an id) to the key a state passes in, [state+0x30]; the bat's 0x32A300 is run for the
// keys 0x75 and 0x76), and when it was read. Taken from the list itself every tick, so it holds out of combat mode too
std::atomic<double> g_slot_at{-1};
std::atomic<uint32_t> g_slot_code{0};

bool Tracing() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_BAT_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Combo {
    uint32_t group = 0, swing = 0;
    bool block = false, queued = false;
    float lockout = 0, left = 0, window = 0;

    static Combo Read(uint32_t w) {
        Combo c;
        c.group = kernel::R32(w + kGroup);
        c.swing = kernel::R32(w + kSwing);
        c.block = G<uint8_t>(w + kBlock) != 0;
        c.queued = G<uint8_t>(w + kQueued) != 0;
        c.lockout = G<float>(w + kLockout);
        c.left = G<float>(w + kLeft);
        c.window = G<float>(w + kWindow);
        return c;
    }
    // a combo runs, between two swings
    bool Running() const { return int32_t(group) > 0 && left > 0.0f; }
    // a press now would be judged by T, not start the combo over
    bool Judged() const { return Running() && !block && lockout == 0.0f && !queued; }
    bool InWindow() const { return Judged() && left < window; }
};

// what Draw shows, from the game thread
struct Shown {
    std::mutex lock;
    double at = -1;       // when the combo was last seen, host seconds
    bool judged = false;  // waiting for the next press
    bool katana = false;  // the Sneeker's katana or saber's (bat_combo::g_sneeker), else the bat's (kIndicator)
    float left = 0, window = 0, total = 0;  // T, the window, T when it was last set
    double missed = -1, taken = -1;  // when a press was last too early or late, and last taken for swing 2
    double done = -1;                // when the press for swing 3 was taken: the combo complete
} g_shown;

// pressed: the attack's press reached the game this tick
void Publish(const Combo& before, const Combo& after, bool pressed, bool katana) {
    const double now = Now();
    std::lock_guard lock(g_shown.lock);
    if (after.left > g_shown.left + 1e-4f || !g_shown.judged) g_shown.total = after.left;
    g_shown.at = now;
    g_shown.katana = katana;
    g_shown.judged = after.Judged();
    g_shown.left = after.left;
    g_shown.window = after.window;
    if (before.lockout == 0.0f && after.lockout > 0.0f) g_shown.missed = now;
    // taken: judged in the window, and the game queued the swing or started it (swing 3's starts at once and ends the
    // combo, group 0)
    const bool taken = pressed && before.InWindow() && after.lockout == 0.0f &&
                       (after.queued || after.swing != before.swing || after.group != before.group);
    if (taken) (before.swing >= 3 ? g_shown.done : g_shown.taken) = now;
}

const char* kModeNames[] = {"original", "hold", "mash", "indicator"};

}  // namespace

X86_EXTERN_FUNC(__imp__sub_00329E80);
X86_FUNC(sub_00329E80) {
    if (const uint32_t st = kernel::R32(ctx.esp + 4); st && kernel::R32(st + 0x38) == kActions) g_melee_at = Now();
    const uint32_t mode = bat_combo::g_mode;
    const uint32_t player = ctx.esi;
    const uint32_t state = kernel::R32(ctx.esp + 4);
    const uint32_t actions = state ? kernel::R32(state + 0x38) : 0;
    const bool ours = mode != bat_combo::kOriginal && mode < bat_combo::kModes && !G<uint8_t>(kMatchFlag) && player &&
                      actions >= kActions && actions < kActions + kActionSlots * kActionsSize &&
                      (actions - kActions) % kActionsSize == 0;
    if (!ours && !Tracing()) {
        __imp__sub_00329E80(ctx, base);
        return;
    }
    const uint32_t w = kernel::R32(player + kWeapon);
    const Combo before = Combo::Read(w);
    const uint32_t press = actions ? kernel::R32(actions + kPress) : 0;
    const uint32_t held = actions ? kernel::R32(actions + kHeld) : 0;
    uint32_t sent = press;
    if (ours) {
        switch (mode) {
            case bat_combo::kHold:
                if (!(press & kAttack) && (held & kAttack) && before.InWindow()) sent = press | kAttack;
                break;
            case bat_combo::kMash:
                if ((press & kAttack) && before.Running() && !before.InWindow()) sent = press & ~kAttack;
                break;
            default:
                break;
        }
        if (sent != press) kernel::W32(actions + kPress, sent);
    }

    const uint32_t ecx = ctx.ecx;
    const uint32_t clip = kernel::R32(player + kClip);
    __imp__sub_00329E80(ctx, base);

    if (sent != press) kernel::W32(actions + kPress, press);
    const Combo after = Combo::Read(w);
    if (ours && mode == bat_combo::kIndicator) Publish(before, after, (sent & kAttack) != 0, false);

    if (Tracing() && ((press | sent) & kAttack)) {
        LOGR("bat: %s press%s (mode %#x clip %#x) group %u swing %u T %.3f window %.3f lockout %.2f queued %d -> group "
             "%u swing %u T %.3f window %.3f lockout %.2f queued %d",
             kModeNames[std::min<uint32_t>(mode, bat_combo::kModes - 1)],
             sent == press ? "" : (sent & kAttack) ? " (added)" : " (dropped)", ecx, clip, before.group,
             before.swing, before.left, before.window, before.lockout, before.queued, after.group, after.swing,
             after.left, after.window, after.lockout, after.queued);
    }
}

// a class's combo in a match (the Sneeker's katana and saber): the indicator alone, for a player on a local pad with
// one view on screen. judged: eax is the control's mode that takes the combo
static void ClassCombo(X86Context& ctx, uint8_t* base, void (*original)(X86Context&, uint8_t*), bool judged,
                       const char* name) {
    const uint32_t player = kernel::R32(ctx.esp + 4);
    const uint32_t state = ctx.ecx;
    const uint32_t actions = state ? kernel::R32(state + 0x38) : 0;
    if (judged && actions == kActions) g_melee_at = Now();
    const bool local = player && actions >= kActions && actions < kActions + 4 * kActionsSize &&
                       (actions - kActions) % kActionsSize == 0 && kernel::R32(kViewsLess1) == 0;
    const bool shown = bat_combo::g_sneeker && local && judged;
    if (!shown && !(Tracing() && judged && player && actions)) {
        original(ctx, base);
        return;
    }
    const uint32_t w = kernel::R32(player + kWeapon);
    const uint32_t press = kernel::R32(actions + kPress);
    const Combo before = Combo::Read(w);
    const uint32_t clip = kernel::R32(player + kClip);
    original(ctx, base);
    const Combo after = Combo::Read(w);
    if (shown) Publish(before, after, press != 0, true);
    if (Tracing() && press) {
        LOGR("bat: %s press (actions %#x slot %d, views %u%s, clip %#x) group %u swing %u T %.3f window %.3f lockout "
             "%.2f queued %d -> group %u swing %u T %.3f window %.3f lockout %.2f queued %d",
             name, actions, int(actions - kActions) / int(kActionsSize), kernel::R32(kViewsLess1) + 1,
             shown ? ", shown" : "", clip, before.group, before.swing, before.left, before.window, before.lockout, before.queued,
             after.group, after.swing, after.left, after.window, after.lockout, after.queued);
    }
}

X86_EXTERN_FUNC(__imp__sub_00321990);
X86_FUNC(sub_00321990) { ClassCombo(ctx, base, __imp__sub_00321990, ctx.eax == 0x12, "katana"); }

X86_EXTERN_FUNC(__imp__sub_00322BF0);
X86_FUNC(sub_00322BF0) { ClassCombo(ctx, base, __imp__sub_00322BF0, ctx.eax != 9, "saber"); }

// The weapon in hand's state (0x32E6F0, eax the player's weapon list): X reloads (0x3319F0) the weapon's ammo record, found
// by the slot's [+0x7C]: 0 the list's own at +0x29C, 1 the slot's at +0x30, else none. A magazine's record has a size
// at +0xC (the clip at +8)
X86_EXTERN_FUNC(__imp__sub_0032E6F0);
X86_FUNC(sub_0032E6F0) {
    const uint32_t list = ctx.eax;
    feel::Weapon(list);
    if (list && !G<uint8_t>(kMatchFlag) && kernel::R32(list + 0x30) == 0) {
        const uint32_t held = list + 0x40 + kernel::R32(list + 0x34) * 0x38;
        const uint32_t def = kernel::R32(held + 0x1C);
        const uint32_t id = def ? kernel::R32(def) : 0xFFFFFFFF;
        g_slot_code = id < 0x4C ? kernel::R32(0x74B2F0 + id * 8) : 0;
        g_slot_at = Now();
        const uint32_t player = kernel::R32(list + 0xC);
        const uint32_t entry = list + 0x40 + kernel::R32(list + 0x34) * 0x38;
        const uint32_t table = kernel::R32(entry + 0x1C);
        if (player && table && (kernel::R32(player + 0x60) & 0xFFFF) == 0) {
            const uint32_t slot = table + kernel::R32(entry + 8) * 0xD8;
            const uint32_t which = kernel::R32(slot + 0x7C);
            const uint32_t record = which == 0 ? table + 0x29C : which == 1 ? slot + 0x30 : 0;
            // combat mode is the control mode W+0xA0 (0 out of it, the weapon's state in it; the bat's is 0x75)
            const uint32_t w = kernel::R32(player + kWeapon);
            // in combat mode with the weapon in hand (W+0xA0 holds its state key, and stays holding it with the weapon away: the
            // stage W+0x1F8 is 1 or 2 only with it drawn, as the game's own state 9 reads it)
            const uint32_t code = g_slot_code.load(), stage = w ? kernel::R32(w + 0x1F8) : 0;
            if (w && code != 0 && kernel::R32(w + kMode) == code && (stage == 1 || stage == 2)) g_combat_at = Now(), g_combat_code = code;
            // not full: the clip (+8) short of its size (a size of 1, the musket's, never shows it), and not already reloading: 0x3327A0, which the game asks before 0x3319F0,
            // is true while the slot's timer [slot+0x98] differs from the constant at 0x648CF8
            const bool reloading = G<float>(slot + 0x98) != G<float>(0x648CF8);
            if (record && !reloading && kernel::R32(record + 0xC) > 1 && kernel::R32(record + 8) != kernel::R32(record + 0xC) && w && kernel::R32(w + kMode) != 0) g_reload_at = Now();
        }
    }
    // a match: the first player's weapon, reloadable while its clip is short of its size and it is not reloading (the touch
    // controller's Reload button). Combat mode is single player's; XBE_AIM_TRACE=1 logs what is read
    else if (list && G<uint8_t>(kMatchFlag) && kernel::R32(list + 0x30) == 0) {
        const uint32_t player = kernel::R32(list + 0xC);
        const uint32_t entry = list + 0x40 + kernel::R32(list + 0x34) * 0x38;
        const uint32_t table = kernel::R32(entry + 0x1C);
        if (player && player == kernel::R32(0x84A5F8) && table && (kernel::R32(player + 0x60) & 0xFFFF) == 0) {
            const uint32_t slot = table + kernel::R32(entry + 8) * 0xD8;
            const uint32_t which = kernel::R32(slot + 0x7C);
            const uint32_t record = which == 0 ? table + 0x29C : which == 1 ? slot + 0x30 : 0;
            const bool reloading = G<float>(slot + 0x98) != G<float>(0x648CF8);
            // not while the Sneeker flies its drone (the short at +0x3AE with the state at +0xA4 one of its three): the gun's clip is not the one in hand
            const uint32_t state = mem::IsCommitted(player + 0xA4 + 3) ? kernel::R32(player + 0xA4) : 0;
            const bool piloting = mem::IsCommitted(player + 0x3AE + 1) && (G<uint8_t>(player + 0x3AE) | G<uint8_t>(player + 0x3AF)) &&
                                  (state == 0x50F || state == 0x510 || state == 0x752);
            const bool ok = record && !piloting && !reloading && kernel::R32(record + 0xC) > 1 && kernel::R32(record + 8) != kernel::R32(record + 0xC);
            if (ok) g_reload_at = Now();
            if (Tracing()) {
                static double last = 0;
                if (Now() - last > 1.0) last = Now(), LOGR("bat: match reload read: which %u record %#x clip %u of %u reloading %d -> %s", which, record, record ? kernel::R32(record + 8) : 0, record ? kernel::R32(record + 0xC) : 0, int(reloading), ok ? "shown" : "hidden");
            }
        }
    }
    __imp__sub_0032E6F0(ctx, base);
}

bool bat_combo::Reloadable() { return Now() - g_reload_at.load() < 0.3; }

static bool IsMelee(uint32_t code) { return code == 0x75 || code == 0x76; }

bool bat_combo::Ranged() { return Now() - g_combat_at.load() < 0.3 && !IsMelee(g_combat_code.load()); }

// The special single-player weapons that fire on one press. The table at 0x74A0B0 (12 bytes a state: code, a weapon
// index, the camera file's path) names each state's code: 2 and 0x13 "cataplult" (the slingshot, 0x32B260), 0xA "knives"
// (0x32BEC0), 0xC "Bazooka" (the stationary one) and 0x16 "walkingBazooka" (the Lift Tunnel's, which walks); 9 is the uzi.
// While one is in play the player's control mode W+0xA0 holds its code (the weapon's own functions compare it with the
// state's code at +0x30, 0x301410).
bool bat_combo::Aiming() { return Aiming(false); }

// context_only: the pad modes B leaves (the icon's), not the ones a tap fires: the walking bazooka (0x16) is left out,
// and any state the pad started is in
bool bat_combo::Aiming(bool context_only) {
    constexpr uint32_t kPlayers = 0x84A5F8;
    if (G<uint8_t>(kMatchFlag)) return false;
    const uint32_t player = kernel::R32(kPlayers);
    if (!player || !mem::IsCommitted(player + 0x568 + 3)) return false;
    const uint32_t w = kernel::R32(player + kWeapon);
    if (!w || !mem::IsCommitted(w + kMode + 3)) return false;
    const uint32_t mode = kernel::R32(w + kMode);
    // a pad's state: the pad sets its mode in W+0x97 (0x2F48A0 hands it to W+0xA0 on B), so the control mode equals it while
    // the state runs (the hypnotist's watch at DinoArena's centre: 0xF, measured, clips 0xB4 and 0xB6)
    // the uzi (9) is combat mode, not a pad's state: Combat is the crosshair crossed out there, not the lightbulb
    const bool pad = mode != 0 && mode != 9 && mode == (G<uint8_t>(w + 0x97) & 0x7F);
    const bool aiming = mode == 2 || mode == 0x13 || mode == 0xA || mode == 0xC || (context_only ? pad : mode == 0x16);
    return aiming;
}

bool bat_combo::MeleeCombat() { return Now() - g_combat_at.load() < 0.3 && IsMelee(g_combat_code.load()); }

bool bat_combo::Melee() {
    // a sight only for a ranged weapon seen in hand (the held slot's state names one); anything else, empty hands before the
    // pan included, is the sword
    if (Now() - g_slot_at.load() < 0.3) { const uint32_t code = g_slot_code.load(); return code == 0 || IsMelee(code); }
    return true;
}

#if __has_include(<imgui.h>) && !defined(XBE_HEADLESS)

#include <imgui.h>

#include "common/display.h"
#include "common/photo.h"

void bat_combo::Draw() {
    if ((g_mode != kIndicator && !g_sneeker) || display::HudHidden() || photo::Active()) return;
    double at, missed, taken, done;
    bool judged, katana;
    float left, window, total;
    {
        std::lock_guard lock(g_shown.lock);
        at = g_shown.at, missed = g_shown.missed, taken = g_shown.taken, done = g_shown.done;
        judged = g_shown.judged, katana = g_shown.katana, left = g_shown.left, window = g_shown.window, total = g_shown.total;
    }
    const double now = Now();
    const double age = now - at;
    if (at < 0 || !(katana ? g_sneeker : g_mode == kIndicator)) return;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const ImVec2 c(std::round(display.x * 0.5f), std::round(display.y * 0.5f));
    const float r = std::max(10.0f, std::round(display.y * 0.028f));
    const float line = std::max(2.0f, std::round(display.y / 300.0f));
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    constexpr int kSegments = 48;
    constexpr float kPi = 3.14159265f;
    // an arc from a0 to a1 (radians, the whole circle closed), thick wide outwards from radius, over a dark copy of
    // itself a pixel wider each side for contrast on bright scenes: both stroke the one path, so they stay centred
    auto arc = [&](float radius, float a0, float a1, ImU32 col, float thick) {
        const bool whole = a1 - a0 >= 2.0f * kPi - 1e-4f;
        const int segments = std::max(2, int(std::ceil(float(kSegments) * (a1 - a0) / (2.0f * kPi))));
        if (whole) a1 = a0 + 2.0f * kPi * float(kSegments - 1) / float(kSegments);
        const ImDrawFlags flags = whole ? ImDrawFlags_Closed : ImDrawFlags_None;
        const float mid = radius + 0.5f * thick;
        dl->PathArcTo(c, mid, a0, a1, whole ? kSegments - 1 : segments);
        dl->PathStroke(IM_COL32(0, 0, 0, (col >> IM_COL32_A_SHIFT & 0xFF) / 2), flags, thick + 2.0f);
        dl->PathArcTo(c, mid, a0, a1, whole ? kSegments - 1 : segments);
        dl->PathStroke(col, flags, thick);
    };
    auto ring = [&](float radius, ImU32 col, float thick) { arc(radius, 0.0f, 2.0f * kPi, col, thick); };
    auto rgba = [](int r, int g, int b, float a) { return IM_COL32(r, g, b, int(std::clamp(a, 0.0f, 1.0f) * 255.0f)); };

    // a press just taken: a green ring opening out; one missed: a red one
    auto flash = [&](double when, double length, int cr, int cg, int cb) {
        const float u = float((now - when) / length);
        if (when < 0 || u < 0.0f || u >= 1.0f) return;
        ring(r * (1.0f + 0.6f * u), rgba(cr, cg, cb, 1.0f - u), line * 1.5f);
    };
    flash(taken, 0.25, 90, 230, 110);
    flash(missed, 0.4, 235, 70, 60);

    // the combo complete: the green ring collapses into the centre, faster as it goes
    constexpr double kCollapse = 0.3;
    if (const float u = float((now - done) / kCollapse); done >= 0 && u >= 0.0f && u < 1.0f) {
        const float e = u * u;
        const float alpha = u < 0.7f ? 1.0f : (1.0f - u) / 0.3f;
        ring(r * (1.0f - e), rgba(90, 230, 110, alpha), line * 2.0f * (1.0f - 0.5f * e));
        dl->AddCircleFilled(c, line * (1.0f + 1.5f * e), rgba(90, 230, 110, alpha), 16);
    }

    // the flashes play out after the bat's state stops judging (swing 3's start ends the calls); the ring only while
    // they go on: not in the bat's state this moment, or the game is paused
    if (!judged || age > 0.2) return;

    const float t = std::max(0.0f, left - float(age));  // T now, run on from when it was read
    if (t >= window) {
        // too early: the target ring dim, a ring closing on it as the window nears
        const float span = std::max(total - window, 1e-3f);
        const float u = std::clamp((total - t) / span, 0.0f, 1.0f);
        ring(r, rgba(255, 255, 255, 0.35f), line);
        ring(r * (1.0f + 1.6f * (1.0f - u)), rgba(255, 255, 255, 0.25f + 0.6f * u), line);
    } else {
        // the window: the ring green and thick, its arc the time left in it
        const float u = std::clamp(t / std::max(window, 1e-3f), 0.0f, 1.0f);
        ring(r, rgba(90, 230, 110, 0.35f), line * 2.0f);
        const float top = -kPi * 0.5f;
        if (u > 0.0f) arc(r, top, top + 2.0f * kPi * u, rgba(90, 230, 110, 1.0f), line * 2.0f);
    }
}

#else  // no ImGui here (the headless harness)

void bat_combo::Draw() {}

#endif
