#pragma once

#include <cstdint>

// The baseball bat's three-hit combo made easier (src/conker/game/bat_combo.cpp), single player only.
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

// from ui::Draw, render thread: the timing ring at the centre of the screen (kIndicator)
void Draw();

}  // namespace bat_combo
