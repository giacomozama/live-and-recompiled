#pragma once

#include <cstdint>

#include "core/input.h"

// What the game feels like in the hands: the triggers' push by the weapon a player holds, and each of the game's
// rumbles as a shake of its own (src/conker/game/feel.cpp), on the controllers core/haptics.h knows. The rest keep the
// game's two motor speeds.
namespace feel {

// [playerN] adaptive_triggers: the triggers push back by the weapon in hand
extern bool g_triggers[input::kPorts];
// [playerN] trigger_resistance_percent, trigger_vibration_percent: how hard they push, and how hard they shake as it
// fires, 0..100
extern uint32_t g_resistance_percent[input::kPorts];
extern uint32_t g_shake_percent[input::kPorts];
// [playerN] detailed_vibration: each shot, blow and blast shakes the grips its own way (vibration_percent scales it);
// off, the game's own two speeds. The DualSense's grips play them as waveforms over USB
extern bool g_detail[input::kPorts];

// 0x32E6F0's weapon list, once a tick before it runs (bat_combo.cpp has the hook). Game thread
void Weapon(uint32_t list);
// the port's triggers for this moment, and the tail hover's hum, at each poll of its pad (gamepad::Pad)
void Update(int port);
// the settings menu's Try: a few seconds of a gun in the triggers and a blast in the grips, at the port's settings. Any thread
void Try(int port);

}  // namespace feel
