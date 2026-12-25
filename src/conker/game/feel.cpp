// Adaptive triggers and grip haptics (common/feel.h) from the game's own state.
//
// Rumbles. The game starts every rumble through 0x15A3F0 (cdecl: a description, two more), which makes an object that
// ages it and hands its strengths to the pad through 0x3D2910 (0x806FE0 + 0x14 a pad: the byte +0 the player's
// vibration option, +8 and +0xC the speeds). The description: +0 flags (1 ends after its time, 2 runs until its owner
// ends it), +2 the time in 60ths (word), +4 and +8 the heavy and the light motor's strength, 0 to 1, +0xC the local
// players it is for (a bit each), +0xD the function that varies it (-1 none). It makes nothing while the game is paused
// or in a cutscene (the flags in Quiet), nor for a player whose view is covered or fading (Covered; the first half
// second of a level too). The pad has one pair of speeds, so an object that ends stills the one that started after it: a
// gun's rumble, an object a shot, stutters. Here each becomes a pulse (haptics::Play), which add up, and the call's
// return address tells a shot from the rest: 0xE8DAA, 0xE8B0B and 0x114639 are the weapons' fire functions, all of them
// at full strength whatever the weapon, 0xAD9EE a blade's or a fist's hit. Some weapons have no rumble at all (single
// player's shotgun): their shots are seen by the magazine, which goes down.
//
// The weapon. 0x32E6F0 runs each tick for each player's weapon list (see bat_combo.cpp): the player at +0xC, the held
// slot's index at +0x34, the slots 0x38 apart from +0x40, whose +0x1C is the weapon's definition with its id at +0 (the
// names at 0x74A950, 8 bytes an id) and whose +8 is its mode, 0xD8 a mode; the mode's +0x7C says where its ammunition is
// (0 the definition's +0x29C, 1 the mode's own +0x30, else none), a record with the magazine at +8 of +0xC, and its
// +0x98 differs from the constant at 0x648CF8 while it reloads. In single player the weapon is out while the control
// mode ([player+0x568]+0xA0) is the weapon's state (0x74B2F0, 8 bytes an id) and the stage (+0x1F8) is 1 or 2.
// A player at a pad has [player+0x564], whose byte +0x2A8 is their number here; [0x8470FC + 4 * number]+8 points to
// their pad's bytes, +0 in use, +2 the port.
//
// The tail hover. 0x2F3B70 starts it on the second press of a jump, in single player and with no weapon out, and keeps
// the clip ([player+0xA4]) at 0xE9, characters\conker\Single\tailhover, until he drops or lands, whatever he wears.
//
// XBE_FEEL_TRACE=1 logs the weapon, the triggers' effects and every rumble.
#include "common/feel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "common/gamepad.h"
#include "core/diag.h"
#include "core/haptics.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

bool feel::g_triggers[input::kPorts] = {true, true, true, true};
uint32_t feel::g_resistance_percent[input::kPorts] = {100, 100, 100, 100};
uint32_t feel::g_shake_percent[input::kPorts] = {100, 100, 100, 100};
bool feel::g_detail[input::kPorts] = {true, true, true, true};

namespace {

using haptics::Pulse;
using haptics::Trigger;
using kernel::G;
using kernel::R32;
using Kind = Trigger::Kind;

constexpr uint32_t kMatchFlag = 0x7819D5;

bool Tracing() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_FEEL_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool Readable(uint32_t va, uint32_t size) { return va && mem::IsCommitted(va) && mem::IsCommitted(va + size - 1); }

// what a weapon is like to hold
enum class Class : uint8_t {
    None,      // nothing the attack trigger would feel
    Auto,      // fires as long as the trigger is held
    Gun,       // a shot a pull
    Heavy,     // the same, with a kick
    Stream,    // a flame or a beam
    Sling,     // drawn against its rubber
    Blade,     // swung
    Throw,
};

Class ClassOf(uint32_t id) {
    switch (id) {
        case 0x01: case 0x04: case 0x08:             // DP_500, Sturm21, Strayfur
        case 0x14: case 0x15: case 0x16: case 0x18:  // the turret's, dropship's and jeep's guns, the thopter
        case 0x24: case 0x29: case 0x2A: case 0x2C:  // single player's uzi, hive gun and WWII gun, the bike's
        case 0x2F: case 0x49: case 0x4A:             // the tank's front gun, the beehive's, the machine gun turret
            return Class::Auto;
        case 0x09: case 0x2B: case 0x32: case 0x33:  // Hogster, crossbow, Krotch_45, Van Helsing's crossbow
            return Class::Gun;
        case 0x02: case 0x03: case 0x06: case 0x44:  // Widowmaker (the sniper's), Bazooka, Shotgun, Widowmaker again
        case 0x17: case 0x23: case 0x25: case 0x2D:  // the tank's gun, single player's shotgun and bazooka, Fauster
        case 0x2E: case 0x30: case 0x43:             // the base's sentry, Wireguide2, the bazooka that walks
            return Class::Heavy;
        case 0x07: case 0x0B: case 0x1F: case 0x20:  // Plague_Gun, Sinurator, Medgun2, Arc_Weld1
        case 0x34: case 0x36: case 0x48:             // flamethrower, piss, the jeep's flames
            return Class::Stream;
        case 0x27: case 0x45:  // the catapults
            return Class::Sling;
        case 0x05: case 0x0A: case 0x31: case 0x46: case 0x47:  // Dagger, Sabre, Berserk, baseball bat, frying pan
        case 0x4B:                                              // the suit's fists
            return Class::Blade;
        case 0x26: case 0x28: case 0x37: case 0x39: case 0x3A:  // knives, bog roll, bomb, the two canisters
            return Class::Throw;
        default:
            return (id >= 0x0C && id <= 0x12) || (id >= 0x3B && id <= 0x41) ? Class::Throw : Class::None;  // grenades
    }
}

struct Held {
    double at = -1;  // when its list last ran: it stops with the player, the pause menu and most cutscenes
    uint32_t id = 0;
    Class cls = Class::None;
    bool out = false;    // in hand, ready to use
    bool dry = false;    // an empty magazine, or it is being changed
    bool reloading = false;
    uint32_t swing = 0;  // the three-hit combo's swing, 0 none
    uint32_t rounds = 0;  // in the magazine
    double shot = -1;  // the last one
    double gap = 0;    // between a burst's shots, evened out; 0 for a single shot
    float hz = 0;      // the rate the trigger shakes at for it
};
std::mutex g_lock;  // the lists and the pads are the game's threads, but not always one
Held g_held[input::kPorts];

// the port of a local player by their number, -1 none
int PortOf(uint32_t number) {
    constexpr uint32_t kPads = 0x8470FC, kPadCount = 2;
    if (number >= kPadCount) return -1;
    const uint32_t holder = R32(kPads + 4 * number);
    if (!Readable(holder + 8, 4)) return -1;
    const uint32_t pad = R32(holder + 8);
    if (!Readable(pad, 3) || !G<uint8_t>(pad)) return -1;
    const int port = G<uint8_t>(pad + 2);
    return port < input::kPorts ? port : -1;
}

// paused, in a cutscene, or between levels, as 0x15A3F0 has it
bool Quiet() {
    return G<uint8_t>(0x8493EC) || R32(0x776574) || G<uint8_t>(0x7FA273) || G<uint8_t>(0x7FA274) || G<uint8_t>(0x7FA275) ||
           G<uint8_t>(0x862D08) || (G<uint8_t>(kMatchFlag) && R32(0x849ACC));
}

// a player's view, by their number: covered (0xFE560) or fading out (0xFB970: [+0x771C50] 0 a fade in, which goes on
// for a while after a level starts)
bool Covered(uint32_t number) { return G<float>(0x771C28 + 4 * number) != 0.0f || R32(0x771C50 + 0x20 * number) != 0; }

// impulse triggers (Xbox One and Series): they add taps of their own and leave the game's grip rumble as it is
bool Impulse(int port) { return feel::g_triggers[port] && (haptics::Caps(port) & haptics::kImpulse); }

bool Detailed(int port) { return feel::g_detail[port] && (haptics::Caps(port) & haptics::kGrips); }

// the vibration option (single player's, or the profile's in a match) and its strength
float Strength(int port) {
    if (!G<uint8_t>(0x806FE0 + 0x14 * uint32_t(port))) return 0;
    return float(std::min(gamepad::g_vibration_percent[port], 100u)) / 100.0f;
}

float Scaled(uint32_t percent) { return float(std::min(percent, 100u)) / 100.0f; }

// the share of what a pulse asks of the impulse triggers: the trigger vibration setting, none with the triggers off
float TriggerShare(int port) { return feel::g_triggers[port] ? Scaled(feel::g_shake_percent[port]) : 0.0f; }

void Shake(int port, Pulse p, const char* what) {
    const float s = Strength(port);
    if (Tracing())
        LOGR("feel: player %d shakes, %s: %.2f %.2f for %.2f and %.2f s, at %.2f", port + 1, what, p.low, p.high, p.hold, p.decay, s);
    p.low *= s, p.high *= s;
    // what the callers asked of the triggers, at the player's trigger vibration setting
    p.trigger_left *= TriggerShare(port), p.trigger_right *= TriggerShare(port);
    haptics::Play(port, p);
}

// a tap in the impulse triggers alone, which the vibration setting and its strength scale
void Tap(int port, Pulse p, const char* what) {
    const float s = Strength(port);
    if (s <= 0) return;
    p.low = p.high = 0;
    if (Tracing()) LOGR("feel: player %d's triggers tap, %s: %.2f %.2f", port + 1, what, p.trigger_left, p.trigger_right);
    p.trigger_left *= TriggerShare(port) * s, p.trigger_right *= TriggerShare(port) * s;
    haptics::Play(port, p);
}

Pulse ShotPulse(Class c) {
    // the last two: what the left and right impulse triggers shake with, a gentle tap by weapon (the right is the attack's)
    switch (c) {
        case Class::Auto: return {0.6f, 0.9f, 0.1f, 0, 0.015f, 0.05f, 0, 0.15f};
        case Class::Heavy: return {1.0f, 1.0f, 0, 0, 0.07f, 0.28f, 0, 0.35f};
        case Class::Stream: return {0.35f, 0.3f, 0, 0.02f, 0.05f, 0.08f, 0, 0.1f};
        case Class::Sling: return {0.4f, 0.7f, 0.2f, 0, 0.01f, 0.09f, 0, 0.18f};
        default: return {0.75f, 0.9f, 0.2f, 0, 0.03f, 0.12f, 0, 0.25f};
    }
}

// a shot: noted for the triggers, and what it does to the grips. One the magazine and a rumble both tell of is one
constexpr double kAutoGap = 0.2;  // seconds; shots closer than this are one burst
bool Shot(int port, Class& cls) {
    std::lock_guard lock(g_lock);
    Held& h = g_held[port];
    const double now = Now();
    if (now - h.shot < 0.04) return false;
    const double gap = now - h.shot;
    h.gap = gap >= kAutoGap ? 0 : h.gap > 0 ? h.gap + (gap - h.gap) * 0.25 : gap;
    h.shot = now;
    cls = h.cls == Class::None || h.cls == Class::Blade || h.cls == Class::Throw ? Class::Gun : h.cls;
    if (h.gap > 0 && cls != Class::Stream) cls = Class::Auto;
    return true;
}

// the attack's trigger and the aim's for a weapon, at a player's settings. rate: shots a second while it fires, 0 not
void Effects(Class c, float rate, bool kick, int port, Trigger& left, Trigger& right) {
    const float push = Scaled(feel::g_resistance_percent[port]), shake = Scaled(feel::g_shake_percent[port]);
    left = right = {};
    if (c == Class::None || c == Class::Blade) return;  // nothing pushes back against a swing
    if (c != Class::Throw) left = {Kind::Resist, 0.15f, 0, 0.3f * push};
    if (shake > 0 && rate > 0 && c == Class::Stream) {
        right = {Kind::Rattle, 0.1f, 0, 0.35f * shake, 45};
        return;
    }
    if (shake > 0 && rate > 0) {
        right = {Kind::Rattle, 0.1f, 0, 0.9f * shake, rate};
        return;
    }
    if (shake > 0 && kick) {
        right = {Kind::Rattle, 0.1f, 0, shake, 35};
        return;
    }
    switch (c) {
        case Class::Auto: right = {Kind::Resist, 0.2f, 0, 0.45f * push}; break;
        case Class::Gun: right = {Kind::Break, 0.3f, 0.55f, 0.65f * push}; break;
        case Class::Heavy: right = {Kind::Break, 0.25f, 0.65f, push}; break;
        case Class::Stream: right = {Kind::Resist, 0.3f, 0, 0.3f * push}; break;
        case Class::Sling: right = {Kind::Resist, 0.1f, 0.9f, push}; break;
        case Class::Throw: right = {Kind::Break, 0.2f, 0.6f, 0.5f * push}; break;
        case Class::None: case Class::Blade: break;
    }
}

constexpr double kStale = 0.3;       // seconds without its list: no weapon
constexpr double kKick = 0.09;       // a heavy gun's kick in the trigger

const char* Name(uint32_t id) {
    const uint32_t name = id < 0x4C ? R32(0x74A950 + 8 * id) : 0;
    return Readable(name, 1) ? reinterpret_cast<const char*>(mem::Base() + name) : "?";
}

// the tail hover's hum, for as long as it lasts
void Hover(int port) {
    constexpr uint32_t kPlayer = 0x84A5F8, kClip = 0xA4, kTailHover = 0xE9;
    static bool on[input::kPorts] = {};
    bool hover = false;
    if (!G<uint8_t>(kMatchFlag) && Detailed(port) && !Quiet() && PortOf(0) == port) {
        const uint32_t player = R32(kPlayer);
        hover = Readable(player + kClip, 4) && R32(player + kClip) == kTailHover;
    }
    if (hover || on[port]) haptics::Purr(port, hover ? Strength(port) : 0.0f);
    if (hover != on[port] && Tracing()) LOGR("feel: player %d's tail %s, at %.2f", port + 1, hover ? "hums" : "rests", Strength(port));
    on[port] = hover;
}

}  // namespace

void feel::Weapon(uint32_t list) {
    if (!Readable(list, 0x40)) return;
    const uint32_t player = R32(list + 0xC);
    if (!Readable(player + 0x564, 8)) return;
    const uint32_t local = R32(player + 0x564), w = R32(player + 0x568);
    if (!Readable(local, 0x2A9)) return;  // a bot or a peer
    const int port = PortOf(G<uint8_t>(local + 0x2A8));
    if (port < 0) return;
    const uint32_t slot = list + 0x40 + R32(list + 0x34) * 0x38;
    if (!Readable(slot, 0x20)) return;
    const uint32_t def = R32(slot + 0x1C);
    const uint32_t mode = def + R32(slot + 8) * 0xD8;
    const bool known = Readable(def, 0x2AC) && Readable(mode, 0x9C);
    const uint32_t id = known ? R32(def) : 0;
    const bool match = G<uint8_t>(kMatchFlag), alive = (R32(player + 0x60) & 0xFFFF) == 0;
    bool out = known && alive;
    if (out && !match) {
        const uint32_t state = id < 0x4C ? R32(0x74B2F0 + 8 * id) : 0;
        const uint32_t stage = Readable(w, 0x570) ? R32(w + 0x1F8) : 0;
        // the ones a context pad hands out (bat_combo::Aiming) are out by the control mode alone
        const bool lent = state == 2 || state == 0x13 || state == 0xA || state == 0xC || state == 0x16;
        out = state && Readable(w, 0x570) && R32(w + 0xA0) == state && (stage == 1 || stage == 2 || lent);
    }
    bool reloading = false, empty = false;
    uint32_t rounds = 0;
    if (known) {
        const uint32_t which = R32(mode + 0x7C), ammo = which == 0 ? def + 0x29C : which == 1 ? mode + 0x30 : 0;
        reloading = G<float>(mode + 0x98) != G<float>(0x648CF8);
        rounds = ammo ? R32(ammo + 8) : 0;
        empty = ammo && R32(ammo + 0xC) > 0 && rounds == 0;
    }
    const uint32_t swing = Readable(w, 0x570) && int32_t(R32(w + 0x548)) > 0 ? R32(w + 0x54C) : 0;

    bool clicked = false, swung = false, fired = false;
    {
        std::lock_guard lock(g_lock);
        Held& h = g_held[port];
        const bool same = h.id == id && Now() - h.at < kStale;
        if (same && out && h.out) {
            clicked = h.reloading && !reloading && !empty;
            swung = swing && swing != h.swing;
            fired = rounds < h.rounds && !h.reloading;
            // the catapults have neither a magazine nor a rumble: the attack's press ([actions+0x24]) is the shot
            const uint32_t press = R32(0x763260 + 0x1B0 * G<uint8_t>(local + 0x2A8) + 0x24);
            fired |= h.cls == Class::Sling && (press & 0x8000) && Now() - h.shot > 0.4;
        }
        if (Tracing() && (!same || h.out != out || h.dry != (reloading || empty)))
            LOGR("feel: player %d holds %X %s, %s%s%s (match %d, mode %X stage %u)", port + 1, id, Name(id), out ? "out" : "away",
                 reloading ? ", reloading" : "", empty ? ", empty" : "", match, Readable(w, 0x570) ? R32(w + 0xA0) : 0,
                 Readable(w, 0x570) ? R32(w + 0x1F8) : 0);
        h.at = Now();
        h.id = id;
        h.cls = ClassOf(id);
        h.out = out;
        h.reloading = reloading;
        h.dry = reloading || empty;
        h.swing = swing;
        h.rounds = rounds;
    }
    Class cls;
    fired = fired && Shot(port, cls);
    if (Quiet()) return;
    if (Impulse(port)) {
        if (fired) Tap(port, ShotPulse(cls), "a shot without a rumble");
        if (swung) Tap(port, {0, 0, 0, 0.04f, 0, 0.12f, 0, 0.18f}, "a swing");
    }
    if (!Detailed(port)) return;
    if (fired) Shake(port, ShotPulse(cls), "a shot without a rumble");
    if (clicked) Shake(port, {0.25f, 0.8f, 0, 0, 0.005f, 0.035f}, "reloaded");
    if (swung) Shake(port, {0.2f, 0.3f, 0.3f, 0.04f, 0, 0.12f, 0, 0.18f}, "a swing");
}

void feel::Update(int port) {
    if (port < 0 || port >= input::kPorts || !(haptics::Caps(port) & (haptics::kTriggers | haptics::kGrips))) return;
    haptics::SetCoils(port, g_detail[port]);
    Hover(port);
    Trigger left, right;
    if (g_triggers[port] && !Quiet()) {
        std::lock_guard lock(g_lock);
        Held& h = g_held[port];
        const double now = Now();
        if (h.out && now - h.at < kStale) {
            // kept through a burst: shots fall on ticks, and one a tick early must not start the effect over
            const float rate = now - h.shot < kAutoGap && h.gap > 0 ? std::clamp(float(1.0 / h.gap), 5.0f, 30.0f) : 0.0f;
            if (rate == 0 || h.hz == 0 || std::abs(rate - h.hz) > 0.25f * h.hz) h.hz = std::round(rate);
            // an empty gun's trigger is slack; one that has just fired its last shot still kicks
            const bool kick = h.cls == Class::Heavy && now - h.shot < kKick;
            if (!h.dry || kick) Effects(h.cls, h.hz, kick, port, left, right);
        }
    }
    if (Tracing()) {
        static Trigger last[input::kPorts][2];
        if (last[port][0] != left || last[port][1] != right)
            LOGR("feel: player %d's triggers: left %d %.2f, right %d %.2f to %.2f at %.2f, %.0f Hz", port + 1, int(left.kind), left.strength,
                 int(right.kind), right.start, right.end, right.strength, right.hz);
        last[port][0] = left, last[port][1] = right;
    }
    haptics::SetTrigger(port, 0, left);
    haptics::SetTrigger(port, 1, right);
}

void feel::Try(int port) {
    if (port < 0 || port >= input::kPorts) return;
    Trigger left, right;
    if (g_triggers[port]) {
        Effects(Class::Heavy, 0, false, port, left, right);
        Trigger unused;
        Effects(Class::Auto, 15, false, port, unused, left);  // a machine gun in the other one
    }
    const float s = gamepad::g_vibration[port] ? Scaled(gamepad::g_vibration_percent[port]) : 0;
    haptics::SetCoils(port, g_detail[port]);
    const float share = g_triggers[port] ? Scaled(g_shake_percent[port]) : 0.0f;
    // a shotgun's kick in the right trigger and a lighter machine gun's in the left
    haptics::Try(port, left, right, {s, s, 0, 0, 0.1f, 0.5f, 0.15f * share, 0.35f * share});
}

// 0x15A3F0: each rumble (see the top). The players whose controller takes pulses leave its mask
X86_EXTERN_FUNC(__imp__sub_0015A3F0);
X86_FUNC(sub_0015A3F0) {
    const uint32_t from = R32(ctx.esp), what = R32(ctx.esp + 4);
    const uint8_t flags = G<uint8_t>(what), players = G<uint8_t>(what + 0xC);
    const float low = std::clamp(G<float>(what + 4), 0.0f, 1.0f), high = std::clamp(G<float>(what + 8), 0.0f, 1.0f);
    const float seconds = float(G<int16_t>(what + 2)) / 60.0f;
    const bool shot = from == 0xE8DAA || from == 0xE8B0B || from == 0x114639;
    const bool quiet = Quiet();
    uint8_t left = players;
    for (uint32_t number = 0; number < 2; number++) {
        const int port = players & 1u << number ? PortOf(number) : -1;
        if (port < 0) continue;
        Class cls;
        const bool fired = shot && !quiet && Shot(port, cls);
        if (Impulse(port) && !quiet && !Covered(number)) {  // the game's own rumble goes on in the grips
            if (fired) Tap(port, ShotPulse(cls), "a shot");
            else if (from == 0xAD9EE) Tap(port, {0, 0, 0, 0, 0.03f, 0.14f, 0, 0.18f}, "a hit");
        }
        // one that ends by itself and holds its strength; the others keep the motors
        if (!(flags & 1) || flags & 2 || G<int8_t>(what + 0xD) != -1 || !Detailed(port)) continue;
        left &= uint8_t(~(1u << number));
        if (quiet || Covered(number)) continue;
        if (fired) Shake(port, ShotPulse(cls), "a shot");
        else if (from == 0xAD9EE) Shake(port, {low, high, 0.2f, 0, 0.03f, 0.14f, 0, 0.18f}, "a hit");
        else if (!shot) Shake(port, {low, high, 0, 0, 0.35f * seconds, 0.8f * seconds}, "a rumble");
    }
    if (Tracing())
        LOGR("feel: rumble from %X: %s, %.2f s, %.2f %.2f, players %X, %X left to the motors%s", from,
             shot ? "a shot" : flags & 2 ? "until ended" : "timed", seconds, low, high, players, left, quiet ? ", quiet" : "");
    if (players && !left) {
        ctx.eax = 0;  // as while quiet: no object
        ctx.esp += 4;
        return;
    }
    if (left != players) G<uint8_t>(what + 0xC) = left;
    __imp__sub_0015A3F0(ctx, base);
}
