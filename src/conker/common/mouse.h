#pragma once

#include <cstdint>

#include "common/keyboard.h"
#include "core/input.h"

// Mouse look: each player's mouse turns their camera as the right stick does (src/conker/game/mouse.cpp). The window
// thread reads raw mouse motion and holds the cursor in the window; keyboard::Pad hands the motion to the game as
// the stick that turns the camera (the right one, the left in a southpaw scheme).
namespace mouse {

// per player, settings.toml [playerN] mouse_look, mouse_sensitivity (percent, horizontal), mouse_sensitivity_y
// (percent, vertical), mouse_invert_x and mouse_invert_y; read live, so the menu applies them
extern bool g_look[input::kPorts];
extern uint32_t g_sensitivity[input::kPorts];
extern uint32_t g_sensitivity_y[input::kPorts];
constexpr uint32_t kDefaultSensitivity = 100;  // both, and what the menu resets them to
extern bool g_invert_x[input::kPorts];
extern bool g_invert_y[input::kPorts];

// posted to the game window when the setting changes off the window thread (WM_APP + 0x41); Message refreshes
constexpr uint32_t kRefresh = 0x8000 + 0x41;

// from ui::Message, window thread: raw motion and the cursor capture; never consumes a message
void Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp);

// takes or lets go of the cursor as the setting, the F1 menu and the window's focus ask; window thread
void Refresh(void* hwnd);

// one of the game's menus ran this frame (single player's pause menu, a menu list), so the cursor goes free while
// they run; game thread
void InMenu();

// one of the game's menus is up, so the cursor goes free: the frontend, a match's pause menu, or a menu that ran
// within the last fifth of a second (InMenu); as the last poll found it
bool GameMenu();

// the player's driver cameras turned within the last quarter second: they are in a tank
bool InTank(int port);

// from keyboard::Pad: the last frame's motion of the port's mice as the camera's stick, while the cursor is held
// (none while photo mode flies the camera: PhotoLook takes it)
void Pad(int port, input::Pad& pad);

// photo mode (photo_mode.cpp): the port's mouse motion since the last call (-1 every looking player's), in degrees at
// their sensitivity (right and up positive, their invert setting followed), taken; game thread
void PhotoLook(int port, float& yaw, float& pitch);

}  // namespace mouse
