#include "common/lighting.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "common/display.h"
#include "core/log.h"
#include "gpu/shaders.h"

#if __has_include(<SDL3/SDL.h>) && !defined(XBE_HEADLESS)
#include <SDL3/SDL.h>
#define EYE_IRIS_MAP 1
#endif

bool lighting::g_per_pixel;
uint32_t lighting::g_rim;
bool lighting::g_eyes;
lighting::EyeTuning lighting::g_eye;

namespace {

// The lit programs (69 shapes in the captures: Conker, the other characters, skinned and rigid props) work out two
// colors from the unit view space normal in a register of their own (R0, R2, R5, R6 or R10 so far) and the view space
// position: the room's ambient, a quadratic in the normal per channel, (n, 1) M (n, 1) with M c166..c169 for red,
// c170..c173 green and c174..c177 blue; and the key light, c180 times max(N.L, 0) toward c179 negated, less the blob
// shadows: groups of four blobs (c50..c53, and c54..c61 for the programs that take three groups), each strength / d^2
// from the position placed by c63..c65 and clipped where it lies above the blob. Most put the ambient in oD0, some
// times a scale from an input (an occlusion baked into the mesh), and the key light in oD1; a few put the sum of the
// two in oD0. The colors are then interpolated across each triangle, which the long ones of a tail or an arm show:
// the key light's edge and the blob shadows crawl along them as they move. The shading hands on the normal and the
// position instead and works both out again at each pixel. The program's own oD0 gives the ambient's scale. Registers
// are hardware order, D3D's + 96.
constexpr const char* kAmbientOf = "dot(float4(((R%d).xyzw).xyz, 1), ((c[166]).xyzw))";
constexpr const char* kKeyInD1 = "((c[180]).xyzz));\n        oD1.xyz = mr.xyz;";
constexpr const char* kKeyInD0 = "((c[180]).xyzz)) + ((";
constexpr const char* kThreeGroups = "c[157]";
constexpr const char* kOneGroup = "c[149]";
constexpr const char* kPlaced = "c[159]";
constexpr int kRegisters = 12;

constexpr const char* kFunctions = R"(
float3 LightAmbient(float3 n) {
    float4 q = float4(n, 1);
    return float3(dot(q, float4(dot(q, c[166]), dot(q, c[167]), dot(q, c[168]), dot(q, c[169]))),
                  dot(q, float4(dot(q, c[170]), dot(q, c[171]), dot(q, c[172]), dot(q, c[173]))),
                  dot(q, float4(dot(q, c[174]), dot(q, c[175]), dot(q, c[176]), dot(q, c[177]))));
}
// soft: the program's steps, spread at a vertex over its triangles, would lie as hard edged flat bands at each pixel.
// Each blob comes in across its own radius (sqrt of its strength, where it alone darkens fully) about the plane it
// clips at, and the sum of them darkens by a knee, (1 - b / 2)^2, that leaves 1 - b's slope at the light and reaches
// the dark flat. The ramp narrows toward the blob's axis, as wide as the distance from it (a cone about the blob)
// out to the radius: the same ramp everywhere put the lit side of a character's own blob, where the axis leaves the
// surface toward the light, a little inside it, and the s / d^2 that climbs without bound there darkened a spot in
// the middle of the lit side (Conker's forehead under its head's blob). Each blob's s / d^2 also stops at the dark
// flat before the ramp scales it.
float4 LightBlobRamp(float4 dz, float4 d2, float4 s) {
    float4 w = max(min(sqrt(d2), sqrt(abs(s))), 1e-4);
    return smoothstep(-w, w, dz);
}
float LightBlobs(float3 p, bool soft) {
    float4 q = float4(p, 1);
    float sx = dot(q, c[159]), sy = dot(q, c[160]), sz = dot(q, c[161]), b = 0;
    [unroll] for (int g = 0; g < LIGHT_GROUPS; g++) {
        float4 dx = c[146 + 4 * g] - sx, dy = c[147 + 4 * g] - sy, s = c[149 + 4 * g];
        float4 d2 = max(dx * dx + dy * dy, 1e-6), e = s / d2, dz = sz - c[148 + 4 * g];
        if (soft) b += dot(LightBlobRamp(dz, d2, s), clamp(e, -2, 2));
        else b += dot((float4)(dz >= 0), e);
    }
    return b;
}
float LightShadow(float b, bool soft) {
    float k = saturate(1 - 0.5 * b);
    return soft ? k * k : saturate(1 - b);
}
float3 LightKey(float3 n, float3 p, bool soft) {
    return c[180].xyz * max(dot(n, -c[179].xyz), 0) * LightShadow(LightBlobs(p, soft), soft);
}
// rim light (lighting::g_rim, r its share): a Fresnel edge, (1 - N.E)^3, where the surface turns away from the eye e.
// It takes the room's ambient a, so it glows in the room's own color, and the key light, on the edges turned toward
// it and most when it lies behind the subject; the key's part is shadowed as the key is (sh)
float3 LightRim(float3 n, float3 e, float3 a, float sh, float r) {
    float f = 1 - saturate(dot(n, e));
    f *= f * f;
    float3 l = normalize(-c[179].xyz);
    float side = saturate(0.5 + 0.5 * dot(n, l)), back = saturate(-dot(l, e));
    return r * f * (0.6 * a + c[180].xyz * side * (0.4 + 0.6 * back) * sh);
}
// the scale the program put on the ambient a to make d
float LightScale(float3 d, float3 a) { return clamp(dot(d, a) / max(dot(a, a), 1e-8), 0, 4); }
)";

// x0: the normal and the ambient's scale; x1: the position. oPos undone for it as the fur's shading does
constexpr const char* kVs = R"(    {
        float w = oPos.w, z = -w;
        float2 clip = (oPos.xy - c[59].xy) * w / c[58].xy;
        float3 p = float3((clip.x - c[99].z * z - c[99].w) / c[99].x, (clip.y - c[100].z * z - c[100].w) / c[100].y, z);
        float3 n = R%d.xyz;
        o.x0 = float4(n, LightScale(oD0.rgb%s, LightAmbient(n)));
        o.x1 = float4(p, 0);
    })";

// the colors again at the pixel: the back faces of a two sided draw keep the back colors the program left them
constexpr const char* kPs = R"({
    float nl = length(i.x0.xyz);
    if ((!PS_TWO_SIDED || front) && nl > 1e-6) {
        float3 n = i.x0.xyz / nl, a = i.x0.w * LightAmbient(n);
        float sh = LightShadow(LightBlobs(i.x1.xyz, true), true);
        float3 k = c[180].xyz * max(dot(n, -c[179].xyz), 0) * sh;
        if (xc.w > 0) a += LightRim(n, normalize(-i.x1.xyz), a, sh, xc.w);
%s
    }
})";
constexpr const char* kPsKeyInD1 = "        v0.rgb = saturate(a);\n        if (misc.w != 0) v1.rgb = saturate(k);";
constexpr const char* kPsKeyInD0 = "        v0.rgb = saturate(a + k);";

// A character's eyes (Conker's in F3 captures 115303_0, draws 0269/0270, and 173944_0, 0279/0280): one lit draw each,
// six combiner stages over three textures, each by a coordinate set of its own: stage 1 takes the iris (128x128, a
// blue iris and black pupil on white, the eye looking about by its coordinates), stage 2 lays the catchlights over it
// by their alpha (a white texture whose alpha is two painted dots), stage 3 the lid by its alpha (the fur's orange,
// alpha 0 with the eye open), stage 4 lights that by v0 (the ambient and the key light, stage 0's), stage 5 scales it
// by c0 times 4. The textures have one level and no anisotropy: at 1440p the iris goes some three texels to a pixel
// in play, and the pupil's edge and the catchlights crawl as the eye moves; in a close-up it is magnified, soft. And
// the catchlights, the room reflected in the eye, are lit as the iris is, grey in the shade. The match: each stage's
// four inputs' registers and channels (their mapping left out), and c0 one per stage (pc[10] is stage 5's).
constexpr uint32_t kEyeInputs[6] = {0, 0x09000000, 0x1A0A0C1A, 0x1B0B0C1B, 0x040C0000, 0x0C010000};
constexpr uint32_t kInputRegs = 0x1F1F1F1F;

uint32_t EyeVariant(const gpu::PixelKey& k) {
    if (!k.programmable || (k.count & 0xFF) != 6 || !((k.count >> 8) & 0x10)) return 0;
    for (int st = 1; st < 6; st++)
        if ((k.rgb_in[st] & kInputRegs) != kEyeInputs[st]) return 0;
    return 1;
}

// After the stages (xc.x the setting) the eye is drawn again, true to the game's look (a flat cartoon blue on clean
// white, its painted catchlights) but sharp at any size and alive to the light. The iris texture's coordinates place
// it (Conker's: the iris an ellipse about (0.508, 0.492), radii 0.219 x 0.344, measured off the texture, scaled by
// eye_iris_width and eye_iris_height, its colors and the white's ball staying the texture's size; the pupil
// 0.4 x 0.6 of it, as the game draws it: the texture's dark reaches past that into the iris's inner edge), the
// iris's colors are the texture's own along each ray from the middle, and the eye's frame (T along u, B along v)
// comes from the position's and the coordinates' derivatives, turned by the side the normal lies on (ddy runs down
// the screen, view space y up: unturned, the frame came out mirrored, the cornea a dent, the crescent on the lit side
// and the brow's shade under the eye). The eye is a ball of its own about the iris (its normal tilted 0.4 per iris
// radius off the mesh's): the mesh's normals follow the head's curve in toward the snout, and the white rounded off
// by them leaned the eye toward the nose.
// - The pupil narrows a little in bright light (to 0.94) and widens a little in the shade (to 1.06), by the light
//   the character stands in, the same in both eyes: the room's ambient toward the camera and the key light's color,
//   not the light on the eye's own surface (by that the eyes went apart, and down to 0.55 the tall pupil was a
//   snake's slit). It narrows more along its height than across; it breathes a little over time (eye_pupil_reaction,
//   0 the game's size; eye_pupil_width and eye_pupil_height scale it, on the texture's scale, whatever the iris's).
//   Its edge and the iris's are a pixel soft whatever the size.
// - The iris lies under a clear cornea, shifting a little against the eye's surface seen from aside (eye_depth);
//   its structure from the iris map (eye_iris.png, tools/graphics/iris_map.py: fiber bundles, crypts, the collarette, furrows,
//   the pupil's ruff, as an ocularist paints them), 4096 round by 1024 across in polar form, its levels by the pixel's
//   span (EyeField), so a close-up has a texel or more a pixel where the game's texture of 128 had a smudge; a faint
//   lighter ring about the pupil (eye_iris_detail the map's strength).
//   Stronger, with the white cream and shaded, it read as another, realistic eye rather than the game's.
// - The key light, entering the cornea from one side, lights the iris's far side as a soft crescent in the key's
//   color, gone in shadow (eye_crescent).
// - The cornea, a dome over the iris (height (1 - r^2 / 1.25^2)^2, its slope gone smoothly at 1.25 iris radii: a
//   dome cut off sharper ringed the white with the lights' arcs), mirrors the key light as a sharp spot where it
//   lines up and the room's ambient toward the reflected ray at grazing angles (eye_sparkle, eye_reflection).
// - The white is rounded off a little where the ball turns from the camera, and its top shaded a little as the brow
//   would (eye_roundness).
// The painted catchlights (stage 2) laid over as the game lays them (eye_catchlights their strength), the lid (stage
// 3) too. The tuning comes in xs (EyeFill), a draw's constants, so the F1 menu's sliders apply live.
constexpr const char* kEyePs = R"(#if PS_VARIANT == 1 && !DEPTH_PASS
{
    float2 euv = tc1.xy / tc1.w + texsize[1].zw;
    float2 eux = ddx(euv), euy = ddy(euv);
    float3 ep = i.x1.xyz, epx = ddx(ep), epy = ddy(ep);
    if (xc.x > 0) {
        const float2 C = float2(0.508, 0.492), R0 = float2(0.219, 0.344);
        float2 iz = max(xs[2].zw, 0.05), R = R0 * iz;
        float nl = length(i.x0.xyz);
        float3 N = nl > 1e-6 ? i.x0.xyz / nl : float3(0, 0, 1);
        float3 V = normalize(-ep);
        float2 e_pre = (euv - C) / R0;
        float3 q2 = cross(epy, N), q1 = cross(N, epx);
        float3 T = q2 * eux.x + q1 * euy.x, B = q2 * eux.y + q1 * euy.y;
        float hand = dot(N, cross(epx, epy)) < 0 ? -1 : 1;
        T *= hand * rsqrt(max(dot(T, T), 1e-30));
        B *= hand * rsqrt(max(dot(B, B), 1e-30));
        float3 tilt = T * e_pre.x + B * e_pre.y;
        float2 e = e_pre / iz;
        float pe = max(length(eux / R), length(euy / R)) + 1e-5;
        float3 Vt = float3(dot(V, T), dot(V, B), dot(V, N));
        float3 L = normalize(-c[179].xyz);
        float3 Lt = float3(dot(L, T), dot(L, B), dot(L, N));
        float sh = LightShadow(LightBlobs(ep, true), true);
        float3 k = pc[10].rgb * 4;
        float3 keyq = c[180].xyz * sh * t0.rgb;
        float3 lit = saturate(v0.rgb);

        // the pupil by the light the character stands in, the same for both eyes
        float3 around = saturate(LightAmbient(float3(0, 0, 1)) + 0.6 * c[180].xyz) * k;
        float light = dot(around, float3(0.3, 0.59, 0.11));
        float dil = 1 + xs[0].z * (0.06 * (1 - smoothstep(0.1, 0.45, light)) - 0.06 * smoothstep(0.55, 1.0, light));
        dil *= 1 + xs[0].z * (0.012 * sin(xc.y * 1.3) + 0.008 * sin(xc.y * 3.1 + 1.7));
        float2 P = min(float2(0.4, 0.6) * xs[0].xy / iz * float2(lerp(1, dil, 0.6), dil), 0.88);

        // the iris under the cornea
        float re = length(e);
        float inside = 1 - smoothstep(1.0, 1.3, re);
        float2 er = e - Vt.xy / max(Vt.z, 0.35) * 0.12 * xs[1].x * inside;
        float r = length(er);
        float2 dir = er / max(r, 1e-4);
        float rp = length(er / P);
        float rpe = r / max(rp, 1e-4);
        float ri = saturate((r - rpe) / max(1 - rpe, 1e-3));
        // across the iris as the map and the texture have it: their inner ring (the pupillary zone, inside the
        // collarette at 0.3), eye_ring_tuck of it tucked under the pupil and what shows narrowed or widened to
        // eye_inner_ring of the iris, the rest stretched to fill
        float cz = clamp(0.3 * xs[3].x, 0.03, 0.9), s0 = 0.3 * saturate(xs[3].z);
        float ra = ri < cz ? lerp(s0, 0.3, ri / cz) : 0.3 + (ri - cz) / (1 - cz) * 0.7;
        // the texture's colors along the ray, smoothed across it (its painted streaks, magnified, were smudges)
        float3 ic = 0;
        [unroll] for (int j = -1; j <= 1; j++) {
            float cs = cos(0.12 * j), sn = sin(0.12 * j);
            float2 d = float2(dir.x * cs - dir.y * sn, dir.x * sn + dir.y * cs);
            ic += tex1.SampleLevel(smp1, C + d * R0 * lerp(0.52, 0.95, ra), 0).rgb / 3;
        }
        // the iris map: round it, across it from the pupil's edge; its levels by how far a pixel spans (the angle's
        // step back across its seam taken off)
        float a01 = atan2(dir.y, dir.x) / 6.2831853 + 0.5;
        float2 gx = float2(ddx(a01), ddx(ra)), gy = float2(ddy(a01), ddy(ra));
        gx.x -= round(gx.x);
        gy.x -= round(gy.x);
        float tone = xfield.SampleGrad(xfield_smp, float2(a01, ra), gx, gy) * 2;
        float inner = 1 - smoothstep(0.22, 0.38, ra);
        ic = lerp(ic, ic * 1.06 + float3(0.02, 0.018, 0.01), inner * 0.5 * saturate(xs[0].w));
        ic *= max(1 + (tone - 1) * xs[0].w, 0.05) * xs[3].y;
        // the pupil's dark rim, tucked under with the ring, drawn again at its edge
        ic *= 1 - 0.35 * saturate(s0 / 0.06) * (1 - smoothstep(0, 0.05, ri)) * saturate(xs[0].w);
        ic *= lerp(1, 0.75, smoothstep(0.85, 1.0, r));
        float caust = 0, ll = length(Lt.xy);
        if (ll > 1e-3) {
            caust = saturate(dot(dir, -Lt.xy / ll));
            caust *= caust * smoothstep(0.25, 0.95, ri) * saturate(ll * 2) * saturate(Lt.z + 0.5) * 0.6 * xs[1].y;
        }
        float aap = pe / min(P.x, P.y) * 1.2;
        float pm = 1 - smoothstep(1 - aap, 1 + aap, rp);
        float im = 1 - smoothstep(1 - 1.5 * pe - 0.04, 1 + 1.5 * pe, r);

        // the white, rounded off and shaded under the brow
        float3 Nb = normalize(N + tilt * 0.4);
        float facing = saturate(dot(Nb, V));
        float rounded = lerp(1 - 0.12 * xs[2].x, 1, smoothstep(0.35, 0.9, facing));
        float up = dot(tilt, float3(0, 1, 0));
        float brow = lerp(1, 1 - 0.1 * xs[2].x, smoothstep(0.6, 1.6, up));
        float warm = saturate((1 - facing) * 0.2 * xs[2].x);
        float3 sclera = lerp(float3(0.97, 0.97, 0.98), float3(0.97, 0.9, 0.88), warm) * rounded;
        float3 iris = ic * (lit + keyq * caust * 2.5);
        float3 col = lerp(sclera * lit, lerp(iris, 0.03 * lit, pm), im) * brow;
        col = lerp(col, lit * t2.rgb, saturate(t2.a * xs[2].y));
        col = saturate(col) * k;

        // the cornea's lights
        float3 Nc = normalize(N + tilt * (0.4 + 0.94 * saturate(1 - re * re / 1.5625)));
        float nh = saturate(dot(Nc, normalize(L + V)));
        float3 keys = keyq * k * saturate(dot(N, L) * 4 + 0.5);
        col += keys * (pow(nh, 600) * 3 + pow(nh, 60) * 0.1) * xs[1].z;
        float fr = 0.04 + 0.96 * pow(1 - saturate(dot(Nc, V)), 5);
        col += saturate(i.x0.w * LightAmbient(reflect(-V, Nc))) * k * fr * 0.35 * xs[1].w;

        // the lid as the game lays it
        col = lerp(col, saturate(lit * t3.rgb) * k, t3.a);
        r0.rgb = saturate(col);
    }
}
#endif
)";

// xs[0]: pupil width, pupil height, pupil reaction, iris detail; xs[1]: depth, crescent, sparkle, reflection; xs[2]:
// roundness, catchlights, iris width, iris height; xs[3]: inner ring, iris brightness, ring tuck: lighting::g_eye's
// percents as shares
void EyeFill(float (*xs)[4], const float*) {
    const lighting::EyeTuning& t = lighting::g_eye;
    auto f = [](uint32_t v) { return float(v) / 100.0f; };
    xs[0][0] = f(t.pupil_width), xs[0][1] = f(t.pupil_height);
    xs[0][2] = f(t.pupil_reaction), xs[0][3] = f(t.iris_detail);
    xs[1][0] = f(t.depth), xs[1][1] = f(t.caustic), xs[1][2] = f(t.sparkle), xs[1][3] = f(t.reflection);
    xs[2][0] = f(t.roundness), xs[2][1] = f(t.catchlights), xs[2][2] = f(t.iris_width), xs[2][3] = f(t.iris_height);
    xs[3][0] = f(t.inner_ring), xs[3][1] = f(t.iris_brightness), xs[3][2] = f(t.ring_tuck);
}

#ifdef EYE_IRIS_MAP
const uint8_t kIrisPng[] = {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#embed "eye_iris.png"
#pragma clang diagnostic pop
};
#endif

// the iris map's texels, half the tone a byte, and its levels after, each a 2 x 2 average of the one before (to 4
// across)
struct IrisMap {
    std::vector<uint8_t> texels;
    uint32_t w = 0, h = 0, levels = 0;
};

IrisMap DecodeIris() {
    IrisMap m;
#ifdef EYE_IRIS_MAP
    SDL_Surface* loaded = SDL_LoadPNG_IO(SDL_IOFromConstMem(kIrisPng, sizeof(kIrisPng)), true);
    SDL_Surface* rgba = loaded ? SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_ABGR8888) : nullptr;  // R first in memory
    if (loaded) SDL_DestroySurface(loaded);
    if (!rgba) {
        LOGR("eyes: the iris map does not decode: %s", SDL_GetError());
        return m;
    }
    m.w = uint32_t(rgba->w), m.h = uint32_t(rgba->h);
    m.texels.resize(size_t(m.w) * m.h);
    for (uint32_t y = 0; y < m.h; y++) {
        const uint8_t* row = static_cast<const uint8_t*>(rgba->pixels) + size_t(y) * size_t(rgba->pitch);
        for (uint32_t x = 0; x < m.w; x++) m.texels[size_t(y) * m.w + x] = row[x * 4];
    }
    SDL_DestroySurface(rgba);
    m.levels = 1;
    size_t at = 0;
    for (uint32_t w = m.w, h = m.h; w >= 2 && h >= 8 && m.levels < 16; w /= 2, h /= 2, m.levels++) {
        const size_t next = at + size_t(w) * h;
        m.texels.resize(next + size_t(w / 2) * (h / 2));
        const uint8_t* a = &m.texels[at];
        uint8_t* b = &m.texels[next];
        for (uint32_t y = 0; y < h / 2; y++)
            for (uint32_t x = 0; x < w / 2; x++) {
                const uint8_t* q = a + size_t(2 * y) * w + 2 * x;
                b[size_t(y) * (w / 2) + x] = uint8_t((q[0] + q[1] + q[w] + q[w + 1] + 2) / 4);
            }
        at = next;
    }
#else
    LOGR("eyes: built without SDL, so no iris map (the irises draw black)");
#endif
    return m;
}

// the eyes' field: the iris map, x wrapping round the iris; decoded the first time the eyes are drawn
gpu::ShadingField EyeField() {
    if (!lighting::g_eyes) return {};
    static const IrisMap m = DecodeIris();
    if (m.texels.empty()) return {};
    return {.w = m.w, .h = m.h, .version = 1, .levels = m.levels, .unorm = m.texels.data(), .wrap_x = true};
}

// the entries' text, kept for the pointers they hand the renderer
std::deque<std::string> g_text;

const char* Keep(std::string s) { return g_text.emplace_back(std::move(s)).c_str(); }

std::string Format(const char* fmt, int r, const char* s) {
    char buf[1024];
    snprintf(buf, sizeof(buf), fmt, r, s);
    return buf;
}

}  // namespace

// The three groups' shapes go first: their programs read c[149] too. The view the shading undoes oPos by is the
// ambient occlusion's and the motion blur's too, the blur's camera handed over by display::SendCamera.
void lighting::Init() {
    gpu::g_view_constants = {.viewport = 58, .projection = 99, .camera = int(display::kCameraRegister),
                             .shell = 156};  // c60
    struct Shape {
        int groups;
        bool key_in_d0;
    };
    for (Shape sh : {Shape{3, true}, Shape{3, false}, Shape{1, false}}) {
        const char* functions = Keep("static const int LIGHT_GROUPS = " + std::to_string(sh.groups) + ";\n" + kFunctions);
        std::string ps = kPs;
        ps.replace(ps.find("%s"), 2, sh.key_in_d0 ? kPsKeyInD0 : kPsKeyInD1);
        const char* pre = Keep(ps);
        const char* eye = kEyePs;
        for (int r = 0; r < kRegisters; r++) {
            gpu::g_program_shading.push_back({
                .match = Keep(Format(kAmbientOf, r, "")),
                .on = &g_per_pixel,
                .vs = Keep(Format(kVs, r, sh.key_in_d0 ? " - LightKey(n, p, false)" : "")),
                .ps = eye,
                .fill = EyeFill,
                .field = EyeField,
                .functions = functions,
                .also = {sh.key_in_d0 ? kKeyInD0 : kKeyInD1, sh.groups == 3 ? kThreeGroups : kOneGroup, kPlaced},
                .pre = pre,
                .plain = true,
                .level = &g_rim,
                .flag = &g_eyes,
                .variant = EyeVariant,
            });
        }
    }
}
