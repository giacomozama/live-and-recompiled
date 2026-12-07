#pragma once

#include <cstdint>

// Characters and props lit per pixel (src/conker/common/lighting.cpp): the vertex programs that light by the room's
// ambient, the key light and the blob shadows get the renderer's gpu::ProgramShading, which works that lighting out
// again at each pixel from the normal and position, with the game's own constants.
namespace lighting {

// settings.toml per_pixel_lighting: the lighting the game works out at each vertex, worked out at each pixel instead,
// so the key light's edge and the blob shadows lie smooth across long triangles rather than crawling along them. Read
// on each draw, so the F1 menu applies it live.
extern bool g_per_pixel;

// settings.toml rim_light: 0..100, how bright the per-pixel lighting lights the edges turned away from the camera, in
// the room's ambient and the key light (most when it lies behind), so characters stand apart from dark backgrounds; 0
// off. Read on each draw.
extern uint32_t g_rim;

// settings.toml eye_shading: with per-pixel lighting, characters' eyes drawn procedurally (lighting.cpp kEyePs): a
// detailed iris under a clear cornea, the pupil narrowing in bright light, the key light focused on the iris and
// mirrored in the cornea. Read on each draw.
extern bool g_eyes;

// settings.toml eye_*: the procedural eyes' tuning, percents (0..200; the defaults tuned by eye
// on Conker), read on each draw: the pupil's and the iris's width and height, how much the pupil reacts to light, the
// iris map's strength, the inner ring's width (the pupillary zone, inside the collarette) and how much of it lies
// tucked under the pupil, the iris's brightness, how
// deep the iris lies under the cornea, the key light's crescent on the iris, the cornea's
// sparkle of the key light and its reflection of the room, the white's rounding and brow shade, and the painted
// catchlights' strength
struct EyeTuning {
    uint32_t pupil_width = 130, pupil_height = 92, iris_width = 110, iris_height = 104;
    uint32_t pupil_reaction = 100, iris_detail = 35, inner_ring = 37, ring_tuck = 57, iris_brightness = 95, depth = 100;
    uint32_t caustic = 200, sparkle = 100, reflection = 100, roundness = 100;
    uint32_t catchlights = 0;
};
extern EyeTuning g_eye;

// hands the renderer the shading; after the settings load, before boot, after fur::Init (its entries go
// first)
void Init();

}  // namespace lighting
