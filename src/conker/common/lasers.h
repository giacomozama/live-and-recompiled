#pragma once

#include <cstdint>

// Laser sights (lasers.cpp): the multiplayer sniper's aiming laser, a quad the game draws with a thin line's picture
// repeated along it, drawn by the renderer as one solid beam worked out per pixel
namespace lasers {

// settings.toml solid_lasers: the beams drawn solid, a thin core with a soft glow, each at least a pixel or two across
// however far, instead of the picture repeated along them. Read on each draw, so the F1 menu applies it live
extern bool g_on;

// hands the renderer the beams' shading; after the settings load, before boot, after every other entry (the shipped
// shader records name entries by their place in the list)
void Init();

}  // namespace lasers
