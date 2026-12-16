#pragma once

#include <cstdint>

// The baseball bat's three-hit combo made easier (src/conker/game/bat_combo.cpp), single player only, and a timing ring
// for it and the Sneeker's katana and saber in a match.
namespace bat_combo {

// settings.toml bat_combo: how the second and third swings are timed
enum Mode : uint32_t {
    kOriginal = 0,  // as the game has it
    kHold = 1,      // holding attack swings each next hit as soon as it is allowed
    kMash = 2,      // early presses are ignored instead of ending the combo
    kIndicator = 3, // the game's timing, with a ring at the centre of the screen showing it
    kModes,
};
extern uint32_t g_mode;

// settings.toml sneeker_indicator: the same ring for the Sneeker's katana and saber combo in a match (Multiplayer tab)
extern bool g_sneeker;

// any thread: true while the first player's three-hit weapon (the bat, the katana, the saber) is being judged, a few
// ticks after its last call: the touch controller's tap is a swing then
bool Melee();

// any thread: true while the first player's equipped weapon has a magazine (the game's X reloads it), a few ticks after
// the weapon state last ran: the touch controller's Reload shows then
bool Reloadable();

// any thread: true while the first player is in combat mode with a ranged weapon (RT fires it), a few ticks after the
// weapon state last ran
bool Ranged();

// any thread: true while the first player is in combat mode with the bat (or another melee weapon): a tap is a swing and
// RT is not Duck. Melee() above is only that one is in hand
bool MeleeCombat();

// any thread: true while the first player has the slingshot, the bazooka or the throwing knives out (control mode 2, 0x13, 0xA, 0xC, 0x16): one tap on the camera thumb is a shot. XBE_AIM_TRACE=1 logs mode changes
// that is not melee, drawn or on a context-sensitive pad (the slingshot, the throwing knives, the bazooka). XBE_AIM_TRACE=1
// logs the values it reads when they change
bool Aiming();

// the same without the walking bazooka (0x16): the context-sensitive modes the pads start, which B leaves: the slingshot, the knives, the stationary bazooka and DinoArena's hypnotist watch
bool Aiming(bool context_only);

// from ui::Draw, render thread: the timing ring at the centre of the screen (kIndicator, g_sneeker)
void Draw();

}  // namespace bat_combo
