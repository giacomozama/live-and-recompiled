#pragma once

namespace parachute {

// any thread: the first player of a match would open the parachute on a press of the weapon mode (or the jump button): a sky
// jockey in the air, past the minimum fall, on foot, with the chute not out; false in any other case (see parachute.cpp)
bool Ready();

// any thread: the first player's parachute is out (the player's states 0x368, 0x36A, 0x36B). The routine closes it only on landing
// (the height above the ground back to 0, or a state change from elsewhere), no button does, so a press means nothing then
bool Open();

// any thread, for the touch controller's Jump: 0 nothing, 1 a press would open the parachute, 2 the parachute is out
int Touch();

}  // namespace parachute
