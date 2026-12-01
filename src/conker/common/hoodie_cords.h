#pragma once

#include <atomic>

// Conker's hoodie cords as ropes (src/conker/game/hoodie_cords.cpp): the rope's settings, read on every step, so the
// Debug tab's sliders apply them live. The XBE_CORDS_* variables set them at start; they are not saved.
namespace cords {

inline constexpr float kGravity = 2000.0f;  // world units / s^2: about Conker's own in a jump (traced 1750..2050)
inline constexpr float kDrag = 5.0f;       // velocity lost a second, as a rate
inline constexpr float kStiff = 0.15f;     // resistance to folding: each pass's pull of every second joint apart
inline constexpr float kShape = 0.0f;      // a spring toward the modelled shape, 1/s^2

struct Tuning {
    std::atomic<bool> physics{true};  // off: the cords drawn in their modelled shape, still
    std::atomic<float> gravity{kGravity}, drag{kDrag}, stiff{kStiff}, shape{kShape};
};
// the settings, the XBE_CORDS_* variables taken on the first call. Any thread
Tuning& Tune();

}  // namespace cords
