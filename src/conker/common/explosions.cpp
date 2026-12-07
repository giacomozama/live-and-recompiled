// Explosions. A multiplayer blast (capture 222927_0, a rocket on the ground) is drawn as camera-facing quads, corners
// in level space some 250 units across, each showing one cell of a flipbook (the cell's UV on stage 0), blended
// additively (SRCALPHA, ONE), depth tested, no depth write:
// - the fire: Level\Multiplayer\Explosion2, DXT5 256x512, 4 columns by 8 rows of 64x64 frames of a pre-rendered
//   fireball, drawn by the particle program 6826C385E5175851 (the flamethrower's, the rocket trail's: v0 the corner in
//   level space, v2 its UV); four quads round the blast, each a frame of its own. The flipbook runs from the last cell
//   to the first (the bottom row a small white-hot ball, the top row a dim dying crescent);
// - the smoke: Level\Multiplayer\explosionSmoke, DXT5 128x256, 4 by 8 frames of 32x32, a program of its own.
// Both are found by their pack keys (tools/dump_textures.py's key column), the same in every package that holds them.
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
#include "common/explosions.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "gpu/draw.h"
#include "gpu/shaders.h"

bool explosions::g_on = false;

namespace {

constexpr uint64_t kFireKey = 0x5308e09bc79eed36ull;   // Level\Multiplayer\Explosion2
constexpr uint64_t kSmokeKey = 0x3ad62b8a6af96536ull;  // Level\Multiplayer\explosionSmoke
constexpr float kGridX = 4, kGridY = 8;
constexpr float kLife = 3.4f;       // seconds a blast is drawn
constexpr float kGameFire = 1.07f;  // seconds the game's 32 frames take (at 30 frames a second)
constexpr size_t kMaxBlasts = 8;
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

struct Quad {
    float c[3];
    float half;
    float age;  // 0 at the flipbook's first frame, 1 at its last
};
struct Blast {
    float c[3];
    float radius;
    float start;  // ShadingClock's
    float seed;
    float last;   // the last frame a quad of it was seen
};
std::vector<Quad> g_quads;  // this frame's, render thread
std::vector<Blast> g_blasts;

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

float Dist(const float* a, const float* b) {
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

// at each present: this frame's quads to the blasts they belong to, new blasts for the rest
void Frame() {
    const float now = gpu::ShadingClock();
    std::vector<bool> taken(g_quads.size(), false);
    for (size_t i = 0; i < g_quads.size(); i++)
        for (Blast& b : g_blasts)
            if (now - b.last < 0.5f && Dist(g_quads[i].c, b.c) < 2.5f * std::max(b.radius, g_quads[i].half)) {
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
        if (g_blasts.size() >= kMaxBlasts) g_blasts.erase(g_blasts.begin());
        g_blasts.push_back(b);
    }
    g_quads.clear();
    std::erase_if(g_blasts, [now](const Blast& b) { return now - b.start > kLife; });
}

// the sparks' paths, by blast seed and spark: a fixed hash
float Hash(float n) {
    uint32_t h = uint32_t(int32_t(n * 1013.0f)) * 0x9E3779B1u;
    h ^= h >> 15, h *= 0x85EBCA77u, h ^= h >> 13, h *= 0xC2B2AE3Du, h ^= h >> 16;
    return float(h >> 8) / float(1u << 24);
}

constexpr int kSparks = 24;         // a blast's
constexpr int kMaxSparks = 112;     // the pass's: two float4 each
constexpr uint32_t kSparkAt = 68;   // the first spark's float, past the count and the blasts (bl[16])

// a blast's sparks, each a hot fleck thrown out on a path of its own, slowed by the air and pulled down, as the
// streak it made over the last 0.05 s: placed on screen here (target pixels, as the pass's ScreenOf), the pass only
// drawing each over the pixels it crosses. view: b1's head (px, frame, vp, pr, pr2)
int AddSparks(float* out, int room, const float c[3], float R, float t, float seed, const float (*cam)[4],
              const float* view) {
    if (t > 1.4f || -c[2] < R * 0.3f) return 0;
    const float *px = view, *frame = view + 4, *vp = view + 8, *pr = view + 12, *pr2 = view + 16;
    float up[3] = {cam[0][1], cam[1][1], cam[2][1]};
    const float ul = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    const float scale = std::sqrt(cam[0][0] * cam[0][0] + cam[0][1] * cam[0][1] + cam[0][2] * cam[0][2]);
    if (ul <= 0 || scale <= 0) return 0;
    for (float& u : up) u /= ul;
    auto screen = [&](const float v[3], float& sx, float& sy) {
        const float w = -v[2];
        sx = ((pr[0] * v[0] + pr[1] * v[2] + pr[2]) / w * vp[0] + vp[2]) / frame[0] / px[0];
        sy = ((pr2[0] * v[1] + pr2[1] * v[2] + pr2[2]) / w * vp[1] + vp[3]) / frame[1] / px[1];
    };
    const float per_unit = std::fabs(pr[0] * vp[0]) / (frame[0] * px[0]);  // pixels a unit covers at distance 1
    const float width = 1.0f / px[0], height = 1.0f / px[1];
    constexpr float kDrag = 2.2f;
    int n = 0;
    for (int k = 0; k < kSparks && n < room; k++) {
        const float h = seed * 17.0f + float(k) * 7.13f;
        const float life = 0.3f + 1.0f * Hash(h + 1.1f);
        if (t > life) continue;
        const float z = Hash(h + 2.2f) * 1.5f - 0.5f, ang = Hash(h + 3.3f) * 6.2832f;
        const float rr = std::sqrt(std::max(1 - z * z, 0.0f));
        const float dl[3] = {rr * std::cos(ang), z, rr * std::sin(ang)};
        float dv[3];
        for (int r = 0; r < 3; r++) dv[r] = (cam[r][0] * dl[0] + cam[r][1] * dl[1] + cam[r][2] * dl[2]) / scale;
        const float speed = R * (2.5f + 4.5f * Hash(h + 4.4f));
        float p[2][3], sx[2], sy[2];
        const float ts[2] = {std::max(t - 0.05f, 0.0f), t};
        bool ok = true;
        for (int e = 0; e < 2; e++) {
            const float go = speed * (1 - std::exp(-kDrag * ts[e])) / kDrag, fall = -0.5f * R * 2.4f * ts[e] * ts[e];
            for (int r = 0; r < 3; r++) p[e][r] = c[r] + dv[r] * go + up[r] * fall;
            ok = ok && -p[e][2] > 1;
            if (ok) screen(p[e], sx[e], sy[e]);
        }
        if (!ok) continue;
        const float zm = -0.5f * (p[0][2] + p[1][2]);
        const float size = std::max(R * 0.01f * per_unit / zm, 0.8f);
        const float pad = size * 3;
        if (std::max(sx[0], sx[1]) < -pad || std::min(sx[0], sx[1]) > width + pad ||
            std::max(sy[0], sy[1]) < -pad || std::min(sy[0], sy[1]) > height + pad)
            continue;
        float* q = out + n * 8;
        q[0] = sx[0], q[1] = sy[0], q[2] = sx[1], q[3] = sy[1];
        q[4] = -p[0][2] - R * 0.05f, q[5] = -p[1][2] - R * 0.05f, q[6] = size, q[7] = 1 - t / life;
        n++;
    }
    return n;
}

// the pass's floats: (blasts, sparks, 0, 0), then per blast (its middle in view space, radius), (age, seed, 0, 0),
// nearest first, then from kSparkAt per spark (its streak's ends on screen), (their distances, less a margin, its
// width in pixels, its heat)
uint32_t Fill(float* p, const float (*cam)[4], const float* view) {
    if (g_blasts.empty()) return 0;
    const float now = gpu::ShadingClock();
    struct Seen {
        float v[3], radius, age, seed, dist;
    };
    std::vector<Seen> seen;
    for (const Blast& b : g_blasts) {
        Seen s{};
        for (int r = 0; r < 3; r++) s.v[r] = cam[r][0] * b.c[0] + cam[r][1] * b.c[1] + cam[r][2] * b.c[2] + cam[r][3];
        s.radius = b.radius;
        s.age = std::max(now - b.start, 0.0f);
        s.seed = b.seed;
        s.dist = std::sqrt(s.v[0] * s.v[0] + s.v[1] * s.v[1] + s.v[2] * s.v[2]);
        if (s.age < kLife) seen.push_back(s);
    }
    if (seen.empty()) return 0;
    std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return a.dist < b.dist; });
    p[0] = float(seen.size());
    for (size_t i = 0; i < seen.size(); i++) {
        float* q = p + 4 + i * 8;
        q[0] = seen[i].v[0], q[1] = seen[i].v[1], q[2] = seen[i].v[2], q[3] = seen[i].radius;
        q[4] = seen[i].age, q[5] = seen[i].seed;
    }
    int sparks = 0;
    for (const Seen& b : seen)
        sparks += AddSparks(p + kSparkAt + sparks * 8, kMaxSparks - sparks, b.v, b.radius, b.age, b.seed, cam, view);
    p[1] = float(sparks);
    return kSparkAt + uint32_t(sparks) * 8;
}

constexpr const char* kPass = R"(
cbuffer B : register(b1) {
    float4 px; float4 frame; float4 vp; float4 pr; float4 pr2;
    float4 cam[3];
    float4 clk;
    float4 head;
    float4 bl[16];
    float4 sp[224];
};
Texture2D a : register(t0);
Texture2D b : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
#define LIFE 3.4
#define NOISE_CELLS 16.0
#define STEPS 34
// value noise, one lattice cell a unit: read from the tiling noise volume (kNoiseCells cells across it)
Texture3D nz : register(t3);
SamplerState ws : register(s3);
float vnoise(float3 p) { return nz.SampleLevel(ws, p * (1.0 / NOISE_CELLS), 0).r; }
float fbm(float3 p, int oct) {
    float s = 0, w = 0.5, n = 0;
    for (int k = 0; k < oct; k++) {
        s += w * vnoise(p);
        n += w;
        p = p * 2.03 + float3(13.1, 7.7, 3.3);
        w *= 0.5;
    }
    return s / n;
}
// heat 0..1 to light: a dull red, orange, yellow, white
float3 glow(float t) {
    float3 c = float3(smoothstep(0.0, 0.3, t), smoothstep(0.15, 0.6, t), smoothstep(0.5, 0.95, t));
    return c * float3(1.0, 0.8, 0.6) * (t * 3.2);
}
float3 ToLevel(float3 v) { return mul(v, float3x3(cam[0].xyz, cam[1].xyz, cam[2].xyz)) / dot(cam[0].xyz, cam[0].xyz); }
float3 ToView(float3 l) { return mul(float3x3(cam[0].xyz, cam[1].xyz, cam[2].xyz), l) / length(cam[0].xyz); }
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
float2 ScreenOf(float3 v) {
    float w = -v.z;
    float2 clip = float2(pr.x * v.x + pr.y * v.z + pr.z, pr2.x * v.y + pr2.y * v.z + pr2.z);
    return (clip / w * vp.xy + vp.zw) / frame.xy;
}

// a blast's density at a point, in units of its ball's radius, in the level's frame; heat its temperature
struct Shape { float rb, rise, heat, fade; };
Shape ShapeOf(float R, float t) {
    Shape s;
    float grow = 1 - exp(-t * 7.0);
    s.rb = R * (0.4 + 0.6 * grow) + R * 0.12 * t;
    s.rise = R * 0.5 * t * t / (0.7 + t);
    s.heat = 1.1 * exp(-t * 1.25);
    s.fade = (1 - smoothstep(LIFE - 1.5, LIFE, t)) * smoothstep(0.0, 0.02, t);
    return s;
}
float Density(float3 q, float t, float seed, out float n) {
    float3 roll = float3(0, -t * 0.45, 0) + seed;
    float3 w = float3(fbm(q * 1.3 + roll + 1.7, 2), fbm(q * 1.3 + roll + 9.2, 2), fbm(q * 1.3 + roll + 4.4, 2)) - 0.5;
    float3 q2 = q + w * 0.7;
    n = fbm(q2 * 2.4 + roll * 1.5, 4);
    float d = length(q2 * float3(1, 0.9, 1));
    return saturate((1 - d + (n - 0.5) * 1.1) * 5);
}

// the pixel's ray (P(w) = o + dir * w at view distance w, dir unnormalized) and its surface's distance along it
void RayOf(float2 uv, out float3 o, out float3 dir, out float tmax, out float3 scene, out bool far) {
    float depth = b.SampleLevel(ps, uv, 0).r;
    far = depth >= 0.9999999;
    float2 s = (uv * frame.xy - vp.zw) / vp.xy;
    o = float3(-pr.z / pr.x, -pr2.z / pr2.x, 0);
    dir = float3((s.x + pr.y) / pr.x, (s.y + pr2.y) / pr2.x, -1);
    scene = 0;
    tmax = 1e9;
    if (!far) {
        scene = o + dir * ViewW(depth);
        tmax = length(scene - o);
    }
}

// the volumes along the pixel's ray, nearest blast first, front to back: (light, what shows through)
float4 volume(O i) : SV_Target {
    float3 o, dir, scene;
    float tmax;
    bool far;
    RayOf(i.uv, o, dir, tmax, scene, far);
    dir = normalize(dir);
    float3 up = normalize(float3(cam[0].y, cam[1].y, cam[2].y));
    float3 sun = normalize(ToView(float3(0.35, 1.0, 0.25)));
    float dither = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    int n = (int)head.x;
    float trans = 1;
    float3 light = 0;
    for (int k = 0; k < n; k++) {
        float3 c = bl[k * 2].xyz;
        float R = bl[k * 2].w, t = bl[k * 2 + 1].x, seed = bl[k * 2 + 1].y;
        Shape sh = ShapeOf(R, t);
        float3 cb = c + up * sh.rise;
        float rbound = sh.rb * 1.7;
        float3 oc = o - cb;
        float bq = dot(oc, dir), cq = dot(oc, oc) - rbound * rbound, disc = bq * bq - cq;
        if (disc <= 0) continue;
        float sq = sqrt(disc);
        float t0 = max(-bq - sq, 0), t1 = min(-bq + sq, tmax);
        if (t1 <= t0) continue;
        float dz = (t1 - t0) / STEPS;
        float ext = 9.0 / sh.rb * lerp(0.8, 1.3, saturate(t * 0.8));
        float3 ql = ToLevel(sun);
        for (int st = 0; st < STEPS; st++) {
            float tt = t0 + (st + dither) * dz;
            float3 x = o + dir * tt;
            float3 q = ToLevel(x - cb) / sh.rb;
            if (dot(q, q) > 2.9) continue;  // past where any billow reaches
            float nz;
            float dens = Density(q, t, seed, nz) * sh.fade;
            if (dens < 0.002) continue;
            float r = length(q);
            float temp = sh.heat * saturate(1.3 - r * 1.05 + (nz - 0.5) * 1.4);
            float3 e = glow(temp);
            // the volume's own shadow toward the sun, by two taps of its outline
            float s1 = saturate((1 - length(q + ql * 0.3) + (nz - 0.5) * 0.6) * 3.5);
            float s2 = saturate((1 - length(q + ql * 0.75) + (nz - 0.5) * 0.6) * 3.5);
            float shadow = exp(-(s1 * 0.35 + s2 * 0.5) * 12.0 * sh.fade);
            float3 soot = float3(0.42, 0.39, 0.36);
            float3 scatter = soot * (float3(0.12, 0.13, 0.16) + float3(1.1, 1.0, 0.88) * shadow)
                             + glow(sh.heat * 0.8) * 0.45 * saturate(1.1 - r);
            float sigma = dens * ext;
            float al = 1 - exp(-sigma * dz);
            light += trans * (scatter * al * (1 - saturate(temp * 1.5)) + e * sigma * dz * 1.1);
            trans *= 1 - al;
            if (trans < 0.005) break;
        }
        if (trans < 0.005) break;
    }
    return float4(light, trans);
}

Texture2D vol : register(t2);
// the view distance of the surface at uv, far for the sky
float DistAt(float2 uv) {
    float d = b.SampleLevel(ps, uv, 0).r;
    return d >= 0.9999999 ? 1e7 : ViewW(d);
}
// the volume's half size result at the pixel: its four nearest texels, each counted by how near the surface it was
// marched to lies to this pixel's, so a body in front of a blast keeps a clean edge
float4 Upsample(float2 uv, float w) {
    float2 g = uv * px.zw - 0.5;
    float2 b0 = floor(g), f = g - b0;
    float4 sum = 0;
    float wsum = 0;
    for (int k = 0; k < 4; k++) {
        float2 off = float2(k & 1, k >> 1);
        float2 q = clamp(b0 + off, 0, px.zw - 1);
        float zq = DistAt((q + 0.5) / px.zw);
        float wb = (off.x > 0 ? f.x : 1 - f.x) * (off.y > 0 ? f.y : 1 - f.y);
        float wd = 1 / (1e-3 + abs(zq - w) / max(w * 0.04, 1));
        float wt = wb * wd + 1e-6;
        sum += vol.Load(int3(q, 0)) * wt;
        wsum += wt;
    }
    return sum / wsum;
}


// the sparks over the pixel (light): their streaks placed by Fill, each hidden behind a nearer surface
float3 Sparks(float2 pix, float w) {
    float3 light = 0;
    int n = (int)head.y;
    for (int s = 0; s < n; s++) {
        float4 e = sp[s * 2], m = sp[s * 2 + 1];
        float pad = m.z * 3;
        if (any(pix < min(e.xy, e.zw) - pad) || any(pix > max(e.xy, e.zw) + pad)) continue;
        float2 ab = e.zw - e.xy;
        float f = saturate(dot(pix - e.xy, ab) / max(dot(ab, ab), 1e-4));
        float d = length(pix - e.xy - ab * f);
        if (lerp(m.x, m.y, f) > w) continue;
        light += glow(0.45 + 0.6 * m.w) * exp(-d * d / (m.z * m.z)) * m.w * (0.6 + f * 0.8);
    }
    return light;
}

float4 effect(O i) : SV_Target {
    float2 uv = i.uv;
    float3 o, dir, scene;
    float tmax;
    bool far;
    RayOf(uv, o, dir, tmax, scene, far);
    float w = far ? 1e7 : -scene.z;
    dir = normalize(dir);
    float3 up = normalize(float3(cam[0].y, cam[1].y, cam[2].y));
    int n = (int)head.x;

    // what lies behind, bent by the shockwaves and the heat, lit by the flashes
    float2 off = 0;
    float3 flash = 0, add = 0;
    float2 pix = uv / px.xy;
    float3 nrm = normalize(cross(ddy(scene), ddx(scene)) + float3(0, 0, 1e-6));
    if (dot(nrm, scene) > 0) nrm = -nrm;
    for (int k = 0; k < n; k++) {
        float3 c = bl[k * 2].xyz;
        float R = bl[k * 2].w, t = bl[k * 2 + 1].x;
        float tc = dot(c - o, dir);
        float dclose = length(c - o - dir * tc);
        float2 cuv = ScreenOf(c);
        float2 away = uv - cuv;
        float al = max(length(away), 1e-5);
        if (tmax > tc - R) {
            float rs = R * (0.4 + t * 10.0);
            float band = (dclose - rs) / (0.45 * R);
            float shock = exp(-band * band) * exp(-t * 4.0) * step(t, 0.7) * saturate(R * 3 / max(tc, 1));
            off += away / al * band * shock * 0.02;  // a lens round the ring: in ahead of it, out behind
            Shape sh = ShapeOf(R, t);
            float3 hc = c + up * (sh.rise + sh.rb * 0.6);
            float hd = length(hc - o - dir * dot(hc - o, dir)) / (sh.rb * 1.4);
            float haze = saturate(1 - hd) * smoothstep(0.0, 0.1, t) * exp(-t * 0.6) * sh.fade;
            float3 hn = float3(uv * frame.xy * 0.06, clk.x * 3.0 + k * 7.0);
            off += (float2(vnoise(hn), vnoise(hn + 31.7)) - 0.5) * haze * 0.008;
            // the fire's glare: a soft halo round the hot ball, as a lens blooms it
            float3 bc = c + up * sh.rise;
            float bd = length(bc - o - dir * dot(bc - o, dir)) / (sh.rb * 1.9);
            add += glow(sh.heat * 0.75) * 0.16 * exp(-bd * bd * 2.0) * sh.fade;
        }
        if (!far) {
            float3 to = c - scene;
            float dd = length(to);
            float att = saturate(1 - dd / (7 * R)) / (1 + (dd / (1.3 * R)) * (dd / (1.3 * R)));
            float lit = saturate(dot(nrm, to / max(dd, 1e-3))) * 0.8 + 0.2;
            float strength = exp(-t * 3.0) * smoothstep(0.0, 0.03, t) * 3.0;
            flash += float3(1.0, 0.55, 0.22) * strength * att * lit;
        }
    }
    add += Sparks(pix, w);
    float4 bg = a.SampleLevel(ls, uv + off, 0);
    bg.rgb += bg.rgb * flash;
    float4 v = Upsample(uv, w);
    return float4(bg.rgb * v.a + v.rgb + add * (0.4 + 0.6 * v.a), bg.a);
}
)";

}  // namespace

void explosions::Init() {
    gpu::g_program_shading.push_back({.on = &g_on, .post = kHidePost, .texture_key = kFireKey});
    gpu::g_program_shading.push_back({.on = &g_on, .post = kHidePost, .texture_key = kSmokeKey});
    gpu::g_texture_watch.push_back({.key = kFireKey, .seen = SeenFire, .frame = Frame, .regs = 0x5, .vertices = 4,
                                    .on = &g_on});
    MakeNoise();
    gpu::g_world_effect = {.on = &g_on, .hlsl = kPass, .fill = Fill, .noise = g_noise, .noise_size = kNoiseSize};
}
