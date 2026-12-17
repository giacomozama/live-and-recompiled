// The sky jockey's parachute in a match. 0x2E3AE0 (eax the player, run each tick) is its routine: with the chute not out
// (the character's state W = [player+0x568], [W+0xBC] != 2) it works out the class ([[W+0x444]+8] == 5, kept at W+0x2BD) and
// opens it, 0x2C18A0 spawning the "Squirrel Parachute" vehicle (the player's state 0x368, the vehicle byte at +0x135 set),
// when all of these hold:
//   - the fall is long: [player+0x3B8] - [player+0x7C] over the float at 0x5A0060, or the height above the ground
//     [player+0xDC] over it with the vertical speed [player+0xD0] below zero
//   - on foot ([player+0x135] 0), [W+0x204] 0, the float [player+0x228] equal to the one at 0x648E60, [W+0x2C6] 0, the state
//     [player+0xA4] not 0x101, the short at +0x3AE not 0, and the bytes at +0x20C and +0x1B5 0
//   - a button went down this tick: the player's actions (0x763260 + port * 0x1B0, the port [player+0x60] kept under the
//     count at 0x6BCFEB, else slot 20) have the dword at +0x190 set, which the controller schemes (0x4D6E0; the story scheme
//     0x4D470 never writes it) fill with the pressed buttons masked by 0xCF00, A B X Y LT RT: the weapon mode is LT.
// The jump is the scheme's own: +0xC4 is the jump's press (A, or the stick click that jumps in two of the schemes), which 0xCF00
// leaves out, so the hook lets it stand for a button when the rest of the routine would open the chute.
#include "common/parachute.h"

#include <cstdint>
#include <cstring>

#include "core/input.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

using kernel::G;
using kernel::R32;

constexpr uint32_t kMatch = 0x7819D5, kPlayers = 0x84A5F8, kActions = 0x763260, kActionsSize = 0x1B0;
constexpr uint32_t kPortCount = 0x6BCFEB, kThreshold = 0x5A0060, kLevelFloat = 0x648E60;
constexpr uint32_t kJumpPress = 0xC4, kAnyPress = 0x190;

bool Readable(uint32_t va, uint32_t n) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + n - 1); }

// the routine's conditions but the button
bool IsOpen(uint32_t player) {
    const uint32_t state = R32(player + 0xA4);
    return state == 0x368 || state == 0x36A || state == 0x36B;
}

bool Ready(uint32_t player) {
    if (!mem::Base()[kMatch] || !Readable(player, 0x400) || IsOpen(player)) return false;
    const uint32_t w = R32(player + 0x568);
    if (!Readable(w, 0x2D0)) return false;
    const uint32_t cls = R32(w + 0x444);
    if (!Readable(cls, 0xC) || R32(cls + 8) != 5 || R32(w + 0xBC) == 2) return false;
    const float limit = G<float>(kThreshold);
    const bool fell = G<float>(player + 0x3B8) - G<float>(player + 0x7C) > limit ||
                      (G<float>(player + 0xDC) > limit && G<float>(player + 0xD0) < 0.0f);
    return fell && mem::Base()[player + 0x135] == 0 && R32(w + 0x204) == 0 &&
           G<float>(player + 0x228) == G<float>(kLevelFloat) && mem::Base()[w + 0x2C6] == 0 &&
           mem::Base()[w + 0x2C7] == 0 && R32(player + 0xA4) != 0x101 && G<uint16_t>(player + 0x3AE) != 0 &&
           mem::Base()[player + 0x20C] == 0 && mem::Base()[player + 0x1B5] == 0;
}

}  // namespace

namespace parachute {

bool Ready() {
    if (!mem::Base()[kMatch]) return false;
    const uint32_t table = R32(kPlayers);
    return Readable(table, 0x6D0) && ::Ready(table);
}

bool Open() {
    if (!mem::Base()[kMatch]) return false;
    const uint32_t table = R32(kPlayers);
    return Readable(table, 0x6D0) && IsOpen(table);
}

int Touch() { return Open() ? 2 : Ready() ? 1 : 0; }

}  // namespace parachute

// 0x2E3AE0: a local player's jump counts as the button that opens the parachute when it would open
X86_EXTERN_FUNC(__imp__sub_002E3AE0);
X86_FUNC(sub_002E3AE0) {
    const uint32_t player = ctx.eax;
    uint32_t actions = 0;
    if (mem::Base()[kMatch] && Readable(player, 0x400)) {
        const uint32_t port = G<uint16_t>(player + 0x60);
        if (port < uint32_t(input::kPorts) && int(port) < int(G<int8_t>(kPortCount))) {
            actions = kActions + port * kActionsSize;
            if (!Readable(actions, kActionsSize) || R32(actions + kAnyPress) || !R32(actions + kJumpPress) || !Ready(player))
                actions = 0;
        }
    }
    if (!actions) {
        __imp__sub_002E3AE0(ctx, base);
        return;
    }
    kernel::W32(actions + kAnyPress, R32(actions + kJumpPress));
    __imp__sub_002E3AE0(ctx, base);
    kernel::W32(actions + kAnyPress, 0);
}
