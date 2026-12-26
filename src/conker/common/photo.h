#pragma once

#include <cstdint>

struct X86Context;

// Photo mode (src/conker/game/photo_mode.cpp): the Photo mode key (keyboard::kPhotoMode, any player's) freezes the
// game as its own pause does, with no pause menu, hides the HUD and lets the camera fly free within a distance of
// where the game had it, kept out of walls by the game camera's own collision test. Single player and local matches
// with one view (Dumbots); not split screen nor system link.
namespace photo {

// asks photo mode on or off, taken at the next frame; any thread
void Toggle();
// the frames after leaving: the pause screen's closing is ended at once (the hook in the pause menu logic)
bool SettleMenu(uint8_t* base);
void SettleFade();
// photo mode is on (asked, or the game paused for it); any thread
bool Active();
// how many asks were refused (the frontend, split screen, system link, a load, already paused), for a notice; any
// thread
uint32_t Refusals();

// from the frame's drawing (the 0x2A3FFF hook, pause_picture.cpp), before the cameras' scenes: takes a request,
// pauses and unpauses, moves the camera and puts it in the frame's view. True while photo mode has the frame (the
// pause picture stays out of it). Game thread
bool Frame(X86Context& ctx, uint8_t* base);

}  // namespace photo
