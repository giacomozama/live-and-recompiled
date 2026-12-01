#pragma once

// Conker's hoodie cords and zipper pull swinging (src/conker/game/hoodie_cords.cpp).
namespace cords {

// settings.toml hoodie_physics: the cords hang and swing as ropes and the zipper pull swings on its hinge, instead of
// staying fixed to his chest. Read at every draw of him, so the F1 menu applies it live.
extern bool g_on;

}  // namespace cords
