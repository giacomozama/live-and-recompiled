#pragma once
#include <cstdint>

// The game's glow (src/conker/game/glow.cpp, the hook on 0x1DA7D0).
namespace glow {

// settings.toml glow: the glow's strength in % of the game's (100, the default; 0 leaves it out). Read on each
// frame, so the F1 menu applies it live.
extern int32_t g_percent;

}  // namespace glow
