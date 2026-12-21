// g_hud_split for the renderers, see hud_split.h
#include "gpu/hud_split.h"

#include <algorithm>
#include <cmath>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/interp.h"
#include "gpu/vertex.h"

namespace gpu {

HudAnchor HudEdge(const HudBox& b, float gw) {
    const float left = b.x0, right = gw - b.x1, middle = std::fabs(b.Mid() - gw * 0.5f);
    if (middle <= left && middle <= right) return kHudMiddle;
    return left <= right ? kHudLeft : kHudRight;
}

bool HudMeasure(const State& s, const Assembled& a, uint32_t start, uint32_t count, const uint8_t* indices, int pos_w,
                float guest_w, HudBox& b) {
    if (!count || count > kHudVertices || !ScreenSpace(s, a, pos_w)) return false;
    float v[kHudVertices][4];
    if (!ReadInput(s, 0, start, indices, count, v)) return false;
    bool prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    int rows = -1;  // a program's position rows, from c[rows]
    if (prog) {
        if (pos_w == kPosWInput) prog = false;
        else if (pos_w >= 3 && size_t(pos_w) < s.vsc.size()) rows = pos_w - 3;
        else return false;
    }
    float m[16] = {};
    const bool as_given = a.pretransformed || ((s.vs_handle & 1) && !prog);  // on the screen already
    if (!as_given && !prog) {
        auto mul = [](const float* l, const float* r, float* o) {
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++)
                    o[i * 4 + j] = l[i * 4] * r[j] + l[i * 4 + 1] * r[4 + j] + l[i * 4 + 2] * r[8 + j] + l[i * 4 + 3] * r[12 + j];
        };
        constexpr size_t kView = 2, kProjection = 3, kWorld = 256;  // D3DTRANSFORMSTATETYPE
        float wv[16];
        mul(s.transforms[kWorld].data(), s.transforms[kView].data(), wv);
        mul(wv, s.transforms[kProjection].data(), m);
    }
    b = {};
    for (uint32_t i = 0; i < count; i++) {
        const float* p = v[i];
        float x = p[0], y = p[1];
        if (prog) {
            auto dot = [&](size_t r) {
                const auto& c = s.vsc[r];
                return p[0] * c[0] + p[1] * c[1] + p[2] * c[2] + p[3] * c[3];
            };
            const float w = dot(size_t(rows) + 3);
            if (!(std::fabs(w) > 1e-6f)) return false;
            x = dot(size_t(rows)) / w * s.vsc[58][0] + s.vsc[59][0];
            y = dot(size_t(rows) + 1) / w * s.vsc[58][1] + s.vsc[59][1];
        } else if (!as_given) {
            const float cx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12];
            const float cy = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
            const float w = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
            if (!(std::fabs(w) > 1e-6f)) return false;
            x = (cx / w + 1) * 0.5f * float(s.viewport.w) + float(s.viewport.x);
            y = (1 - cy / w) * 0.5f * float(s.viewport.h) + float(s.viewport.y);
        }
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        b.Add({x, y, x, y});
    }
    const float gw = guest_w;
    return !(b.x1 < -gw || b.x0 > gw * 2);  // nowhere near the frame: not what it seems
}

bool HudSplit::Place(const State& s, const Assembled& a, uint32_t start, uint32_t count, const uint8_t* indices,
                     int pos_w, uint32_t target_gw, uint32_t target_gh, uint32_t guest_w, uint32_t guest_h, bool replay) {
    const interp::Tag& tag = interp::g_run_tag;
    uint8_t mode = tag.hud_mode;
    if (mode == kHudNone || !tag.hud[0]) return false;
    if (target_gw != guest_w || target_gh != guest_h) return false;
    const float gw = float(guest_w), gh = float(guest_h);
    if (mode == kHudColumn) {
        // a wheel's pictures: item k of n sits at the angle 90 + span / 2 - k span / (n - 1) degrees on an arc of radius 130
        // about the middle of the 640 by 480 frame (the game's own layout, 0x1CA190), span 180 for two, 240 for more
        const int n = std::min(g_hud_column.count.load(std::memory_order_relaxed), kHudColumnMax);
        HudBox b;
        if (n > 0 && g_hud_column.kind.load(std::memory_order_relaxed) >= 0 &&
            HudMeasure(s, a, start, count, indices, pos_w, gw, b) && b.x1 - b.x0 >= 50 && b.x1 - b.x0 <= 80) {
            const float cx = b.Mid(), cy = (b.y0 + b.y1) * 0.5f;
            int best = -1;
            float best_d = 40, px = 0, py = 0;
            for (int k = 0; k < n; k++) {
                const float span = n == 2 ? 180.0f : 240.0f;
                const float degrees = n == 1 ? 90.0f : 90.0f + span / 2 - float(k) * span / float(n - 1);
                const float r = degrees * 3.14159265f / 180.0f;
                const float x = 320.0f + 130.0f * std::cos(r), y = 240.0f - 130.0f * std::sin(r);
                const float d = std::hypot(cx - x - 0.75f, cy - y - 0.75f);  // (the picture and its shadow, a pixel and a half apart)
                if (d < best_d) best = k, best_d = d, px = x, py = y;
            }
            float d[4];
            if (best >= 0)
                for (int k = 0; k < 4; k++) d[k] = g_hud_column.dest[best][k].load(std::memory_order_relaxed);
            if (best >= 0 && d[2] > d[0] && d[3] > d[1]) {
                scale = (d[2] - d[0]) * gw / 64.0f;
                shift = d[0] * gw - (px - 32.0f) * scale;
                scale_y = (d[3] - d[1]) * gh / 64.0f;
                shift_y = d[1] * gh - (py - 32.0f) * scale_y;
                box = b;
                took = 'T';
                return true;
            }
        }
        hide = true;
        took = 'X';
        return true;
    }
    if (mode == kHudSlot) {
        // a draw in a slot's box goes into the slot's place (the box mapped onto it, the frame's place by the viewport and
        // scissor, in both directions); one in the hidden box is left out; the rest of the element is as kHudEdge has it
        HudBox b;
        if (g_hud_slots.load(std::memory_order_relaxed) && HudMeasure(s, a, start, count, indices, pos_w, gw, b)) {
            const float cx = b.Mid(), cy = (b.y0 + b.y1) * 0.5f, bw = b.x1 - b.x0;
            const bool steed = g_hud_slot_steed.load(std::memory_order_relaxed);
            for (int n = 0; n <= kHudSlots; n++) {
                // the steed's picture stands in for slot 1's; the panel's own slot 1 is then hidden with the rest
                if (n == kHudSlots ? !steed : (steed && n == 1)) continue;
                const int i = n == kHudSlots ? 1 : n;
                const float* src = n == kHudSlots ? g_hud_slot_steed_src : g_hud_slot_src[i];
                // the picture is about as big as its box and about its middle: a button glyph drawn in a corner of it is not
                const float sw = src[2] - src[0], sh = src[3] - src[1], margin = 0.2f * sw;
                if (!(sw > 0 && sh > 0) || std::fabs(cx - (src[0] + src[2]) * 0.5f) > margin ||
                    std::fabs(cy - (src[1] + src[3]) * 0.5f) > 0.2f * sh || bw < 0.75f * sw || bw > 1.5f * sw)
                    continue;
                float d[4];
                for (int k = 0; k < 4; k++) d[k] = g_hud_slot_dest[i][k].load(std::memory_order_relaxed);
                if (!(d[2] > d[0] && d[3] > d[1])) break;
                scale = (d[2] - d[0]) * gw / sw;
                shift = d[0] * gw - src[0] * scale;
                scale_y = (d[3] - d[1]) * gh / sh;
                shift_y = d[1] * gh - src[1] * scale_y;
                box = b;
                took = 'T';
                return true;
            }
            const float* zone = g_hud_slot_hide;
            if (cx >= zone[0] && cx <= zone[2] && cy >= zone[1] && cy <= zone[3]) {
                hide = true;
                took = 'X';
                return true;
            }
        }
        mode = kHudEdge;
    }
    if (mode == kHudNative) {
        // the quad covers the frame, 4:3 picture and all: its middle 640 by 480 host pixels, the corner on a whole pixel
        const float hx = std::max(host_x, 1e-3f), hy = std::max(host_y, 1e-3f);
        const float w = 640.0f / hx, h = 480.0f / hy;  // the picture's size in guest pixels
        scale = w / gw;
        scale_y = h / gh;
        shift = std::round((gw - w) * 0.5f * hx) / hx;
        shift_y = std::round((gh - h) * 0.5f * hy) / hy;
        static const bool trace = diag::Env("XBE_HUD_TRACE") != nullptr;
        static int logged = 0;
        if (trace && logged++ < 4)
            LOGR("hud: native frame %.0fx%.0f target %ux%u host %.3f x %.3f -> scale %.3f x %.3f shift %.2f x %.2f", gw, gh,
                 target_gw, target_gh, hx, hy, scale, scale_y, shift, shift_y);
        took = 'N';
        box = {};
        return true;
    }
    if (mode != kHudCentred && !g_hud_split.load(std::memory_order_relaxed)) return false;
    const float wider = app::FrameAspect() * gh / gw;  // the frame's width as the window shows it, over its own
    if (wider < 1.01f) return false;
    took = 'S';
    box = {};
    if (mode == kHudStretched) return true;
    if (mode == kHudCentred) {
        scale = 1 / wider;
        shift = gw * 0.5f * (1 - scale);
        took = 'C';
        return true;
    }
    HudBox b;
    const bool measured = HudMeasure(s, a, start, count, indices, pos_w, gw, b);
    HudElement& e = elements[tag.hud[0]];
    if (measured && !replay) {
        if (e.first_now.Empty()) e.first_now = b;
        e.now.Add(b);
    }
    float mid = -1;  // the middle the frame's shape is taken about
    HudAnchor anchor = kHudNoEdge;
    if (mode == kHudInPlaceEach) {
        if (measured) mid = b.Mid();
    } else if (mode == kHudInPlace || mode == kHudInPlaceBars) {
        // during the frame's drawing again, its own boxes are last already (Roll)
        const HudBox& first = replay ? e.first_last : e.first_now;
        if (!e.last.Empty() && !first.Empty() && !e.first_last.Empty())
            mid = e.last.Mid() + (replay ? 0 : first.Mid() - e.first_last.Mid());
        else if (!first.Empty()) mid = first.Mid();  // the first draw's, the same for each of the frame's draws
        else if (measured) mid = b.Mid();
    } else if (mode == kHudLeftEdge) {
        anchor = kHudLeft;
    } else {
        anchor = e.anchor;
        if (anchor == kHudNoEdge) {  // new: the third of its box so far
            const HudBox& so_far = !e.now.Empty() ? e.now : e.last;
            if (!so_far.Empty()) anchor = HudEdge(so_far, gw);
        }
    }
    const float sc = 1 / wider;
    if (anchor != kHudNoEdge) {
        scale = sc;
        shift = anchor == kHudRight ? gw * (1 - sc) : anchor == kHudMiddle ? gw * 0.5f * (1 - sc) : 0;
        took = anchor == kHudLeft ? 'L' : anchor == kHudRight ? 'R' : 'M';
    } else if (mid >= 0) {
        scale = sc;
        shift = mid * (1 - sc);
        took = 'P';
        bars = mode == kHudInPlaceBars && measured && b.x0 <= 1 && b.x1 >= gw - 1;
    }
    if (measured) box = b;
    return true;
}

void HudSplit::Roll(uint32_t guest_w) {
    const float gw = float(guest_w);
    for (auto it = elements.begin(); it != elements.end();) {
        HudElement& e = it->second;
        if (e.now.Empty()) {
            if (++e.unseen > kHudForget) {
                it = elements.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        e.unseen = 0;
        const HudAnchor own = HudEdge(e.now, gw);
        if (e.anchor == kHudNoEdge || own == e.anchor) {
            e.anchor = own;
            e.against = 0;
        } else if (++e.against >= kHudTurnFrames) {
            e.anchor = own;
            e.against = 0;
        }
        e.last = e.now;
        e.first_last = e.first_now;
        e.now = e.first_now = {};
        ++it;
    }
}

}  // namespace gpu
