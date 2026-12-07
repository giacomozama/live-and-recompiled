#pragma once

#include <cstdint>
#include <string>

// Conker's colours chosen by the player (src/conker/common/conker_colors.cpp): his hoodie (its blue, its grey hood,
// its yellow trim, the shorts' stripes with it, and its cords), shorts, shoes (their violet, their yellow tips, and the socks'
// and soles' grey), fur (its orange, its peach, its cream and yellow, and its white:
// the tail's tip) and irises, each recoloured in his textures as the renderer
// draws them (gpu::SetRedraw). Vulkan only.
namespace conker_colors {

enum Part { kHoodie, kHood, kTrim, kCords, kShorts, kShoes, kShoeTip, kSole, kFur, kFurPeach, kFurLight, kFurWhite, kIris, kParts };

// settings.toml conker_colors: the colours below drawn (off: the game's own)
extern bool g_on;
// settings.toml conker_hoodie, conker_hood, conker_hoodie_trim, conker_cords, conker_shorts, conker_shoes, conker_shoe_tips,
// conker_soles, conker_fur, conker_fur_peach, conker_fur_light, conker_fur_white, conker_irises: "#rrggbb",
// or "" for the game's own
extern std::string g_color[kParts];

// the game's own colour of a part, 0xRRGGBB (the texels' average there)
uint32_t GameColor(Part p);
// the colour a part is drawn in, 0xRRGGBB: its setting's, else the game's
uint32_t Color(Part p);
void SetColor(Part p, uint32_t rgb);  // the setting written, "" where rgb is the game's
// hands the renderer what the settings ask for now; cheap when nothing changed. After the settings load and after
// each change (the settings menu's thread)
void Apply();

}  // namespace conker_colors
