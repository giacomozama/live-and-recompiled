// A match's wheels for the Android touch controller (common/touch_wheel.h). The HUD (0x1C7C60, its object hud) keeps three wheel
// states, [hud+0x3C] the items', [hud+0x4C] the weapon's modes' and [hud+0x48] the weapons', each a struct with a dword at +0
// that is 1 while the wheel's button is held (the wheel is drawn then, or while its fade at +0xC differs from 0x648CF8's value),
// a dword at +4 that is 1 once it has opened, and the fade at +0xC easing to the value at +0x10. The wheel is the player's
// weapon list (the inventory, [[hud+0x38]], the player at +0x0C), and 0x32E6F0 (run each frame with the player's actions as its
// argument, 0x763260 + 0x1B0 a player) picks from the left stick while the wheel is held:
// - weapons: the slots in use (the byte at +0x40 + 0x38 a slot), the slot at +0x34; the pick writes +0x20 = 0, +0x34 = the slot and
//   +0x24 = the float at 0x649228
// - items: four of 0x20 bytes from +0x200, in use while the first byte is 1 and the dword at +0x14 is not 10, the item at
//   +0x3C; the pick writes +0x3C and +0x28 = the float at 0x649228
// - modes: the held slot's own choices (the slot at +0x40 + 0x38 [+0x34], its definition at +0x1C, [def+0x10] of them 0xD8
//   bytes apart from +0x14, left out where the byte at def+0x81 + 0xD8 i is set unless the byte at +0x10 is), the mode at slot +8,
//   which 0x32FAB0 sets (the list in eax, the mode in edx, checked against the definition's count); the wheel only does it for
//   a mode that is not the current one while the current mode's timer (def + 0xB0 + 0xD8 current) is 0, once a frame (slot +0xC)
// The wheel's index among these is kept in the actions, +0xE0 for the weapons', +0xE4 the modes' and +0xE8 the items'.
#include "common/touch_wheel.h"

#include <atomic>
#include <cctype>
#include <cstring>
#include <string>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "common/warp.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "gpu/shaders.h"

namespace touch_wheel {
namespace {

using kernel::R32;

constexpr uint32_t kMatch = 0x7819D5, kActions = 0x763260, kActionsSize = 0x1B0, kSetMode = 0x32FAB0;
constexpr uint32_t kInventory = 0x38, kOwner = 0x0C, kPort = 0x60, kState = 0x568, kSwitch = 0x530;
constexpr uint32_t kWheel[3] = {0x3C, 0x4C, 0x48};  // by kind
constexpr uint32_t kSwitchConst = 0x649228;

std::atomic<uint32_t> g_hud{0};      // the first player's HUD, as the last Before saw it
std::atomic<int> g_pending{-1};      // the kind asked to choose, -1 none
std::atomic<int> g_pending_at{0};
// the wheel state Before put in the held state, and what it held
struct Forced {
    uint32_t state = 0, held = 0, opened = 0, fade = 0, target = 0;
};
thread_local Forced g_forced;

bool Readable(uint32_t va, uint32_t n) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + n - 1); }

uint32_t Inventory(uint32_t hud) {
    if (!Readable(hud + kInventory, 4)) return 0;
    const uint32_t inventory = R32(hud + kInventory);
    return Readable(inventory, 0x300) ? inventory : 0;
}

// the first player's: the inventory's player at +0x0C has the actions index 0 at +0x60
bool FirstPlayer(uint32_t inventory) {
    if (!Readable(inventory + kOwner, 4)) return false;
    const uint32_t player = R32(inventory + kOwner);
    if (!Readable(player + kPort, 2)) return false;
    uint16_t port;
    std::memcpy(&port, mem::Base() + player + kPort, 2);
    return port == 0;
}

// the items the wheel lists, in its order (what the game's index among them reads), and the chosen one's place in it
int List(uint32_t inventory, int kind, int ids[8], int& selected) {
    const uint8_t* m = mem::Base();
    int n = 0;
    selected = -1;
    if (kind == 0) {
        const uint32_t chosen = R32(inventory + 0x3C);
        for (uint32_t i = 0; i < 4; i++)
            if (m[inventory + 0x200 + i * 0x20] == 1 && R32(inventory + 0x214 + i * 0x20) != 10) {
                if (i == chosen) selected = n;
                ids[n++] = int(i);
            }
    } else if (kind == 2) {
        const uint32_t chosen = R32(inventory + 0x34);
        for (uint32_t i = 0; i < 8; i++)
            if (m[inventory + 0x40 + i * 0x38]) {
                if (i == chosen) selected = n;
                ids[n++] = int(i);
            }
    } else if (kind == 1) {
        const uint32_t held = R32(inventory + 0x34);
        if (held >= 8 || R32(inventory + 0x30) != 0) return 0;
        const uint32_t slot = inventory + 0x40 + held * 0x38;
        if (!m[slot]) return 0;
        const uint32_t def = R32(slot + 0x1C);
        if (!Readable(def, 0x20)) return 0;
        const uint32_t modes = R32(def + 0x10);
        if (modes > 8 || !Readable(def, 0x82 + modes * 0xD8)) return 0;
        const uint32_t current = R32(slot + 8);
        if (m[def + 4] != 0) return 0;
        for (uint32_t i = 0; i < modes; i++)
            if (m[def + 0x81 + i * 0xD8] == 0 || m[inventory + 0x10] != 0) {
                if (i == current) selected = n;
                ids[n++] = int(i);
            }
    }
    return n;
}

}  // namespace

int Count(int kind, int& selected) {
    selected = -1;
    if (kind < 0 || kind > 2 || !mem::Base()[kMatch]) return 0;
    const uint32_t hud = g_hud.load(std::memory_order_relaxed);
    const uint32_t inventory = hud ? Inventory(hud) : 0;
    if (!inventory) return 0;
    int ids[8];
    return List(inventory, kind, ids, selected);
}

// The weapon list's held slot (inventory +0x34, slots 0x38 apart from +0x40, each with its definition at +0x1C): the definition
// (built by 0x332000 from the weapon's record, 0x800580 + 4 * id) holds the weapon's id at +0 (the names at 0x74A950: 4 Sturm21,
// the grunt's uzi, 5 Dagger, 10 Sabre) and its mode count at +0x10. The record has the modes 0xE4 apart, each with its mode id (the names at
// 0x74A698) at +0xC, and the definition's mode i is the record's mode i (0x332000 leaves one out in place).
// The vehicle the first player sits in (the first record of the table at [0x84A5F8], 0x6D0 each). Its byte at +0x135 is 0 on foot,
// else the vehicle's record index + 1; that record (kind 0x35 at +0x64) has a type word at +0x68, which the HUD (0x1C7C60, at
// 0x1C97F0) sorts by 0x38B640: 0xDF and 0xE9 are class 7, the one with three weapons (rockets, miniguns and missiles, the pictures
// 0x207..0x209 by the dword at +0xF1C of the record's object at +0x570, drawn by the crosshair): the steed. The steed's weapons are
// its own, not the player's weapon list's.
int Vehicle() {
    constexpr uint32_t kPlayers = 0x84A5F8, kRecord = 0x6D0, kKind = 0x64, kType = 0x68;
    if (!mem::Base()[kMatch]) return 0;
    const uint32_t table = R32(kPlayers);
    if (!Readable(table, 0x140)) return 0;
    const uint32_t seat = mem::Base()[table + 0x135];
    if (seat == 0) return 0;
    const uint32_t vehicle = table + (seat - 1) * kRecord;
    if (!Readable(vehicle + kKind, 0x10) || R32(vehicle + kKind) != 0x35) return 2;
    const uint32_t type = R32(vehicle + kType);
    if (type == 0xDF || type == 0xE9) return 1;
    // the dropship (the Mule 52 is the same vehicle): types 0xEC (Future) and 0x12F (WWII) in the setup 0x2B5870 gives each
    // vehicle record (its param_1[4] is the record's +0x68), the tank 0xEB / 0xDD, the jeep 0xEA / 0xE0 and the quadbike 0xE8 / 0xDE
    if (type == 0xE8 || type == 0xDE) return 4;
    return type == 0xEC || type == 0x12F ? 3 : 2;
}

namespace {
// the steed's object (the vehicle record's +0x570), 0 when the first player is not in the steed
uint32_t SteedObject() {
    if (Vehicle() != 1) return 0;
    const uint32_t table = R32(0x84A5F8);
    const uint32_t object = R32(table + (mem::Base()[table + 0x135] - 1) * 0x6D0 + 0x570);
    return Readable(object, 0x1300) ? object : 0;
}
}  // namespace

int SteedWeapon() {
    const uint32_t object = SteedObject();
    if (!object) return 0;
    const uint32_t mode = R32(object + 0xF1C);
    return mode < 3 ? int(mode) : 0;
}

// The first player's class from its full model's name ([[player+0x50C]] is the model, the table of names at 0x6A58F0: e.g.
// "...CombatSquirrelMultiGrunt", "...CombatTedizMultiWWIIDemolisher"), lowercase; "" when no match runs, the model is not a
// class's or cannot be read
std::string ClassName() {
    if (!mem::Base()[kMatch]) return "";
    const uint32_t hud = g_hud.load(std::memory_order_relaxed);
    const uint32_t inventory = hud ? Inventory(hud) : 0;
    if (!inventory || !FirstPlayer(inventory)) return "";
    const uint32_t player = R32(inventory + kOwner);
    if (!Readable(player + 0x50C, 4)) return "";
    const uint32_t list = R32(player + 0x50C);
    if (!Readable(list, 4)) return "";
    const uint32_t model = R32(list);
    if (model >= 0x205) return "";
    const uint32_t at = R32(0x6A58F0 + 4 * model);
    if (!Readable(at, 96)) return "";
    std::string name;
    for (uint32_t i = 0; i < 95 && mem::Base()[at + i]; i++)
        name += char(std::tolower(static_cast<unsigned char>(mem::Base()[at + i])));
    return name.find("multi") == std::string::npos ? "" : name;
}

// The grunt, demolisher and sharpshooter (the long ranger) can change posture; the other classes cannot.
bool CanPosture() {
    const std::string name = ClassName();
    if (name.empty()) return true;
    for (const char* cls : {"grunt", "demolisher", "sharpshooter"})
        if (name.find(cls) != std::string::npos) return true;
    return false;
}

// The sneeker has no zoom (its drone's view is not the camera's).
bool CanZoom() {
    const std::string name = ClassName();
    return name.find("sneeker") == std::string::npos && name.find("sneaker") == std::string::npos;
}

bool SingleTap() {
    if (!mem::Base()[kMatch]) return false;
    // the steed's: only its rockets are fired by a press; the miniguns and the missiles' lock are held (the double tap's hold)
    if (Vehicle() == 1) return SteedWeapon() == 0;
    const uint32_t hud = g_hud.load(std::memory_order_relaxed);
    const uint32_t inventory = hud ? Inventory(hud) : 0;
    if (!inventory || !FirstPlayer(inventory)) return false;
    const uint32_t held = R32(inventory + 0x34);
    if (held >= 8 || R32(inventory + 0x30) != 0) return false;
    const uint32_t slot = inventory + 0x40 + held * 0x38;
    if (!mem::Base()[slot]) return false;
    const uint32_t def = R32(slot + 0x1C), mode = R32(slot + 8);
    if (!Readable(def, 0x14)) return false;
    const uint32_t weapon = R32(def), modes = R32(def + 0x10);
    if (weapon >= 76 || mode >= modes) return false;
    const uint32_t record = R32(0x800580 + weapon * 4);
    if (!Readable(record, 0x10) || mode >= mem::Base()[record + 1] || !Readable(record + mode * 0xE4, 0x10)) return false;
    // knife (Dagger) and katana (Sabre): every mode
    if (weapon == 5 || weapon == 10) return true;

    switch (R32(record + mode * 0xE4 + 0xC)) {
        case 2:   // DUM-DUM
        case 3:   // 768MM
        case 4:   // DU_TIP
        case 5:   // STANDARD1
        case 10:  // STANDARD2
        case 12:  // STANDARD3
        case 8:   // STAB
        case 9:   // THROW
        case 31:  // ROCKETS1
        case 35:  // ROCKETS2
        case 36:  // ROCKETS3
        case 80:  // GRENADE_LAUNCHER_EXPLODE_ON_IMPACT
        case 81:  // GRENADE_LAUNCHER_EXPLODE_ON_RELEASE
            return true;
        default:
            return false;
    }
}

void Select(int kind, int index) {
    g_pending_at.store(index, std::memory_order_relaxed);
    g_pending.store(kind, std::memory_order_release);
}

void Before(X86Context& ctx, uint32_t hud) {
    if (!mem::Base()[kMatch]) return;
    const uint32_t inventory = Inventory(hud);
    if (!inventory || !FirstPlayer(inventory)) return;
    g_hud.store(hud, std::memory_order_relaxed);
    uint8_t* m = mem::Base();
    // a choice asked for, as the wheel's own code makes it
    if (const int kind = g_pending.exchange(-1, std::memory_order_acquire); kind >= 0) {
        const int index = g_pending_at.load(std::memory_order_relaxed);
        int ids[8], selected;
        const int n = List(inventory, kind, ids, selected);
        if (index >= 0 && index < n) {
            const uint32_t actions = kActions;  // the first player's
            const uint32_t id = uint32_t(ids[index]), pick = uint32_t(index), zero = 0;
            uint32_t constant;
            std::memcpy(&constant, m + kSwitchConst, 4);
            if (kind == 2) {
                std::memcpy(m + inventory + 0x20, &zero, 4);
                std::memcpy(m + inventory + 0x34, &id, 4);
                std::memcpy(m + inventory + 0x24, &constant, 4);
                std::memcpy(m + actions + 0xE0, &pick, 4);
                // the game's own switch (0x330060) clears the switch request as the slot changes
                const uint32_t player = R32(inventory + kOwner);
                if (Readable(player + kState, 4)) {
                    const uint32_t state = R32(player + kState);
                    if (Readable(state + kSwitch, 4)) std::memcpy(m + state + kSwitch, &zero, 4);
                }
            } else if (kind == 0) {
                std::memcpy(m + inventory + 0x3C, &id, 4);
                std::memcpy(m + inventory + 0x28, &constant, 4);
                std::memcpy(m + actions + 0xE8, &pick, 4);
            } else {
                const uint32_t slot = inventory + 0x40 + R32(inventory + 0x34) * 0x38;
                const uint32_t def = R32(slot + 0x1C), current = R32(slot + 8);
                float busy, rest;
                std::memcpy(&busy, m + def + current * 0xD8 + 0xB0, 4);
                std::memcpy(&rest, m + 0x648CF8, 4);
                if (id != current && busy == rest && m[slot + 0xC] == 0) {
                    std::memcpy(m + inventory + 0x20, &constant, 4);
                    std::memcpy(m + inventory + 0x24, &zero, 4);
                    m[slot + 0xC] = 1;
                    X86Context call = ctx;
                    call.eax = inventory;
                    call.edx = id;
                    kernel::CallGuest(call, kSetMode, {});
                    std::memcpy(m + actions + 0xE4, &pick, 4);
                }
            }
            LOG_FIRST(1, "touch: wheel %d chose item %d", kind, index);
        }
    }
    // the wheel the controller has up is drawn as if its button were held: its held flag set and its fade at full, as they were
    // before the HUD draws put back after it
    const int up = gpu::g_hud_column.kind.load(std::memory_order_relaxed);
    if (up < 0 || up > 2) return;
    const uint32_t state = R32(hud + kWheel[up]);
    if (!Readable(state, 0x14)) return;
    g_forced = {state, R32(state), R32(state + 4), R32(state + 0xC), R32(state + 0x10)};
    const float full_f = 255.0f;  // the fade runs 0 to 255 (0x648EEC); its target is 0 while the wheel is shut
    uint32_t full;
    std::memcpy(&full, &full_f, 4);
    const uint32_t held = 1;
    std::memcpy(m + state, &held, 4);
    std::memcpy(m + state + 0xC, &full, 4);
    std::memcpy(m + state + 0x10, &full, 4);
}

void After(uint32_t hud) {
    (void)hud;
    if (!g_forced.state) return;
    uint8_t* m = mem::Base();
    std::memcpy(m + g_forced.state, &g_forced.held, 4);
    std::memcpy(m + g_forced.state + 4, &g_forced.opened, 4);
    std::memcpy(m + g_forced.state + 0xC, &g_forced.fade, 4);
    std::memcpy(m + g_forced.state + 0x10, &g_forced.target, 4);
    g_forced = {};
}

}  // namespace touch_wheel
