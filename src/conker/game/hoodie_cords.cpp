// Conker's hoodie cords as ropes: they swing, trail and settle as he moves instead of staying painted to his chest.
//
// The two cords (with their toggles) are tubes of their own in his body piece (8574 indices, the atlas's braided rope
// strip, about 70 vertices each), skinned to the piece's palette slot 0 like the hoodie around them, so the game moves
// them rigidly with his chest. Here each is a chain of kSegments bones of its own: the first time the piece draws its
// cord vertices are weighted (two bones each, blended across the joints, as the body program skins: index v1.xy,
// weight v2.xy, matrix rows at c[v1 + 108]) to matrices this file puts in vertex constants no program of the game
// reads (kRegBase on, hardware order). The program skins with them as with its own bones, so the depth, shadow and
// motion passes and frame interpolation all take the cords as they draw.
//
// Each cord is a Verlet rope in the world: its top pinned where the hood's eyelet is (slot 0's bone), gravity, air
// drag, length and a little stiffness, and kept out of his chest by the cord's own modelled shape (in the bone's
// space, nothing behind it toward his body). Its segments' matrices are the slot's palette matrix (the bone times the
// draw's view, rows at c12..c14) times a turn of the modelled segment onto the rope's, so every view of him (the main
// one, the light's for his shadow) draws the same rope. It steps by the game's 60 Hz ticks, once a frame.
//
// Which bone slot 0 is: a palette node (ndMtxArray, through 0x3EF650) writes each bone times the view into a ring, 64 bytes
// an entry, transposed (its first three rows are a slot's three registers), for its pieces to take slices of; each run
// is kept here (the ring, its table of bone numbers [node+0x30] 8 bytes an entry, count [node+0x34], and the bones
// [0x81BD80], world matrices, 64 bytes, row vectors). The draw's slot 0 rows are found among the entries, which names
// the bone. The bones map the program's positions (the shorts times 1/32, c[145] or c[144]) to the world.
//
// The zipper pull (its plate; the loop it hangs from stays on the hood) gets a bone of its own the same way, a weight
// on a hinge across his chest that bounces off it.
//
// Settings hoodie_physics (cords::g_on, Tweaks). XBE_CORDS=0 leaves the cords as the game draws them whatever the
// setting. XBE_CORDS_TRACE=1: a line a second (meshes found, bone found, the ropes' sag, his fall in a jump).
#include "cpu/x86_ops.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "common/display.h"
#include "common/hoodie_cords.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/interp.h"
#include "gpu/state.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"

namespace {

constexpr int kSegments = 6;
constexpr int kCords = 2;
constexpr uint32_t kRegBase = 20;     // hardware order: D3D c-76 on, 3 a bone, kCords * kSegments bones (to c-41)
constexpr uint32_t kPaletteReg = 108;  // the programs' c[a0 + 108]: D3D c12
constexpr float kPosScale = 1.0f / 32.0f;  // the programs' position scale (c[145].x in the main pass, c[144].x shadow)
// the rope strip of the atlas, in the texcoord shorts (1/16384 of the texture): 170..320 x 720..760 of 1024
constexpr int kStripU0 = 170 * 16, kStripU1 = 320 * 16, kStripV0 = 720 * 16, kStripV1 = 760 * 16;
// the zipper pull's plate on the atlas: 20..75 x 455..515 of 1024 (its loop, the slider's pin, stays on the hood)
constexpr int kTabU0 = 20 * 16, kTabU1 = 75 * 16, kTabV0 = 455 * 16, kTabV1 = 515 * 16;
constexpr uint32_t kTabReg = 12;  // hardware order: D3D c-84..c-82, the pull's own bone

// the rope (world units: Conker is ~56 tall)
constexpr float kGravity = 2000.0f;  // units/s^2: about Conker's own in a jump (traced 1750..2050)
constexpr float kDrag = 5.0f;        // velocity lost a second, as a rate
constexpr float kStiff = 0.15f;      // resistance to folding: each pass's pull of every second joint apart
constexpr float kTabDrag = 0.5f;     // the zipper pull's air drag: a metal pull barely feels the air
constexpr float kTabBounce = 0.5f;   // the share of its speed into his chest it bounces back out with
// how far the pull turns out from hanging as modelled, radians (~150 degrees): over the top, lying on his chest above
// the hinge (straight up, ~161 degrees, it touches). Not a stop short of that: lying on his back, gravity points past
// any such stop (~-109 degrees, into his chest and toward his head), so a landing's bounce left the pull held there
// standing up from his chest
constexpr float kTabMaxTurn = 2.62f;
constexpr float kTabStopBounce = 0.2f;  // the share of its speed into his chest above it bounces back with
constexpr uint32_t kTypePos = 0x35, kTypeIndex = 0x45, kTypeWeight = 0x44, kTypeUv = 0x25;
constexpr uint32_t kResData = 4;  // a resource header's data address (physical)

// the ndMtxArray runs
constexpr uint32_t kBoneMats = 0x81BD80, kPaletteRings = 0x81DEF0, kPaletteLevel = 0x84B80C, kPaletteRingStride = 0x90;

// XBE_CORDS=0 (the cords left as the game draws them) and XBE_CORDS_TRACE, read once
struct Startup {
    bool on = true;
    bool trace = false;
};

const Startup& Tune() {
    static const Startup t = [] {
        Startup r;
        const char* on = diag::Env("XBE_CORDS");
        r.on = !(on && *on == '0');
        const char* tr = diag::Env("XBE_CORDS_TRACE");
        r.trace = tr && *tr && *tr != '0';
        return r;
    }();
    return t;
}

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Len(V3 a) { return std::sqrt(Dot(a, a)); }

// a bone's placing, column form: world = a * model + t (model: the program's positions, shorts times kPosScale)
struct Frame {
    float a[3][3]{};
    V3 t;
    V3 Apply(V3 m) const {
        return {a[0][0] * m.x + a[0][1] * m.y + a[0][2] * m.z + t.x, a[1][0] * m.x + a[1][1] * m.y + a[1][2] * m.z + t.y,
                a[2][0] * m.x + a[2][1] * m.y + a[2][2] * m.z + t.z};
    }
};

// the inverse of f's 3x3 (false when it has none)
bool Invert(const Frame& f, float inv[3][3]) {
    const auto& m = f.a;
    const float c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2],
                c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    const float det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) return false;
    const float r = 1.0f / det;
    inv[0][0] = c00 * r;
    inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * r;
    inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * r;
    inv[1][0] = c01 * r;
    inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * r;
    inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * r;
    inv[2][0] = c02 * r;
    inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * r;
    inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * r;
    return true;
}

V3 Mul(const float m[3][3], V3 v) {
    return {m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z, m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z,
            m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z};
}

// the world point at model m by f, and back
V3 ToModel(const Frame& f, const float inv[3][3], V3 w) { return Mul(inv, w - f.t); }

// a bone matrix from the guest (64 bytes, row vectors: x * M) as a Frame
bool ReadBone(uint32_t at, Frame& f) {
    float m[4][4];
    std::memcpy(m, kernel::g_base + at, sizeof(m));
    for (auto& row : m)
        for (float v : row)
            if (!std::isfinite(v)) return false;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) f.a[i][j] = m[j][i];
    f.t = {m[3][0], m[3][1], m[3][2]};
    return true;
}

Frame Lerp(const Frame& p, const Frame& q, float s) {
    Frame r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r.a[i][j] = p.a[i][j] + (q.a[i][j] - p.a[i][j]) * s;
    r.t = p.t + (q.t - p.t) * s;
    return r;
}

// the turn taking unit u onto unit v by the shortest way (column form)
void TurnOnto(V3 u, V3 v, float r[3][3]) {
    const V3 ax = Cross(u, v);
    const float c = Dot(u, v), s = Len(ax);
    if (s < 1e-6f) {
        // the same way: none; the opposite way: half a turn about some axis across u
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) r[i][j] = i == j ? 1.0f : 0.0f;
        if (c > 0) return;
        V3 p = std::fabs(u.x) < 0.9f ? Cross(u, {1, 0, 0}) : Cross(u, {0, 1, 0});
        p = p * (1.0f / Len(p));
        const float q[3] = {p.x, p.y, p.z};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) r[i][j] = 2.0f * q[i] * q[j] - (i == j ? 1.0f : 0.0f);
        return;
    }
    const V3 k = ax * (1.0f / s);
    const float t = 1.0f - c;
    r[0][0] = t * k.x * k.x + c;
    r[0][1] = t * k.x * k.y - s * k.z;
    r[0][2] = t * k.x * k.z + s * k.y;
    r[1][0] = t * k.x * k.y + s * k.z;
    r[1][1] = t * k.y * k.y + c;
    r[1][2] = t * k.y * k.z - s * k.x;
    r[2][0] = t * k.x * k.z - s * k.y;
    r[2][1] = t * k.y * k.z + s * k.x;
    r[2][2] = t * k.z * k.z + c;
}

// one cord as modelled
struct Cord {
    std::vector<uint32_t> verts;  // its vertex numbers in the piece's streams
    // per vertex: its two bones (a0, relative to kPaletteReg) and the first one's weight (the second takes the rest)
    std::vector<int16_t> ia, ib;
    std::vector<uint8_t> w0;
    size_t check = 0;  // a vertex on the last segment: patched when its first bone is that one's
    V3 rest[kSegments + 1];         // the chain's joints, model space (program units)
};

// a vertex buffer seen in a draw: the body piece with the cords, or not
struct Mesh {
    uint32_t key = 0;  // the position stream's guest address
    bool cords = false;
    bool patched = false;  // its cords weighted to the ropes (then every draw of it needs their matrices)
    uint32_t anchor = 0;  // the a0 of the cords' top (slot 0: 0)
    Cord cord[kCords];
    uint32_t index_at = 0, index_stride = 0, weight_at = 0, weight_stride = 0;  // v1 and v2 streams, guest addresses
    // the zipper pull: its plate's vertices, turning about the model's x through pivot (the top of the plate, where
    // the slider's loop goes through it), its middle at mid as modelled
    std::vector<uint32_t> tab;
    V3 pivot, mid;
};
std::unordered_map<uint32_t, Mesh> g_meshes;  // by key

// a palette node's run (ndMtxArray)
struct Palette {
    uint32_t ring = 0, table = 0, count = 0, mats = 0;
};
constexpr size_t kPaletteRuns = 512;
std::array<Palette, kPaletteRuns> g_palettes{};
size_t g_palette_next = 0;

// a rope's state, per drawn instance (by its anchor bone's address)
struct Rope {
    uint32_t bone = 0;
    uint32_t tick = 0;
    bool live = false;
    Frame anchor;  // the bone at the last step
    float vy = 0;    // its vertical speed over the last step, units/s (XBE_CORDS_TRACE)
    bool vy_known = false;
    V3 x[kCords][kSegments + 1], prev[kCords][kSegments + 1];
    // the modelled lengths in the world (the bones scale the model: Conker's by a half), from the reset
    float len[kCords][kSegments]{}, bend[kCords][kSegments - 1]{};
    V3 tab, tab_prev;  // the zipper pull's middle, a weight on its hinge
    V3 tab_rest;       // where the chest held it as modelled at the last substep (the chest's own speed there)
    bool tab_rest_known = false;
    float tab_len = 0;
};
std::array<Rope, 4> g_ropes{};

struct TraceCounts {
    uint32_t draws = 0, found = 0, stepped = 0;
    float sag = 0;  // the first rope's bottom joint off its modelled place, world units
    std::vector<float> fall;  // the anchor's vertical accelerations below -100 units/s^2 (a jump's airtime: the game's gravity)
    float tab_turn = 0, tab_chest = 0;  // the pull's largest turn out (radians), its chest's fastest speed (units/s)
    uint32_t tab_stops = 0;            // substeps it reached the stop
};
TraceCounts g_counts;
uint32_t g_strip_verts = 0;  // the last judged draw's vertices on the rope strip
uint32_t g_palette_runs = 0, g_watched = 0;  // since the last trace line

uint32_t StreamAddress(const gpu::State& s, const gpu::InputAt& at) {
    const uint32_t vb = s.streams[at.stream].vb;
    if (!vb) return 0;
    return mem::VirtualFromPhysical(kernel::R32(vb + kResData)) + at.offset;
}

int16_t R16s(uint32_t at) {
    int16_t v;
    std::memcpy(&v, kernel::g_base + at, 2);
    return v;
}

// a0 (relative to kPaletteReg) of cord c's segment k
int16_t SegmentA0(int c, int k) { return int16_t(int(kRegBase + uint32_t(c * kSegments + k) * 3) - int(kPaletteReg)); }

// the piece's cords from its draw: the vertices of the triangles on the atlas's rope strip, two tubes either side
// null when found, else why not
const char* FindCords(const gpu::State& s, uint32_t count, const uint8_t* indices, Mesh& m) {
    gpu::InputAt pos, idx, wt, uv;
    if (!gpu::InputPlace(s, 0, pos) || !gpu::InputPlace(s, 1, idx) || !gpu::InputPlace(s, 2, wt) ||
        !gpu::InputPlace(s, 4, uv))
        return "inputs missing";
    if (pos.type != kTypePos || idx.type != kTypeIndex || wt.type != kTypeWeight || uv.type != kTypeUv) return "input types";
    const uint32_t pos_at = StreamAddress(s, pos), idx_at = StreamAddress(s, idx), wt_at = StreamAddress(s, wt),
                   uv_at = StreamAddress(s, uv);
    if (!pos_at || !idx_at || !wt_at || !uv_at) return "stream unbound";
    std::vector<uint32_t> verts;
    for (uint32_t t = 0; t + 2 < count; t += 3) {
        uint16_t id[3];
        std::memcpy(id, indices + t * 2, 6);
        int su = 0, sv = 0;
        for (uint16_t v : id) {
            su += R16s(uv_at + v * uv.stride);
            sv += R16s(uv_at + v * uv.stride + 2);
        }
        if (su < kStripU0 * 3 || su > kStripU1 * 3 || sv < kStripV0 * 3 || sv > kStripV1 * 3) continue;
        verts.insert(verts.end(), id, id + 3);
    }
    std::sort(verts.begin(), verts.end());
    verts.erase(std::unique(verts.begin(), verts.end()), verts.end());
    g_strip_verts = uint32_t(verts.size());
    if (verts.empty()) return "no rope strip";
    auto P = [&](uint32_t v) {
        return V3{float(R16s(pos_at + v * pos.stride)) * kPosScale, float(R16s(pos_at + v * pos.stride + 2)) * kPosScale,
                  float(R16s(pos_at + v * pos.stride + 4)) * kPosScale};
    };
    for (int c = 0; c < kCords; c++) {
        Cord& cd = m.cord[c];
        cd.verts.clear();
        for (uint32_t v : verts)
            if ((P(v).x < 0) == (c == 0)) cd.verts.push_back(v);
        if (cd.verts.size() < 30 || cd.verts.size() > 200) return "vertex count";
        float top = -1e9f, bottom = 1e9f;
        uint32_t top_v = cd.verts[0];
        for (uint32_t v : cd.verts) {
            const float y = P(v).y;
            if (y > top) top = y, top_v = v;
            bottom = std::min(bottom, y);
        }
        const float span = top - bottom;
        if (span < 600.0f * kPosScale) return "too short";
        if (c == 0) {
            // a buffer patched before (judged again) has the chains' indices: the anchor found then
            static uint32_t found_anchor = 0;
            const int16_t a0 = R16s(idx_at + top_v * idx.stride);
            if (a0 < 0) {
                if (a0 != SegmentA0(0, 0)) return "patched by another";
                m.anchor = found_anchor;
            } else {
                m.anchor = uint32_t(a0);
                if (m.anchor % 3 || m.anchor > 81) return "anchor index";
                found_anchor = m.anchor;
            }
        }
        // the knot at the top (the eyelet, the top 0.7 of an even segment or so) stays on the hood's own bone, as
        // the hood vertices it shares its top with; the rope hangs from the knot's foot, its joints at even heights,
        // each the middle of the vertices within half a segment of it
        const float foot = top - span / kSegments * 0.8f;
        const float step = (foot - bottom) / kSegments;
        for (int k = 0; k <= kSegments; k++) {
            const float y = foot - step * float(k);
            V3 sum;
            int n = 0;
            for (uint32_t v : cd.verts) {
                const V3 p = P(v);
                if (std::fabs(p.y - y) <= step * (k ? 0.5f : 0.25f)) sum = sum + p, n++;
            }
            if (!n) return "empty joint";
            cd.rest[k] = sum * (1.0f / float(n));
            cd.rest[k].y = y;
        }
        // weights: above the foot the hood's bone alone, fading into the first segment over half a segment below it;
        // past that a vertex half way along a segment is that one's alone, and across a joint it blends into the next
        const size_t nv = cd.verts.size();
        cd.ia.assign(nv, 0);
        cd.ib.assign(nv, 0);
        cd.w0.assign(nv, 255);
        float lowest = 1e9f;
        for (size_t i = 0; i < nv; i++) {
            const float y = P(cd.verts[i]).y;
            const float along = (foot - y) / step;  // segments below the foot
            if (y < lowest) lowest = y, cd.check = i;
            if (along <= 0.5f) {
                const float into = std::clamp(along * 2.0f, 0.0f, 1.0f);
                cd.ia[i] = int16_t(m.anchor);
                cd.ib[i] = SegmentA0(c, 0);
                cd.w0[i] = uint8_t(std::lround((1.0f - into) * 255.0f));
                continue;
            }
            const float u = along - 0.5f;
            int j = int(std::floor(u));
            float f = u - float(j);
            if (j >= kSegments - 1) j = kSegments - 1, f = 0;
            cd.ia[i] = SegmentA0(c, j);
            cd.ib[i] = SegmentA0(c, std::min(j + 1, kSegments - 1));
            cd.w0[i] = uint8_t(std::lround((1.0f - f) * 255.0f));
        }
    }
    // the zipper pull: the plate's triangles; its hinge across its top, the middle of its top tenth
    m.tab.clear();
    for (uint32_t t = 0; t + 2 < count; t += 3) {
        uint16_t id[3];
        std::memcpy(id, indices + t * 2, 6);
        int su = 0, sv = 0;
        for (uint16_t v : id) {
            su += R16s(uv_at + v * uv.stride);
            sv += R16s(uv_at + v * uv.stride + 2);
        }
        if (su < kTabU0 * 3 || su > kTabU1 * 3 || sv < kTabV0 * 3 || sv > kTabV1 * 3) continue;
        m.tab.insert(m.tab.end(), id, id + 3);
    }
    std::sort(m.tab.begin(), m.tab.end());
    m.tab.erase(std::unique(m.tab.begin(), m.tab.end()), m.tab.end());
    if (m.tab.size() >= 16 && m.tab.size() <= 200) {
        float top = -1e9f, bottom = 1e9f;
        for (uint32_t v : m.tab) top = std::max(top, P(v).y), bottom = std::min(bottom, P(v).y);
        const float h = top - bottom;
        V3 hi, all;
        int nh = 0;
        for (uint32_t v : m.tab) {
            const V3 p = P(v);
            all = all + p;
            if (p.y >= top - h * 0.1f) hi = hi + p, nh++;
        }
        m.pivot = hi * (1.0f / float(nh));
        m.mid = all * (1.0f / float(m.tab.size()));
        if (Len(m.mid - m.pivot) < 1e-3f) m.tab.clear();
    } else {
        m.tab.clear();
    }
    m.index_at = idx_at;
    m.index_stride = idx.stride;
    m.weight_at = wt_at;
    m.weight_stride = wt.stride;
    return nullptr;
}

// the cords' vertices weighted to their chains (again if the model was loaded afresh over it)
void Patch(Mesh& m) {
    const Cord& first = m.cord[0];
    m.patched = true;
    if (R16s(m.index_at + first.verts[first.check] * m.index_stride) == first.ia[first.check]) return;
    for (int c = 0; c < kCords; c++) {
        const Cord& cd = m.cord[c];
        for (size_t i = 0; i < cd.verts.size(); i++) {
            const int16_t ids[4] = {cd.ia[i], cd.ib[i], 0, 0};
            std::memcpy(kernel::g_base + m.index_at + cd.verts[i] * m.index_stride, ids, sizeof(ids));
            const uint8_t w[4] = {cd.w0[i], uint8_t(255 - cd.w0[i]), 0, 0};
            std::memcpy(kernel::g_base + m.weight_at + cd.verts[i] * m.weight_stride, w, sizeof(w));
        }
    }
    const int16_t tab_a0 = int16_t(int(kTabReg) - int(kPaletteReg));
    for (uint32_t v : m.tab) {
        const int16_t ids[4] = {tab_a0, tab_a0, 0, 0};
        std::memcpy(kernel::g_base + m.index_at + v * m.index_stride, ids, sizeof(ids));
        const uint8_t w[4] = {255, 0, 0, 0};
        std::memcpy(kernel::g_base + m.weight_at + v * m.weight_stride, w, sizeof(w));
    }
    LOGR("cords: hoodie cords weighted to their ropes (%zu + %zu vertices, streams %08X %08X, anchor slot %u), "
         "zipper pull %zu vertices",
         m.cord[0].verts.size(), m.cord[1].verts.size(), m.index_at, m.weight_at, m.anchor / 3, m.tab.size());
}

// the bone whose palette entry the draw's slot has (its three rows), 0 if none of the frame's palettes has it
uint32_t FindBone(const gpu::State& s, uint32_t a0) {
    float rows[12];
    for (int r = 0; r < 3; r++) std::memcpy(rows + r * 4, s.vsc[kPaletteReg + a0 + uint32_t(r)].data(), 16);
    for (size_t n = 0; n < kPaletteRuns; n++) {
        const Palette& p = g_palettes[(g_palette_next + kPaletteRuns - 1 - n) % kPaletteRuns];
        if (!p.ring) continue;
        for (uint32_t e = 0; e < p.count; e++) {
            if (std::memcmp(kernel::g_base + p.ring + e * 64, rows, sizeof(rows)) != 0) continue;
            uint16_t bone;
            std::memcpy(&bone, kernel::g_base + p.table + e * 8, 2);
            return p.mats + uint32_t(bone) * 64;
        }
    }
    // XBE_CORDS_TRACE: where the slot's first row lies in the rings instead (a few times), for the entry layout
    static int told = 0;
    if (Tune().trace && told < 6) {
        bool any = false;
        for (size_t n = 0; n < kPaletteRuns && !any; n++) {
            const Palette& p = g_palettes[(g_palette_next + kPaletteRuns - 1 - n) % kPaletteRuns];
            if (!p.ring) continue;
            for (uint32_t o = 0; o + 16 <= p.count * 64; o += 4) {
                for (int r = 0; r < 3; r++) {
                    if (std::memcmp(kernel::g_base + p.ring + o, rows + r * 4, 16) != 0) continue;
                    LOGR("cords: slot row %d found in palette run -%zu (ring %08X, %u entries) at byte %u (entry %u + %u)",
                         r, n, p.ring, p.count, o, o / 64, o % 64);
                    any = true;
                }
                if (any) break;
            }
        }
        if (!any)
            LOGR("cords: slot rows %g %g %g %g not in any of the kept palette runs (next %zu)", rows[0], rows[1], rows[2],
                 rows[3], g_palette_next);
        told++;
    }
    return 0;
}

Rope& RopeFor(uint32_t bone) {
    for (auto& r : g_ropes)
        if (r.bone == bone) return r;
    // the one stepped longest ago
    Rope* old = &g_ropes[0];
    for (auto& r : g_ropes)
        if (int32_t(r.tick - old->tick) < 0) old = &r;
    *old = Rope{};
    old->bone = bone;
    return *old;
}

void Reset(Rope& r, const Mesh& m, const Frame& f) {
    for (int c = 0; c < kCords; c++)
        for (int k = 0; k <= kSegments; k++) r.x[c][k] = r.prev[c][k] = f.Apply(m.cord[c].rest[k]);
    for (int c = 0; c < kCords; c++) {
        for (int k = 0; k < kSegments; k++) r.len[c][k] = Len(r.x[c][k + 1] - r.x[c][k]);
        for (int k = 0; k + 2 <= kSegments; k++) r.bend[c][k] = Len(r.x[c][k + 2] - r.x[c][k]);
    }
    r.tab = r.tab_prev = r.tab_rest = f.Apply(m.mid);
    r.tab_rest_known = true;
    r.tab_len = Len(r.tab - f.Apply(m.pivot));
    r.anchor = f;
    r.live = true;
}

// the pull's modelled direction (pivot to middle) and the way out from his chest across it, both in the y-z plane
void TabFrame(const Mesh& m, V3& down, V3& out) {
    down = m.mid - m.pivot;
    down.x = 0;
    down = down * (1.0f / std::max(Len(down), 1e-6f));
    out = {0, down.z, -down.y};
    if (out.z < 0) out = out * -1.0f;
}

// q's turn (model space, from the pivot, x ignored) out from hanging as modelled: 0 hanging, positive out from his
// chest, negative into it; past half a turn (over the top) it reads as below -pi/2
float TabTurn(V3 q, V3 down, V3 out) { return std::atan2(Dot(q, out), Dot(q, down)); }

// the pull's middle q (model space, from the pivot) turned no further toward his chest than modelled, nor further out
// than the stop
V3 TabClamp(const Mesh& m, V3 q) {
    V3 down, out;
    TabFrame(m, down, out);
    q.x = 0;
    const float a = TabTurn(q, down, out), l = Len(q);
    if (a < 0 && a > -1.5707964f) return down * l;
    if (a < 0 || a > kTabMaxTurn) return (down * std::cos(kTabMaxTurn) + out * std::sin(kTabMaxTurn)) * l;
    return q;
}

// one substep of h seconds of the pull: a weight on a hinge across his chest (the bone's x), swinging only about it,
// with little air drag (a metal pull) and bouncing off his chest, by its speed against the chest's there (running,
// his chest bobs into it and knocks it out again)
void StepTab(Rope& r, const Mesh& m, const Frame& f, const float inv[3][3], float h, V3 g) {
    const float keep = std::exp(-kTabDrag * h), bounce = kTabBounce;
    const V3 piv = f.Apply(m.pivot);
    V3 axis = {f.a[0][0], f.a[1][0], f.a[2][0]};
    axis = axis * (1.0f / std::max(Len(axis), 1e-6f));
    const V3 v = (r.tab - r.tab_prev) * keep;
    V3 d = r.tab + v + g - piv;
    d = d - axis * Dot(d, axis);
    const float l = Len(d);
    if (l < 1e-6f) return;
    d = d * (r.tab_len / l);
    const float arm = Len(m.mid - m.pivot);
    const V3 rest_now = f.Apply(m.mid);
    const V3 chest = r.tab_rest_known ? rest_now - r.tab_rest : V3{};  // the chest's move at the pull this substep
    r.tab_rest = rest_now;
    r.tab_rest_known = true;
    const V3 q = ToModel(f, inv, piv + d) - m.pivot;
    V3 down, out;
    TabFrame(m, down, out);
    V3 qp = q;
    qp.x = 0;
    const float turn = TabTurn(qp, down, out);
    if (Tune().trace) {
        g_counts.tab_turn = std::max(g_counts.tab_turn, turn < -1.5707964f ? turn + 6.2831855f : turn);
        g_counts.tab_chest = std::max(g_counts.tab_chest, Len(chest) / h);
    }
    if (turn >= 0 && turn <= kTabMaxTurn) {
        r.tab_prev = r.tab;
        r.tab = f.Apply(m.pivot + qp * (arm / std::max(Len(qp), 1e-6f)));
        return;
    }
    // at a stop: held there, the speed into it (against the chest's own) turned back, e of it
    auto hit = [&](V3 at_model, V3 n_model, float e_hit) {
        const V3 at = f.Apply(m.pivot + at_model * arm);
        V3 n = Mul(f.a, n_model);
        n = n * (1.0f / std::max(Len(n), 1e-6f));
        const V3 moved = (piv + d) - r.tab;  // this substep's move, as it came in
        const V3 rel = moved - chest;
        const float into = Dot(rel, n);
        // a slow touch (under 30 units/s: resting, gravity tipping it back) settles instead of shivering
        const float e = into < -30.0f * h ? e_hit : 0.0f;
        const V3 out_move = into < 0 ? chest + rel - n * ((1.0f + e) * into) : moved;
        r.tab = at;
        r.tab_prev = at - out_move;
    };
    if (turn < 0 && turn > -1.5707964f) {
        // into his chest: back to the modelled place, bounced out from it
        hit(down, out, bounce);
        return;
    }
    // past the stop (or over the top): held at the stop, bounced back down from it
    const float c = std::cos(kTabMaxTurn), sn = std::sin(kTabMaxTurn);
    if (Tune().trace) g_counts.tab_stops++;
    hit(down * c + out * sn, down * sn - out * c, kTabStopBounce);  // the normal: back toward hanging
}

// one substep of h seconds with the bone at f
void Step(Rope& r, const Mesh& m, const Frame& f, float h) {
    constexpr float drag = kDrag, gravity = kGravity, stiff = kStiff;
    float inv[3][3];
    if (!Invert(f, inv)) return;
    const float keep = std::exp(-drag * h);
    const V3 g{0, -gravity * h * h, 0};
    for (int c = 0; c < kCords; c++) {
        const Cord& cd = m.cord[c];
        V3* x = r.x[c];
        V3* p = r.prev[c];
        for (int k = 1; k <= kSegments; k++) {
            const V3 v = (x[k] - p[k]) * keep;
            p[k] = x[k];
            x[k] = x[k] + v + g;
        }
        x[0] = p[0] = f.Apply(cd.rest[0]);
        for (int pass = 0; pass < 6; pass++) {
            for (int k = 0; k < kSegments; k++) {
                const V3 d = x[k + 1] - x[k];
                const float l = Len(d);
                if (l < 1e-6f) continue;
                const V3 fix = d * ((l - r.len[c][k]) / l);
                if (k == 0) {
                    x[1] = x[1] - fix;
                } else {
                    x[k] = x[k] + fix * 0.5f;
                    x[k + 1] = x[k + 1] - fix * 0.5f;
                }
            }
            for (int k = 0; k + 2 <= kSegments; k++) {
                const V3 d = x[k + 2] - x[k];
                const float l = Len(d);
                if (l < 1e-6f || l >= r.bend[c][k]) continue;  // resists folding only
                const V3 fix = d * ((l - r.bend[c][k]) / l * stiff);
                if (k == 0) {
                    x[2] = x[2] - fix;
                } else {
                    x[k] = x[k] + fix * 0.5f;
                    x[k + 2] = x[k + 2] - fix * 0.5f;
                }
            }
            // never behind its modelled place toward his chest (model z is his front)
            for (int k = 1; k <= kSegments; k++) {
                V3 q = ToModel(f, inv, x[k]);
                if (q.z < cd.rest[k].z) {
                    q.z = cd.rest[k].z;
                    x[k] = f.Apply(q);
                }
            }
        }
    }
    if (!m.tab.empty()) StepTab(r, m, f, inv, h, g);
}

// the rope stepped to now, by the bone at its current place
void Advance(Rope& r, const Mesh& m, const Frame& now_frame) {
    const uint32_t now = display::Ticks();
    if (r.live && r.tick == now) return;  // stepped this frame (another view of him)
    const uint32_t ticks = now - r.tick;
    const float jump = Len(now_frame.t - r.anchor.t);
    if (!r.live || ticks > 8 || jump > 30.0f) {
        Reset(r, m, now_frame);
        r.tick = now;
        return;
    }
    const float dt = float(ticks) / 60.0f;
    const int steps = std::clamp(int(std::ceil(dt * 240.0f)), 1, 16);
    for (int i = 0; i < steps; i++)
        Step(r, m, Lerp(r.anchor, now_frame, float(i + 1) / float(steps)), dt / float(steps));
    if (Tune().trace) {
        const float vy = (now_frame.t.y - r.anchor.t.y) / dt;
        if (r.vy_known) {
            const float a = (vy - r.vy) / dt;
            if (a < -100.0f && g_counts.fall.size() < 512) g_counts.fall.push_back(a);
        }
        r.vy = vy;
        r.vy_known = true;
    }
    r.anchor = now_frame;
    r.tick = now;
    g_counts.stepped++;
}

// the draw's segment matrices: slot rows P times each segment's turn onto the rope (or the modelled shape)
void WriteBones(gpu::State& s, const Mesh& m, const Rope* r) {
    float P[3][4];
    auto write = [&](uint32_t reg, const float R[3][3], V3 off) {
        for (int i = 0; i < 3; i++) {
            std::array<float, 4> row;
            for (int j = 0; j < 3; j++) row[size_t(j)] = P[i][0] * R[0][j] + P[i][1] * R[1][j] + P[i][2] * R[2][j];
            row[3] = P[i][0] * off.x + P[i][1] * off.y + P[i][2] * off.z + P[i][3];
            s.vsc.set(reg + uint32_t(i), row);
        }
    };
    for (int i = 0; i < 3; i++) std::memcpy(P[i], s.vsc[kPaletteReg + m.anchor + uint32_t(i)].data(), 16);
    float inv[3][3];
    const bool roped = r && r->live && Invert(r->anchor, inv);
    for (int c = 0; c < kCords; c++) {
        const Cord& cd = m.cord[c];
        for (int k = 0; k < kSegments; k++) {
            // model space: x -> R (x - rest_k) + joint_k
            float R[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
            V3 joint = cd.rest[k];
            if (roped) {
                const V3 a = ToModel(r->anchor, inv, r->x[c][k]), b = ToModel(r->anchor, inv, r->x[c][k + 1]);
                const V3 u = cd.rest[k + 1] - cd.rest[k], v = b - a;
                const float lu = Len(u), lv = Len(v);
                if (lu > 1e-6f && lv > 1e-6f) {
                    TurnOnto(u * (1.0f / lu), v * (1.0f / lv), R);
                    joint = a;
                }
            }
            write(kRegBase + uint32_t(c * kSegments + k) * 3, R, joint - Mul(R, cd.rest[k]));
        }
    }
    // the pull: turned about its hinge from its modelled direction onto the weight's
    float T[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    if (roped && !m.tab.empty()) {
        V3 down, out;
        TabFrame(m, down, out);
        const V3 q = TabClamp(m, ToModel(r->anchor, inv, r->tab) - m.pivot);
        const float l = Len(q);
        if (l > 1e-6f) TurnOnto(down, q * (1.0f / l), T);
    }
    write(kTabReg, T, m.pivot - Mul(T, m.pivot));
}

void TraceLine() {
    static std::chrono::steady_clock::time_point last;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return;
    last = now;
    size_t meshes = 0;
    for (const auto& [key, m] : g_meshes) meshes += m.cords;
    LOGR("cords: %u draws watched, %u palette runs, %u draws of the cords, bone found in %u, %u steps, %zu cord "
         "meshes of %zu seen, bottom off rest %.2f",
         g_watched, g_palette_runs, g_counts.draws, g_counts.found, g_counts.stepped, meshes, g_meshes.size(),
         g_counts.sag);
    if (!g_counts.fall.empty()) {
        // a jump's airtime falls at one rate: the middle of the samples is the game's gravity
        std::sort(g_counts.fall.begin(), g_counts.fall.end());
        LOGR("cords: anchor falling %zu ticks, acceleration median %.0f, from %.0f to %.0f units/s^2 (rope gravity %.0f)",
             g_counts.fall.size(), g_counts.fall[g_counts.fall.size() / 2], g_counts.fall.front(), g_counts.fall.back(),
             kGravity);
    }
    LOGR("cords: zipper pull turned out to %.0f degrees at most (stop %.0f, reached %u substeps), chest at it up to "
         "%.0f units/s",
         g_counts.tab_turn * 57.29578f, kTabMaxTurn * 57.29578f, g_counts.tab_stops, g_counts.tab_chest);
    g_counts = {};
    g_watched = g_palette_runs = 0;
}

void Watch(gpu::State& s, uint32_t prim, uint32_t, uint32_t count, const uint8_t* indices) {
    if (!Tune().on) return;
    g_watched++;
    if (Tune().trace) TraceLine();
    gpu::InputAt pos;
    if (!gpu::InputPlace(s, 0, pos) || pos.type != kTypePos) return;
    const uint32_t key = StreamAddress(s, pos);
    if (!key) return;
    Mesh* m = nullptr;
    if (auto it = g_meshes.find(key); it != g_meshes.end()) m = &it->second;
    if (!m) {
        // judged by a draw with the texcoords (the main pass), indexed triangles; others wait for one
        gpu::InputAt uv;
        if (prim != 5 || !indices || count < 300 || !gpu::InputPlace(s, 4, uv)) return;
        Mesh fresh;
        fresh.key = key;
        g_strip_verts = 0;
        const char* why = FindCords(s, count, indices, fresh);
        fresh.cords = !why;
        // XBE_CORDS_TRACE: every buffer judged that has triangles on the rope strip, and the first few others
        static int others = 0;
        if (Tune().trace && (g_strip_verts || others++ < 8)) {
            gpu::InputAt in[5];
            uint32_t types[5] = {};
            for (int r = 0; r < 5; r++) types[r] = gpu::InputPlace(s, r, in[r]) ? in[r].type : 0;
            LOGR("cords: buffer %08X, %u indices, types %02X %02X %02X %02X %02X, %u strip vertices: %s", key, count,
                 types[0], types[1], types[2], types[3], types[4], g_strip_verts, why ? why : "the cords");
        }
        if (g_meshes.size() > 8192) g_meshes.clear();  // levels' worth of buffers since; judged again as they draw
        m = &(g_meshes[key] = std::move(fresh));
    }
    if (!m->cords) return;
    // off: the cords left as the game weights them, or, once weighted to the ropes, drawn as modelled
    if (!cords::g_on && !m->patched) return;
    Patch(*m);
    g_counts.draws++;
    const uint32_t bone = FindBone(s, m->anchor);
    Rope* r = nullptr;
    Frame f;
    const bool physics = cords::g_on;
    if (!physics)
        for (auto& rope : g_ropes) rope.live = false;  // set off: drawn as modelled; back on, they start from there
    if (physics && bone && ReadBone(bone, f)) {
        g_counts.found++;
        r = &RopeFor(bone);
        Advance(*r, *m, f);
        g_counts.sag = Len(r->x[0][kSegments] - f.Apply(m->cord[0].rest[kSegments]));
    }
    WriteBones(s, *m, r);
    // frame generation's in-between pictures blend the ropes' and the pull's bones too (else drawn where the frame
    // ends while his chest is part way)
    constexpr uint64_t kRopeRegs = ((uint64_t(1) << (kCords * kSegments * 3)) - 1) << kRegBase;
    gpu::interp::g_next_extra_reads = kRopeRegs | uint64_t(7) << kTabReg;
}

}  // namespace

bool cords::g_on = true;

namespace {

// the draw watch set as the program starts (it only keeps the pointer)
[[maybe_unused]] const bool g_watch_set = [] {
    d3d::SetDrawWatch(Watch);
    return true;
}();

}  // namespace

// 0x3EF650 (eax: the palette node): a palette node (ndMtxArray,
// 0x3EF6C0, and the node renderers that build one themselves) writes its bones times the view into the palette ring;
// the run kept for the cords to name the bone a draw's slot is
X86_EXTERN_FUNC(__imp__sub_003EF650);
X86_FUNC(sub_003EF650) {
    const uint32_t node = ctx.eax;
    __imp__sub_003EF650(ctx, base);
    if (!Tune().on || !node) return;
    g_palette_runs++;
    Palette& p = g_palettes[g_palette_next++ % kPaletteRuns];
    p.ring = kernel::R32(kPaletteRings + kernel::R32(kPaletteLevel) * kPaletteRingStride);
    p.table = kernel::R32(node + 0x30);
    p.count = std::min<uint32_t>(kernel::R32(node + 0x34), 128);
    p.mats = kernel::R32(kBoneMats);
}
