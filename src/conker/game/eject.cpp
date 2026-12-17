// The ejection from an aircraft. 0x38E690 is the vehicle's seat update (this = the vehicle's object, the vehicle record's
// +0x570; the record's type word at +0x68, 0xDF 0xE9 0x12F 0xEC the aircraft). Its seats are at +0x1F0, 0xB0 apart, +0x1EC of
// them, each with the seated player at +0, a float at +4 (0x38E210 wants it over the float at 0x648CE0) and 0x391690 finds a
// player's. The aircraft's tick (0x39EC4D, 0x3A3C7A, 0x3ABF4D) sets the byte at +0xC3A, true while the vehicle cannot be left
// the normal way, and then
//   - the leave request through A (actions +0x164) is not taken (it needs +0xC3A clear)
//   - the player's actions +0x170, the held B (0x200 of the controller schemes' held word; the crouch key on a keyboard), for
//     the float at 0x648D10 (0.5) seconds, with 0x38E210(1) true, sets the seat's state to 4 and the character's W+0x439:
//     the ejection (the sound AD_SFX_THOPTER_EJECT_BLAST), a W+0xBC of 1 skipping the wait.
// 0x38E210's conditions: the seat found; the character without a state or with W+0xBC 2, or the port's bit in the byte at
// 0x849E8C clear; and for the aircraft types the object's float at +0xEE8 at most the one at 0x648CF8 (0).
#include "common/eject.h"

#include <cstdint>

#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace eject {

namespace {

using kernel::G;
using kernel::R32;

bool Readable(uint32_t va, uint32_t n) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + n - 1); }

}  // namespace

bool Ready() {
    constexpr uint32_t kMatch = 0x7819D5, kPlayers = 0x84A5F8, kRecord = 0x6D0;
    if (!mem::Base()[kMatch]) return false;
    const uint32_t player = R32(kPlayers);
    if (!Readable(player, 0x600)) return false;
    const uint32_t seat_index = mem::Base()[player + 0x135];
    if (!seat_index) return false;
    const uint32_t vehicle = player + (seat_index - 1) * kRecord;
    if (!Readable(vehicle, 0x580)) return false;
    const uint32_t object = R32(vehicle + 0x570);
    if (!Readable(object, 0xF00) || !mem::Base()[object + 0xC3A]) return false;
    uint32_t seat = 0;
    const int seats = G<int8_t>(object + 0x1EC);
    for (int i = 0; i < seats && i < 16; i++)
        if (R32(object + 0x1F0 + i * 0xB0) == player) seat = object + 0x1F0 + i * 0xB0;
    if (!seat || !(G<float>(seat + 4) > G<float>(0x648CE0))) return false;
    const uint32_t w = R32(player + 0x568);
    const uint32_t port = G<uint16_t>(player + 0x60);
    if (w && (!Readable(w, 0xC0) || R32(w + 0xBC) != 2) && (mem::Base()[0x849E8C] & (1u << (port & 31)))) return false;
    const uint32_t type = R32(vehicle + 0x68);
    if ((type == 0xDF || type == 0xE9 || type == 0x12F || type == 0xEC) && G<float>(object + 0xEE8) > G<float>(0x648CF8))
        return false;
    return true;
}

}  // namespace eject
