#pragma once

// Explosions (src/conker/common/explosions.cpp): the multiplayer blasts' fire and smoke billboards get the renderer's
// gpu::ProgramShading, found by their textures' pack keys.
namespace explosions {

// settings.toml modern_explosions: the blasts drawn by the runtime's shading instead of the console's small flipbook
// pictures stretched over the billboards. Read on each draw, so the F1 menu applies it live.
extern bool g_on;

// hands the renderer the explosions' shading; after the settings load, before boot, after every other entry (the
// shipped shader records name entries by their place in the list)
void Init();

}  // namespace explosions
