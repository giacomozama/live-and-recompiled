// VR theater mode's furnished room: the models room.bin carries, baked by tools/graphics/room_pack.py from
// tools/graphics/room_layout.py, decoded here for the renderer (vulkan.cpp) to upload.
#pragma once

#include <cstdint>
#include <vector>

namespace gpu::room {

// 28 bytes. b: the normal as (n * 127 + 128) in xyz, and in w the vertex's bits: 1 and 2 the gloss, 16 alpha test, 32
// emissive, 64 the shell's own look (uv.x its material). lit: the light baked here: sqrt(irradiance / 8) of red, green
// and blue (everything but the screen) and sqrt(irradiance / 2) of the screen's
struct Vertex {
    float p[3];
    uint8_t b[4];
    float uv[2];
    uint8_t lit[4];
};
static_assert(sizeof(Vertex) == 28);
// a run of indices drawn with one texture
struct Group {
    uint32_t texture, first, count;
    uint32_t door;  // 1: the doorway's, drawn when the vr_room_door setting is on; 2: the wall in its hole, drawn when it is off
};
// RGBA texels, every level after the one before it
struct Texture {
    uint32_t w = 0, h = 0, levels = 0;
    std::vector<uint8_t> texels;
};
// the lamp the glossy things take highlights from: its place (metres from the eyes), colour with brightness in w
struct Light {
    float pos[3];
    float color[4];
    float falloff;
    float anchor;
};
struct Scene {
    std::vector<Texture> textures;
    std::vector<Group> groups;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<Light> lights;
};

// the embedded pack decoded; false (and logged) when it does not decode
bool Load(Scene& out);

}  // namespace gpu::room
