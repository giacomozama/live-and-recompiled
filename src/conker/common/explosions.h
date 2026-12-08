#pragma once

#include <cstdint>

// Explosions (src/conker/common/explosions.cpp): the multiplayer blasts' fire and smoke billboards get the renderer's
// gpu::ProgramShading, found by their textures' pack keys.
namespace explosions {

// settings.toml modern_explosions: the blasts drawn by the runtime's shading instead of the console's small flipbook
// pictures stretched over the billboards. Read on each draw, so the F1 menu applies it live.
extern bool g_on;

// hands the renderer the explosions' shading; after the settings load, before boot, after every other entry (the
// shipped shader records name entries by their place in the list)
void Init();

// a multiplayer grenade of this model (grenade_alert.cpp's list) went off at pos, in the level's space: its effect,
// for the kinds that have one (the stun, the EMP, the gas, the napalm, the smoke). Game thread
void GrenadeWentOff(uint32_t model, const float pos[3]);

// the particle simulator made a system (particle_emitters.cpp): its name and where it is placed (its matrix's place,
// as the level gives it). Game thread
void ParticleSystemMade(const char* name, const float pos[3]);

}  // namespace explosions
