// Explosions. A multiplayer blast (capture 222927_0, a rocket on the ground) is drawn as camera-facing quads, corners
// in level space some 250 units across, each showing one cell of a flipbook (the cell's UV on stage 0), blended
// additively (SRCALPHA, ONE), depth tested, no depth write:
// - the fire: Level\Multiplayer\Explosion2, DXT5 256x512, 4 columns by 8 rows of 64x64 frames of a pre-rendered
//   fireball, drawn by the particle program 6826C385E5175851 (the flamethrower's, the rocket trail's: v0 the corner in
//   level space, v2 its UV); four quads round the blast, each a frame of its own. The flipbook runs from the last cell
//   to the first (the bottom row a small white-hot ball, the top row a dim dying crescent);
// - the smoke: Level\Multiplayer\explosionSmoke, DXT5 128x256, 4 by 8 frames of 32x32, a program of its own.
// Both are found by their pack keys (tools/extract/dump_textures.py's key column), the same in every package that holds them.
//
// With modern_explosions on, the game's quads are left undrawn (gpu::ProgramShading::texture_key, a post that
// discards) and serve only to find the blasts (gpu::TextureWatch on the fire): a frame's fire quads that no blast
// seen lately lies near start one, at their middle, its size from their spread and their sides, its start put back by
// the age the game's frame shows (a blast first seen part way through). The blast then runs on the renderer's clock
// for kLife seconds, whatever the game's quads do.
//
// The blasts are drawn over the 3D picture (gpu::WorldEffect, before the HUD), in view space: the volumes at half
// the frame's size (upsampled by the surfaces' depth, so a body in front keeps its edge), the rest at full size. Each
// pixel's ray through the camera is marched through each blast's volume up to the depth buffer's surface, so the
// volume stands in the level, is cut softly by the floor and the walls it reaches into and turns with the camera.
// - The volume: a ball swelling fast and slowing, then spreading and rising, its outline broken into billows by
//   domain warped noise in the level's frame (the camera's rows turned back), which churns and rolls up with time.
// - The fire: heat from white through yellow and orange to a dull red, hottest in the core and the billows' ridges,
//   cooling over about a second and a half; the light it gives out is added along the ray. Tuned offline by a numpy
//   copy of the march over a ground plane.
// - The smoke: soot that scatters a sun from above (two taps toward it for the volume's own shadow) and the sky's
//   ambient, lit from inside by the fire while it burns, thinning out over the last second and a half.
// - Over the picture behind: a shockwave ring racing out over the first half second that bends what lies beyond the
//   blast's middle, a shimmer of heat over the fire, and an orange flash lighting the surfaces round the blast (their
//   normals from the depth's slopes), fading over a few tenths of a second.
// - Over it all: a soft glare round the hot ball, and sparks thrown out on their own paths (slowed by the air, pulled
//   down), drawn as streaks that cool from white to red, hidden behind surfaces.
//
// The grenades with effects of their own are told by the game itself (grenade_alert.cpp's hook on the thrown record's
// tick reports the tick one goes off, its model and where), each kind drawn for a time of its own (kKinds):
// - the frag (MPGrenade): its fire quads' blast grown half as big again, and a blast wave racing out as far as the
//   grenade warning's range: a lens round its outline, faintly pale edge on, a band of lit dust where it sweeps the surfaces;
// - the stun (MPStun): a blinding violet white pop (a core, a long flat lens streak and rays, a white veil over the
//   view when it is near and in sight), a blast wave of sound (the frag's, violet) and two fainter shells after it
//   racing out, bending what lies behind their outlines, splitting its colours and sweeping pale violet rings over
//   the surfaces they pass, a burst of glitter flung out
//   and fluttering down twinkling (streaks), and a thin lavender haze lit from within at first, lingering;
// - the EMP (MPMag): a shell of charge swelling and holding, a flickering blue rim and light, a crackle where it meets
//   the surfaces, and jagged arcs struck again 15 times a second (streaks, as the sparks);
// - the gas (MPgas): a wide low churning cloud of sickly yellow green, lit by the sun through its own shadow,
//   swelling from its middle; in it a painted can lying on its side where the grenade went off, spun round on the
//   floor by the short jet its glowing nozzle hisses out sideways (bending up into the air, its top trailing behind
//   the turn), for the 5 s the game's cloud lasts, when the spin runs down and the cloud thins away;
// - the napalm (MPNapalm): a glowing pool of red and orange molten blobs heaving over the floors, and a low
//   sheet of flame over the ground the game's own flames cover (85-odd billboards of Level\Multiplayer\flames on
//   stage 1, watched for their middles: the ellipse of their spread), dark smoke above, embers rising, heat shimmer
//   and a flickering light round it, for as long as the game's flames burn (its first blast is the fire's, found by
//   its quads);
// - the smoke (MPSmoke): a tall thick grey cloud swelling from its middle over a few seconds, its can the same,
//   for the same 5 s (the game's own puffs, the explosionSmoke quads, are left undrawn with the rest).
// The gas's and the smoke's clouds last as long as the game's (0x175270, 0x175160: 300 ticks, 5 s, then its last
// puffs, 100 to 160 ticks each, fade): 5 s full, gone 2.5 s later.
// The gas's, the smoke's and the napalm's areas are outlined on the floor: a crisp line and a soft tint just inside
// it (the clouds' edges as they fill, the napalm fire's ellipse), seen faintly through the clouds.
// While ours stand in, the game's napalm flames and its gas and smoke puffs (dusty_inta) are left undrawn; its other
// particles for these (the purple stars, the bolts) are still drawn.
//
// The smoke flares (War Beach's red and green, captures 144528_0, 144537_0) are the game's particle sprites (the
// point sprite program, c96..c98 its view rows by the sprite's place in v0, v1 its colour, a quad of four each), told
// from the rest by their strong colour (green 0.18 0.5 0.23, orange 0.95 0.48 0.01; its grey smoke and dust are grey).
// Their places, in the level by the camera's rows (display.cpp SendCamera, hardware c8..c10), are grouped into plumes
// of like colour each frame, standing on the particle system nearest below their lowest sprites (the simulator's
// systems as they are made, particle_emitters.cpp: where the level places each, the flare's canister), or by the
// lowest sprites alone, eased, without one. Each is drawn while its sprites are (they are
// left undrawn): the smoke grenade's cloud (CloudAt) in the flare's colour, thick, slow billows churning round where
// it burns, lit by the sun through its own shadow and the sky, and from inside by the flare, glowing round it; the
// flare's burning tip a hot core in a halo of its colour; its flicker on the surfaces round it. Their colours are the
// game's (single player flares, no team's). A fire's plume (its particle system named as one, FireName: its sprites
// coloured by its light) is the same cloud in dark grey and black, a faint warm glow under it, no tip or light.
#include "common/explosions.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "common/display.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/draw.h"
#include "gpu/fullscreen_glsl.h"
#include "gpu/shaders.h"

bool explosions::g_on = false;

namespace {

constexpr uint64_t kFireKey = 0x5308e09bc79eed36ull;   // Level\Multiplayer\Explosion2
constexpr uint64_t kSmokeKey = 0x3ad62b8a6af96536ull;  // Level\Multiplayer\explosionSmoke
constexpr uint64_t kFlamesKey = 0xb347ea7d32eeff62ull; // Level\Multiplayer\flames, on stage 1 of the napalm's flames
constexpr uint64_t kPuffKey = 0x222ae2770b26e443ull;   // globaleffects/dusty_inta, the gas's and smoke's puffs
// shared_background/MPBeach_barbedwire, on stage 1 of the beaches' barbed wire (stage 0 its lightmap): the level's
// blended pass draws it without writing depth (capture 154226_0, draws 0289-0294), so the volumes, marched to the
// depth's surfaces, went on through it and covered it, and fur shells behind it drew over it; it now always writes
// its depth where it is solid (in its colour pass, ProgramShading::no_velocity). Some draws (capture 033837_0, draws 0267-0269) have it on stage 0 with no lightmap, so both stages are taken
constexpr uint64_t kWireKey = 0x615a8d44a1aee30eull;
// the beach's coiled wire, the tube itself (capture 034949_0, draw 0361: 512x256 strands on black), no name known
constexpr uint64_t kWireKeyCoil = 0x1cfcbc957bf6dcc6ull;
// the wire's depth is not an explosions matter: the fur shells behind it test against it too, so it is always on
bool g_wire_on = true;
constexpr float kGridX = 4, kGridY = 8;
constexpr float kLife = 3.4f;       // seconds a blast is drawn
// a frag grenade's blast wave's reach, in level units: grenade_alert.cpp's kNear, the range its warning shows at (the
// game's bot warning radius)
constexpr float kFragShock = 900.0f;
constexpr float kGameFire = 1.07f;  // seconds the game's 32 frames take (at 30 frames a second)
constexpr uint32_t kMaxBlasts = 12;
// the pass's noise: a volume of kNoiseSize texels a side tiling kNoiseCells cells of smooth value noise, each texel
// the noise at its centre (the sampler's linear blend between texels follows the smooth curve closely), so a lookup
// costs one texture read where hashing the cell's eight corners cost some hundred instructions
constexpr uint32_t kNoiseSize = 64, kNoiseCells = 16;
uint8_t g_noise[kNoiseSize * kNoiseSize * kNoiseSize];

void MakeNoise() {
    float lattice[kNoiseCells * kNoiseCells * kNoiseCells];
    uint32_t h = 0x9E3779B9u;
    for (float& v : lattice) {
        h ^= h << 13, h ^= h >> 17, h ^= h << 5;
        v = float(h >> 8) / float(1u << 24);
    }
    auto at = [&](int x, int y, int z) {
        const int n = int(kNoiseCells);
        return lattice[((z % n + n) % n * n + (y % n + n) % n) * n + (x % n + n) % n];
    };
    auto smooth = [](float t) { return t * t * (3 - 2 * t); };
    const float per = float(kNoiseCells) / float(kNoiseSize);
    for (uint32_t z = 0; z < kNoiseSize; z++)
        for (uint32_t y = 0; y < kNoiseSize; y++)
            for (uint32_t x = 0; x < kNoiseSize; x++) {
                const float px = (float(x) + 0.5f) * per, py = (float(y) + 0.5f) * per, pz = (float(z) + 0.5f) * per;
                const int ix = int(std::floor(px)), iy = int(std::floor(py)), iz = int(std::floor(pz));
                const float fx = smooth(px - float(ix)), fy = smooth(py - float(iy)), fz = smooth(pz - float(iz));
                auto lx = [&](int yy, int zz) { return at(ix, yy, zz) + (at(ix + 1, yy, zz) - at(ix, yy, zz)) * fx; };
                const float a = lx(iy, iz) + (lx(iy + 1, iz) - lx(iy, iz)) * fy;
                const float b = lx(iy, iz + 1) + (lx(iy + 1, iz + 1) - lx(iy, iz + 1)) * fy;
                g_noise[(z * kNoiseSize + y) * kNoiseSize + x] = uint8_t(std::lround((a + (b - a) * fz) * 255.0f));
            }
}

// the game's quads: drawn as nothing
constexpr const char* kHidePost = "discard;\n";
// the game's particle sprites of a strong colour (SeenSprites's kFlareSat): the smoke flares'
// A plume's young sprites, where it burns, are near white (pale pink or green), under kFlareSat: so besides the strongly
// coloured, every sprite in a burning flare's reach goes too, by its place in the level (the vertex hook's x0: v0 by the
// view rows c96..c98, then back through the camera's rows c8..c10). xs[k] is a flare's base and radius, w 0 past the
// last (FlareZones); the reach is a ball at the base and one round the cloud's middle, a little inside its bound
constexpr const char* kFlareHideVs = R"(
    {
        vec3 fv = vec3(dot(vec4(i.v0.xyz, 1), c[96]), dot(vec4(i.v0.xyz, 1), c[97]),
                           dot(vec4(i.v0.xyz, 1), c[98])) - vec3(c[8].w, c[9].w, c[10].w);
        vec3 r0 = c[8].xyz, r1 = c[9].xyz, r2 = c[10].xyz;
        vec3 k0 = cross(r1, r2), k1 = cross(r2, r0), k2 = cross(r0, r1);
        float det = dot(r0, k0);
        o.x0 = vec4(abs(det) > 1e-6 ? (k0 * fv.x + k1 * fv.y + k2 * fv.z) / det : vec3(1e9), 1.0);
        o.x1 = vec4(0.0);
    }
)";
constexpr const char* kFlareHidePost = R"(
    {
        vec3 fsv = saturate(v0.rgb);
        bool gone = max(fsv.r, max(fsv.g, fsv.b)) - min(fsv.r, min(fsv.g, fsv.b)) > 0.2;
        for (int k = 0; k < 20 && !gone; k++) {
            if (xs[k].w <= 0) break;
            vec3 d = i.x0.xyz - xs[k].xyz;
            vec3 dc = d - vec3(0, xs[k].w * 1.38, 0);  // kFlareRise
            gone = dot(d, d) < xs[k].w * xs[k].w * 0.64 || dot(dc, dc) < xs[k].w * xs[k].w * 2.25;
        }
        if (gone) discard;
    }
)";

// The mud a shell throws up from wet sand (War Beach): the particle simulator's sprites of the point sprite program
// with an unnamed speckle (General\Singleplayer, 128x128) on stage 2 and a swirl normal map on stage 1 (capture
// 160345_0, draws 0222 and 0273). The game lights each sprite by its corners' colours (v0) and the normal map's dot
// with its light (r1), then multiplies by the speckle, four times over: sparse bright grains that read as white
// static. In its place a lump of wet sand: a body ragged by noise, darker clods in and round it and fine spatter thrown
// out at the rim, coloured by the speckle's own mean (its smallest mip) under the game's light, the sprite's own
// alpha (its age's fade) kept. Being taken by texture, not program, these draws miss the flares' hiding entry, so the
// post hides as that does too: the strongly coloured while a flare burns (xc.x, g_hide_flares) and what lies in a
// burning flare's reach
constexpr uint64_t kMudKey = 0x64d4349410cbb636ull;
constexpr const char* kMudFunctions = R"(
// value noise: the four corners of its cell hashed at once, in arithmetic only (no sin, a quarter rate instruction),
// as Dave Hoskins's hash12 laid across a vec4
float MudNoise(vec2 p) {
    vec2 c = floor(p), f = fract(p);
    vec4 hx = fract((c.x + vec4(0, 1, 0, 1)) * 0.1031), hy = fract((c.y + vec4(0, 0, 1, 1)) * 0.1031);
    vec4 d = hx * (hy + 33.33) + hy * (hx + 33.33) + hx * (hx + 33.33);
    vec4 h = fract((hx + hy + 2 * d) * (hx + d));
    f = f * f * (3 - 2 * f);
    vec2 e = mix(h.xz, h.yw, f.x);
    return mix(e.x, e.y, f.y);
}
// turned a little between octaves, so the lattice's rows don't line up into blocks
vec2 MudTurn(vec2 p) { return vec2(p.x * 0.8 - p.y * 0.6, p.x * 0.6 + p.y * 0.8); }
float MudFbm(vec2 p) {
    return MudNoise(p) * 0.5 + MudNoise(MudTurn(p) * 2.03 + 5.2) * 0.3 + MudNoise(MudTurn(MudTurn(p)) * 4.1 + 9.7) * 0.2;
}
)";
// cheapest tests first: a sprite faded under the game's alpha test (16 of 255, the most coverage being 1) and the
// quad's corners past the torn edge's furthest reach (1 - 1.25 r + 0.6 > 0) are left at once, before the flares'
// zones and any noise; the clods are worked out only inside the lump and the spatter only in its band
constexpr const char* kMudPost = R"(
    {
        vec2 uv = tc2.xy;
        vec2 p = uv * 2 - 1;
        float r2 = dot(p, p);
        if (v0.a < 0.06 || r2 > 1.64) discard;
        vec3 fsv = saturate(v0.rgb);
        bool gone = xc.x > 0 && max(fsv.r, max(fsv.g, fsv.b)) - min(fsv.r, min(fsv.g, fsv.b)) > 0.2;
        for (int k = 0; k < 20 && !gone; k++) {
            if (xs[k].w <= 0) break;
            vec3 d = i.x0.xyz - xs[k].xyz;
            vec3 dc = d - vec3(0, xs[k].w * 1.38, 0);  // kFlareRise
            gone = dot(d, d) < xs[k].w * xs[k].w * 0.64 || dot(dc, dc) < xs[k].w * xs[k].w * 2.25;
        }
        if (gone) discard;
        float r = sqrt(r2);
        float n = MudFbm(p * 2.3 + 7.1);
        // the lump: round, its edge torn by the noise, denser inward
        float body = saturate((1 - r * 1.25 + (n - 0.5) * 1.2) * 2.0);
        // clods of wet sand, solid, in the lump and just past it
        float clod = 0;
        if (r < 1) {
            vec2 q = MudTurn(p) * 7 + 3.3;
            float cn = MudNoise(q) * 0.6 + MudNoise(q * 2.1 + 1.7) * 0.4;
            clod = smoothstep(0.66, 0.72, cn) * saturate((1.0 - r) * 4);
        }
        // spatter: fine drops flung out round the rim
        float drop = 0;
        if (r > 0.3 && r < 0.98) {
            float sn = MudNoise(MudTurn(MudTurn(p)) * 18 + 11.0);
            drop = smoothstep(0.8, 0.86, sn) * saturate((r - 0.3) * 3) * saturate((0.98 - r) * 6);
        }
        float a = saturate(body * 0.8 + clod * 0.9 + drop * 0.8);
        if (v0.a * a < 0.06) discard;
        // the game's light before its speckle: corner colours and the normal map's shading
        vec3 lit = max(dot(r1.rgb, 2 * t1.rgb - 1), 0) * pc[6].rgb + v0.rgb;
        vec3 sand = textureLod(sampler2D(tex2, smp2), uv, 6.0).rgb;
        // wet: darker than the dry speckle, the dense middle and the clods darkest, the thin rim dustier
        float shade = mix(0.5, 0.85, n) * mix(0.8, 1.1, saturate(r)) * (1 - 0.35 * clod) * 0.6;
        outc.rgb = saturate(lit * sand * 4 * shade);
        outc.a = saturate(v0.a * a);
    }
)";

struct Quad {
    float c[3];
    float half;
    float age;  // 0 at the flipbook's first frame, 1 at its last
};
// what a blast is drawn as (the pass's kind, bl[k * 3 + 1].z)
enum Kind : int { kFire = 0, kSonic = 1, kEmp = 2, kGas = 3, kNapalm = 4, kSmoke = 5, kFlare = 6 };
struct Blast {
    float c[3];
    float radius;
    float start;  // ShadingClock's
    float seed;
    float last;   // the last frame a quad of it was seen (the fire's)
    int kind = kFire;
    float life = kLife;
    // a napalm fire's area, from the game's flames once seen: an ellipse on the ground, its first axis's direction
    // (level x, z) and its half lengths along it and across
    float axis[2] = {1, 0};
    float ex = 0, ez = 0;
    int fits = 0;  // frames its flames have been fitted, for the mean of its height
    // a frag grenade's fire: how far its blast wave reaches, in level units (0: the plain ring of the others)
    float shock = 0;
    // a smoke flare's: its smoke's colour, the game's sprites' at full brightness (c is where it burns); fire set for
    // a fire's plume (its particle system's name, FireName), drawn as dark grey smoke instead
    float col[3] = {};
    bool fire = false;
};
// the game's napalm flames seen this frame, their middles in the level's space
std::vector<std::array<float, 3>> g_flames;
// the game's own draws left out while ours stand in for them: its napalm flames while a napalm fire burns, its gas
// and smoke puffs (dusty_inta) while a gas or smoke cloud hangs; read by their entries on each draw
bool g_hide_flames = false, g_hide_puffs = false;
// the smoke flares' sprites seen this frame, in the level, and whether ours stand in for them (their sprites left
// undrawn)
struct FlarePuff {
    float p[3];
    float col[3];
};
std::vector<FlarePuff> g_flare_puffs;
bool g_hide_flares = false;
// the burning smoke flares' bases and radii (fires' plumes left out: their flames are the game's), for the sprites'
// hiding, render thread; w 0 past the last
float g_flare_zones[20][4] = {};
// the particle simulator's systems made (particle_emitters.cpp, game thread): where each is placed, the latest
// kMaxEmitters; a flare's plume stands on the one nearest its sprites
struct Emitter {
    float p[3];
    char name[48];
};
constexpr size_t kMaxEmitters = 512;
std::mutex g_emitters_lock;
std::vector<Emitter> g_emitters;
std::vector<Quad> g_quads;  // this frame's, render thread
std::vector<Blast> g_blasts;

// the grenades gone off since the last present, from the game thread
struct WentOff {
    size_t k;  // in kKinds
    float c[3];
};
std::mutex g_went_lock;
std::vector<WentOff> g_went;

// a grenade model's effect: its kind, its size and how long it lasts (the frag, the stun, the EMP, the gas, the
// napalm, the smoke; the others' blasts are found by their fire quads alone)
struct KindOf {
    uint32_t model;
    int kind;
    float radius, life;
};
constexpr KindOf kKinds[] = {
    {0x1B, kFire, 200, kLife},    // MPGrenade: its fire quads' blast made bigger, with a blast wave
    {0xC7, kSonic, 320, 4.0f},    // MPStun: its haze and glitter linger
    {0xE3, kEmp, 300, 2.4f},      // MPMag
    {0xE5, kGas, 650, 7.5f},      // MPgas
    {0xC9, kNapalm, 200, 4.0f},   // MPNapalm: kept up while its flames are drawn
    {0xC8, kSmoke, 420, 7.5f},    // MPSmoke
};

bool Tracing() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_WORLD_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

void SeenFire(const gpu::WatchedDraw& d) {
    if (!d.v[0] || !d.v[2] || d.vertices < 3) return;
    Quad q{};
    float uv[2] = {};
    for (uint32_t i = 0; i < d.vertices; i++) {
        for (int k = 0; k < 3; k++) q.c[k] += d.v[0][i][k] / float(d.vertices);
        uv[0] += d.v[2][i][0] / float(d.vertices);
        uv[1] += d.v[2][i][1] / float(d.vertices);
    }
    auto side = [&](uint32_t a, uint32_t b) {
        float s = 0;
        for (int k = 0; k < 3; k++) s += (d.v[0][a][k] - d.v[0][b][k]) * (d.v[0][a][k] - d.v[0][b][k]);
        return std::sqrt(s);
    };
    q.half = 0.25f * (side(0, 1) + side(1, 2));
    const float cx = std::clamp(std::floor(uv[0] * kGridX), 0.0f, kGridX - 1);
    const float cy = std::clamp(std::floor(uv[1] * kGridY), 0.0f, kGridY - 1);
    q.age = 1 - (cy * kGridX + cx) / (kGridX * kGridY - 1);
    if (q.half > 1 && g_quads.size() < 64) g_quads.push_back(q);
}

// the game's napalm flames: billboards of Level\Multiplayer\flames (on stage 1), four corners each, v1 the middle
void SeenFlames(const gpu::WatchedDraw& d) {
    if (!d.v[1]) return;
    for (uint32_t i = 0; i + 3 < d.vertices && g_flames.size() < 512; i += 4)
        g_flames.push_back({d.v[1][i][0], d.v[1][i][1], d.v[1][i][2]});
}

// the game's particle sprites (the point sprite program): a quad of four vertices each, v0 its place (by the view rows
// c96..c98 into the view), v1 its colour. The strongly coloured are the smoke flares': into the level by the camera's
// rows (hardware c8..c10, display.cpp SendCamera's)
constexpr const char* kSpriteMatch = "mac_mul(((i.v5).xyzw), ((c[clamp(a0 + 117, 0, 191)]).xyyy))";
constexpr float kFlareSat = 0.2f;  // a sprite's colour's top channel less its least, past which it is a flare's
void SeenSprites(const gpu::WatchedDraw& d) {
    if (!d.v[0] || !d.v[1] || !d.c || d.vertices < 4) return;
    const auto* c = d.c;
    float m[3][3], tr[3];
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 3; k++) m[r][k] = c[display::kCameraRegister + r][k];
        tr[r] = c[display::kCameraRegister + r][3];
    }
    const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                      m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                      m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (!std::isfinite(det) || std::fabs(det) < 1e-6f) return;
    float inv[3][3];
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) {
            const int r1 = (k + 1) % 3, r2 = (k + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
            inv[r][k] = (m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1]) / det;
        }
    for (uint32_t i = 0; i + 3 < d.vertices && g_flare_puffs.size() < 1024; i += 4) {
        const float* col = d.v[1][i];
        const float hi = std::max({col[0], col[1], col[2]}), lo = std::min({col[0], col[1], col[2]});
        if (hi - lo < kFlareSat || col[3] < 0.02f) continue;
        const float* v = d.v[0][i];
        float view[3];
        for (int r = 0; r < 3; r++) view[r] = c[96 + r][0] * v[0] + c[96 + r][1] * v[1] + c[96 + r][2] * v[2] + c[96 + r][3] - tr[r];
        FlarePuff f{};
        for (int r = 0; r < 3; r++) f.p[r] = inv[r][0] * view[0] + inv[r][1] * view[1] + inv[r][2] * view[2];
        for (int k = 0; k < 3; k++) f.col[k] = col[k] / hi;
        if (std::isfinite(f.p[0]) && std::isfinite(f.p[1]) && std::isfinite(f.p[2])) g_flare_puffs.push_back(f);
    }
}

// a napalm fire's area from the flames round it: their middle and the ellipse that holds them (their spread's main
// axes), eased in so it doesn't jump from frame to frame, its height a mean over the frames; its life held 1.5 s past
// the last frame they were seen
void ShapeNapalm(Blast& b, float now) {
    float m[3] = {}, lo = 1e9f;
    int n = 0;
    for (const auto& f : g_flames) {
        const float dx = f[0] - b.c[0], dz = f[2] - b.c[2];
        if (dx * dx + dz * dz > 25 * b.radius * b.radius || std::fabs(f[1] - b.c[1]) > 400) continue;
        m[0] += f[0], m[2] += f[2], lo = std::min(lo, f[1]);
        n++;
    }
    if (!n) return;
    m[0] /= float(n), m[2] /= float(n);
    float sxx = 0, szz = 0, sxz = 0;
    for (const auto& f : g_flames) {
        const float dx = f[0] - b.c[0], dz = f[2] - b.c[2];
        if (dx * dx + dz * dz > 25 * b.radius * b.radius || std::fabs(f[1] - b.c[1]) > 400) continue;
        const float x = f[0] - m[0], z = f[2] - m[2];
        sxx += x * x, szz += z * z, sxz += x * z;
    }
    const float th = 0.5f * std::atan2(2 * sxz, sxx - szz);
    const float u[2] = {std::cos(th), std::sin(th)};
    float ex = 0, ez = 0;
    for (const auto& f : g_flames) {
        const float dx = f[0] - b.c[0], dz = f[2] - b.c[2];
        if (dx * dx + dz * dz > 25 * b.radius * b.radius || std::fabs(f[1] - b.c[1]) > 400) continue;
        const float x = f[0] - m[0], z = f[2] - m[2];
        ex = std::max(ex, std::fabs(x * u[0] + z * u[1]));
        ez = std::max(ez, std::fabs(-x * u[1] + z * u[0]));
    }
    // the ellipse through the farthest flames along each axis leaves out the corners of a spread more square than
    // round: grown by sqrt 2 it holds them; then a flame's own half width and some
    ex = ex * 1.35f + 70, ez = ez * 1.35f + 70;
    const float target[3] = {m[0], lo - 20, m[2]};
    if (b.ex <= 0) {
        std::copy(target, target + 3, b.c);
        b.ex = ex, b.ez = ez, b.axis[0] = u[0], b.axis[1] = u[1];
        b.fits = 0;
    } else {
        // the axis's sign is free: keep the one nearer the last
        float v[2] = {u[0], u[1]};
        if (v[0] * b.axis[0] + v[1] * b.axis[1] < 0) v[0] = -v[0], v[1] = -v[1];
        constexpr float k = 0.15f;
        b.c[0] += (target[0] - b.c[0]) * k, b.c[2] += (target[2] - b.c[2]) * k;
        // the height a mean over the frames (the last two seconds' or so): the flames bob, and the pool's level,
        // which stands on it, followed them up and down
        b.fits = std::min(b.fits + 1, 120);
        b.c[1] += (target[1] - b.c[1]) / float(b.fits + 1);
        b.ex += (ex - b.ex) * k, b.ez += (ez - b.ez) * k;
        b.axis[0] += (v[0] - b.axis[0]) * k, b.axis[1] += (v[1] - b.axis[1]) * k;
        const float l = std::hypot(b.axis[0], b.axis[1]);
        if (l > 1e-4f) b.axis[0] /= l, b.axis[1] /= l;
    }
    b.life = std::max(b.life, now - b.start + 1.5f);
}

float Dist(const float* a, const float* b) {
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

bool ColourNear(const float* a, const float* b) {
    return std::fabs(a[0] - b[0]) + std::fabs(a[1] - b[1]) + std::fabs(a[2] - b[2]) < 0.6f;
}

// the smoke flares from this frame's sprites: grouped by like colour and nearness (one plume's next sprite within
// kFlareLink), each group's lowest sprites where its flare burns; each kept up while its sprites are seen, eased so
// it doesn't jump
constexpr float kFlareLink = 260.0f;
// the particle system a flare's sprites come from: the one placed nearest below where its lowest sprites are (within
// kEmitterReach across, 500 up or down), at its place as the level gives it or ten times that (the simulator's tenth
// of the level's, should the matrix be in its units); false for none
constexpr float kEmitterReach = 350.0f;
// a particle system named as a fire's rather than a flare's: its coloured sprites are the fire's light on its smoke,
// whose cloud is grey and black
bool FireName(const char* name) {
    if (!name) return false;
    std::string n(name);
    for (char& ch : n) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (n.find("flare") != std::string::npos) return false;
    for (const char* w : {"fire", "flame", "burn", "smok", "torch", "brazier"})
        if (n.find(w) != std::string::npos) return true;
    return false;
}
bool EmitterNear(const float est[3], float at[3], const char** name, float* scale) {
    std::lock_guard lock(g_emitters_lock);
    float best = kEmitterReach;
    bool found = false;
    for (const Emitter& e : g_emitters)
        for (float s : {1.0f, 10.0f}) {
            const float p[3] = {e.p[0] * s, e.p[1] * s, e.p[2] * s};
            const float across = std::hypot(p[0] - est[0], p[2] - est[2]);
            if (across >= best || std::fabs(p[1] - est[1]) > 500.0f) continue;
            best = across;
            std::copy(p, p + 3, at);
            *name = e.name;
            *scale = s;
            found = true;
        }
    return found;
}
constexpr int kFlareSprites = 5;  // the fewest sprites a flare's plume is told by
constexpr float kFlareCloud = 220.0f;  // its cloud's radius, level units (the smoke grenade's full 420)
constexpr float kFlareRise = 1.38f;    // its cloud's middle over where it burns, in its radii (FLARE_RISE)
void TrackFlares(float now, const std::function<void(const Blast&)>& add) {
    // the sprites in a gas or smoke cloud are its own
    std::erase_if(g_flare_puffs, [](const FlarePuff& f) {
        for (const Blast& b : g_blasts)
            if ((b.kind == kGas || b.kind == kSmoke) && std::hypot(f.p[0] - b.c[0], f.p[2] - b.c[2]) < b.radius * 1.5f)
                return true;
        return false;
    });
    const size_t n = g_flare_puffs.size();
    std::vector<int> group(n, -1);
    std::vector<size_t> stack, members;
    for (size_t i = 0; i < n; i++) {
        if (group[i] >= 0) continue;
        group[i] = int(i);
        stack.assign(1, i);
        members.clear();
        while (!stack.empty()) {
            const size_t j = stack.back();
            stack.pop_back();
            members.push_back(j);
            for (size_t k = 0; k < n; k++)
                if (group[k] < 0 && Dist(g_flare_puffs[j].p, g_flare_puffs[k].p) < kFlareLink &&
                    ColourNear(g_flare_puffs[j].col, g_flare_puffs[k].col)) {
                    group[k] = int(i);
                    stack.push_back(k);
                }
        }
        if (members.size() < size_t(kFlareSprites)) continue;
        // its lowest three: where it burns; the whole group's mean colour
        std::sort(members.begin(), members.end(),
                  [](size_t a, size_t b) { return g_flare_puffs[a].p[1] < g_flare_puffs[b].p[1]; });
        float base[3] = {}, col[3] = {};
        const size_t low = std::min<size_t>(3, members.size());
        for (size_t j = 0; j < low; j++)
            for (int k = 0; k < 3; k++) base[k] += g_flare_puffs[members[j]].p[k] / float(low);
        base[1] = g_flare_puffs[members[0]].p[1];
        for (size_t j : members)
            for (int k = 0; k < 3; k++) col[k] += g_flare_puffs[j].col[k] / float(members.size());
        const float hi = std::max({col[0], col[1], col[2], 1e-3f});
        for (float& v : col) v /= hi;
        base[1] -= 10.0f;  // the sprites leave it from a little above
        const char* emitter = nullptr;
        float scale = 0;
        float at[3];
        const bool placed = EmitterNear(base, at, &emitter, &scale);
        if (placed) std::copy(at, at + 3, base);
        Blast* had = nullptr;
        for (Blast& b : g_blasts)
            if (b.kind == kFlare && std::hypot(b.c[0] - base[0], b.c[2] - base[2]) < 300.0f &&
                std::fabs(b.c[1] - base[1]) < 400.0f && ColourNear(b.col, col))
                had = &b;
        if (!had) {
            Blast b{};
            std::copy(base, base + 3, b.c);
            std::copy(col, col + 3, b.col);
            b.kind = kFlare;
            b.fire = placed && FireName(emitter);
            b.radius = kFlareCloud;
            b.start = b.last = now;
            b.life = 2.0f;
            b.seed = std::fmod(std::fabs(base[0] * 0.0137f + base[2] * 0.0071f + base[1] * 0.0031f), 97.0f);
            if (Tracing())
                LOGR("world effect: %s at (%.0f %.0f %.0f), colour %.2f %.2f %.2f, %zu sprites, %s%s%s x%.0f",
                     b.fire ? "fire's smoke" : "smoke flare", base[0], base[1], base[2], col[0], col[1], col[2],
                     members.size(),
                     placed ? "on particle system '" : "by its sprites (no particle system near)", placed ? emitter : "",
                     placed ? "'" : "", scale);
            add(b);
            continue;
        }
        Blast& b = *had;
        if (placed) {
            std::copy(base, base + 3, b.c);  // its particle system's place: still
            b.fire = FireName(emitter);
        } else {
            // by its sprites alone: the lowest sprite rises from the flare until the next leaves it, so down
            // quickly, up very slowly, and across slowly
            b.c[0] += (base[0] - b.c[0]) * 0.02f, b.c[2] += (base[2] - b.c[2]) * 0.02f;
            b.c[1] += (base[1] - b.c[1]) * (base[1] < b.c[1] ? 0.2f : 0.005f);
        }
        for (int k = 0; k < 3; k++) b.col[k] += (col[k] - b.col[k]) * 0.1f;
        b.last = now;
        b.life = std::max(b.life, now - b.start + 1.5f);
    }
    g_flare_puffs.clear();
}

// at each present: the grenades gone off, this frame's quads to the blasts they belong to, new blasts for the rest
void Frame() {
    const float now = gpu::ShadingClock();
    auto add = [&](const Blast& b) {
        // full: the oldest goes, a burning smoke flare's last
        if (g_blasts.size() >= kMaxBlasts) {
            auto old = std::find_if(g_blasts.begin(), g_blasts.end(), [](const Blast& o) { return o.kind != kFlare; });
            g_blasts.erase(old != g_blasts.end() ? old : g_blasts.begin());
        }
        g_blasts.push_back(b);
    };
    {
        std::lock_guard lock(g_went_lock);
        for (const WentOff& w : g_went) {
            const KindOf& k = kKinds[w.k];
            if (k.kind == kFire) {
                // the frag: its fire quads may have been seen first and made its blast already; that one grows
                Blast* had = nullptr;
                for (Blast& b : g_blasts)
                    if (b.kind == kFire && b.shock == 0 && now - b.start < 0.6f && Dist(b.c, w.c) < 400) had = &b;
                if (had) {
                    if (Tracing()) LOGR("world effect: frag blast of radius %.0f grown", had->radius);
                    had->radius = std::max(had->radius * 1.5f, k.radius);
                    had->shock = kFragShock;
                    continue;
                }
            }
            Blast b{};
            std::copy(w.c, w.c + 3, b.c);
            b.radius = k.radius;
            b.start = b.last = now;
            b.seed = std::fmod(std::fabs(b.c[0] * 0.0137f + b.c[2] * 0.0071f + b.c[1] * 0.0031f), 97.0f);
            b.kind = k.kind;
            b.life = k.life;
            if (k.kind == kFire) b.shock = kFragShock;
            add(b);
        }
        g_went.clear();
    }
    std::vector<bool> taken(g_quads.size(), false);
    for (size_t i = 0; i < g_quads.size(); i++)
        for (Blast& b : g_blasts)
            if (b.kind == kFire && now - b.last < 0.5f &&
                Dist(g_quads[i].c, b.c) < 2.5f * std::max(b.radius, g_quads[i].half)) {
                b.last = now;
                taken[i] = true;
                break;
            }
    for (size_t i = 0; i < g_quads.size(); i++) {
        if (taken[i]) continue;
        // the quads near this one, one blast
        std::vector<size_t> group;
        for (size_t j = i; j < g_quads.size(); j++)
            if (!taken[j] && Dist(g_quads[i].c, g_quads[j].c) < 3.0f * g_quads[i].half) group.push_back(j);
        Blast b{};
        float half = 0, age = 1;
        for (size_t j : group) {
            for (int k = 0; k < 3; k++) b.c[k] += g_quads[j].c[k] / float(group.size());
            half = std::max(half, g_quads[j].half);
            age = std::min(age, g_quads[j].age);
            taken[j] = true;
        }
        float spread = 0;
        for (size_t j : group) spread = std::max(spread, Dist(g_quads[j].c, b.c));
        b.radius = half * 0.9f + spread * 0.6f;
        b.start = now - std::max(age - 0.04f, 0.0f) * kGameFire;
        b.seed = std::fmod(std::fabs(b.c[0] * 0.0137f + b.c[2] * 0.0071f + b.c[1] * 0.0031f), 97.0f);
        b.last = now;
        add(b);
    }
    g_quads.clear();
    for (Blast& b : g_blasts)
        if (b.kind == kNapalm) ShapeNapalm(b, now);
    g_flames.clear();
    TrackFlares(now, add);
    std::erase_if(g_blasts, [now](const Blast& b) { return now - b.start > b.life; });
    g_hide_flames = g_hide_puffs = g_hide_flares = false;
    for (const Blast& b : g_blasts) {
        g_hide_flames |= explosions::g_on && b.kind == kNapalm;
        g_hide_flares |= explosions::g_on && b.kind == kFlare;
        g_hide_puffs |= explosions::g_on && (b.kind == kGas || b.kind == kSmoke);
    }
    size_t zones = 0;
    for (const Blast& b : g_blasts)
        if (b.kind == kFlare && !b.fire && zones < std::size(g_flare_zones)) {
            std::copy(b.c, b.c + 3, g_flare_zones[zones]);
            g_flare_zones[zones++][3] = b.radius;
        }
    for (size_t k = zones; k < std::size(g_flare_zones); k++) g_flare_zones[k][3] = 0;
}
void FlareZones(float (*xs)[4], const float*) { std::copy(&g_flare_zones[0][0], &g_flare_zones[0][0] + 80, &xs[0][0]); }

// at each present whatever the setting (the watches above look only while it is on, Frame among them): with it off,
// nothing of ours is drawn and nothing of the game's left undrawn. The flags that hide the game's flames, puffs and
// flare sprites are set by Frame alone, and kept their last value once the F1 menu turned the setting off, so the
// game's own were gone until a restart
void Settle() {
    if (explosions::g_on) return;
    g_hide_flames = g_hide_puffs = g_hide_flares = false;
    g_blasts.clear();
    g_quads.clear();
    g_flames.clear();
    g_flare_puffs.clear();
    for (auto& z : g_flare_zones) z[3] = 0;
}
// a program watch's match no translation holds: it takes no draws, its frame runs at each present
constexpr const char* kNoProgram = "\x01";

// the streaks' paths, by blast seed and streak: a fixed hash
float Hash(float n) {
    uint32_t h = uint32_t(int32_t(n * 1013.0f)) * 0x9E3779B1u;
    h ^= h >> 15, h *= 0x85EBCA77u, h ^= h >> 13, h *= 0xC2B2AE3Du, h ^= h >> 16;
    return float(h >> 8) / float(1u << 24);
}

constexpr int kSparks = 24;         // a fire blast's
constexpr int kEmbers = 18;         // a napalm fire's at any time
constexpr int kArcs = 7;            // an EMP's
constexpr int kArcSteps = 6;        // the segments of an arc
constexpr int kGlitter = 36;        // a stun's
constexpr int kMaxStreaks = 96;     // the pass's: two float4 each
constexpr uint32_t kStreakAt = 4 + kMaxBlasts * 12;  // the first streak's float, past the count and the blasts
// the streaks sorted into a grid of tiles over the box that holds them all, so a pixel goes through only those that
// may cross its tile: the grid's corner and its tiles' sizes' inverses, then each tile's streaks as a mask of
// kMaxStreaks bits (three words, read as uints)
constexpr int kTilesX = 12, kTilesY = 8;
constexpr uint32_t kMaskWords = (kMaxStreaks + 31) / 32;
constexpr uint32_t kGridAt = kStreakAt + kMaxStreaks * 8;
constexpr uint32_t kMasksAt = kGridAt + 4;
constexpr uint32_t kFloats = kMasksAt + kTilesX * kTilesY * kMaskWords;
static_assert(kFloats <= gpu::kWorldEffectFloats && kMasksAt % 4 == 0);

// streaks placed on screen (target pixels, as the pass's ScreenOf), the pass only drawing each over the pixels it
// crosses: a fire blast's sparks, a napalm fire's embers, an EMP's arcs
struct Streaks {
    float* out;
    int n = 0;
    const float (*cam)[4];
    const float *px, *frame, *vp, *pr, *pr2;
    float up[3], scale;

    Streaks(float* o, const float (*c)[4], const float* view) : out(o), cam(c) {
        px = view, frame = view + 4, vp = view + 8, pr = view + 12, pr2 = view + 16;
        up[0] = cam[0][1], up[1] = cam[1][1], up[2] = cam[2][1];
        const float ul = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        scale = std::sqrt(cam[0][0] * cam[0][0] + cam[0][1] * cam[0][1] + cam[0][2] * cam[0][2]);
        for (float& u : up) u /= ul > 0 ? ul : 1;
    }
    bool Full() const { return n >= kMaxStreaks; }
    // a level space direction in view space, its length kept
    void ToView(const float l[3], float v[3]) const {
        for (int r = 0; r < 3; r++) v[r] = (cam[r][0] * l[0] + cam[r][1] * l[1] + cam[r][2] * l[2]) / scale;
    }
    void Screen(const float v[3], float& sx, float& sy) const {
        const float w = -v[2];
        sx = ((pr[0] * v[0] + pr[1] * v[2] + pr[2]) / w * vp[0] + vp[2]) / frame[0] / px[0];
        sy = ((pr2[0] * v[1] + pr2[1] * v[2] + pr2[2]) / w * vp[1] + vp[3]) / frame[1] / px[1];
    }
    // from a to b in view space, width in level units, heat (0..1, or 2 + brightness for an electric arc)
    void Add(const float a[3], const float b[3], float width, float margin, float heat) {
        if (Full() || -a[2] < 1 || -b[2] < 1) return;
        float sx[2], sy[2];
        Screen(a, sx[0], sy[0]);
        Screen(b, sx[1], sy[1]);
        const float zm = -0.5f * (a[2] + b[2]);
        const float per_unit = std::fabs(pr[0] * vp[0]) / (frame[0] * px[0]);
        const float size = std::max(width * per_unit / zm, 0.8f), pad = size * 3;
        if (std::max(sx[0], sx[1]) < -pad || std::min(sx[0], sx[1]) > 1 / px[0] + pad ||
            std::max(sy[0], sy[1]) < -pad || std::min(sy[0], sy[1]) > 1 / px[1] + pad)
            return;
        float* q = out + n * 8;
        q[0] = sx[0], q[1] = sy[0], q[2] = sx[1], q[3] = sy[1];
        q[4] = -a[2] - margin, q[5] = -b[2] - margin, q[6] = size, q[7] = heat;
        // the pixels the pass may light for it (Sparks' test)
        const float sp = size * (heat >= 4 ? 14 : 3);
        float* bx = box[n];
        bx[0] = std::min(sx[0], sx[1]) - sp, bx[1] = std::min(sy[0], sy[1]) - sp;
        bx[2] = std::max(sx[0], sx[1]) + sp, bx[3] = std::max(sy[0], sy[1]) + sp;
        n++;
    }
    float box[kMaxStreaks][4];
};

// a fire blast's sparks: hot flecks thrown out on paths of their own, slowed by the air and pulled down, each the
// streak it made over the last 0.05 s
void AddSparks(Streaks& st, const float c[3], float R, float t, float seed) {
    if (t > 1.4f || -c[2] < R * 0.3f) return;
    constexpr float kDrag = 2.2f;
    for (int k = 0; k < kSparks; k++) {
        const float h = seed * 17.0f + float(k) * 7.13f;
        const float life = 0.3f + 1.0f * Hash(h + 1.1f);
        if (t > life) continue;
        const float z = Hash(h + 2.2f) * 1.5f - 0.5f, ang = Hash(h + 3.3f) * 6.2832f;
        const float rr = std::sqrt(std::max(1 - z * z, 0.0f));
        const float dl[3] = {rr * std::cos(ang), z, rr * std::sin(ang)};
        float dv[3];
        st.ToView(dl, dv);
        const float speed = R * (2.5f + 4.5f * Hash(h + 4.4f));
        float p[2][3];
        const float ts[2] = {std::max(t - 0.05f, 0.0f), t};
        for (int e = 0; e < 2; e++) {
            const float go = speed * (1 - std::exp(-kDrag * ts[e])) / kDrag, fall = -0.5f * R * 2.4f * ts[e] * ts[e];
            for (int r = 0; r < 3; r++) p[e][r] = c[r] + dv[r] * go + st.up[r] * fall;
        }
        st.Add(p[0], p[1], R * 0.01f, R * 0.05f, 1 - t / life);
    }
}

// a napalm fire's embers: each rises from somewhere in the pool, drifting, and cools; one ends as another starts
void AddEmbers(Streaks& st, const float c[3], float R, float t, float seed, float life, const float axis[2], float ex,
               float ez) {
    if (ex <= 0) ex = ez = R * 0.5f;
    if (t > life - 1.0f) return;
    for (int k = 0; k < kEmbers; k++) {
        const float h = seed * 13.0f + float(k) * 5.31f;
        const float period = 1.0f + 1.2f * Hash(h + 0.7f);
        const float phase = std::fmod(t / period + Hash(h + 1.9f), 1.0f);
        const float a = phase * period;
        if (t < a) continue;  // started before the fire
        const float lap = std::floor(t / period + Hash(h + 1.9f));
        const float r = 0.8f * std::sqrt(Hash(h + lap * 3.7f + 2.6f)), ang = Hash(h + lap * 2.3f + 3.1f) * 6.2832f;
        const float ea = r * ex * std::cos(ang), eb = r * ez * std::sin(ang);
        const float gx = ea * axis[0] - eb * axis[1], gz = ea * axis[1] + eb * axis[0];
        const float drift = Hash(h + lap * 1.3f + 4.2f) * 6.2832f;
        float p[2][3];
        const float as[2] = {std::max(a - 0.06f, 0.0f), a};
        for (int e = 0; e < 2; e++) {
            const float rise = 110.0f * (0.9f + 0.8f * Hash(h + 5.5f)) * as[e];
            const float sway = 40.0f * as[e];
            const float l[3] = {gx + sway * std::cos(drift), rise, gz + sway * std::sin(drift)};
            float v[3];
            st.ToView(l, v);
            for (int q = 0; q < 3; q++) p[e][q] = c[q] + v[q];
        }
        st.Add(p[0], p[1], 1.6f, 8.0f, (1 - phase) * 0.85f);
    }
}

// an EMP's arcs: jagged bolts from its middle out to where its shell has reached, struck again 15 times a second,
// each flickering out now and then
void AddArcs(Streaks& st, const float c[3], float R, float t, float seed, float life) {
    const float fade = 1 - std::clamp((t - (life - 0.6f)) / 0.6f, 0.0f, 1.0f);
    if (fade <= 0) return;
    const float grow = 1 - std::exp(-t * 6.0f);
    const float strike = std::floor(t * 15.0f);
    for (int k = 0; k < kArcs; k++) {
        const float h = seed * 11.0f + float(k) * 3.77f + strike * 1.618f;
        if (Hash(h + 0.3f) < 0.3f) continue;
        const float z = Hash(h + 1.4f) * 1.2f - 0.25f, ang = Hash(h + 2.5f) * 6.2832f;
        const float rr = std::sqrt(std::max(1 - z * z, 0.0f));
        const float dl[3] = {rr * std::cos(ang), z, rr * std::sin(ang)};
        const float len = R * grow * (0.55f + 0.5f * Hash(h + 3.6f));
        float prev[3] = {c[0], c[1], c[2]};
        for (int s = 1; s <= kArcSteps; s++) {
            const float f = float(s) / kArcSteps, jag = s < kArcSteps ? len * 0.14f : 0.0f;
            const float l[3] = {dl[0] * len * f + (Hash(h + s * 4.1f) - 0.5f) * 2 * jag,
                                dl[1] * len * f + (Hash(h + s * 5.3f) - 0.5f) * 2 * jag,
                                dl[2] * len * f + (Hash(h + s * 6.7f) - 0.5f) * 2 * jag};
            float v[3], next[3];
            st.ToView(l, v);
            for (int q = 0; q < 3; q++) next[q] = c[q] + v[q];
            st.Add(prev, next, R * 0.006f, R * 0.05f, 2.0f + fade * (0.6f + 0.4f * Hash(h + 7.9f)));
            std::copy(next, next + 3, prev);
        }
    }
}

// a stun's glitter: bright flecks flung out fast, stopped short by the air, then fluttering down and swaying, each
// twinkling at a rate of its own (heat 4 + brightness: the pass draws a glint cross on it)
void AddGlitter(Streaks& st, const float c[3], float R, float t, float seed) {
    if (t > 2.8f || -c[2] < R * 0.2f) return;
    constexpr float kDrag = 4.5f;
    for (int k = 0; k < kGlitter; k++) {
        const float h = seed * 19.0f + float(k) * 6.37f;
        const float life = 1.0f + 1.8f * Hash(h + 1.3f);
        if (t > life) continue;
        const float z = Hash(h + 2.1f) * 1.3f - 0.3f, ang = Hash(h + 3.7f) * 6.2832f;
        const float rr = std::sqrt(std::max(1 - z * z, 0.0f));
        const float speed = R * (1.5f + 3.0f * Hash(h + 4.9f));
        const float sway = Hash(h + 5.3f) * 6.2832f, rate = 3.0f + 3.0f * Hash(h + 6.1f);
        float p[2][3];
        const float ts[2] = {std::max(t - 0.04f, 0.0f), t};
        for (int e = 0; e < 2; e++) {
            const float go = speed * (1 - std::exp(-kDrag * ts[e])) / kDrag;
            const float sw = R * 0.05f * std::sin(ts[e] * rate + sway) * std::min(ts[e] * 3, 1.0f);
            const float l[3] = {rr * std::cos(ang) * go + sw * std::cos(sway), z * go - R * 0.18f * ts[e],
                                rr * std::sin(ang) * go + sw * std::sin(sway)};
            float v[3];
            st.ToView(l, v);
            for (int q = 0; q < 3; q++) p[e][q] = c[q] + v[q];
        }
        const float tw = std::pow(0.5f + 0.5f * std::sin(t * (12.0f + 14.0f * Hash(h + 7.7f)) + Hash(h + 8.3f) * 6.2832f), 3.0f);
        const float bright = (1 - t / life) * (0.25f + 0.75f * tw) * std::min(t * 20, 1.0f);
        st.Add(p[0], p[1], R * 0.006f, R * 0.05f, 4.0f + bright * 0.99f);
    }
}

// the pass's floats: (blasts, streaks, 0, 0), then per blast (its middle in view space, radius), (age, seed, kind,
// life), (a napalm fire's ellipse: its axis's level x and z, its half lengths, 0 before its flames are seen; a fire's:
// its blast wave's reach in ball radii, 0 for the plain ring), nearest
// first, then from kStreakAt per streak (its ends on screen), (their distances, less a margin, its
// width in pixels, its heat)
// how far round a light of size R lit with strength s (Lit's) it still shows: past it under a 1024th of the picture
float LitReach(float R, float s) {
    const auto lit = [&](float d) {
        const float e = d / (1.3f * R);
        return s * std::max(1 - d / (7 * R), 0.0f) / (1 + e * e);
    };
    constexpr float kFaint = 1.0f / 1024;
    if (lit(0) <= kFaint) return 0;
    float lo = 0, hi = 7 * R;
    for (int i = 0; i < 16; i++) {
        const float m = 0.5f * (lo + hi);
        (lit(m) > kFaint ? lo : hi) = m;
    }
    return hi;
}

// a blast wave's reach at age t (Wave's): its front and the lens and dust band round it; 0 once it is gone
float WaveReach(float R, float rmax, float rate, float dur, float t) {
    if (t >= dur * 1.4f) return 0;
    const float rs = R * 0.3f + (rmax - R * 0.3f) * (1 - std::exp(-t * rate));
    const float wl = 0.05f * R + 0.06f * rs, wd = 0.025f * R + 0.01f * rs;
    return rs + std::max(3 * wl, 3.2f * wd);
}

// how far round its middle (view space) a blast's passes change anything at its age, each part to where it fades
// past seeing (the effect's terms past three of their widths, its lights past LitReach), its parts' heights over its
// middle added in; whole when it covers the view (the stun's pop)
float ReachOf(int kind, float R, float t, float shock, float ex, float ez, bool& whole) {
    switch (kind) {
    case kFire: {
        const float rb = R * (0.4f + 0.6f * (1 - std::exp(-t * 7.0f))) + R * 0.12f * t;
        const float rise = R * 0.5f * t * t / (0.7f + t);
        // the volume (1.7 of its ball), the haze (1.4 round a point 0.6 up) and the glare (past 1.74 of its 1.9)
        float r = rise + 3.4f * rb;
        if (shock > 0) r = std::max(r, WaveReach(R, shock, 3.5f, 1.0f, t));
        else if (t < 0.7f) r = std::max(r, R * (0.4f + t * 10.0f) + 1.35f * R);  // the ring's lens
        return std::max(r, LitReach(R, 3.0f * std::exp(-t * 3.0f)));
    }
    case kSonic: {
        if (t < 0.7f && std::exp(-t * 9.0f) > 0.002f) whole = true;  // the pop: its streak, its rays, the veil
        const float unit = R * (0.3f + 0.45f * (1 - std::exp(-t * 2.5f)));
        float r = std::max(1.1f * R, unit * 2.1f);  // the glare, the haze
        r = std::max(r, WaveReach(R, R * 2.4f, 2.6f, 1.2f, t));
        for (int s = 0; s < 3; s++) {
            const float ts = t - 0.11f * float(s);
            if (ts <= 0 || std::exp(-ts * 2.0f) * (1 - 0.25f * float(s)) < 0.01f) continue;
            const float rs = R * 2.4f * (1 - std::exp(-ts * 2.6f));
            r = std::max(r, rs + 3 * (0.12f * R + 0.1f * rs));
        }
        return std::max(r, LitReach(R, 4.0f * std::exp(-t * 7.0f)));
    }
    case kEmp: return std::max(R * (1 - std::exp(-t * 5.0f)) + 0.45f * R, LitReach(R, 1.0f));
    case kGas:
    case kSmoke: {
        // the volume's ball (its jet within) over its middle, the canister, the outline on the floor
        const float unit = R * (0.1f + 0.9f * (1 - std::exp(-t * (kind == kSmoke ? 0.8f : 0.65f))));
        return std::max(unit * 1.8f, 110.0f) + unit * 0.45f + 30.0f;
    }
    case kNapalm: {
        const float rp = ex > 0 ? std::max(ex, ez) : R * (0.5f + 0.5f * (1 - std::exp(-t * 4.0f)));
        const float unit = 90.0f * (0.6f + 0.4f * (1 - std::exp(-t * 3.0f)));
        float r = std::sqrt(rp * rp + unit * unit * 3.2f) * 1.05f + 1.4f * unit;  // the flames and their smoke
        r = std::max(r, 120.0f + 1.3f * rp);                                     // the heat shimmer
        return std::max(r, 60.0f + LitReach(std::max(rp, R) * 0.8f, 0.8f));      // its flicker's light
    }
    }
    whole = true;
    return 0;
}

// how far round where it burns a smoke flare's passes reach: its cloud's ball over it, its glow's light
float FlareReach(float R) { return R * 2.0f + R * kFlareRise + 60.0f; }
// its colour for the pass, a byte a channel in one float (exact below 2^24)
float FlareColour(const float col[3]) {
    uint32_t u = 0;
    for (int k = 0; k < 3; k++) u = u << 8 | uint32_t(std::lround(std::clamp(col[k], 0.0f, 1.0f) * 255.0f));
    return float(u);
}

uint32_t Fill(float* p, const float (*cam)[4], const float* view, float rect[4]) {
    if (g_blasts.empty()) return 0;
    const float now = gpu::ShadingClock();
    struct Seen {
        float v[3], radius, age, seed, dist, life;
        int kind;
        float axis[2], ex, ez, shock;
    };
    std::vector<Seen> seen;
    for (const Blast& b : g_blasts) {
        Seen s{};
        for (int r = 0; r < 3; r++) s.v[r] = cam[r][0] * b.c[0] + cam[r][1] * b.c[1] + cam[r][2] * b.c[2] + cam[r][3];
        s.radius = b.radius;
        s.age = std::max(now - b.start, 0.0f);
        s.seed = b.seed;
        s.dist = std::sqrt(s.v[0] * s.v[0] + s.v[1] * s.v[1] + s.v[2] * s.v[2]);
        s.kind = b.kind;
        s.life = b.life;
        s.axis[0] = b.axis[0], s.axis[1] = b.axis[1], s.ex = b.ex, s.ez = b.ez, s.shock = b.shock;
        if (b.kind == kFlare) {
            static constexpr float kSmoke[3] = {0.16f, 0.15f, 0.14f};  // a fire's: dark grey (FlareCloudAt's dark)
            s.ez = FlareColour(b.fire ? kSmoke : b.col);
        }
        if (s.age < b.life) seen.push_back(s);
    }
    if (seen.empty()) return 0;
    std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return a.dist < b.dist; });
    p[0] = float(seen.size());
    for (size_t i = 0; i < seen.size(); i++) {
        float* q = p + 4 + i * 12;
        q[0] = seen[i].v[0], q[1] = seen[i].v[1], q[2] = seen[i].v[2], q[3] = seen[i].radius;
        q[4] = seen[i].age, q[5] = seen[i].seed, q[6] = float(seen[i].kind), q[7] = seen[i].life;
        q[8] = seen[i].axis[0], q[9] = seen[i].axis[1], q[10] = seen[i].ex, q[11] = seen[i].ez;
        if (seen[i].kind == kFire) q[8] = seen[i].shock / seen[i].radius, q[9] = 0;
    }
    Streaks st(p + kStreakAt, cam, view);
    for (const Seen& b : seen) {
        if (b.kind == kFire) AddSparks(st, b.v, b.radius, b.age, b.seed);
        if (b.kind == kNapalm) AddEmbers(st, b.v, b.radius, b.age, b.seed, b.life, b.axis, b.ex, b.ez);
        if (b.kind == kEmp) AddArcs(st, b.v, b.radius, b.age, b.seed, b.life);
        if (b.kind == kSonic) AddGlitter(st, b.v, b.radius, b.age, b.seed);
    }
    p[1] = float(st.n);

    // the box the passes change: each blast's reach round its middle on screen (its bounding cube's corners), the
    // streaks' boxes; the whole picture for a blast whose reach comes within a unit of the eye's plane
    float box[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    const auto grow = [&](const float* b) {
        box[0] = std::min(box[0], b[0]), box[1] = std::min(box[1], b[1]);
        box[2] = std::max(box[2], b[2]), box[3] = std::max(box[3], b[3]);
    };
    bool whole = false;
    for (const Seen& b : seen) {
        const float r = b.kind == kFlare ? FlareReach(b.radius) : ReachOf(b.kind, b.radius, b.age, b.shock, b.ex, b.ez, whole);
        if (whole) break;
        if (r <= 0) continue;
        if (-b.v[2] - r < 1) {
            whole = true;
            break;
        }
        for (int k = 0; k < 8; k++) {
            const float v[3] = {b.v[0] + (k & 1 ? r : -r), b.v[1] + (k & 2 ? r : -r), b.v[2] + (k & 4 ? r : -r)};
            float sx, sy;
            st.Screen(v, sx, sy);
            const float pt[4] = {sx, sy, sx, sy};
            grow(pt);
        }
    }
    for (int i = 0; i < st.n; i++) grow(st.box[i]);
    if (!whole) {
        rect[0] = std::max(rect[0], box[0]), rect[1] = std::max(rect[1], box[1]);
        rect[2] = std::min(rect[2], box[2]), rect[3] = std::min(rect[3], box[3]);
    }
    if (!st.n) return kStreakAt;

    // the streaks into the tiles of a grid over theirs
    float sb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    for (int i = 0; i < st.n; i++) {
        sb[0] = std::min(sb[0], st.box[i][0]), sb[1] = std::min(sb[1], st.box[i][1]);
        sb[2] = std::max(sb[2], st.box[i][2]), sb[3] = std::max(sb[3], st.box[i][3]);
    }
    const float tw = std::max((sb[2] - sb[0]) / kTilesX, 1.0f), th = std::max((sb[3] - sb[1]) / kTilesY, 1.0f);
    float* g = p + kGridAt;
    g[0] = sb[0], g[1] = sb[1], g[2] = 1 / tw, g[3] = 1 / th;
    uint32_t* masks = reinterpret_cast<uint32_t*>(p + kMasksAt);
    std::fill(masks, masks + kTilesX * kTilesY * kMaskWords, 0u);
    for (int i = 0; i < st.n; i++) {
        const float* b = st.box[i];
        const int tx0 = std::clamp(int(std::floor((b[0] - sb[0]) / tw)), 0, kTilesX - 1);
        const int ty0 = std::clamp(int(std::floor((b[1] - sb[1]) / th)), 0, kTilesY - 1);
        const int tx1 = std::clamp(int(std::floor((b[2] - sb[0]) / tw)), 0, kTilesX - 1);
        const int ty1 = std::clamp(int(std::floor((b[3] - sb[1]) / th)), 0, kTilesY - 1);
        for (int ty = ty0; ty <= ty1; ty++)
            for (int tx = tx0; tx <= tx1; tx++)
                masks[(ty * kTilesX + tx) * kMaskWords + uint32_t(i) / 32] |= 1u << (i % 32);
    }
    return kFloats;
}

constexpr const char* kPass = R"(#version 450
layout(CBUF(1)) uniform B {
    vec4 px; vec4 frame; vec4 vp; vec4 pr; vec4 pr2;
    vec4 cam[3];
    vec4 clk;
    vec4 head;
    vec4 bl[36];
    vec4 sp[192];
    vec4 grid;      // the streaks' tiles: the grid's corner (pixels), its tiles' sizes' inverses
    uvec4 tm[72];     // each tile's streaks, TILES_X by TILES_Y tiles of three words
};
#define TILES_X 12
#define TILES_Y 8
layout(TEXB(0)) uniform texture2D a;
layout(TEXB(1)) uniform texture2D b;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
struct O { vec4 p; vec2 uv; };
#define NOISE_CELLS 16.0
const float BAYER[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0, 3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
#define STEPS 34
#define CLOUD_STEPS 16
#define FLAME_STEPS 20  // the napalm's, through the slab its fire and smoke lie in
#define FLARE_RISE 1.38  // a smoke flare's cloud's middle over it, in its radii (kFlareRise)
// its cloud's upright squash: under 1 stands it taller than wide (its foot kept just over the flare by FLARE_RISE)
#define FLARE_SQUASH 0.9
#define PLUME_STEPS 14  // a gas or smoke canister's jet, over the part of the ray near it
#define MAGMA_STEPS 6  // the molten pool's march through its slab, on its coarse surface (then four halvings)
// value noise, one lattice cell a unit: read from the tiling noise volume (kNoiseCells cells across it)
layout(TEXB(3)) uniform texture3D nz;
layout(SMPB(3)) uniform sampler ws;
float vnoise(vec3 p) { return textureLod(sampler3D(nz, ws), p * (1.0 / NOISE_CELLS), 0.0).r; }
float fbm(vec3 p, int oct) {
    float s = 0, w = 0.5, n = 0;
    for (int k = 0; k < oct; k++) {
        s += w * vnoise(p);
        n += w;
        p = p * 2.03 + vec3(13.1, 7.7, 3.3);
        w *= 0.5;
    }
    return s / n;
}
// heat 0..1 to light: a dull red, orange, yellow, white
vec3 glow(float t) {
    vec3 c = vec3(smoothstep(0.0, 0.3, t), smoothstep(0.15, 0.6, t), smoothstep(0.5, 0.95, t));
    return c * vec3(1.0, 0.8, 0.6) * (t * 3.2);
}
vec3 ToLevel(vec3 v) { return (mat3(cam[0].xyz, cam[1].xyz, cam[2].xyz) * v) / dot(cam[0].xyz, cam[0].xyz); }
vec3 ToView(vec3 l) { return (l * mat3(cam[0].xyz, cam[1].xyz, cam[2].xyz)) / length(cam[0].xyz); }
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
vec2 ScreenOf(vec3 v) {
    float w = -v.z;
    vec2 clip = vec2(pr.x * v.x + pr.y * v.z + pr.z, pr2.x * v.y + pr2.y * v.z + pr2.z);
    return (clip / w * vp.xy + vp.zw) / frame.xy;
}

// a blast's density at a point, in units of its ball's radius, in the level's frame; heat its temperature
struct Shape { float rb, rise, heat, fade; };
Shape ShapeOf(float R, float t, float life) {
    Shape s;
    float grow = 1 - exp(-t * 7.0);
    s.rb = R * (0.4 + 0.6 * grow) + R * 0.12 * t;
    s.rise = R * 0.5 * t * t / (0.7 + t);
    s.heat = 1.1 * exp(-t * 1.25);
    s.fade = (1 - smoothstep(life - 1.5, life, t)) * smoothstep(0.0, 0.02, t);
    return s;
}
float Density(vec3 q, float t, float seed, out float n) {
    vec3 roll = vec3(0, -t * 0.45, 0) + seed;
    vec3 w = vec3(fbm(q * 1.3 + roll + 1.7, 2), fbm(q * 1.3 + roll + 9.2, 2), fbm(q * 1.3 + roll + 4.4, 2)) - 0.5;
    vec3 q2 = q + w * 0.7;
    n = fbm(q2 * 2.4 + roll * 1.5, 4);
    float d = length(q2 * vec3(1, 0.9, 1));
    return saturate((1 - d + (n - 0.5) * 1.1) * 5);
}

// the pixel's ray (P(w) = o + dir * w at view distance w, dir unnormalized) and its surface's distance along it
void RayOf(vec2 uv, out vec3 o, out vec3 dir, out float tmax, out vec3 scene, out bool far) {
    float depth = textureLod(sampler2D(b, ps), uv, 0.0).r;
    far = depth >= 0.9999999;
    vec2 s = (uv * frame.xy - vp.zw) / vp.xy;
    o = vec3(-pr.z / pr.x, -pr2.z / pr2.x, 0);
    dir = vec3((s.x + pr.y) / pr.x, (s.y + pr2.y) / pr2.x, -1);
    scene = vec3(0.0);
    tmax = 1e9;
    if (!far) {
        scene = o + dir * ViewW(depth);
        tmax = length(scene - o);
    }
}

// a point of a volume: its extinction (per unit), the light it gives out (per unit) and the colour it scatters
struct Med { float sigma; vec3 emit; vec3 scatter; };

// the fire blast's, q in its ball's radii from its middle
Med FireAt(vec3 q, Shape sh, float t, float seed, float ext, vec3 ql) {
    Med m = Med(0.0, vec3(0.0), vec3(0.0));
    if (dot(q, q) > 2.9) return m;  // past where any billow reaches
    float nz;
    float dens = Density(q, t, seed, nz) * sh.fade;
    if (dens < 0.002) return m;
    float r = length(q);
    float temp = sh.heat * saturate(1.3 - r * 1.05 + (nz - 0.5) * 1.4);
    // the volume's own shadow toward the sun, by two taps of its outline
    float s1 = saturate((1 - length(q + ql * 0.3) + (nz - 0.5) * 0.6) * 3.5);
    float s2 = saturate((1 - length(q + ql * 0.75) + (nz - 0.5) * 0.6) * 3.5);
    float shadow = exp(-(s1 * 0.35 + s2 * 0.5) * 12.0 * sh.fade);
    vec3 soot = vec3(0.42, 0.39, 0.36);
    m.sigma = dens * ext;
    m.scatter = (soot * (vec3(0.12, 0.13, 0.16) + vec3(1.1, 1.0, 0.88) * shadow)
                 + glow(sh.heat * 0.8) * 0.45 * saturate(1.1 - r)) * (1 - saturate(temp * 1.5));
    m.emit = glow(temp) * m.sigma * 1.1;
    return m;
}

// a gas or smoke cloud's, q in its radii from its middle (squashed upright, the gas lying low): slow billows that
// churn and drift, lit by the sun through their own shadow and the sky; the gas a sickly yellow green, faintly aglow;
// the stun's haze (haze) thin and lavender, lit violet from within as its flash dies
Med CloudAt(vec3 q, float t, float seed, bool smoke, bool haze, float fade, float ext, vec3 ql) {
    Med m = Med(0.0, vec3(0.0), vec3(0.0));
    if (dot(q, q) > 3.2) return m;
    vec3 roll = vec3(t * 0.06, -t * 0.1, t * 0.04) + seed;
    vec3 w = vec3(vnoise(q * 1.1 + roll + 1.7), vnoise(q * 1.1 + roll + 9.2), vnoise(q * 1.1 + roll + 4.4)) - 0.5;
    vec3 q2 = q + w * 0.9;
    float n = fbm(q2 * 2.0 + roll * 1.3, 3);
    float dens = saturate((1 - length(q2) + (n - 0.5) * 1.2) * 2.5) * fade;
    if (dens < 0.002) return m;
    float s1 = saturate((1 - length(q + ql * 0.35) + (n - 0.5) * 0.6) * 2.5);
    float s2 = saturate((1 - length(q + ql * 0.8) + (n - 0.5) * 0.6) * 2.5);
    float shadow = exp(-(s1 * 0.35 + s2 * 0.5) * (smoke ? 6.0 : haze ? 2.0 : 3.0) * fade);
    vec3 albedo = haze ? vec3(0.78, 0.74, 0.88) : smoke ? vec3(0.62, 0.62, 0.64) : vec3(0.5, 0.62, 0.16);
    m.sigma = dens * ext;
    m.scatter = albedo * (vec3(0.32, 0.34, 0.38) + vec3(1.0, 0.96, 0.88) * shadow * 0.85);
    m.emit = haze ? vec3(0.6, 0.45, 1.0) * (exp(-t * 3.0) * 0.7 + 0.03) * m.sigma
           : smoke ? vec3(0.0) : vec3(0.05, 0.09, 0.0) * m.sigma;
    return m;
}

// a gas or smoke grenade's canister, lying on its side on the floor where it went off (c, view space), spun round
// its middle by the jet hissing out of its nozzle (a hole in its side near one end, NozzleOf) backward against its
// turn: its axis's ends in view space at age t, its axis's way in the level (axl), the way its nozzle faces (jl), and
// how fast it turns then (spin, radians a second, signed by its way); its size in level units
#define CAN_R 7.0
#define CAN_H 15.0
#define CAN_SPIN 9.0  // radians a second, at full pour
// how far it has turned by age t, of a cloud lasting life (and how fast): spinning up fast, held while it pours, then
// running down
float SpinOf(float t, float life, out float rate) {
    float te = max(life - 2.75, 0.5);
    float tt = min(t, te);
    float s = tt - (1 - exp(-tt * 4.0)) / 4.0;
    rate = 1 - exp(-tt * 4.0);
    if (t > te) {
        s += (1 - exp(-(t - te) * 1.5)) / 1.5;
        rate = exp(-(t - te) * 1.5);
    }
    rate *= CAN_SPIN;
    return s * CAN_SPIN;
}
void CanisterOf(vec3 c, float seed, float t, float life, vec3 up, out vec3 pa, out vec3 pb, out vec3 axl,
                out vec3 jl, out float spin) {
    float turn = fract(seed * 3.71) < 0.5 ? 1 : -1, rate;
    float a = fract(seed * 7.13) * 6.2832 + turn * SpinOf(t, life, rate);
    spin = turn * rate;
    axl = vec3(cos(a), 0, sin(a));
    jl = -turn * vec3(-axl.z, 0, axl.x);
    vec3 ax = ToView(axl);
    vec3 m = c + up * CAN_R;
    pa = m - ax * CAN_H;
    pb = m + ax * CAN_H;
}
// the nozzle's middle, in level units from the can's middle
vec3 NozzleOf(vec3 axl, vec3 jl) { return axl * CAN_H * 0.72 + jl * CAN_R; }
// the ray's (o + rd w, rd normalized) nearest hit of a capped cylinder from pa to pb, -1 for none: its normal and its
// place along the axis, 0 at pa, 1 at pb
float CylHit(vec3 ro, vec3 rd, vec3 pa, vec3 pb, float ra, out vec3 nrm, out float along) {
    nrm = vec3(0.0);
    along = 0;
    vec3 ba = pb - pa, oc = ro - pa;
    float baba = dot(ba, ba), bard = dot(ba, rd), baoc = dot(ba, oc);
    float k2 = baba - bard * bard;
    float k1 = baba * dot(oc, rd) - baoc * bard;
    float k0 = baba * dot(oc, oc) - baoc * baoc - ra * ra * baba;
    float h = k1 * k1 - k2 * k0;
    if (h < 0) return -1;
    h = sqrt(h);
    float w = (-k1 - h) / k2;
    float y = baoc + w * bard;
    if (y > 0 && y < baba) {
        nrm = (oc + w * rd - ba * y / baba) / ra;
        along = y / baba;
        return w;
    }
    w = ((y < 0 ? 0 : baba) - baoc) / bard;
    if (abs(k1 + k2 * w) < h) {
        nrm = ba * sign(y) / sqrt(baba);
        along = y < 0 ? 0 : 1;
        return w;
    }
    return -1;
}
// a gas or smoke cloud's radius at age t (level units): swelling from its middle over a few seconds
float CloudUnit(float R, float t, bool smoke) { return R * (0.1 + 0.9 * (1 - exp(-t * (smoke ? 0.8 : 0.65)))); }
// an area's outline on the floor round it (for the gas, the smoke and the napalm): sl the surface's point in the
// level, cxz the area's middle, fy its floor's height, an ellipse of half lengths en along u and across (a circle:
// both its radius), pxs a pixel's size there; a crisp line, a soft band of tint just inside it, on the surfaces
// within some height of the floor
vec3 AoeRing(vec3 sl, vec2 cxz, float fy, vec2 u, vec2 en, float pxs, vec3 col, float fade) {
    float hy = abs(sl.y - fy);
    if (hy > 70.0 || fade <= 0.001) return vec3(0.0);
    vec2 dxz = sl.xz - cxz;
    vec2 e = vec2(dot(dxz, u), dot(dxz, vec2(-u.y, u.x))) / max(en, 1);
    float le = length(e);
    vec2 g = vec2(e.x / en.x, e.y / en.y) / max(le, 1e-4);  // the slope of le over the floor
    float d = (le - 1) / max(length(g), 1e-6);  // level units out from the outline
    float lw = 2.5 + pxs * 0.75;
    float edge = saturate(1 - abs(d) / lw) * 0.9;
    float band = d < 0 ? exp(d / 22.0) * 0.18 : 0;
    float pulse = 0.85 + 0.15 * sin(clk.x * 3.0);
    return col * (edge + band) * pulse * fade * (1 - smoothstep(40.0, 70.0, hy));
}
// how long a canister keeps pouring out its gas or smoke, of a cloud lasting life: from its start until the cloud
// starts to thin, 2.5 s before it is gone
float PourOf(float t, float life) { return smoothstep(0.0, 0.1, t) * (1 - smoothstep(life - 3.0, life - 2.5, t)); }
// a canister's jet, for show (the cloud swells by itself): lw the point in level units from its nozzle, jl the way
// the nozzle faces, spin how fast the can turns (its higher part trails behind the turn): a short hissing jet shot out sideways along the floor, bending up as it slows and widening, torn
// by turbulence racing along it, gone into the air a few tens of units up; densest at the nozzle, a faint burning
// glow in the smoke's
#define JET_J 38.0  // how far it throws sideways
#define JET_H 70.0  // how high it lasts
Med JetAt(vec3 lw, vec3 jl, float spin, float t, float seed, float pour, bool smoke, vec3 ql) {
    Med m = Med(0.0, vec3(0.0), vec3(0.0));
    if (pour <= 0.001 || lw.y > JET_H || lw.y < -CAN_R * 1.3) return m;
    float y = max(lw.y, 0);
    float d = JET_J * (1 - exp(-y / 12.0));
    // as the can turns, what left it earlier (higher up) left facing where the nozzle faced then: it trails behind
    float lag = -spin * y / 120.0, cl = cos(lag), sl = sin(lag);
    vec2 jw = vec2(jl.x * cl - jl.z * sl, jl.x * sl + jl.z * cl);
    vec2 hd = lw.xz - jw * d;
    float r = 2.5 + y * 0.35;
    float dr = length(hd) / r;
    if (dr > 1.7) return m;
    float n = fbm(vec3(hd.x * 0.07, y * 0.05 - t * 5.0, hd.y * 0.07) + seed * 1.7, 3);
    float dens = saturate((1 - dr + (n - 0.5) * 1.2) * 2.2) * (1 - smoothstep(JET_H * 0.35, JET_H, y))
                 * saturate(1 + lw.y / (CAN_R * 1.2)) * pour;
    if (dens < 0.002) return m;
    float fresh = exp(-y / 20.0);
    m.sigma = dens * (smoke ? 2.0 : 1.3) / r;
    float side = length(hd) > 1e-3 ? dot(hd / length(hd), normalize(ql.xz + 1e-4)) * 0.5 + 0.5 : 0.5;
    float lit = 0.55 + 0.45 * side * saturate(1.2 - dr);
    vec3 albedo = smoke ? vec3(0.66, 0.66, 0.68) : mix(vec3(0.5, 0.62, 0.16), vec3(0.75, 0.8, 0.2), fresh);
    m.scatter = albedo * (vec3(0.32, 0.34, 0.38) + vec3(1.0, 0.96, 0.88) * lit * 0.8);
    m.emit = (smoke ? vec3(1.0, 0.45, 0.12) * 0.03 : vec3(0.12, 0.2, 0.0) * 0.04) * exp(-y / 4.0) * m.sigma;
    return m;
}

// a napalm fire's, q in units of its flames' height (unit level units) from where it burns, lw the point in the level:
// a low sheet of flame over the ellipse its flames cover (u its first axis in the level's x, z, en its half lengths in
// the same units), its height wandering slowly over the ground, broken by noise stretched upright so it rises in
// streaks and licks rather than lumps, hottest low in its body; and the dark smoke it gives off above
Med NapalmAt(vec3 q, vec3 lw, float t, float seed, float fade, float unit, vec2 u, vec2 en) {
    Med m = Med(0.0, vec3(0.0), vec3(0.0));
    float h = q.y + 0.15;  // above the ground, the middle measured a little above it
    vec2 e = vec2(dot(q.xz, u), dot(q.xz, vec2(-u.y, u.x))) / en;
    float rim = 1 - length(e);  // 0 on the ellipse, 1 in its middle
    if (h < -0.05 || h > 3.2 || rim < -0.3) return m;
    float y = h * unit;  // level units above the ground
    float flame = 0, temp = 0;
    float hf = unit * (0.25 + 0.75 * vnoise(vec3(lw.xz * 0.008, t * 0.6) + seed)) * saturate(rim * 3 + 0.15);
    if (y < hf * 1.3) {
        float n = fbm(vec3(lw.x * 0.022, y * 0.008 - t * 1.8, lw.z * 0.022) + seed, 3);
        float body = saturate(1 - y / max(hf, 1));
        flame = saturate((n - 0.58 + body * 0.55) * 3) * sqrt(body) * fade;
        temp = saturate(body * 0.85 + (n - 0.5) * 0.4);
    }
    float soot = 0;
    if (h > 0.7) {  // the smoke's noise only where there can be smoke
        vec3 fp = vec3(q.x * 1.7, h * 1.3 - t * 2.6, q.z * 1.7) + seed;
        float sn = fbm(fp * 0.5 + vec3(3.1, 1.2, 1.7), 3);
        soot = saturate((h - 0.7) * 1.5) * saturate(3.0 - h) * saturate(rim * 2 + 0.5) * saturate(sn * 1.8 - 0.7)
               * fade * 0.5;
    }
    m.sigma = flame * 0.003 + soot * 4.0 / unit;
    m.emit = glow(0.25 + 0.6 * temp) * flame * 0.016;
    m.scatter = vec3(0.13, 0.12, 0.11) * (vec3(0.5, 0.5, 0.55) + glow(0.6) * 0.3);
    return m;
}

// a smoke flare's colour, packed a byte a channel (Fill's FlareColour)
vec3 FlareColor(float p) {
    uint u = uint(p);
    return vec3(float((u >> 16) & 255u), float((u >> 8) & 255u), float(u & 255u)) / 255.0;
}
// a smoke flare's cloud, q in its radii from its middle: the smoke grenade's (CloudAt) in the flare's colour, its
// billows churning and rising four times as fast (fed all the while), lit from below by the flare (fl, in its radii
// from the middle), a glow of its colour round it. A flare's (not a fire's) smoke is thickest where it pours out: a
// squat knot of dense smoke just over the flare, churning fast, its top billowing up into the cloud
Med FlareCloudAt(vec3 q, vec3 fl, float t, float seed, vec3 col, float fade, float ext, vec3 ql) {
    Med m = CloudAt(q, t * 4.0, seed, true, false, fade, ext, ql);
    bool dark = max(col.r, max(col.g, col.b)) < 0.5;  // a fire's smoke: grey and black, a faint warm glow under it
    if (!dark) {
        vec3 qb = q - fl - vec3(0, 0.38, 0);
        qb.y /= FLARE_SQUASH;  // q comes squashed upright; the knot's own shape is in radii
        float rise = saturate(qb.y / 0.45 + 0.5);  // 0 at its foot, 1 at its top
        vec3 roll = vec3(t * 0.3, -t * 0.9, t * 0.2) + seed * 1.7;
        vec3 qw = qb + (vec3(vnoise(qb * 3.0 + roll), vnoise(qb * 3.0 + roll + 5.3), vnoise(qb * 3.0 + roll + 2.1)) - 0.5) * 0.3;
        float n = fbm(qw * 5.0 + roll * 2.0, 3);
        // narrow at the foot, swelling as it rises
        float d = length(qw * vec3(1, 0.8, 1) / mix(0.7, 1.15, rise)) / 0.42;
        float dens = saturate((1 - d + (n - 0.5) * 0.9) * 2.0) * fade * 2.2;
        if (dens > 0.002) {
            float sh = saturate(1 - length(qb + ql * 0.25) / 0.42);
            vec3 sc = vec3(0.62, 0.62, 0.64) * (vec3(0.32, 0.34, 0.38) + vec3(1.0, 0.96, 0.88) * exp(-sh * 3.0) * 0.85);
            float sk = dens * ext;
            m.scatter = (m.scatter * m.sigma + sc * sk) / max(m.sigma + sk, 1e-6);
            m.sigma += sk;
        }
    }
    if (m.sigma <= 0) return m;
    vec3 albedo = dark ? col : col * 0.8 + 0.06;
    m.scatter *= albedo / vec3(0.62, 0.62, 0.64);
    float fd = length(q - fl) / 0.3;
    float flick = 0.8 + 0.2 * vnoise(vec3(t * 15.0, seed, 2.0));
    vec3 inner = dark ? vec3(1.0, 0.45, 0.15) * 0.12 : albedo * mix(col, vec3(1.0), 0.25);
    m.emit = inner * (1.6 / (1 + fd * fd)) * flick * m.sigma;
    return m;
}

// the volumes along the pixel's ray, nearest blast first, front to back: (light, what shows through)
vec4 volume(O i) {
    vec3 o, dir, scene;
    float tmax;
    bool far;
    RayOf(i.uv, o, dir, tmax, scene, far);
    dir = normalize(dir);
    vec3 up = normalize(vec3(cam[0].y, cam[1].y, cam[2].y));
    vec3 sun = normalize(ToView(vec3(0.35, 1.0, 0.25)));
    vec3 ql = ToLevel(sun);
    // where along its first step each ray starts: a 4x4 ordered pattern, which the upsample's four texel box averages out
    // (the interleaved gradient noise before it showed as diagonal stripes, nothing over the frames evening it out)
    uvec2 bp = uvec2(i.p.xy) & 3;
    float dither = (BAYER[bp.y * 4 + bp.x] + 0.5) / 16.0;
    int n = int(head.x);
    float trans = 1;
    vec3 light = vec3(0.0);
    // what the camera follows lies at the middle of the picture: a volume nearer the eye than that stands between
    // them, and fades (the smoke grenade's alone keeps blocking)
    float dmid = textureLod(sampler2D(b, ps), vec2(0.5, 0.5), 0.0).r;
    float fade_mid = clamp(dmid >= 0.9999999 ? 250.0 : ViewW(dmid), 80.0, 250.0);
    for (int k = 0; k < n; k++) {
        vec3 c = bl[k * 3].xyz;
        float R = bl[k * 3].w, t = bl[k * 3 + 1].x, seed = bl[k * 3 + 1].y;
        int kind = int(bl[k * 3 + 1].z);
        float life = bl[k * 3 + 1].w;
        if (kind == 2) continue;  // the EMP's is drawn over the picture alone
        Shape sh = ShapeOf(R, t, life);
        // the volume's bounding ball, the point q is measured from, its unit, its extinction
        vec3 cb, qc;
        float rbound, unit, ext, fade = 1;
        vec3 squash = vec3(1.0);
        if (kind == 6) {
            // a smoke flare's: the smoke grenade's full cloud, smaller, hanging over the flare, there for as long as
            // it burns
            unit = R;
            cb = qc = c + up * unit * FLARE_RISE;
            rbound = unit * 2.0;
            ext = 6.5 / unit;
            fade = smoothstep(0.0, 0.6, t) * (1 - smoothstep(life - 1.5, life, t));
            squash = vec3(1, FLARE_SQUASH, 1);
        } else if (kind == 0) {
            cb = qc = c + up * sh.rise;
            unit = sh.rb;
            rbound = unit * 1.7;
            ext = 9.0 / unit * mix(0.8, 1.3, saturate(t * 0.8));
        } else if (kind == 4) {
            vec4 ax = bl[k * 3 + 2];
            float er = ax.z > 0 ? max(ax.z, ax.w) : R * (0.5 + 0.5 * (1 - exp(-t * 4.0)));
            unit = 90.0 * (0.6 + 0.4 * (1 - exp(-t * 3.0)));  // the flames' height
            qc = c;
            cb = c + up * unit * 1.4;
            rbound = sqrt(er * er + unit * unit * 3.2) * 1.05;
            ext = 4.0 / unit;
            fade = smoothstep(0.0, 0.15, t) * (1 - smoothstep(life - 1.5, life, t));
        } else if (kind == 1) {
            // the stun's haze: a thin puff swelling fast from the flash, drifting apart over the next seconds
            unit = R * (0.3 + 0.45 * (1 - exp(-t * 2.5)));
            cb = qc = c + up * unit * 0.3;
            rbound = unit * 1.8;
            ext = 1.6 / unit;
            fade = smoothstep(0.0, 0.08, t) * (1 - smoothstep(life - 2.4, life, t));
            squash = vec3(1, 1.3, 1);
        } else {
            // swelling from its middle
            bool smoke = kind == 5;
            unit = CloudUnit(R, t, smoke);
            cb = qc = c + up * unit * (smoke ? 0.45 : 0.15);
            rbound = max(unit * 1.8, 110.0);  // its canister's jet within
            ext = (smoke ? 6.5 : 2.4) / unit;
            fade = smoothstep(0.0, 0.3, t) * (1 - smoothstep(life - 2.5, life, t));
            squash = vec3(1, smoke ? 1.2 : 2.2, 1);
        }
        vec3 oc = o - cb;
        float bq = dot(oc, dir), cq = dot(oc, oc) - rbound * rbound, disc = bq * bq - cq;
        if (disc <= 0) continue;
        float sq = sqrt(disc);
        float t0 = max(-bq - sq, 0), t1 = min(-bq + sq, tmax);
        if (kind == 4) {
            // the napalm's fire and smoke lie in a slab over the floor: the ray's part within it
            float y0 = dot(o - c, up), dy = dot(dir, up);
            float lo = -0.15 * unit, hi = 3.2 * unit;
            if (abs(dy) < 1e-5) {
                if (y0 < lo || y0 > hi) continue;
            } else {
                float ta = (lo - y0) / dy, tb = (hi - y0) / dy;
                t0 = max(t0, min(ta, tb));
                t1 = min(t1, max(ta, tb));
            }
        }
        // a gas or smoke grenade's canister: hides what lies behind it, its jet (thin beside its cloud) marched on
        // steps of its own over the part of the ray near it
        bool can = kind == 3 || kind == 5;
        vec3 pa, pb, axl, jl, nozzle = vec3(0.0);
        float pour = 0, spin = 0;
        float sa[3] = {t0, 0, 0}, sb[3] = {t1, 0, 0};
        int sn[3] = {0, 0, 0}, segs = 1;
        if (can) {
            CanisterOf(c, seed, t, life, up, pa, pb, axl, jl, spin);
            vec3 cn;
            float ca;
            float th = CylHit(o, dir, pa, pb, CAN_R, cn, ca);
            if (th > 0) t1 = min(t1, th);
            nozzle = c + up * CAN_R + ToView(NozzleOf(axl, jl));
            pour = PourOf(t, life);
            vec3 pcen = nozzle + ToView(jl) * JET_J * 0.6 + up * JET_H * 0.45;
            float prad = sqrt(JET_J * JET_J + JET_H * JET_H) * 0.75 + 2.5 + JET_H * 0.37;  // its curl too
            vec3 po = o - pcen;
            float pbq = dot(po, dir), pdisc = pbq * pbq - (dot(po, po) - prad * prad);
            if (pour > 0.001 && pdisc > 0) {
                float pq = sqrt(pdisc);
                float p0 = clamp(-pbq - pq, t0, t1), p1 = clamp(-pbq + pq, t0, t1);
                if (p1 > p0) {
                    sa[0] = t0, sb[0] = p0, sa[1] = p0, sb[1] = p1, sa[2] = p1, sb[2] = t1;
                    sn[1] = PLUME_STEPS;
                    segs = 3;
                }
            }
            sb[segs == 3 ? 2 : 0] = t1;
        }
        if (t1 <= t0) continue;
        // a cloud's steps fewer, as it fills the view from inside (the dither hides the coarser steps)
        int steps = kind == 1 || can ? CLOUD_STEPS : kind == 4 ? FLAME_STEPS : kind == 6 ? CLOUD_STEPS + 8 : STEPS;
        if (segs == 1) sn[0] = steps;
        else sn[0] = sn[2] = steps / 2;
        for (int sg = 0; sg < segs; sg++) {
        if (sb[sg] <= sa[sg]) continue;
        float dz = (sb[sg] - sa[sg]) / sn[sg];
        for (int st = 0; st < sn[sg]; st++) {
            vec3 x = o + dir * (sa[sg] + (st + dither) * dz);
            vec3 q = ToLevel(x - qc) / unit;
            Med m;
            if (kind == 0) m = FireAt(q, sh, t, seed, ext, ql);
            else if (kind == 4) {
                vec4 ax = bl[k * 3 + 2];
                vec2 u = ax.z > 0 ? ax.xy : vec2(1, 0);
                vec2 en = (ax.z > 0.0 ? ax.zw : vec2(R * (0.5 + 0.5 * (1 - exp(-t * 4.0))))) / unit;
                vec3 lw = ToLevel(x - vec3(cam[0].w, cam[1].w, cam[2].w));
                m = NapalmAt(q, lw, t, seed, fade, unit, u, en);
            } else if (kind == 6) {
                m = FlareCloudAt(q * squash, vec3(0, -FLARE_RISE * FLARE_SQUASH, 0), t, seed, FlareColor(bl[k * 3 + 2].w), fade, ext, ql);
            } else {
                m = CloudAt(q * squash, t, seed, kind == 5, kind == 1, fade, ext, ql);
                if (can) {
                    Med pm = JetAt(ToLevel(x - nozzle), jl, spin, t, seed, pour, kind == 5, ql);
                    float sum = m.sigma + pm.sigma;
                    if (sum > 0) m.scatter = (m.scatter * m.sigma + pm.scatter * pm.sigma) / sum;
                    m.sigma = sum;
                    m.emit += pm.emit;
                }
            }
            // only the smoke grenade's cloud may blind the camera: every other volume thins out over the stretch
            // nearest the eye, so one the camera sits in or passes through fades instead of filling the view
            if (kind != 5) {
                float cf = smoothstep(fade_mid * 1.0, fade_mid * 1.4, sa[sg] + (st + dither) * dz);
                cf *= cf * cf;
                m.sigma *= cf;
                m.emit *= cf;
            }
            if (m.sigma <= 0 && !any(greaterThan(m.emit, vec3(0.0)))) continue;
            float al = 1 - exp(-m.sigma * dz);
            light += trans * (m.scatter * al + m.emit * dz);
            trans *= 1 - al;
            if (trans < 0.01) break;
        }
        if (trans < 0.01) break;
        }
        if (trans < 0.01) break;
    }
    return vec4(light, trans);
}

layout(TEXB(2)) uniform texture2D vol;
// the view distance of the surface at uv, far for the sky
float DistAt(vec2 uv) {
    float d = textureLod(sampler2D(b, ps), uv, 0.0).r;
    return d >= 0.9999999 ? 1e7 : ViewW(d);
}
// the volume's half size result at the pixel: a box exactly four texels wide round it (5x5 texels, the outer ones
// in part), which gives each of the march's 4x4 ordered starts the same share, so where the volume is smooth its
// steps' error cancels out and leaves no grain. Where the box spans a surface's edge (its corners' or its middle's
// surfaces not at this pixel's distance), each texel is counted by how near the surface it was marched to lies to this
// pixel's, so a body in front of a blast keeps a clean edge
float Box4(int k, float f) { return (k == 0 ? 1 - f : k == 4 ? f : 1) * 0.25; }
// where along the ray (o + dir w, dir normalized) the blasts' volumes may begin and end: their bounding balls, a
// little wider than the volume pass's own
void VolumeSpan(vec3 o, vec3 dir, out float tin, out float tout) {
    vec3 up = normalize(vec3(cam[0].y, cam[1].y, cam[2].y));
    tin = 1e9;
    tout = 0;
    int n = int(head.x);
    for (int k = 0; k < n; k++) {
        vec3 c = bl[k * 3].xyz;
        float R = bl[k * 3].w;
        int kind = int(bl[k * 3 + 1].z);
        if (kind == 2) continue;  // the EMP: no volume
        vec3 cb = c;
        float rr = 2.3 * R;
        if (kind == 6) cb = c + up * R * FLARE_RISE, rr = 2.1 * R;
        else if (kind == 0) cb = c + up * R * 0.7, rr = 2.6 * R;
        else if (kind == 1) rr = 1.6 * R;
        else if (kind == 4) rr = max(R, max(bl[k * 3 + 2].z, bl[k * 3 + 2].w)) * 1.3 + 200;
        vec3 oc = o - cb;
        float bq = dot(oc, dir), disc = bq * bq - (dot(oc, oc) - rr * rr);
        if (disc <= 0) continue;
        float sq = sqrt(disc);
        if (-bq + sq <= 0) continue;
        tin = min(tin, max(-bq - sq, 0));
        tout = max(tout, -bq + sq);
    }
}
vec4 Upsample(vec2 uv, float w, vec3 o, vec3 dir, float tmax) {
    vec2 g = uv * px.zw - 0.5;
    vec2 b0 = floor(g), f = g - b0;
    float tol = max(w * 0.02, 1);
    bool flatn = true;
    float zmin = 1e9;  // the nearest of the texels' surfaces looked at
    for (int c = 0; c < 8; c++) {
        vec2 off = c < 4 ? vec2(float(c & 1), float(c >> 1)) : vec2((c & 1) != 0 ? 2.0 : -2.0, (c & 2) != 0 ? 2.0 : -2.0);
        vec2 q = clamp(b0 + off, vec2(0.0), px.zw - 1.0);
        float zq = DistAt((q + 0.5) / px.zw);
        zmin = min(zmin, zq);
        flatn = flatn && abs(zq - w) <= tol;
    }
    vec4 sum = vec4(0.0);
    float wsum = 0;
    for (int y = 0; y < 5; y++)
        for (int x = 0; x < 5; x++) {
            vec2 q = clamp(b0 + vec2(float(x - 2), float(y - 2)), vec2(0.0), px.zw - 1.0);
            float wt = Box4(x, f.x) * Box4(y, f.y);
            if (wt <= 0) continue;
            if (!flatn) wt *= 1 / (1e-3 + abs(DistAt((q + 0.5) / px.zw) - w) / max(w * 0.04, 1));
            sum += texelFetch(vol, ivec2(q), 0) * (wt + 1e-6);
            wsum += wt + 1e-6;
        }
    vec4 v = sum / wsum;
    if (!flatn && w < zmin - tol) {
        // a body too thin for the half size march (barbed wire, a twig) in front of every texel's surface: they hold
        // the volume past it too. Only the share of it between the eye and the body is kept, the volume taken as
        // spread evenly along the ray from where the blasts' balls begin to where the texels' march ended
        float tin, tout;
        VolumeSpan(o, dir, tin, tout);
        float k = tmax / max(w, 1e-3);  // view depth to distance along this ray
        float tend = min(zmin * k, tout);
        float a = tin < 1e8 ? saturate((tmax - tin) / max(tend - tin, 1)) : 0;
        float T = saturate(v.a);
        float Ta = pow(max(T, 1e-4), a);
        v = vec4(v.rgb * (T > 0.999 ? a : (1 - Ta) / (1 - T)), Ta);
    }
    return v;
}


// the sparks over the pixel (light): their streaks placed by Fill, each hidden behind a nearer surface
vec3 Sparks(vec2 pix, float w) {
    vec3 light = vec3(0.0);
    if (head.y < 0.5) return light;
    ivec2 tc = ivec2(floor((pix - grid.xy) * grid.zw));
    if (any(lessThan(tc, ivec2(0))) || any(greaterThanEqual(tc, ivec2(TILES_X, TILES_Y)))) return light;
    int ti = (tc.y * TILES_X + tc.x) * 3;
    for (int j = 0; j < 3; j++) {
    int wi = ti + j;
    uint bits = tm[wi >> 2][wi & 3];
    while (bits != 0u) {
        int s = j * 32 + int(findLSB(bits));
        bits &= bits - 1;
        vec4 e = sp[s * 2], m = sp[s * 2 + 1];
        float pad = m.z * (m.w >= 4 ? 14 : 3);
        if (any(lessThan(pix, min(e.xy, e.zw) - pad)) || any(greaterThan(pix, max(e.xy, e.zw) + pad))) continue;
        vec2 ab = e.zw - e.xy;
        float f = saturate(dot(pix - e.xy, ab) / max(dot(ab, ab), 1e-4));
        float d = length(pix - e.xy - ab * f);
        if (mix(m.x, m.y, f) > w) continue;
        if (m.w >= 4) {  // a stun's glitter: a violet white fleck, a glint cross on its head as it twinkles
            float g = m.w - 4;
            vec2 dp = abs(pix - e.zw);
            float cr = exp(-dp.y / (m.z * 0.35) - dp.x / (m.z * 4.5)) + exp(-dp.x / (m.z * 0.35) - dp.y / (m.z * 4.5));
            vec3 col = mix(vec3(0.65, 0.5, 1.0), vec3(1.0, 0.97, 1.0), g);
            light += col * (exp(-d * d / (m.z * m.z * 0.8)) * 1.4 + cr * g * g * 0.9) * g;
        } else if (m.w >= 2) {  // an electric arc: a white core in a blue glow
            float e2 = m.w - 2;
            light += (vec3(0.45, 0.65, 1.0) * exp(-d * d / (m.z * m.z * 6)) * 0.7
                      + vec3(0.9, 0.95, 1.0) * exp(-d * d / (m.z * m.z * 0.6)) * 1.5) * e2;
        } else {
            light += glow(0.45 + 0.6 * m.w) * exp(-d * d / (m.z * m.z)) * m.w * (0.6 + f * 0.8);
        }
    }
    }
    return light;
}

// 2D Perlin (gradient) noise: at each lattice corner two random gradients from one cheap sineless hash (Dave
// Hoskins' hash42; the first normalized), blended by the quintic fade. Perlin2 gives two noises from the one lookup
// (the pool's warp), Perlin one, its gradients turned by rot (as the time goes, so the noise churns in place)
vec4 Grad4(vec2 c) {
    vec4 p4 = fract(c.xyxy * vec4(0.1031, 0.1030, 0.0973, 0.1099));
    p4 += dot(p4, p4.wzxy + 33.33);
    vec4 g = fract((p4.xxyz + p4.yzzw) * p4.zywx) * 2 - 1;
    return vec4(g.xy * inversesqrt(dot(g.xy, g.xy) + 1e-4), g.zw);
}
vec2 Perlin2(vec2 p) {
    vec2 i = floor(p), f = p - i;
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    vec4 ga = Grad4(i), gb = Grad4(i + vec2(1, 0)), gc = Grad4(i + vec2(0, 1)), gd = Grad4(i + 1);
    vec2 fb = f - vec2(1, 0), fc = f - vec2(0, 1), fd = f - 1;
    // each noise a gradient's and a value's at each corner (the second's gradient the first's turned a right angle),
    // so the two are not both naught at the corners, which pinched the warp on a grid
    vec2 a = vec2(dot(ga.xy, f), dot(vec2(-ga.y, ga.x), f)) + ga.zw * 0.5;
    vec2 b = vec2(dot(gb.xy, fb), dot(vec2(-gb.y, gb.x), fb)) + gb.zw * 0.5;
    vec2 c = vec2(dot(gc.xy, fc), dot(vec2(-gc.y, gc.x), fc)) + gc.zw * 0.5;
    vec2 d = vec2(dot(gd.xy, fd), dot(vec2(-gd.y, gd.x), fd)) + gd.zw * 0.5;
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}
float Perlin(vec2 p, mat2 rot) {
    vec2 i = floor(p), f = p - i;
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float a = dot((Grad4(i).xy * rot), f), b = dot((Grad4(i + vec2(1, 0)).xy * rot), f - vec2(1, 0));
    float c = dot((Grad4(i + vec2(0, 1)).xy * rot), f - vec2(0, 1)), d = dot((Grad4(i + vec2(1.0)).xy * rot), f - vec2(1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

// the napalm's molten pool at p (level x, z): its height over the floor in level units, its mean level held, and
// how hot it glows (0 red, 1 orange). Big soft blobs of Perlin noise heaving up and down: the pool's coordinates
// warped by a pair of noises drifting, the blobs' own noise's gradients turning as time goes, so they swell, sink,
// stretch and merge in place rather than slide; a second, smaller octave for lumps on them, left out for the march
// (coarse). Hot follows height (shade: work out hot too)
#define MAGMA_LEVEL 12.0
#define MAGMA_AMP 8.0
#define MAGMA_FLOW 10.0  // how fast its blobs churn
float MagmaH(vec2 p, float t, float seed, bool shade, bool coarse, out float hot) {
    t *= MAGMA_FLOW;
    vec2 q = p * 0.011 + seed;
    vec2 qw = q + Perlin2(q * 0.7 + vec2(t * 0.08, t * 0.06)) * 1.6;
    float sa = sin(t * 0.12), ca = cos(t * 0.12);
    mat2 rot = mat2(ca, -sa, sa, ca);
    float h = Perlin(qw + vec2(-t * 0.03, t * 0.02), rot) * 0.75;
    if (!coarse) h += Perlin(qw * 2.3 + vec2(t * 0.07, -t * 0.06) + 9.1, transpose(rot)) * 0.25;
    hot = 0;
    if (shade) hot = smoothstep(-0.2, 0.3, h);
    return max(MAGMA_LEVEL + h * 2.0 * MAGMA_AMP, 1.0);
}

// the pool's surface height (level y) at p: over the floor (base) within its ellipse, rounding down to the floor at
// its rim (w, 1 inside, 0 past the rim); never below the floor
float MagmaSurf(vec2 p, vec2 mid, vec2 u, vec2 en, float base, float t, float seed, bool shade, bool coarse,
                out float hot, out float w) {
    vec2 d2 = p - mid;
    float rim = 1 - length(vec2(dot(d2, u), dot(d2, vec2(-u.y, u.x))) / en);
    w = saturate(rim * 9);
    hot = 0;
    if (w <= 0) return base - 1e4;
    return base + MagmaH(p, t, seed, shade, coarse, hot) * sqrt(w);
}

// molten rock's glow by heat: red, orange
vec3 MagmaColor(float hot) { return mix(vec3(0.7, 0.06, 0.01), vec3(1.0, 0.45, 0.04), hot); }

// whether a blast at c (view space, on screen at cuv) is in sight, not behind a wall: the depth buffer there reaches
// to within r of it, or it is off the screen (taken as seen); for the rings and crackles it draws on the surfaces it
// passes through, which would otherwise show on the surfaces of rooms beyond a wall
float Seen(vec3 c, vec2 cuv, float r) {
    if (any(lessThan(cuv, vec2(0.0))) || any(greaterThan(cuv, vec2(1.0))) || c.z > -1) return 1;
    return DistAt(cuv) > -c.z - r ? 1 : 0;
}

// how much a light at c of size R reaches a surface at scene facing nrm
float Lit(vec3 scene, vec3 nrm, vec3 c, float R) {
    vec3 to = c - scene;
    float dd = length(to);
    float att = saturate(1 - dd / (7 * R)) / (1 + (dd / (1.3 * R)) * (dd / (1.3 * R)));
    return att * (saturate(dot(nrm, to / max(dd, 1e-3))) * 0.8 + 0.2);
}

// a blast wave: a shell of shocked air racing out from c to rmax, slowing as it goes (rate), fading (decay, gone by
// dur): a sharp front ahead and a longer wake behind, a strong lens round its outline, a faint rim where it is seen
// edge on, and a band of dust kicked up and lit where it sweeps over the surfaces
void Wave(vec3 c, float R, float rmax, float rate, float decay, float dur, vec3 rim, vec3 dust, float t,
          float seed, vec3 o, vec3 dir, vec3 scene, bool far, float tmax, float tc, float dclose, vec2 cuv,
          vec2 away, float al, inout vec2 off, inout vec3 add) {
    float rs = mix(R * 0.3, rmax, 1 - exp(-t * rate));
    float amp = exp(-t * decay) * smoothstep(0.0, 0.02, t) * (1 - smoothstep(dur, dur * 1.4, t));
    if (amp <= 0) return;  // gone: the rest of the blast's life costs nothing here
    float wd = 0.025 * R + 0.01 * rs;
    float reach = saturate(rmax * 1.5 / max(tc, 1));
    // a sharp front: the air piled up in a thin skin ahead, thinned out in a longer wake behind
    // the lens is wider than the skin, so it bends a band of what lies behind, not a line of it
    float b1 = (dclose - rs) / wd;
    float wl = 0.05 * R + 0.06 * rs;
    float bw = (dclose - rs) / wl;
    float lens = bw > 0 ? bw * exp(-bw * bw * 2.0) * 1.6 : bw * exp(-bw * bw * 0.3) * 0.6;
    if (tc > 0 && tmax > tc - 0.15 * rs) {  // its outline lies at its middle's depth: none behind the eye
        off += away / al * lens * amp * 0.035 * reach;
        add += rim * exp(-b1 * b1 * 3.0) * amp * 0.05 * reach;  // its rim catching light
    }
    float xr = dclose / max(rs, 1);
    float zr = sqrt(saturate(1 - xr * xr));
    if (xr < 1 && tc > 0 && length(c - o) > rs && tmax > tc - zr * rs) {  // its front in front of the scene
        float edge = xr * xr * xr * xr / max(zr, 0.08);
        add += rim * 0.9 * min(edge, 8.0) * 0.02 * amp;
        off += away / al * min(edge, 8.0) * 0.012 * amp * reach;
    }
    float sd = length(scene - c) - rs;
    float ds = sd / (wd * 1.6), dg = sd / wl;
    if (!far && ds < 2.0 && (ds > -8.0 || dg > -3.0)) {  // only near its band: the depth and noise reads left out elsewhere
        float vis = amp * Seen(c, cuv, rs);
        float band = (ds > 0 ? exp(-ds * ds * 3.0) : exp(-ds * ds * 0.15)) * vis;  // sharp ahead, a trail
        float grit = 0.6 + 0.8 * vnoise(ToLevel(scene - c) / R * 3.0 + seed);
        add += dust * band * grit * 0.3;
        off += away / al * dg * exp(-dg * dg) * vis * 0.03;
    }
}

vec4 effect(O i) {
    vec2 uv = i.uv;
    vec3 o, dir, scene;
    float tmax;
    bool far;
    RayOf(uv, o, dir, tmax, scene, far);
    float w = far ? 1e7 : -scene.z;
    dir = normalize(dir);
    vec3 up = normalize(vec3(cam[0].y, cam[1].y, cam[2].y));
    int n = int(head.x);

    // what lies behind, bent by the shockwaves and the heat, lit by the flashes
    vec2 off = vec2(0.0), ca = vec2(0.0);  // ca: a split of the colours, red one way and blue the other
    vec3 flash = vec3(0.0), add = vec3(0.0), lava = vec3(0.0), lava_crust = vec3(0.0);
    float lava_cover = 0, cover_best = 0, can_cover = 0, can_t = 1e9;
    vec3 can_col = vec3(0.0);  // a gas or smoke grenade's canister, where it is in front of the scene
    vec2 pix = uv / px.xy;
    vec3 nrm = normalize(cross(dFdy(scene), dFdx(scene)) + vec3(0, 0, 1e-6));
    vec3 camT = vec3(cam[0].w, cam[1].w, cam[2].w);
    vec3 sl = ToLevel(scene - camT);  // the surface's point in the level, for the areas' outlines
    float pxs = length(dFdx(sl)) + length(dFdy(sl));
    if (dot(nrm, scene) > 0) nrm = -nrm;
    for (int k = 0; k < n; k++) {
        vec3 c = bl[k * 3].xyz;
        float R = bl[k * 3].w, t = bl[k * 3 + 1].x, seed = bl[k * 3 + 1].y;
        int kind = int(bl[k * 3 + 1].z);
        float life = bl[k * 3 + 1].w;
        float tc = dot(c - o, dir);
        float dclose = length(c - o - dir * tc);
        vec2 cuv = ScreenOf(c);
        vec2 away = uv - cuv;
        float al = max(length(away), 1e-5);
        float nearby = saturate(R * 3 / max(tc, 1));
        if (kind == 0) {
            Shape sh = ShapeOf(R, t, life);
            float big = bl[k * 3 + 2].x;
            if (big > 0) {
                // a frag's blast wave: a shell of shocked air racing out far past the fire, slowing as it goes, a
                // strong lens round its outline, faintly pale where it is seen edge on, and a band of dust kicked up
                // and lit where it sweeps over the surfaces
                Wave(c, R, R * big, 3.5, 1.2, 1.0, vec3(0.95, 0.95, 0.92), vec3(1.0, 0.82, 0.6), t, seed, o, dir,
                     scene, far, tmax, tc, dclose, cuv, away, al, off, add);
            }
            if (tc > 0 && tmax > tc - R) {  // round its middle, which is in front of the eye
                if (big <= 0 && t < 0.7) {
                    float rs = R * (0.4 + t * 10.0);
                    float band = (dclose - rs) / (0.45 * R);
                    float shock = exp(-band * band) * exp(-t * 4.0) * step(t, 0.7) * nearby;
                    off += away / al * band * shock * 0.02;  // a lens round the ring: in ahead of it, out behind
                }
                vec3 hc = c + up * (sh.rise + sh.rb * 0.6);
                float hd = length(hc - o - dir * dot(hc - o, dir)) / (sh.rb * 1.4);
                float haze = saturate(1 - hd) * smoothstep(0.0, 0.1, t) * exp(-t * 0.6) * sh.fade;
                if (haze > 0) {  // its noise read only where it shimmers
                    vec3 hn = vec3(uv * frame.xy * 0.06, clk.x * 3.0 + k * 7.0);
                    off += (vec2(vnoise(hn), vnoise(hn + 31.7)) - 0.5) * haze * 0.008;
                }
                // the fire's glare: a soft halo round the hot ball, as a lens blooms it
                vec3 bc = c + up * sh.rise;
                float bd = length(bc - o - dir * dot(bc - o, dir)) / (sh.rb * 1.9);
                add += glow(sh.heat * 0.75) * 0.16 * exp(-bd * bd * 2.0) * sh.fade;
            }
            if (!far) {
                float strength = exp(-t * 3.0) * smoothstep(0.0, 0.03, t) * 3.0;
                flash += vec3(1.0, 0.55, 0.22) * strength * Lit(scene, nrm, c, R);
            }
        } else if (kind == 1) {
            // the stun: a blast wave of sound racing out, the frag's with a pale violet rim and a violet band where it
            // sweeps the surfaces, and two fainter shells after it, each bending what lies behind its outline and
            // sweeping a pale violet ring over the surfaces it passes through; all three split the colours round
            // their outlines; a violet white flash and glare at its start
            Wave(c, R, R * 2.4, 2.6, 1.6, 1.2, vec3(0.85, 0.8, 1.0), vec3(0.7, 0.6, 1.0), t, seed, o, dir, scene,
                 far, tmax, tc, dclose, cuv, away, al, off, add);
            for (int s = 0; s < 3; s++) {
                float ts = t - 0.11 * s;
                if (ts <= 0) continue;
                float rs = R * 2.4 * (1 - exp(-ts * 2.6));
                float amp = exp(-ts * 2.0) * (1 - 0.25 * s);
                if (amp < 0.01) continue;  // faded past seeing (some 2.3 s on)
                float b1 = (dclose - rs) / (0.12 * R + 0.1 * rs);
                if (tc > 0 && tmax > tc - 0.15 * rs) {
                    if (s > 0) off += away / al * b1 * exp(-b1 * b1) * amp * 0.06 * nearby;
                    ca += away / al * exp(-b1 * b1) * amp * 0.006 * nearby;
                }
                if (!far && s > 0) {  // the first's is the wave's
                    float ds = (length(scene - c) - rs) / (0.06 * R + 0.04 * rs);
                    float ring = exp(-ds * ds) * amp;
                    float vis = Seen(c, cuv, rs);
                    add += vec3(0.55, 0.45, 1.0) * ring * 0.1 * vis;
                    float dg = (length(scene - c) - rs) / (0.12 * R + 0.1 * rs);
                    off += away / al * dg * exp(-dg * dg) * amp * 0.02 * vis;
                }
            }
            float pop = exp(-t * 9.0) * smoothstep(0.0, 0.015, t);
            if (!far) flash += vec3(0.75, 0.65, 1.0) * exp(-t * 7.0) * smoothstep(0.0, 0.02, t) * 4.0 * Lit(scene, nrm, c, R);
            if (tc > 0 && tmax > tc - R) {
                float bd = dclose / (R * 0.6);
                add += vec3(0.8, 0.75, 1.0) * exp(-bd * bd * 2.0) * exp(-t * 6.0) * 0.8;
            }
            if (c.z < -1 && pop > 0.002) {
                // the pop, as a lens takes it: a blinding core, a long flatn streak and six rays, where its middle is
                // in sight; near, a white veil over the whole view
                float vis = Seen(c, cuv, R * 0.3);
                vec2 dp = (uv - cuv) / px.xy;
                float rpx = R * abs(pr.x * vp.x) / frame.x / px.x / -c.z;
                float sz = max(rpx * (0.2 + 0.5 * (1 - exp(-t * 30.0))), 2.0);
                float r = length(dp);
                float core = exp(-r * r / (sz * sz) * 2.0) * 2.5;
                float streak = exp(-abs(dp.y) / (sz * 0.05) - abs(dp.x) / (sz * 6.0)) * 1.2;
                float rays = pow(abs(cos(atan(dp.y, dp.x) * 3.0 + seed)), 60.0) * exp(-r / (sz * 2.2)) * 0.8;
                add += (vec3(1.0, 0.97, 1.0) * core + vec3(0.6, 0.55, 1.0) * streak + vec3(0.85, 0.8, 1.0) * rays)
                       * pop * vis;
                float near = saturate(R * 2.0 / length(c));
                float facing = saturate(1.2 - length(cuv - 0.5) * 1.4);
                add += vec3(0.95, 0.93, 1.0) * near * near * facing * vis * exp(-t * 4.0) * smoothstep(0.0, 0.02, t) * 1.5;
            }
        } else if (kind == 2) {
            // the EMP: a bubble of charge swelling out and holding, brightest at its outline as a thin shell seen edge
            // on, thin filaments of charge crawling over it and over the surfaces where it meets them, a flickering
            // blue light on what is round it (its arcs are streaks)
            float rs = R * (1 - exp(-t * 5.0));
            float fade = 1 - smoothstep(life - 0.6, life, t);
            float flick = 0.6 + 0.4 * vnoise(vec3(t * 28.0, k * 5.0, seed));
            float shell = exp(-t * 1.5) * 0.7 + 0.3;
            float xr = rs > 1 ? dclose / rs : 2;
            float zr = sqrt(saturate(1 - xr * xr));
            // the shell where this ray meets it nearest in front of the eye: its front, or from inside it its back
            // (dclose is from the ray's whole line, so a bubble behind the eye would otherwise show mirrored in front)
            float tf = tc - zr * rs, tb = tc + zr * rs;
            float th = tf > 0 ? tf : tb;
            if (xr < 1 && th > 0 && tmax > th) {
                float x = xr;
                float zf = zr;
                float edge = x * x * x * x / max(zf, 0.08);  // the shell's thickness along the ray
                vec3 pf = (o + dir * th - c) / rs;  // that point of the bubble, in its radii
                float fil = pow(1 - abs(vnoise(ToLevel(pf) * 3.0 + vec3(0, t * 4.0, seed)) * 2 - 1), 10);
                add += vec3(0.4, 0.65, 1.0) * (edge * 0.1 + fil * 0.45 * x) * shell * fade * flick;
                if (tf > 0) off += away / al * edge * 0.0015 * fade;  // the lens round its outline, seen from outside
            }
            if (!far) {
                float ds = (length(scene - c) - rs) / (0.15 * R);
                vec3 sl = ToLevel(scene - c) / R * 4.0;
                float fil = pow(1 - abs(vnoise(sl + vec3(t * 6.0, 0, seed)) * 2 - 1), 12);
                add += vec3(0.6, 0.8, 1.0) * exp(-ds * ds) * fil * 1.5 * fade * flick * Seen(c, cuv, rs);
                flash += vec3(0.35, 0.55, 1.0) * fade * flick * 1.0 * Lit(scene, nrm, c, R);
            }
        } else if (kind == 3 || kind == 5) {
            // a gas or smoke grenade's canister lying where it went off, spinning on the floor, its nozzle hissing
            // out a jet sideways (the volume pass): a dull painted can, a band round its middle (yellow for the gas, white for the smoke),
            // lit by the sun as dimly as the floor under it is lit; a glow in its nozzle while it pours
            {
                bool smk = kind == 5;
                vec3 lc = ToLevel(c - camT);
                float fade = smoothstep(0.0, 0.5, t) * (1 - smoothstep(life - 2.5, life, t));
                float ru = CloudUnit(R, t, smk);
                if (!far) add += AoeRing(sl, lc.xz, lc.y, vec2(1, 0), vec2(ru), pxs,
                                         smk ? vec3(0.85, 0.87, 0.9) : vec3(0.7, 0.95, 0.15), fade);
            }
            vec3 pa, pb, axl, cn;
            vec3 jl;
            float spin;
            CanisterOf(c, seed, t, life, up, pa, pb, axl, jl, spin);
            float along;
            float th = CylHit(o, dir, pa, pb, CAN_R, cn, along);
            if (th > 0 && th < min(tmax, can_t) && t < life) {
                bool smoke = kind == 5;
                vec3 nl = normalize(ToLevel(cn));
                vec3 vl = normalize(ToLevel(dir));
                vec3 hit = ToLevel(o + dir * th - (c + up * CAN_R));  // from its middle
                vec3 loc = vec3(dot(hit, axl), dot(hit, jl), hit.y);  // turning with it
                vec3 paint = smoke ? vec3(0.24, 0.26, 0.23) : vec3(0.2, 0.25, 0.1);
                float band = smoothstep(0.03, 0.0, abs(along - 0.45) - 0.07);
                paint = mix(paint, smoke ? vec3(0.75, 0.75, 0.72) : vec3(0.75, 0.62, 0.12), band);
                float cap = abs(dot(nl, axl));
                paint = mix(paint, vec3(0.32, 0.32, 0.33), step(0.9, cap));  // bare metal ends
                paint *= 0.8 + 0.35 * vnoise(loc * 0.6 + seed);
                vec3 sunl = normalize(vec3(0.35, 1.0, 0.25));
                float diff = saturate(dot(nl, sunl));
                float spec = pow(saturate(dot(reflect(vl, nl), sunl)), 18) * (0.25 + 0.5 * step(0.9, cap));
                vec3 under = textureLod(sampler2D(a, ls), ScreenOf(c), 0.0).rgb;
                float env = clamp(dot(under, vec3(0.333)) * 1.8, 0.25, 1.3);
                vec3 col = (paint * (0.35 + 0.85 * diff) + spec) * env;
                // the nozzle: a hole in its side near one end, glowing while it pours
                float nd = length(hit - NozzleOf(axl, jl)) / (CAN_R * 0.45);
                if (nd < 1.2) {
                    float pour = PourOf(t, life);
                    float flick = 0.7 + 0.3 * vnoise(vec3(t * 20.0, seed, 3.0));
                    vec3 hole = smoke ? vec3(1.0, 0.45, 0.12) : vec3(0.6, 0.85, 0.15);
                    col = mix(col, vec3(0.03, 0.03, 0.03), smoothstep(1.15, 0.95, nd));  // its rim
                    col = mix(col, hole * pour * flick * 1.4 + 0.02, smoothstep(0.8, 0.6, nd));
                }
                can_col = col;
                can_cover = 1;
                can_t = th;
            }
        } else if (kind == 6) {
            // a smoke flare's burning tip: a hot core in a halo of its colour where it is in sight, a little over the
            // surfaces, and its flicker lighting what is round it
            vec3 col = FlareColor(bl[k * 3 + 2].w);
            if (max(col.r, max(col.g, col.b)) < 0.5) continue;  // a fire's smoke: the fire is the game's own
            float fade = smoothstep(0.0, 0.6, t) * (1 - smoothstep(life - 1.5, life, t));
            float flick = 0.75 + 0.25 * vnoise(vec3(t * 15.0, seed, 2.0));
            vec3 tip = c + up * 6.0;
            if (tip.z < -1) {
                vec2 tuv = ScreenOf(tip);
                float vis = Seen(tip, tuv, 8.0);
                vec2 dp = (uv - tuv) / px.xy;
                float upx = abs(pr.x * vp.x) / frame.x / px.x / -tip.z;  // pixels a level unit there
                float sz = max(5.0 * upx, 1.5);
                float r = length(dp);
                float core = exp(-r * r / (sz * sz) * 1.5) * 2.0;
                float halo = exp(-r / (sz * 4.0)) * 0.35 + exp(-r / (sz * 14.0)) * 0.08;
                // in front of what the camera follows it fades like the volumes (only the smoke grenade's blocks)
                float dm = DistAt(vec2(0.5, 0.5));
                dm = clamp(dm > 1e6 ? 250.0 : dm, 80.0, 250.0);
                float cf = smoothstep(dm * 1.0, dm * 1.4, -tip.z);
                add += (mix(col, vec3(1.0), 0.75) * core + col * halo) * flick * fade * vis * cf * cf;
            }
            if (!far) flash += col * flick * fade * 0.6 * Lit(scene, nrm, c + up * 15.0, 45.0);
        } else if (kind == 4) {
            // the napalm: heat shimmering over the pool and its flicker lighting what is round it
            float fade = smoothstep(0.0, 0.15, t) * (1 - smoothstep(life - 1.5, life, t));
            vec4 ax = bl[k * 3 + 2];
            float rp = ax.z > 0 ? max(ax.z, ax.w) : R * (0.5 + 0.5 * (1 - exp(-t * 4.0)));
            vec3 hc = c + up * 120.0;
            if (tmax > dot(hc - o, dir) - rp) {
                float hd = length(hc - o - dir * dot(hc - o, dir)) / (rp * 1.3);
                if (hd < 1) {  // its noise read only where it shimmers
                    vec3 hn = vec3(uv * frame.xy * 0.06, clk.x * 3.0 + k * 7.0);
                    off += (vec2(vnoise(hn), vnoise(hn + 31.7)) - 0.5) * (1 - hd) * fade * 0.006;
                }
            }
            float flick = 0.75 + 0.25 * vnoise(vec3(t * 11.0, k * 3.0, seed));
            if (!far) {
                vec3 lc = ToLevel(c - camT);
                add += AoeRing(sl, lc.xz, lc.y - 5, ax.z > 0 ? ax.xy : vec2(1, 0), ax.z > 0.0 ? ax.zw : vec2(rp), pxs,
                               vec3(1.0, 0.45, 0.1), fade);
            }
            if (!far) flash += vec3(1.0, 0.5, 0.18) * fade * flick * 0.8 * Lit(scene, nrm, c + up * 60.0, max(rp, R) * 0.8);
            // the ground it burns on: a glowing pool of molten fire within its ellipse, a height field standing over
            // the floor (MagmaSurf) that each ray is marched through: where it meets the surface before the scene the
            // pool is drawn there, hiding what lies behind and swallowing the feet of whatever stands in it, its
            // ripples shading it, a molten sheen where they mirror the glow above; where the floor stands higher than
            // the pool's surface, the pool is drawn on the floor itself, so it is never lost under it
            {
                vec3 T = vec3(cam[0].w, cam[1].w, cam[2].w);
                vec3 lc = ToLevel(c - T);
                float base = lc.y - 5;  // the floor: the flames' lowest middles stand some 25 units over it
                vec2 u = ax.z > 0 ? ax.xy : vec2(1, 0);
                vec2 en = ax.z > 0.0 ? ax.zw : vec2(rp);
                vec3 Ol = ToLevel(o - T), dl = normalize(ToLevel(dir));
                if (abs(dl.y) < 1e-4) dl.y = -1e-4;
                float tsc = far ? 1e9 : dot(ToLevel(scene - T) - Ol, dl);
                const float A = MAGMA_LEVEL + MAGMA_AMP + 1.0;  // the slab the surface lies in, over the floor
                float ta = (base + A - Ol.y) / dl.y, tb = (base - 1 - Ol.y) / dl.y;
                float t0 = max(min(ta, tb), 0), t1 = min(max(ta, tb), tsc);
                // the ray's nearest pass by the pool's middle, to leave out the rays that miss it
                float tm = clamp(dot(lc.xz - Ol.xz, dl.xz) / max(dot(dl.xz, dl.xz), 1e-6), t0, t1);
                vec2 dm = Ol.xz + dl.xz * tm - lc.xz;
                float reach = max(en.x, en.y) + length(dl.xz) * (t1 - t0);
                float hot = 0, wr = 0;
                bool hit = false;
                vec3 P = vec3(0.0);
                if (t1 > t0 && dot(dm, dm) < reach * reach) {
                    float dt = (t1 - t0) / MAGMA_STEPS;
                    float dith = fract(52.9829189 * fract(dot(i.p.xy, vec2(0.06711056, 0.00583715))));
                    float lo = t0, hi = t1;
                    for (int st = 0; st <= MAGMA_STEPS; st++) {
                        float tt = min(t0 + (st + (st < MAGMA_STEPS ? dith : 0)) * dt, t1);
                        vec3 Q = Ol + dl * tt;
                        if (Q.y < MagmaSurf(Q.xz, lc.xz, u, en, base, t, seed, false, true, hot, wr)) {
                            hi = tt;
                            hit = true;
                            break;
                        }
                        lo = tt;
                    }
                    if (hit) {
                        // the coarse surface crossed between lo and hi; the lumps may stand above it a step earlier
                        lo = max(lo - dt, t0);
                        for (int r = 0; r < 4; r++) {
                            float tt = (lo + hi) * 0.5;
                            vec3 Q = Ol + dl * tt;
                            if (Q.y < MagmaSurf(Q.xz, lc.xz, u, en, base, t, seed, false, false, hot, wr)) hi = tt;
                            else lo = tt;
                        }
                        P = Ol + dl * hi;
                    }
                }
                if (!hit && !far) {
                    // the floor above the pool's surface: drawn on it
                    vec3 S = ToLevel(scene - T);
                    float hs = MagmaSurf(S.xz, lc.xz, u, en, base, t, seed, false, false, hot, wr);
                    if (wr > 0 && S.y >= hs - 0.5 && S.y < base + 40.0) {
                        hit = true;
                        P = vec3(S.x, hs, S.z);
                    }
                }
                if (hit) {
                    float h0 = MagmaSurf(P.xz, lc.xz, u, en, base, t, seed, true, false, hot, wr), hx, wx;
                    float sx = MagmaSurf(P.xz + vec2(1.5, 0), lc.xz, u, en, base, t, seed, false, false, hx, wx);
                    float sz = MagmaSurf(P.xz + vec2(0, 1.5), lc.xz, u, en, base, t, seed, false, false, hx, wx);
                    vec3 nm = normalize(vec3(-(sx - h0) / 1.5, 1, -(sz - h0) / 1.5));
                    float diff = saturate(dot(nm, normalize(vec3(0.3, 1.0, 0.2))));
                    float sheen = pow(saturate(dot(reflect(dl, nm), vec3(0, 1, 0))), 16);
                    float cover = saturate(wr * 1.5) * fade;
                    if (cover > lava_cover) {
                        lava_cover = cover;
                        lava_crust = MagmaColor(hot) * (0.75 + 0.35 * diff) + vec3(1.0, 0.6, 0.2) * sheen * 0.2;
                    }
                }
            }
        }
    }
    add += Sparks(pix, w);
    vec4 bg = textureLod(sampler2D(a, ls), uv + off, 0.0);
    if (any(greaterThan(abs(ca), vec2(1e-5)))) {
        bg.r = textureLod(sampler2D(a, ls), uv + off + ca, 0.0).r;
        bg.b = textureLod(sampler2D(a, ls), uv + off - ca, 0.0).b;
    }
    bg.rgb += bg.rgb * flash;
    bg.rgb = mix(bg.rgb, lava_crust, lava_cover) + lava;
    bg.rgb = mix(bg.rgb, can_col, can_cover);
    vec4 v = Upsample(uv, w, o, dir, tmax);
    return vec4(bg.rgb * v.a + v.rgb + add * (0.4 + 0.6 * v.a), bg.a);
}
#if defined(XBE_ENTRY_volume)
void main() { O i; i.p = gl_FragCoord; i.uv = uv; frag = volume(i); }
#elif defined(XBE_ENTRY_effect)
void main() { O i; i.p = gl_FragCoord; i.uv = uv; frag = effect(i); }
#endif
)" GPU_FS_END R"(
)";

}  // namespace

void explosions::GrenadeWentOff(uint32_t model, const float pos[3]) {
    for (const KindOf& k : kKinds)
        if (k.model == model) {
            if (Tracing())
                LOGR("world effect: grenade %#x went off at (%.0f %.0f %.0f), kind %d for %.1f s", model, pos[0], pos[1],
                     pos[2], k.kind, k.life);
            std::lock_guard lock(g_went_lock);
            if (g_went.size() < 16) g_went.push_back({size_t(&k - kKinds), {pos[0], pos[1], pos[2]}});
        }
}

void explosions::ParticleSystemMade(const char* name, const float pos[3]) {
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) return;
    if (Tracing()) LOGR("world effect: particle system '%s' placed at (%.0f %.0f %.0f)", name, pos[0], pos[1], pos[2]);
    Emitter e{};
    std::copy(pos, pos + 3, e.p);
    std::strncpy(e.name, name, sizeof(e.name) - 1);
    std::lock_guard lock(g_emitters_lock);
    if (g_emitters.size() >= kMaxEmitters) g_emitters.erase(g_emitters.begin());
    g_emitters.push_back(e);
}

void explosions::Init() {
    gpu::g_program_shading.push_back({.on = &g_on, .post = kHidePost, .texture_key = kFireKey});
    gpu::g_program_shading.push_back({.on = &g_on, .post = kHidePost, .texture_key = kSmokeKey});
    gpu::g_program_shading.push_back({.on = &g_hide_flames, .post = kHidePost, .texture_key = kFlamesKey,
                                      .texture_stage = 1});
    gpu::g_program_shading.push_back({.on = &g_hide_puffs, .post = kHidePost, .texture_key = kPuffKey});
    gpu::g_program_shading.push_back({.on = &g_wire_on, .surface_alpha = 0.004f, .no_velocity = true,
                                      .texture_key = kWireKey, .texture_stage = 1});
    gpu::g_program_shading.push_back({.on = &g_wire_on, .surface_alpha = 0.004f, .no_velocity = true,
                                      .texture_key = kWireKey, .texture_stage = 0});
    gpu::g_program_shading.push_back({.on = &g_wire_on, .surface_alpha = 0.004f, .no_velocity = true,
                                      .texture_key = kWireKeyCoil, .texture_stage = 0});
    gpu::g_program_shading.push_back({.on = &g_on, .vs = kFlareHideVs, .fill = FlareZones, .functions = kMudFunctions,
                                      .post = kMudPost, .flag = &g_hide_flares, .texture_key = kMudKey,
                                      .texture_stage = 2});
    // the smoke flares' sprites, told from the program's others by their strong colour
    gpu::g_program_shading.push_back({.match = kSpriteMatch, .on = &g_hide_flares, .vs = kFlareHideVs,
                                     .fill = FlareZones, .post = kFlareHidePost});
    gpu::g_texture_watch.push_back({.key = kFireKey, .seen = SeenFire, .frame = Frame, .regs = 0x5, .vertices = 4,
                                    .on = &g_on});
    gpu::g_texture_watch.push_back({.key = kFlamesKey, .seen = SeenFlames, .regs = 0x2, .vertices = 512, .on = &g_on,
                                    .stage = 1});
    gpu::g_program_watch.push_back({.match = kSpriteMatch, .seen = SeenSprites, .regs = 0x3, .vertices = 512, .on = &g_on});
    gpu::g_program_watch.push_back({.match = kNoProgram, .frame = Settle});
    MakeNoise();
    gpu::g_world_effect = {.on = &g_on, .glsl = kPass, .fill = Fill, .noise = g_noise, .noise_size = kNoiseSize};
}
