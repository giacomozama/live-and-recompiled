#pragma once

#include <cstdint>

struct X86Context;

// A match's three wheels (items on X, the weapon's own modes on LT, weapons on Y), as the Android touch controller's columns of
// buttons work them (src/conker/game/touch_wheel.cpp). The game's own wheel opens while its button is held and picks from the
// left stick; the touch controller never holds the button for it, but has the game draw the wheel it asks for (so the pictures
// of its items can be carried into the column, gpu::kHudColumn) and picks by writing what the wheel's own code writes.
// kind: 0 the items (X), 1 the weapon's modes (LT), 2 the weapons (Y)
namespace touch_wheel {

// any thread: how many items the first player's wheel of this kind lists, and which one is chosen (an index, -1 none); 0 when
// no match runs
int Count(int kind, int& selected);

// any thread: choose the wheel's index'th item, on the game thread when the HUD next draws
void Select(int kind, int index);

// 0x1C7C60 (the HUD object hud), on the game thread: before it draws, takes the choices asked for and puts the wheel the
// controller has up (gpu::g_hud_column) in the held state, which it draws; after it, puts the wheel's state back
void Before(X86Context& ctx, uint32_t hud);
void After(uint32_t hud);

// any thread: the first player's held weapon mode is one a tap fires once (the sniper's modes, knives, standard modes, dum-dum, the grenade
// launcher, every mode of a Thopter's), as the touch controller's camera side taps it like a melee swing; false for the rest (bursts,
// auto, flame and beam guns, minigun, turret) and for the special ones (the bazooka's guided and fire-and-forget), which keep the double tap's hold
bool SingleTap();

// any thread: what the first player sits in: 0 nothing, 1 the steed (the Thopter), 2 another vehicle (a tank, a jeep, a turret), 3 the dropship (the Mule 52), 4 the quadbike (another vehicle, with no gun)
int Vehicle();

// any thread: the first player's class can change posture (crouch and stand: the grunt, the demolisher and the long ranger);
// true when no match runs or the class is not known
bool CanPosture();
// any thread: the first player's class has the Zoom button (not the sneeker); true when no match runs or the class is not known
bool CanZoom();

// any thread: in the steed, which weapon is up: 0 the rockets (fired by the trigger's press), 1 the miniguns (held), 2 the missiles
// (held to lock on, let go to fire), the steed object's dword at +0xF1C; 0 elsewhere
int SteedWeapon();


}  // namespace touch_wheel
