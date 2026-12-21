#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpu/texture.h"

// Texture packs: pictures drawn in place of the title's textures, found by a hash of each texture's contents (Key).
// They live in ConfigDir/textures, in any folders under it, as PNGs any power of two times the texture's size (1x for
// a retouch, the same factor both ways). A file is found by its name: <key>.png (16 hex digits), or, beside an
// index.tsv as tools/extract/dump_textures.py writes it with the dump, by the path the index gives the texture
// (<name>.png, an animated one's frames <name>.<frame>.png), so an upscaled copy of the dump works as it is, with its
// index.tsv or without.
// conker-live-recompiled packs work too: by their textures.tsv, files named <their hash>_anything.png, or files laid
// out as their dump (zpackage/..., texture/...).
// Each picture is made ready off the render thread (its levels, BC1 or BC3 where it has alpha) and kept in
// CacheDir/texture_pack until the PNG changes. Vulkan, OpenGL and Metal.
namespace gpu::pack {

// a pack's picture, ready to upload
struct Picture {
    uint32_t width = 0, height = 0, levels = 0;
    uint32_t shift = 0;  // levels above the texture's level 0: 2 for a picture 4x its size
    bool alpha = false;  // BC3, else BC1
    std::vector<std::vector<uint8_t>> mips;  // each level's 4x4 blocks, rows tightly packed
};
using PictureRef = std::shared_ptr<const Picture>;

// reads the folder; once, as the renderer starts
void Start();
// any pictures found: textures are looked up
bool Active();
size_t Files();   // pictures the folder holds
size_t Loaded();  // pictures made ready this run
std::string Folder();

// whether a texture of this layout is ever looked up: 2D, swizzled or compressed, a colour format, 16 to 1024 a side
bool Eligible(const TextureDesc& d);
// whether it has a key (Key), packs or not: Eligible's layout (a recolouring, gpu::SetRedraw, keys by it too)
bool Keyable(const TextureDesc& d);
// its key: the format, the size and the palette's hash, then level 0's bytes (tools/extract/dump_textures.py pack_key).
// A conker-live-recompiled picture for the same bytes is filed under it here, for Find
uint64_t Key(const TextureDesc& d, const uint8_t* guest, uint64_t palette_hash);

enum class State : uint8_t { None, Pending, Ready };
// the pack's picture for the key, for a texture laid out as d: Pending while it is made (ask again next frame), then
// Ready with out set, or None for good. The first call for a key starts it
State Find(uint64_t key, const TextureDesc& d, PictureRef& out);

}  // namespace gpu::pack
