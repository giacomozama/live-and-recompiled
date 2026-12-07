// Conker's colours (settings conker_colors and conker_<part>, Tweaks): the renderer draws his textures recoloured
// (gpu::SetRedraw, found by their pack keys as tools/dump_textures.py lists them), whatever program draws them, so the
// fur's shells and super fur take the fur's colour from the atlas as they take the game's.
//
// The textures: his two body atlases (shared_character\New_Conker_Main1 and F_Conker_Main.1, 256x256 DXT1, one
// layout: the head, hands and tail's fur, the hoodie and the shorts in the middle, the shoe at the bottom left), his
// eyes' first two frames (New_Conker_Eye.1: the blue iris on white, then on a bloodshot white) and his lids
// (New_Conker_Lid.*: the fur's orange, all lid); in the war chapter his grimy atlas of the same layout (his uniform
// and helmet left as they are), in the heist his suited atlas of a layout of its own (its fur only) and that level's
// lids, and Helsing's atlas (its fur only). The multiplayer models are left as they are.
//
// A part is the texels within a band of hue, of saturation and of value, each band's edges smooth, in its rectangles of
// the atlas: the hoodie's blue and the trim's yellow in the hoodie's and shorts' rectangles (the shorts' yellow stripes
// go with the hoodie's trim), the hood's greys (no hue: unsaturated) in its rectangle, the cords' tan stripes and
// yellow toggle, the shorts' green, the shoe's
// violet in its corner, its tip's yellow (the oval beside the sole), the greys of the sole, the sock's ribbed cuff and
// the row of tiles under them. The fur is four, apart from the shoe's corner and the red pad above the tail
// (its texels each split between them, so with every one changed none of the game's orange shows through; the cream
// kept off the clothes, whose trim is as yellow): its orange
// and its peach (the pale strip above the nose, the paw pads, a few of the tail's strands: as orange but less
// saturated and bright, to a hue of 32; paler and darker it is orange, as along the edges against the background, and
// past 32, where the tail's orange turns yellow) up to a hue of 41, its cream and yellow (the muzzle, the ears' insides, the fingertips, the tail's band; the war chapter's grimy
// cream greener, to 81) past it, its white (no
// hue: pale and bright, less saturated than the cream) in the tail's lower end.
//
// A part's texels are moved in Oklab from the part's game colour (its texels' average) to the chosen colour: lightness
// by the difference (each end softly kept in range, so a black or white keeps its folds), chroma by the ratio, hue by
// the turn (from the white, all but grey, the target's tint added), so the cloth's weave, the fur's strands and the
// shading stay as painted. A texel shared by parts takes each one's move of its own colour by that part's weight.
#include "common/conker_colors.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

#include "gpu/texture.h"

namespace conker_colors {

bool g_on;
std::string g_color[kParts];

namespace {

// measured off New_Conker_Main1 (the masked texels' average in Oklab) and New_Conker_Eye.1
constexpr uint32_t kGame[kParts] = {0x0D4ACC, 0x9D99A0, 0xD2C91E, 0xB59C46, 0x47791C, 0x362391,
                                    0xDBD331, 0xB0A6B4, 0xE87525, 0xE5A36A, 0xDFD070, 0xF0EDE3, 0x3477D8};

enum Kind { kAtlas, kEye, kLid, kHeist, kHelsing, kKinds };
struct Texture {
    uint64_t key;
    Kind kind;
};
constexpr Texture kTextures[] = {
    {0x71402CE7FD250F04ull, kAtlas},  // New_Conker_Main1
    {0x3C02EDB4C984CDEDull, kAtlas},  // F_Conker_Main.1
    {0xE9B559135335D7F9ull, kEye},    // New_Conker_Eye.1 frame 0
    {0x6BD42550B4B40406ull, kEye},    // frame 1, bloodshot
    {0x262DB33E3A0ECF75ull, kLid},    // New_Conker_Lid.1's twelve frames
    {0x36DD06859090616Dull, kLid},
    {0x025E7EFF6DE242AAull, kLid},
    {0x6601139A5CA713B7ull, kLid},
    {0xA25162F76E1708B1ull, kLid},
    {0x26F938F0AB630FA3ull, kLid},
    {0xE708D20D540E7FC9ull, kLid},
    {0x2E91E6174613742Dull, kLid},
    {0xE9EDD8B82FDB95DFull, kLid},
    {0x0A4CB35E295C0E57ull, kLid},
    {0xD251D09D9D670D68ull, kLid},
    {0x2AF4C883A0F46ADCull, kLid},
    {0xFD07E9B6F411AFDFull, kLid},  // New_Conker_Lid.11
    {0xFDA81D05875027FBull, kLid},  // New_Conker_Lid.4
    // the war chapter's atlas (F_Conker_Main_War.1's two frames, the second F_Conker_Main_War.2 too): the usual layout,
    // the head and hands grimy; its tail, as clean, is the usual atlas's
    {0x41FB1245964B7679ull, kAtlas},
    {0x45950C11A5C48D29ull, kAtlas},
    // the heist's suited Conker (Level\Bank, unnamed): his atlas, 512x512, a layout of its own, and his lids' twelve frames
    {0x9BFE0C15BC29E719ull, kHeist},
    // the same picture in DXT5, which his gloved in-game hands (the weapon-holding model) are drawn from
    {0x1E06E60E941F2ECCull, kHeist},
    // Helsing's (Level\HauntedHouse, Conker_HelsingFace.1's two frames): the heist's layout, the hat, collar and boots
    // in brown and buff where the heist's suit is black
    {0xE76062D2ACA5116Dull, kHelsing},
    {0xCE8806A09DD04860ull, kHelsing},
    // the face as Level\HauntedHouse draws it: the same two frames at 512x512, unnamed
    {0xFA7140A513AF5C92ull, kHelsing},
    {0xC3BD9DA11A71AC1Eull, kHelsing},
    {0x30A6678A093B4871ull, kLid},
    {0x5DC94D2E3332DEA8ull, kLid},
    {0x6B9B3740931AE04Full, kLid},
    {0x031401F326BA2A9Full, kLid},
    {0x44BF35D4B43C6176ull, kLid},
    {0xA7590A896CD296E6ull, kLid},
    {0x8E4820777FBEB339ull, kLid},
    {0x09B768EF9DD45C75ull, kLid},
    {0x9CC678A91A14D425ull, kLid},
    {0xE1C97A73053E6096ull, kLid},
    {0xFE8C759CBAAEF0EDull, kLid},
    {0xE82E59597C42616Full, kLid},
};

struct Rect {
    float x0, y0, x1, y1;  // in a 256-texel atlas's texels
};
// the hoodie, the shorts (the fur's tuft under their right side left out)
constexpr Rect kClothes[] = {{124, 0, 204, 129}, {108, 129, 152, 234}, {152, 129, 183, 226}};
constexpr Rect kShoe[] = {{0, 176, 58, 224}};
constexpr Rect kHoodRect[] = {{125, 30, 154, 101}};
constexpr Rect kShoeTipRect[] = {{56, 208, 110, 240}};
constexpr Rect kSoleRects[] = {{16, 208, 60, 242}, {40, 188, 108, 213}, {0, 238, 152, 254}};  // sole, sock, tiles
constexpr Rect kAnywhere[] = {{0, 0, 256, 256}};
// the hoodie's cords: the striped rope and the yellow toggle between its two lengths, beside the zipper's bar
constexpr Rect kCordRects[] = {{36, 180, 82, 192}, {48, 175, 58, 180}};
// apart from the orange and the peach: the cords, the shoe's yellow tip and the red pad (the hues part them from the
// clothes)
constexpr Rect kNotFur[] = {{36, 180, 82, 192}, {48, 175, 58, 180}, {0, 192, 112, 245}, {228, 40, 256, 76}};
// apart from the cream and yellow: those and the clothes, whose trim is yellow
constexpr Rect kNotCream[] = {{36, 180, 82, 192}, {48, 175, 58, 180}, {0, 192, 112, 245}, {228, 40, 256, 76},
                              {124, 0, 204, 129}, {108, 129, 152, 234}, {152, 129, 183, 226}};
constexpr Rect kTailEnd[] = {{183, 140, 256, 256}};

// a band: none below a, rising to full at b, full to c, falling to none at d
struct Band {
    float a, b, c, d;
};
constexpr Band kAny = {-1000, -999, 999, 1000};
constexpr Band From(float a, float b) { return {a, b, 999, 1000}; }
constexpr Band Upto(float c, float d) { return {-1000, -999, c, d}; }
// a part's texels: in rects, not in out; hue in degrees from -60 to 300 (the reds below 0)
struct Mask {
    Part part;
    const Rect* rects;
    size_t count;
    Band hue, sat, val;
    const Rect* out = nullptr;
    size_t out_count = 0;
};
template <size_t N>
constexpr Mask M(Part p, const Rect (&r)[N], Band hue, Band sat, Band val) {
    return {p, r, N, hue, sat, val};
}
template <size_t N>
constexpr Mask Except(Mask m, const Rect (&r)[N]) {
    m.out = r;
    m.out_count = N;
    return m;
}
constexpr Band kFurHue = {-12, -4, 36, 46};  // orange and peach; cream and yellow past it
// peach only to a hue of 32: past it, as the tail's orange turns to yellow, its less saturated texels are orange
constexpr Band kPeachHue = {-12, -4, 28, 36};
constexpr Band kPastPeachHue = {28, 36, 36, 46};
constexpr Band kPeachSat = {0.30f, 0.38f, 0.56f, 0.64f};
const Mask kAtlasMasks[] = {
    M(kHoodie, kClothes, {188, 204, 240, 256}, From(0.35f, 0.55f), From(0.04f, 0.08f)),
    M(kHood, kHoodRect, kAny, Upto(0.30f, 0.45f), From(0.10f, 0.20f)),
    M(kTrim, kClothes, {42, 50, 66, 74}, From(0.45f, 0.65f), From(0.075f, 0.15f)),
    M(kCords, kCordRects, {5, 15, 65, 75}, From(0.20f, 0.35f), From(0.15f, 0.30f)),  // the zipper's grey bar left
    M(kShorts, kClothes, {58, 74, 110, 126}, From(0.35f, 0.55f), From(0.04f, 0.08f)),
    M(kShoes, kShoe, {200, 220, 270, 290}, From(0.30f, 0.50f), From(0.015f, 0.03f)),
    M(kShoeTip, kShoeTipRect, {36, 46, 70, 80}, From(0.30f, 0.50f), From(0.15f, 0.30f)),
    M(kSole, kSoleRects, kAny, Upto(0.17f, 0.24f), From(0.175f, 0.35f)),  // the background around is more violet
    // the orange: saturated, or less so and paler or darker than the peach
    Except(M(kFur, kAnywhere, kFurHue, From(0.56f, 0.64f), From(0.10f, 0.20f)), kNotFur),
    Except(M(kFur, kAnywhere, kFurHue, kPeachSat, {0.10f, 0.20f, 0.72f, 0.84f}), kNotFur),
    Except(M(kFur, kAnywhere, kPastPeachHue, kPeachSat, From(0.72f, 0.84f)), kNotFur),
    Except(M(kFurPeach, kAnywhere, kPeachHue, kPeachSat, From(0.72f, 0.84f)), kNotFur),
    Except(M(kFurLight, kAnywhere, {36, 46, 76, 86}, From(0.12f, 0.25f), From(0.225f, 0.45f)), kNotCream),
    M(kFurWhite, kTailEnd, kAny, Upto(0.12f, 0.25f), From(0.60f, 0.75f)),
};
const Mask kEyeMasks[] = {M(kIris, kAnywhere, {181, 197, 233, 249}, From(0.30f, 0.50f), From(0.025f, 0.05f))};
// a lid is all fur, its lit middle yellower than the atlas's fur goes
const Mask kLidMasks[] = {M(kFur, kAnywhere, {-2, 10, 54, 66}, From(0.35f, 0.55f), From(0.05f, 0.10f))};
// the heist atlas (in 256ths): the head at the top left, the gloved hands under it (black, their fingertips fur), the
// shades, suit and belt black and grey, the tail at the right with its white tip, a tuft beside it, and a red jewel
// above the tail the fur's reds would take
constexpr Rect kHeistNotFur[] = {{225, 40, 252, 75}};
constexpr Rect kHeistTailEnd[] = {{148, 195, 256, 256}};
#define FUR_MASKS(not_fur)                                                                                         \
    Except(M(kFur, kAnywhere, kFurHue, From(0.56f, 0.64f), From(0.10f, 0.20f)), not_fur),                          \
        Except(M(kFur, kAnywhere, kFurHue, kPeachSat, {0.10f, 0.20f, 0.72f, 0.84f}), not_fur),                     \
        Except(M(kFur, kAnywhere, kPastPeachHue, kPeachSat, From(0.72f, 0.84f)), not_fur),                         \
        Except(M(kFurPeach, kAnywhere, kPeachHue, kPeachSat, From(0.72f, 0.84f)), not_fur),                        \
        Except(M(kFurLight, kAnywhere, {36, 46, 76, 86}, From(0.12f, 0.25f), From(0.225f, 0.45f)), not_fur),       \
        M(kFurWhite, kHeistTailEnd, kAny, Upto(0.12f, 0.25f), From(0.60f, 0.75f))
const Mask kHeistMasks[] = {FUR_MASKS(kHeistNotFur)};
#undef FUR_MASKS
// Helsing's: the jewel, the column of hat brim, collar and boot sole between the head and the tail, and the buff boots
// under the hands, whose browns and yellows the fur's bands would take. His head under the hat and beside the muzzle
// is painted the hair's dark brown (the orange's hue and saturation at a value under 0.4), left as it is, and his
// muzzle is a grimy olive yellow, its shade darker than the usual cream's
constexpr Rect kHelsingNotFur[] = {{225, 40, 252, 75}, {126, 0, 183, 256}, {0, 186, 126, 256}};
const Mask kHelsingMasks[] = {
    Except(M(kFur, kAnywhere, kFurHue, From(0.56f, 0.64f), From(0.40f, 0.52f)), kHelsingNotFur),
    Except(M(kFur, kAnywhere, kFurHue, kPeachSat, {0.40f, 0.52f, 0.72f, 0.84f}), kHelsingNotFur),
    Except(M(kFur, kAnywhere, kPastPeachHue, kPeachSat, From(0.72f, 0.84f)), kHelsingNotFur),
    Except(M(kFurPeach, kAnywhere, kPeachHue, kPeachSat, From(0.72f, 0.84f)), kHelsingNotFur),
    Except(M(kFurLight, kAnywhere, {40, 46, 76, 86}, From(0.12f, 0.25f), From(0.12f, 0.20f)), kHelsingNotFur),
    M(kFurWhite, kHeistTailEnd, kAny, Upto(0.12f, 0.25f), From(0.60f, 0.75f)),
};

// what the textures are drawn with: each part's colour, or ~0 for the game's (the worker reads them)
std::atomic<uint32_t> g_target[kParts] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
std::mutex g_apply_lock;
bool g_registered[kKinds];

float Smooth(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

float Linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float Encode(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f;
}

struct Lab {
    float L, a, b;
};
// sRGB 0..1 to Oklab and back
Lab ToLab(float r, float g, float b) {
    r = Linear(r), g = Linear(g), b = Linear(b);
    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return {0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
            1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
            0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s};
}
std::array<float, 3> ToRgb(const Lab& c) {
    const float l = c.L + 0.3963377774f * c.a + 0.2158037573f * c.b;
    const float m = c.L - 0.1055613458f * c.a - 0.0638541728f * c.b;
    const float s = c.L - 0.0894841775f * c.a - 1.2914855480f * c.b;
    const float l3 = l * l * l, m3 = m * m * m, s3 = s * s * s;
    return {Encode(4.0767416621f * l3 - 3.3077115913f * m3 + 0.2309699292f * s3),
            Encode(-1.2684380046f * l3 + 2.6097574011f * m3 - 0.3413193965f * s3),
            Encode(-0.0041960863f * l3 - 0.7034186147f * m3 + 1.7076147010f * s3)};
}
Lab LabOf(uint32_t rgb) {
    return ToLab(float(rgb >> 16 & 0xFF) / 255, float(rgb >> 8 & 0xFF) / 255, float(rgb & 0xFF) / 255);
}

// lightness kept in 0..1, the last tenth at each end approached softly
float SoftRange(float x) {
    constexpr float k = 0.1f;
    if (x < k) return k * std::exp((x - k) / k);
    if (x > 1 - k) return 1 - k * std::exp((1 - k - x) / k);
    return x;
}

// how a part moves: from its game colour to its target
struct Move {
    float dL, scale, cos_turn, sin_turn;
    float da = 0, db = 0;  // added after: from a near grey (the white) the target's tint
};
Move MoveOf(uint32_t from, uint32_t to) {
    const Lab f = LabOf(from), t = LabOf(to);
    const float cf = std::hypot(f.a, f.b), ct = std::hypot(t.a, t.b);
    if (cf < 0.03f) return {t.L - f.L, 1, 1, 0, t.a - f.a, t.b - f.b};  // no hue to turn from
    const float turn = std::atan2(t.b, t.a) - std::atan2(f.b, f.a);
    return {t.L - f.L, ct / cf, std::cos(turn), std::sin(turn)};
}

float InBand(const Band& b, float x) { return Smooth(b.a, b.b, x) * (1 - Smooth(b.c, b.d, x)); }

float Weight(const Mask& m, float x, float y, float h, float s, float v) {
    bool in = false;
    for (size_t i = 0; i < m.count && !in; i++)
        in = x >= m.rects[i].x0 && x < m.rects[i].x1 && y >= m.rects[i].y0 && y < m.rects[i].y1;
    for (size_t i = 0; i < m.out_count && in; i++)
        in = !(x >= m.out[i].x0 && x < m.out[i].x1 && y >= m.out[i].y0 && y < m.out[i].y1);
    if (!in) return 0;
    return InBand(m.hue, h) * InBand(m.sat, s) * InBand(m.val, v);
}

// gpu::RedrawFn: the texels (B, G, R, A) recoloured part by part, each part's weight and move of the texel as painted
void Recolour(int kind, std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    const Mask* masks = kind == kAtlas     ? kAtlasMasks
                        : kind == kEye     ? kEyeMasks
                        : kind == kHeist   ? kHeistMasks
                        : kind == kHelsing ? kHelsingMasks
                                           : kLidMasks;
    const size_t count = kind == kAtlas   ? std::size(kAtlasMasks)
                         : kind == kEye   ? std::size(kEyeMasks)
                         : kind == kHeist ? std::size(kHeistMasks)
                         : kind == kHelsing ? std::size(kHelsingMasks)
                                          : std::size(kLidMasks);
    Move moves[kParts];
    bool moved[kParts] = {};
    bool any_part = false;
    for (int p = 0; p < kParts; p++) {
        const uint32_t t = g_target[p].load(std::memory_order_relaxed);
        if (t == ~0u) continue;
        moves[p] = MoveOf(kGame[p], t);
        moved[p] = true;
    }
    for (size_t i = 0; i < count; i++) any_part |= moved[masks[i].part];
    if (!any_part) return;
    const float sx = 256.0f / float(w), sy = 256.0f / float(h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* t = &px[(size_t(y) * w + x) * 4];
            const float r = float(t[2]) / 255, g = float(t[1]) / 255, b = float(t[0]) / 255;
            const float mx = std::max({r, g, b}), mn = std::min({r, g, b}), d = mx - mn;
            float hue = d <= 0 ? 0 : mx == r ? std::fmod((g - b) / d + 6, 6.0f) : mx == g ? (b - r) / d + 2 : (r - g) / d + 4;
            hue *= 60;
            if (hue > 300) hue -= 360;
            const float sat = mx > 0 ? d / mx : 0;
            const float ax = (float(x) + 0.5f) * sx, ay = (float(y) + 0.5f) * sy;
            float weight[kParts] = {};
            float total = 0;
            for (size_t i = 0; i < count; i++) {
                const float wt = Weight(masks[i], ax, ay, hue, sat, mx);
                weight[masks[i].part] += wt;
                total += wt;
            }
            if (total <= 0) continue;
            // the weights of a texel shared by parts make at most its whole
            const float norm = total > 1 ? 1 / total : 1;
            const Lab c = ToLab(r, g, b);
            float out[3] = {r, g, b};
            bool any = false;
            for (int p = 0; p < kParts; p++) {
                const float wt = weight[p] * norm;
                if (wt <= 0 || !moved[p]) continue;
                any = true;
                const Move& mv = moves[p];
                const float na = (c.a * mv.cos_turn - c.b * mv.sin_turn) * mv.scale + mv.da;
                const float nb = (c.a * mv.sin_turn + c.b * mv.cos_turn) * mv.scale + mv.db;
                const std::array<float, 3> m = ToRgb({SoftRange(c.L + mv.dL), na, nb});
                const float src[3] = {r, g, b};
                for (int k = 0; k < 3; k++) out[k] += (m[size_t(k)] - src[k]) * wt;
            }
            if (!any) continue;
            t[2] = uint8_t(std::lround(std::clamp(out[0], 0.0f, 1.0f) * 255));
            t[1] = uint8_t(std::lround(std::clamp(out[1], 0.0f, 1.0f) * 255));
            t[0] = uint8_t(std::lround(std::clamp(out[2], 0.0f, 1.0f) * 255));
        }
}

// "#rrggbb" (the # optional) as 0xRRGGBB, ~0 for anything else ("" the game's)
uint32_t Parse(const std::string& s) {
    const char* p = s.c_str();
    if (*p == '#') p++;
    unsigned v = 0;
    int used = 0;
    if (std::strlen(p) != 6 || std::sscanf(p, "%6x%n", &v, &used) != 1 || used != 6) return ~0u;
    return v & 0xFFFFFF;
}

}  // namespace

uint32_t GameColor(Part p) { return kGame[p]; }

uint32_t Color(Part p) {
    const uint32_t v = Parse(g_color[p]);
    return v == ~0u ? kGame[p] : v;
}

void SetColor(Part p, uint32_t rgb) {
    rgb &= 0xFFFFFF;
    if (rgb == kGame[p]) {
        g_color[p].clear();
        return;
    }
    char text[8];
    std::snprintf(text, sizeof(text), "#%06x", rgb);
    g_color[p] = text;
}

void Apply() {
    std::lock_guard<std::mutex> lock(g_apply_lock);
    uint32_t want[kParts];
    bool changed = false;
    for (int p = 0; p < kParts; p++) {
        uint32_t v = g_on ? Parse(g_color[p]) : ~0u;
        if (v == kGame[p]) v = ~0u;
        want[p] = v;
        changed |= g_target[p].load(std::memory_order_relaxed) != v;
    }
    if (!changed) return;
    for (int p = 0; p < kParts; p++) g_target[p].store(want[p], std::memory_order_relaxed);
    // a texture with nothing to change is drawn as the game's, untouched
    bool needed[kKinds] = {false, want[kIris] != ~0u, want[kFur] != ~0u, false, false};
    for (int p = kHoodie; p <= kFurWhite; p++) needed[kAtlas] |= want[p] != ~0u;
    for (int p = kFur; p <= kFurWhite; p++) needed[kHeist] |= want[p] != ~0u;
    needed[kHelsing] = needed[kHeist];
    for (int k = 0; k < kKinds; k++) {
        if (needed[k] == g_registered[k]) continue;
        g_registered[k] = needed[k];
        for (const Texture& t : kTextures)
            if (t.kind == k) gpu::SetRedraw(t.key, needed[k] ? Recolour : nullptr, k);
    }
    gpu::RedrawAgain();
}

}  // namespace conker_colors
