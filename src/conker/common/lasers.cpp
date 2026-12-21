// Laser sights. The multiplayer sniper casts a line as it aims, for the others to see it coming, and the game draws it
// as one quad per beam (F3 capture 135552_0: draws 0963 red, 0965 green, by 0x0DB8F0 from the character effects' draw
// loop, through 0x151394): program 6826C385E5175851, corners in the level's space, the diffuse colour the team's, u
// along the beam (0 to some 70..95 repeats) and v 0 and 1 across, the 128x32 picture
// globaleffects\laser_beam_1_091099 repeated along it and alpha blended (the colour the vertices' times the picture's,
// the alpha theirs times its). The picture is a bright line some 5% of the quad's width (some 2 of its 38 or so
// units) in a soft glow fading to its edges, its brightness wavering along it. Far away the line is narrower than a
// pixel and comes out dotted, though the quad is still a few pixels across.
//
// The renderer takes that picture's draws (by its pack key) and works the line out per pixel instead: from v, how far
// the pixel is from the quad's middle in quad widths and, by how fast v changes, in host pixels; a core whiter than the
// colour of the picture's width but never under about a host pixel and a half across, and a glow round it of the
// picture's falloff, never narrower than a pixel or two, fading out before the quad's edges. Solid along the beam. The
// quad, its depth test and its ends are the game's. Single player's beams (white
// vertices, a red picture: F3 capture 162919_0) are always red; multiplayer's carry the team's colour in the vertices
// (red / green) and follow team_colors (display::g_team_colors): with Blue / orange, orange and blue.
#include "common/lasers.h"

#include <cstdint>

#include "common/display.h"
#include "gpu/shaders.h"
#include "kernel/kernel.h"

bool lasers::g_on = true;

namespace {

constexpr uint64_t kLaserKey = 0x9f532608d2bbb394ull;  // globaleffects\laser_beam_1_091099 (tools/extract/dump_textures.py)

// Over the combiner's output, before the alpha test: lv the place across (0..1), lg quad widths a host pixel, the core
// (half width: the picture's 0.023 of the quad, at least 0.6 host pixels, a pixel's edge smoothed) and the glow (0.45
// at the middle falling by e every 0.2 quad widths, or 1.5 host pixels when that is wider; gone at the quad's edge),
// the core over the glow
constexpr const char* kPost = R"(
    float lv = tc0.y / tc0.w;
    float lg = max(length(vec2(dFdx(lv), dFdy(lv))), 1e-6);
    float lx = abs(lv - 0.5);
    float ld = lx / lg;
    float lcore = saturate(max(0.6, 0.023 / lg) + 0.5 - ld);
    float lglow = 0.45 * exp(-ld / max(1.5, 0.2 / lg)) * saturate((0.5 - lx) * 10.0);
    float la = 1.0 - (1.0 - lcore) * (1.0 - lglow);
    vec3 lc = saturate(v0.rgb);
    // multiplayer beams carry their team's colour in the vertices; single player's are white (the red is the picture's)
    if (min(lc.r, min(lc.g, lc.b)) > 0.7) lc = vec3(1.0, 0.04, 0.0);
    // team_colors Blue / orange (xc.w its value / 100), in a match only (xs[0].x): the game's green and red as the other
    // team colours' solid ones; single player's red beams stay red
    else if (xc.w > 0.005 && xs[0].x > 0.5) {
        if (lc.g > 0.6 && lc.r < 0.5) lc = vec3(0x28, 0x8C, 0xFF) / 255.0;
        else if (lc.r > 0.6 && lc.g < 0.5) lc = vec3(0xFF, 0x94, 0x00) / 255.0;
    }
    vec3 lrgb = (mix(lc, vec3(1.0), 0.55) * lcore + lc * lglow * (1.0 - lcore)) / max(la, 1e-4);
    la *= saturate(v0.a);
    // dither the alpha: the glow's tail spans a few dozen of the 8 bit levels, which shows as bands
    float ln = fract(52.9829189 * fract(dot(i.pos.xy, vec2(0.06711056, 0.00583715))));
    float ln2 = fract(52.9829189 * fract(dot(i.pos.xy + 17.0, vec2(0.06711056, 0.00583715))));
    la = saturate(la + (ln + ln2 - 1.0) / 255.0);
    if (la < 0.5 / 255.0) discard;
    outc = vec4(saturate(lrgb), la);
)";

// xs[0].x: 1 in a match ([0x7819D5]), when the beams' colours are teams'
void Fill(float (*xs)[4], const float*) {
    xs[0][0] = kernel::G<uint8_t>(0x7819D5) ? 1.0f : 0.0f;
}

}  // namespace

void lasers::Init() {
    gpu::g_program_shading.push_back(
        {.on = &g_on, .fill = Fill, .post = kPost, .level = &display::g_team_colors, .texture_key = kLaserKey});
}
