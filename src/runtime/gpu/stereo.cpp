#include "gpu/stereo.h"

#include <algorithm>
#include <cmath>

#include "app/app.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"

namespace gpu::stereo {

Output Parse(const std::string& key) {
    for (const auto& o : kOutputs)
        if (key == o.key) return o.output;
    return Output::kOff;
}

Output Wanted() { return g_supported.load(std::memory_order_relaxed) ? Parse(app::Get().stereo_output) : Output::kOff; }

float EyeShareX(Output o) { return o == Output::kSideBySideFull ? 0.5f : 1.0f; }
float EyeShareY(Output o) { return o == Output::kOverUnderFull ? 0.5f : 1.0f; }

Cameras FromSettings(float nearest) {
    const app::Settings& set = app::Get();
    Cameras c;
    c.on = Wanted() != Output::kOff;
    if (!c.on) return c;
    // at 100 % what is infinitely far is 8 % of the picture's width apart: a 27" display's 60 cm then has 4.8 cm, short
    // of the 6 cm between the eyes, past which they would have to turn outwards
    constexpr float kMostShift = 0.08f;
    c.shift = kMostShift * float(set.stereo_depth) / 100.0f;
    c.converge = float(std::max(set.stereo_convergence, 1u));
    // what comes nearest the camera stays within a quarter of the depth behind the screen in front of it:
    // shift * (converge / nearest - 1) is how far it comes out
    constexpr float kOut = 1.25f;
    if (set.stereo_auto_convergence && nearest > 0) c.converge = std::min(c.converge, nearest * kOut);
    if (set.stereo_swap_eyes) c.shift = -c.shift;
    return c;
}

namespace {

// the frame's own size, or a picture of its shape drawn smaller (the reflections the floors and water mirror)
bool FrameShaped(const State& s, uint32_t gw, uint32_t gh) {
    if (!s.rt.header || !gw || !gh) return false;
    uint32_t w = 0, h = 0;
    SurfaceSize(s.rt, w, h);
    return w == gw && h == gh;
}

int PosW(const State& s) {
    if (s.vs->pos_w == VertexShader::kPosWUnasked) s.vs->pos_w = PositionWSource(s.vs->program);
    return s.vs->pos_w;
}

// a box drawn round the camera itself (ViewConstants::shell)
bool AroundCamera(const State& s) {
    const ViewConstants& vc = g_view_constants;
    if (vc.shell < 0 || vc.camera < 0) return false;
    const auto &a = s.vsc[size_t(vc.shell)], &b = s.vsc[size_t(vc.shell + 1)];
    if (a[3] != 1.0f || a[0] != b[1] || a[1] != b[2] || a[2] != b[3] || !(b[0] > 0)) return false;
    if (s.vsc[size_t(vc.camera + 3)][3] != 1.0f) return false;
    // the camera's place: the point its rows take to 0
    float off = 0;
    for (size_t i = 0; i < 3; i++) {
        float at = 0;
        for (size_t r = 0; r < 3; r++) {
            const auto& row = s.vsc[size_t(vc.camera) + r];
            at -= row[i] * row[3];
        }
        off = std::max(off, std::fabs(at - a[i]));
    }
    return off < b[0];
}

}  // namespace

bool ToEye(State& s, const Cameras& cameras, int eye, uint32_t gw, uint32_t gh, interp::Undo& undo) {
    if (!cameras.on || interp::g_run_tag.flat || !FrameShaped(s, gw, gh)) return false;
    // what is far moves to the side the eye is on, what is nearer than the convergence to the other: that eye's camera,
    // off to its side, sees it there
    const float shift = eye ? cameras.shift : -cameras.shift;
    if ((s.vs_handle & 1) && s.vs && !s.vs->program.empty()) {
        // clip w = row w . p is the distance along the view; x moves by shift * (w - converge)
        const int w = PosW(s);
        if (w < 3 || size_t(w) >= s.vsc.size()) return false;
        const uint32_t x = uint32_t(w) - 3;
        const std::array<float, 4>& rw = s.vsc[size_t(w)];
        const float len = std::sqrt(rw[0] * rw[0] + rw[1] * rw[1] + rw[2] * rw[2]);
        if (!(len > 1e-6f) || !std::isfinite(len)) return false;  // w constant: 2D
        std::array<float, 4> row = s.vsc[x];
        undo.vsc.emplace_back(x, row);
        for (int i = 0; i < 4; i++) row[size_t(i)] += shift * rw[size_t(i)];
        // what is all round the camera is as far as can be, not at its walls' distance
        if (!AroundCamera(s)) row[3] -= shift * cameras.converge * len;
        s.vsc.v[x] = row;
        return true;
    }
    // row vectors: clip = view position * projection, x from the first column, w from the last
    std::array<float, 16>& m = s.transforms[3];
    const float len = std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
    if (!(len > 1e-6f) || !std::isfinite(len)) return false;
    undo.xf.emplace_back(3, m);
    for (size_t i = 0; i < 4; i++) m[i * 4] += shift * m[i * 4 + 3];
    m[12] -= shift * cameras.converge * len;
    return true;
}

}  // namespace gpu::stereo
