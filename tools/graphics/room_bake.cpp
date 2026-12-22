// The VR room's light baker (tools/graphics/room_pack.py runs it): diffuse light at every vertex of the room from a
// few lights, with soft shadows and bounces, written for the renderer to shade with.
//
//   room_bake scene.bin lit.bin [rays per vertex = 256] [bounces = 3]
//
// scene.bin, little endian:
//   u32 vertices; per vertex f32 position[3], normal[3], albedo[3] (linear)
//   u32 triangles; per triangle u32 a, b, c, flags (1: light goes through it: glass, glow)
//   u32 lights; per light f32 kind (0 a point of an emitter, 1 a direction), position or direction toward the light [3],
//       emitter normal[3] (zero: it shines all round), intensity rgb[3], intensity of the screen channel
// A point's irradiance on a surface is intensity * cos(surface) * cos(emitter) / distance^2 where nothing is between
// them; a direction's is intensity * cos(surface). The channels are the three colours of everything but the screen and,
// apart, the screen, whose colour the renderer puts in as it plays.
// lit.bin: per vertex f32 irradiance[4] (rgb, screen): what falls on it, direct and bounced, before its albedo.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

struct V3 {
    float x = 0, y = 0, z = 0;
};
static V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
static float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static float Len(V3 a) { return std::sqrt(Dot(a, a)); }
static V3 Norm(V3 a) {
    const float l = Len(a);
    return l > 0 ? a * (1.0f / l) : a;
}
static float At(const V3& v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }

struct Vertex {
    V3 p, n, albedo;
};
struct Tri {
    uint32_t a, b, c, flags;
};
struct Light {
    float kind;
    V3 pos, nrm, rgb;
    float screen;
};

// ---- a bounding volume hierarchy over the triangles that block light
struct Node {
    V3 lo, hi;
    int first;  // a leaf's first triangle in order_, else its left child (the right is the next node after the left's
                // subtree: stored in right)
    int count;  // triangles of a leaf; 0 for an inner node
    int right;
};

struct Hit {
    float t;
    int tri;
    float u, v;
};

class Scene {
public:
    std::vector<Vertex> verts;
    std::vector<Tri> tris;
    std::vector<Light> lights;

    void Build() {
        for (uint32_t i = 0; i < tris.size(); i++)
            if (!(tris[i].flags & 1)) order_.push_back(int(i));
        cent_.resize(tris.size());
        for (int i : order_) {
            const Tri& t = tris[size_t(i)];
            cent_[size_t(i)] = (verts[t.a].p + verts[t.b].p + verts[t.c].p) * (1.0f / 3.0f);
        }
        nodes_.reserve(order_.size() * 2);
        BuildNode(0, int(order_.size()));
    }

    // the nearest hit along origin + t * dir, t in (0, tmax), triangles from either side
    bool Closest(V3 o, V3 d, float tmax, Hit& hit) const {
        bool found = false;
        hit.t = tmax;
        Walk(o, d, hit, false, found);
        return found;
    }
    bool Blocked(V3 o, V3 d, float tmax) const {
        Hit h;
        h.t = tmax;
        bool found = false;
        Walk(o, d, h, true, found);
        return found;
    }

private:
    std::vector<int> order_;
    std::vector<V3> cent_;
    std::vector<Node> nodes_;

    int BuildNode(int begin, int end) {
        const int id = int(nodes_.size());
        nodes_.push_back({});
        V3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f}, clo = lo, chi = hi;
        for (int k = begin; k < end; k++) {
            const Tri& t = tris[size_t(order_[size_t(k)])];
            for (uint32_t vi : {t.a, t.b, t.c}) {
                const V3& p = verts[vi].p;
                lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
                hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
            }
            const V3& c = cent_[size_t(order_[size_t(k)])];
            clo = {std::min(clo.x, c.x), std::min(clo.y, c.y), std::min(clo.z, c.z)};
            chi = {std::max(chi.x, c.x), std::max(chi.y, c.y), std::max(chi.z, c.z)};
        }
        nodes_[size_t(id)].lo = lo;
        nodes_[size_t(id)].hi = hi;
        if (end - begin <= 4) {
            nodes_[size_t(id)].first = begin;
            nodes_[size_t(id)].count = end - begin;
            return id;
        }
        const V3 ext = chi - clo;
        const int axis = ext.x > ext.y && ext.x > ext.z ? 0 : ext.y > ext.z ? 1 : 2;
        const int mid = (begin + end) / 2;
        std::nth_element(order_.begin() + begin, order_.begin() + mid, order_.begin() + end,
                         [&](int a, int b) { return At(cent_[size_t(a)], axis) < At(cent_[size_t(b)], axis); });
        nodes_[size_t(id)].count = 0;
        BuildNode(begin, mid);  // the left child is the next node
        const int right = BuildNode(mid, end);
        nodes_[size_t(id)].right = right;
        return id;
    }

    static bool Slab(const Node& n, V3 o, V3 inv, float tmax) {
        float t0 = 0, t1 = tmax;
        for (int a = 0; a < 3; a++) {
            const float ia = At(inv, a), oa = At(o, a);
            float tn = (At(n.lo, a) - oa) * ia, tf = (At(n.hi, a) - oa) * ia;
            if (tn > tf) std::swap(tn, tf);
            t0 = std::max(t0, tn);
            t1 = std::min(t1, tf);
            if (t0 > t1) return false;
        }
        return true;
    }

    void Walk(V3 o, V3 d, Hit& hit, bool any, bool& found) const {
        const V3 inv{1.0f / (d.x != 0 ? d.x : 1e-20f), 1.0f / (d.y != 0 ? d.y : 1e-20f), 1.0f / (d.z != 0 ? d.z : 1e-20f)};
        int stack[64];
        int sp = 0;
        stack[sp++] = 0;
        while (sp) {
            const Node& n = nodes_[size_t(stack[--sp])];
            if (!Slab(n, o, inv, hit.t)) continue;
            if (n.count == 0) {
                // the left child is the node after this one
                stack[sp++] = n.right;
                stack[sp++] = int(&n - nodes_.data()) + 1;
                continue;
            }
            for (int k = n.first; k < n.first + n.count; k++) {
                const int ti = order_[size_t(k)];
                const Tri& t = tris[size_t(ti)];
                const V3 a = verts[t.a].p, e1 = verts[t.b].p - a, e2 = verts[t.c].p - a;
                const V3 pv = Cross(d, e2);
                const float det = Dot(e1, pv);
                if (std::fabs(det) < 1e-12f) continue;
                const float id = 1.0f / det;
                const V3 tv = o - a;
                const float u = Dot(tv, pv) * id;
                if (u < 0 || u > 1) continue;
                const V3 qv = Cross(tv, e1);
                const float v = Dot(d, qv) * id;
                if (v < 0 || u + v > 1) continue;
                const float tt = Dot(e2, qv) * id;
                if (tt <= 1e-4f || tt >= hit.t) continue;
                hit.t = tt, hit.tri = ti, hit.u = u, hit.v = v;
                found = true;
                if (any) return;
            }
        }
    }
};

// ---- sampling
static uint32_t Hash(uint32_t x) {
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
struct Rng {
    uint32_t s;
    float Next() {
        s = Hash(s + 0x9e3779b9u);
        return float(s >> 8) * (1.0f / 16777216.0f);
    }
};

static void Basis(V3 n, V3& t, V3& b) {
    const V3 up = std::fabs(n.y) < 0.9f ? V3{0, 1, 0} : V3{1, 0, 0};
    t = Norm(Cross(up, n));
    b = Cross(n, t);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "room_bake scene.bin lit.bin [rays] [bounces]\n");
        return 1;
    }
    const int rays = argc > 3 ? std::atoi(argv[3]) : 256;
    const int bounces = argc > 4 ? std::atoi(argv[4]) : 3;
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) return 1;
    Scene sc;
    uint32_t n = 0;
    auto rd = [&](void* p, size_t sz) {
        if (std::fread(p, 1, sz, f) != sz) {
            std::fprintf(stderr, "scene cut short\n");
            std::exit(1);
        }
    };
    rd(&n, 4);
    sc.verts.resize(n);
    for (Vertex& v : sc.verts) {
        float a[9];
        rd(a, sizeof(a));
        v.p = {a[0], a[1], a[2]}, v.n = Norm({a[3], a[4], a[5]}), v.albedo = {a[6], a[7], a[8]};
    }
    rd(&n, 4);
    sc.tris.resize(n);
    for (Tri& t : sc.tris) rd(&t, sizeof(t));
    rd(&n, 4);
    sc.lights.resize(n);
    for (Light& l : sc.lights) {
        float a[12];
        rd(a, sizeof(a));
        l.kind = a[0], l.pos = {a[1], a[2], a[3]}, l.nrm = {a[4], a[5], a[6]}, l.rgb = {a[7], a[8], a[9]}, l.screen = a[10];
    }
    std::fclose(f);
    sc.Build();
    const size_t nv = sc.verts.size();
    std::fprintf(stderr, "%zu vertices, %zu triangles, %zu light samples, %d rays, %d bounces\n", nv, sc.tris.size(),
                 sc.lights.size(), rays, bounces);

    struct E4 {
        float c[4] = {};
    };
    std::vector<E4> direct(nv), cur(nv), next(nv);
    std::vector<E4> radiosity(nv);  // the light leaving a vertex: its irradiance times its albedo
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    auto parallel = [&](auto&& body) {
        std::atomic<size_t> at{0};
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < threads; t++)
            pool.emplace_back([&] {
                for (;;) {
                    const size_t i = at.fetch_add(256);
                    if (i >= nv) return;
                    for (size_t k = i; k < std::min(nv, i + 256); k++) body(k);
                }
            });
        for (auto& t : pool) t.join();
    };
    // a vertex's own seed: the same place gets the same samples, so seams of the models light alike
    auto seed = [&](size_t i) {
        const Vertex& v = sc.verts[i];
        auto q = [](float x) { return uint32_t(int32_t(std::lround(x * 500.0f))); };
        return Hash(q(v.p.x) * 73856093u ^ q(v.p.y) * 19349663u ^ q(v.p.z) * 83492791u ^ q(v.n.x) * 2654435761u ^ q(v.n.y) * 97u ^ q(v.n.z) * 7919u);
    };

    // the lights themselves
    parallel([&](size_t i) {
        const Vertex& v = sc.verts[i];
        const V3 o = v.p + v.n * 0.004f;
        E4 e;
        for (const Light& l : sc.lights) {
            V3 dir;
            float dist = 1e9f, w;
            if (l.kind == 1) {
                dir = Norm(l.pos);
                w = Dot(v.n, dir);
                if (w <= 0) continue;
            } else {
                V3 d = l.pos - o;
                const float d2 = Dot(d, d);
                dist = std::sqrt(d2);
                dir = d * (1.0f / dist);
                float cs = Dot(v.n, dir);
                if (cs <= 0) continue;
                float ce = 1.0f;
                if (Len(l.nrm) > 0) {
                    ce = -Dot(l.nrm, dir);
                    if (ce <= 0) continue;
                }
                w = cs * ce / std::max(d2, 0.0016f);
            }
            if (sc.Blocked(o, dir, l.kind == 1 ? 1e9f : dist - 0.01f)) continue;
            e.c[0] += l.rgb.x * w, e.c[1] += l.rgb.y * w, e.c[2] += l.rgb.z * w, e.c[3] += l.screen * w;
        }
        direct[i] = e;
    });
    cur = direct;
    auto lum = [](V3 a) { return 0.2126f * a.x + 0.7152f * a.y + 0.0722f * a.z; };
    for (int b = 0; b < bounces; b++) {
        parallel([&](size_t i) {
            const V3 al = sc.verts[i].albedo;
            radiosity[i] = {{cur[i].c[0] * al.x, cur[i].c[1] * al.y, cur[i].c[2] * al.z, cur[i].c[3] * lum(al)}};
        });
        parallel([&](size_t i) {
            const Vertex& v = sc.verts[i];
            const V3 o = v.p + v.n * 0.004f;
            V3 t, bt;
            Basis(v.n, t, bt);
            Rng rng{seed(i) + uint32_t(b) * 7919u};
            // a stratified grid of cosine weighted directions, turned by a random angle
            const int gx = std::max(1, int(std::sqrt(float(rays))));
            const int gy = std::max(1, rays / gx);
            const float spin = rng.Next() * 6.2831853f;
            E4 acc;
            for (int sy = 0; sy < gy; sy++) {
                for (int sx = 0; sx < gx; sx++) {
                    const float u1 = (float(sx) + rng.Next()) / float(gx), u2 = (float(sy) + rng.Next()) / float(gy);
                    const float r = std::sqrt(u1), phi = 6.2831853f * u2 + spin;
                    const V3 d = Norm(t * (r * std::cos(phi)) + bt * (r * std::sin(phi)) + v.n * std::sqrt(std::max(0.0f, 1.0f - u1)));
                    Hit h;
                    if (!sc.Closest(o, d, 1e9f, h)) continue;
                    const Tri& tr = sc.tris[size_t(h.tri)];
                    const float w0 = 1.0f - h.u - h.v;
                    for (int c = 0; c < 4; c++)
                        acc.c[c] += w0 * radiosity[tr.a].c[c] + h.u * radiosity[tr.b].c[c] + h.v * radiosity[tr.c].c[c];
                }
            }
            const float inv = 1.0f / float(gx * gy);
            for (int c = 0; c < 4; c++) next[i].c[c] = direct[i].c[c] + acc.c[c] * inv;
        });
        cur = next;
        std::fprintf(stderr, "bounce %d done\n", b + 1);
    }
    f = std::fopen(argv[2], "wb");
    if (!f) return 1;
    std::fwrite(cur.data(), sizeof(E4), nv, f);
    std::fclose(f);
    return 0;
}
