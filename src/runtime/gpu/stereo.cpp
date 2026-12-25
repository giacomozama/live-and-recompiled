#include "gpu/stereo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <vector>
#include <cstring>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/openxr.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"

namespace gpu::stereo {

namespace {
constexpr float kLeast = 20, kMost = 2000;  // the convergence's, as the setting's own (stereo_convergence)

// Cameras::shift by the setting's depth: at 100 % what is infinitely far is 8 % of the picture's width apart: a 27"
// display's 60 cm then has 4.8 cm, short of the 6 cm between the eyes, past which they would have to turn outwards
float Shift() { return 0.08f * float(app::Get().stereo_depth) / 100.0f; }
}  // namespace

float TheaterWidth() { return float(app::Get().vr_screen_width) / 100.0f; }
float TheaterDistance() { return float(app::Get().vr_distance) / 100.0f; }

Output Parse(const std::string& key) {
    for (const auto& o : kOutputs)
        if (key == o.key) return o.output;
    return Output::kOff;
}

Output Wanted() {
    // VR theater mode's screen is the two eyes side by side at their own width, whatever the monitor's setting says
    if (xr::Active()) return Output::kSideBySideFull;
    if (!g_supported.load(std::memory_order_relaxed)) return Output::kOff;
    const Output o = Parse(app::Get().stereo_output);
    // a test of the depth with no glasses: whichever output is set, the eyes' pictures one after the other
    static const bool wiggle = diag::Env("XBE_STEREO_WIGGLE") != nullptr;
    return wiggle && o != Output::kOff ? Output::kWiggle : o;
}

AnaglyphMode ParseAnaglyphMode(const std::string& key) {
    for (const auto& m : kAnaglyphModes)
        if (key == m.key) return m.mode;
    return AnaglyphMode::kDubois;
}

AnaglyphTuning Anaglyph() {
    const app::Settings& set = app::Get();
    auto percent = [](const char* env, uint32_t setting, float lo, float hi) {
        float v = float(setting);
        if (const char* e = diag::Env(env)) v = float(std::atof(e));
        return std::clamp(v, lo, hi) / 100.0f;
    };
    AnaglyphTuning t;
    const char* mode = diag::Env("XBE_ANAGLYPH_MODE");
    t.mode = ParseAnaglyphMode(mode ? mode : set.stereo_anaglyph_mode);
    t.red = percent("XBE_ANAGLYPH_RED", set.stereo_anaglyph_red, 20, 200);
    t.green = percent("XBE_ANAGLYPH_GREEN", set.stereo_anaglyph_green, 20, 200);
    t.blue = percent("XBE_ANAGLYPH_BLUE", set.stereo_anaglyph_blue, 20, 200);
    t.crosstalk = percent("XBE_ANAGLYPH_CROSSTALK", set.stereo_anaglyph_crosstalk, 0, 50);
    // only the ratios between the channels matter for how much of one eye shows in the other: the whole is brought up
    // until the strongest channel can reach white again (a gain above 100 has nothing to bring up)
    t.brightness = std::clamp(1.0f / std::max({t.red, t.green, t.blue}), 1.0f, 10.0f);
    return t;
}

float EyeShareX(Output o) { return o == Output::kSideBySide || o == Output::kSideBySideFull ? 0.5f : 1.0f; }
float EyeShareY(Output o) { return o == Output::kOverUnder || o == Output::kOverUnderFull ? 0.5f : 1.0f; }
float OverlayShareX(Output o) { return o == Output::kSideBySideFull ? 0.5f : 1.0f; }
float OverlayShareY(Output o) { return o == Output::kOverUnderFull ? 0.5f : 1.0f; }

Cameras FromSettings(float nearest, float automatic) {
    const app::Settings& set = app::Get();
    Cameras c;
    c.on = Wanted() != Output::kOff;
    if (!c.on) return c;
    c.shift = Shift();
    // on the VR theater's screen the same share of the width is a different distance across: 8 % of 3.2 m is 26 cm,
    // four times what the eyes can take without turning outwards. The slider is scaled to that screen instead of
    // capped (a cap left it dead past a third of its range): 100 % puts what is infinitely far 3 eye separations
    // apart, the default (35 %) a little over one, where the eyes are just parallel
    if (gpu::xr::Active()) c.shift = 3.0f * kEyeSeparation / TheaterWidth() * float(set.stereo_depth) / 100.0f;
    c.converge = float(std::max(set.stereo_convergence, 1u));
    // what comes nearest the camera stays within a quarter of the depth behind the screen in front of it:
    // shift * (converge / nearest - 1) is how far it comes out
    constexpr float kOut = 1.25f;
    if (set.stereo_dynamic_convergence && automatic > 0) c.converge = automatic;
    else if (set.stereo_auto_convergence && nearest > 0) c.converge = std::min(c.converge, nearest * kOut);
    if (set.stereo_swap_eyes) c.shift = -c.shift;
    return c;
}

bool Cut(const View& before, const View& now, float reach) {
    constexpr float kTurn = 0.94f;  // the cosine of 20 degrees
    for (size_t r = 0; r < 3; r++) {
        const auto &a = before[r], &b = now[r];
        if (a[0] * b[0] + a[1] * b[1] + a[2] * b[2] < kTurn) return true;
    }
    // each camera's place: the point its rows take to 0
    float moved = 0;
    for (size_t i = 0; i < 3; i++) {
        float d = 0;
        for (size_t r = 0; r < 3; r++) d += now[r][i] * now[r][3] - before[r][i] * before[r][3];
        moved += d * d;
    }
    return std::sqrt(moved) > std::max(reach * 0.35f, 20.0f);
}

void AutoConvergence::Read(const float* cells, uint32_t w, uint32_t h, float seconds, bool cut) {
    const size_t n = size_t(w) * h;
    if (!n) return;
    // what the picture is of: the distance a third of its middle is nearer than, the characters there and what they
    // stand on, by a weight that falls off towards the edges
    std::vector<std::pair<float, float>> by(n);
    float all = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const float dx = ((float(x) + 0.5f) / float(w) - 0.5f) / 0.18f, dy = ((float(y) + 0.5f) / float(h) - 0.52f) / 0.22f;
            const float weight = std::exp(-0.5f * (dx * dx + dy * dy));
            by[size_t(y) * w + x] = {cells[size_t(y) * w + x], weight};
            all += weight;
        }
    std::sort(by.begin(), by.end());
    auto share = [&](float part) {
        float sum = 0;
        for (const auto& [d, weight] : by)
            if ((sum += weight) >= part * all) return d;
        return by.back().first;
    };
    const float subject = share(0.33f);
    const float nearest = std::clamp(by[n / 32].first, 1.0f, 1e6f);  // as FromSettings': a few cells may come nearer
    // the nearest comes out of the screen by 3 % of the picture's width at most, what eyes take without strain: it is
    // shift * (converge / nearest - 1) there. With little depth still no more than 4 times as near as the screen
    const float out = std::min(1.0f + 0.03f / std::max(Shift(), 1e-4f), 4.0f);
    const bool anew = at_ <= 0 || cut || seconds > 0.5f;
    if (anew || near_ <= 0) near_ = nearest;
    else near_ *= std::pow(nearest / near_, 1.0f - std::exp(-seconds * (nearest < near_ ? 1.0f : 6.0f)));
    const float to = std::clamp(std::min(subject, near_ * out), kLeast, kMost);
    const float was = at_;
    if (anew) {
        at_ = to;
        moving_ = false;
        settle_ = 0.3f;
    } else {
        // small changes are left alone, an animation's or the ground's passing by: it sets off past the first ratio and
        // stops within the second
        const float off = std::fabs(std::log(to / at_));
        if (off > 0.1f) moving_ = true;
        else if (off < 0.02f) moving_ = false;
        const float rate = settle_ > 0 ? 12.0f : to < at_ ? 5.0f : 2.5f;  // faster in than out
        if (moving_) at_ *= std::pow(to / at_, 1.0f - std::exp(-seconds * rate));
        settle_ = std::max(settle_ - seconds, 0.0f);
    }
    // XBE_STEREO_TRACE=1: what it reads and where it goes, at each cut and twice a second; 2: at each frame
    static const int trace = [] {
        const char* e = diag::Env("XBE_STEREO_TRACE");
        return e ? std::atoi(e) : 0;
    }();
    if (!trace) return;
    static float since = 0;
    if ((since += seconds) < 0.5f && !cut && trace < 2) return;
    since = 0;
    LOGR("stereo: %s nearest %.0f middle %.0f %.0f %.0f %.0f, to %.0f: %.0f, was %.0f", cut ? "cut," : "shot,", nearest,
         share(0.1f), share(0.2f), subject, share(0.5f), to, at_, was);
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

// the shifted rows ToEye made this frame: the scene's draws share a projection, so the camera's x row is shifted once
// and found again. A frame's start clears them (ResetEyeCache).
struct EyeRow {
    uint32_t x = ~0u;
    std::array<float, 4> in{}, w{}, out{};
    float shift = 0, converge = 0, len = 0;
    bool around = false;
};
struct EyeMatrix {
    std::array<float, 16> in{}, out{};
    float shift = 0, converge = 0, len = 0;
};
thread_local std::array<EyeRow, 16> g_eye_rows;
thread_local uint32_t g_eye_rows_n = 0;
thread_local std::array<EyeMatrix, 8> g_eye_mats;
thread_local uint32_t g_eye_mats_n = 0;

}  // namespace

void ResetEyeCache() { g_eye_rows_n = g_eye_mats_n = 0; }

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
        // what is all round the camera is as far as can be, not at its walls' distance
        const bool around = AroundCamera(s);
        for (uint32_t i = 0; i < g_eye_rows_n; i++) {
            const EyeRow& e = g_eye_rows[i];
            if (e.x != x || e.shift != shift || e.converge != cameras.converge || e.around != around ||
                e.len != len || std::memcmp(e.in.data(), s.vsc[x].data(), sizeof(float) * 4) != 0 ||
                std::memcmp(e.w.data(), rw.data(), sizeof(float) * 4) != 0)
                continue;
            undo.vsc.emplace_back(x, s.vsc[x]);
            s.vsc.v[x] = e.out;
            return true;
        }
        const std::array<float, 4> orig = s.vsc[x];
        std::array<float, 4> row = orig;
        undo.vsc.emplace_back(x, orig);
        for (int i = 0; i < 4; i++) row[size_t(i)] += shift * rw[size_t(i)];
        if (!around) row[3] -= shift * cameras.converge * len;
        s.vsc.v[x] = row;
        if (g_eye_rows_n < g_eye_rows.size())
            g_eye_rows[g_eye_rows_n++] = {x, orig, rw, row, shift, cameras.converge, len, around};
        return true;
    }
    // row vectors: clip = view position * projection, x from the first column, w from the last
    std::array<float, 16>& m = s.transforms[3];
    const float len = std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
    if (!(len > 1e-6f) || !std::isfinite(len)) return false;
    for (uint32_t i = 0; i < g_eye_mats_n; i++) {
        const EyeMatrix& e = g_eye_mats[i];
        if (e.shift != shift || e.converge != cameras.converge || e.len != len ||
            std::memcmp(e.in.data(), m.data(), sizeof(float) * 16) != 0)
            continue;
        undo.xf.emplace_back(3, m);
        m = e.out;
        return true;
    }
    const std::array<float, 16> orig = m;
    undo.xf.emplace_back(3, m);
    for (size_t i = 0; i < 4; i++) m[i * 4] += shift * m[i * 4 + 3];
    m[12] -= shift * cameras.converge * len;
    if (g_eye_mats_n < g_eye_mats.size())
        g_eye_mats[g_eye_mats_n++] = {orig, m, shift, cameras.converge, len};
    return true;
}

}  // namespace gpu::stereo
