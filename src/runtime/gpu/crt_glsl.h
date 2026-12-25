#pragma once

#include "gpu/fullscreen_glsl.h"

namespace gpu {

// The CRT filter (app::Settings::crt): the finished picture laid out as a tube would draw it, at the output's size.
// Two entries over kCrtGlsl's constants (b1: p, q, r), each reading the picture (t0, in the display's encoding, about
// gamma 2.2) and working in linear light:
//   glow: the picture's light spread, into a target a quarter of the output's size (encoded again, so 8 bits keep its
//         darks). p.xy the output's size in pixels
//   crt:  the picture (t0) and the glow (t1) through the tube, at the output's size
//     p.xy the output's size; p.z the scanlines' strength 0 to 1; p.w the phosphor mask's strength 0 to 1
//     q.x the glow's strength; q.y the lines the beam draws down the picture (the console's 480); q.z the glass's
//     curvature (0 flat, 1 a tube's, 2 more of it); q.w the pixels between the source's columns at the output's size
//   The beam: every line is a Gaussian in the distance to its centre, harder in the dark and wider in the bright (a
//   CRT's spot grows with the current), scaled so the picture keeps its average light. The lines either side of the
//   pixel are summed. The scanlines fade as the lines fall under three pixels, where they would only be moire; the
//   mask under 720 lines of output, where a triad is no longer three pixels of anything
//   The mask: an aperture grille, one pixel a colour, the channels' mean kept at one
//   The glass: Lottes' warp (a pincushion sampled, so the corners leave the picture), the picture's edge, and a vignette
//   that darkens toward the corners as it curves
inline const char* kCrtGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; vec4 r; };
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D glo;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
const float kGamma = 2.2;
const float kPi = 3.14159265;
vec3 Lin(vec3 c) { return pow(saturate(c), vec3(kGamma)); }
vec3 Enc(vec3 c) { return pow(saturate(c), vec3(1.0 / kGamma)); }

vec4 glow() {
    // 4 x 4 bilinear taps two output pixels apart (each covers 2 x 2): a Gaussian eight pixels wide over each
    // texel's four
    vec2 px = 1.0 / p.xy;
    vec3 sum = vec3(0.0);
    float wsum = 0.0;
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            vec2 o = (vec2(float(x), float(y)) - 1.5) * 2.0;
            float w = exp(-dot(o, o) / (2.0 * 2.4 * 2.4));
            sum += w * Lin(SAMPLE_LOD(img, ls, uv + o * px, 0.0).rgb);
            wsum += w;
        }
    }
    return vec4(Enc(sum / wsum), 1.0);
}

// the picture's colour at x on the beam's line i (its centre): the line's rows averaged (two taps), the columns a little
// softened (three, a third of a source pixel apart)
vec3 Beam(float i, float x) {
    float y = (i + 0.5) / q.y;
    float h = 0.25 / q.y;
    float s = q.w * 0.5 / p.x;
    vec3 c = vec3(0.0);
    for (int k = -1; k <= 1; k++) {
        float w = k == 0 ? 0.5 : 0.25;
        float xx = x + float(k) * s;
        c += w * (Lin(SAMPLE_LOD(img, ls, vec2(xx, y - h), 0.0).rgb) + Lin(SAMPLE_LOD(img, ls, vec2(xx, y + h), 0.0).rgb));
    }
    return c * 0.5;
}

// a line's light at distance d (in lines) from its centre: the spot's width follows the line's own brightness, per
// channel; sqrt(h / pi) keeps the average over the picture
vec3 Spot(vec3 c, float d) {
    vec3 h = mix(vec3(11.0), vec3(4.0), sqrt(saturate(c)));
    return c * exp(-h * d * d) * sqrt(h / kPi);
}

vec4 crt() {
    float curve = q.z;
    vec2 pos = uv * 2.0 - 1.0;
    float vig = 1.0;
    float edge = 1.0;
    vec2 at = uv;
    if (curve > 0.0) {
        vec2 warped = pos * vec2(1.0 + pos.y * pos.y * (1.0 / 32.0) * curve, 1.0 + pos.x * pos.x * (1.0 / 24.0) * curve);
        at = warped * 0.5 + 0.5;
        vec2 inside = min(at, 1.0 - at) * p.xy;
        edge = saturate(min(inside.x, inside.y) / 1.5 + 0.5);
        vig = 1.0 - 0.12 * curve * dot(pos, pos);
    }

    // the beam: the two lines either side of this row, 0..1 from the upper's centre to the lower's
    float yl = at.y * q.y - 0.5;
    float i0 = floor(yl);
    float d = yl - i0;
    vec3 a = Beam(i0, at.x);
    vec3 b = Beam(i0 + 1.0, at.x);
    vec3 flat_ = mix(a, b, d);
    vec3 lit = Spot(a, d) + Spot(b, 1.0 - d);
    float lines = smoothstep(1.6, 3.0, p.y / q.y);
    vec3 c = mix(flat_, lit, p.z * lines);

    // the glow: the light the glass and the phosphor throw about, a ring of the quarter size picture around the pixel
    if (q.x > 0.0) {
        vec2 gpx = 4.0 / p.xy;
        vec3 g = vec3(0.0);
        for (int y = -1; y <= 1; y++)
            for (int x = -1; x <= 1; x++)
                g += (x == 0 && y == 0 ? 0.25 : (x == 0 || y == 0 ? 0.125 : 0.0625)) *
                     Lin(SAMPLE_LOD(glo, ls, at + vec2(float(x), float(y)) * gpx * 1.5, 0.0).rgb);
        c += g * q.x;
    }

    // the mask: three pixels a triad, each colour's column on its third
    float m = p.w * smoothstep(500.0, 900.0, p.y);
    float phase = mod(floor(gl_FragCoord.x), 3.0);
    vec3 on = vec3(phase < 0.5 ? 1.0 : 0.0, phase > 0.5 && phase < 1.5 ? 1.0 : 0.0, phase > 1.5 ? 1.0 : 0.0);
    c *= vec3(1.0 - 0.7 * m) + on * (2.1 * m);

    return vec4(Enc(c * vig * edge), 1.0);
}
#if defined(XBE_ENTRY_glow)
void main() { frag = glow(); }
#elif defined(XBE_ENTRY_crt)
void main() { frag = crt(); }
#endif
)" GPU_FS_END R"(
)";

}  // namespace gpu
