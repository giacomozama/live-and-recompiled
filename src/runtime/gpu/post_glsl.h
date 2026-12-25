#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "gpu/cvd_glsl.h"
#include "gpu/fullscreen_glsl.h"
#include "gpu/smaa.h"

namespace gpu {

// Full-screen passes shared by the native renderers, in GLSL (gpu/glsl.h; a pass's entries are picked by
// XBE_ENTRY_<name>, its vertex shader is the "vs" entry: gpu/fullscreen_glsl.h).
// the frame as an SDR display shows it (gamma p.y, Rec.709) into HDR10: Rec.2020, PQ, white at p.x x 10000 nits.
// encode: the game's picture (t0) under the overlay (t2, premultiplied over transparent, when q.y), its highlights
// taken up to p.z x white above p.w where the mask (t1 when q.x, the picture's 3D, vp its viewport) has them.
// r.x 4: the calibration's peak pattern (g_calibrate) in the picture's place, r.y its square in white's times, r.zw
// the window
// the highlights go as far as the picture's glow says (the mask's blue, below): glow weight 0 takes a share
// (kBaseLift) of the lift, 1 all of it
// mask: r 1 where the finished picture (t0) is still the 3D picture as the 2D came to draw over it (t1), else 0; b the glow weight
// there (t3, kGlowGlsl's), 1 everywhere when p.y (none was kept).
// g also where it is that picture only darkened, by at most half (black drawn see-through: a speech bubble's shadow),
// the share of it left; the highlights follow it, scaled. When p.x, both no more than the mask so far (t2, HdrTrack)
inline const char* kHdrGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 vp; vec4 q; vec4 r; };
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D aux;
layout(TEXB(2)) uniform texture2D ui;
layout(TEXB(3)) uniform texture2D glow;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
vec3 Pq(vec3 y) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    vec3 ym = pow(saturate(y), vec3(m1));
    return pow((c1 + c2 * ym) / (1.0 + c3 * ym), vec3(m2));
}
float Hash(vec2 v) { return fract(sin(dot(v, vec2(12.9898, 78.233))) * 43758.5453); }
)" GPU_CVD_GLSL R"(
// the picture's brightness above the knee p.w bent up toward the peak p.z at white; the hue kept. The brightness is
// the luminance blended with the brightest channel (a saturated blue at 1.0 is far dimmer than a white), and the bend
// is a smoothstep so the lift eases in from the knee instead of starting at a corner. w, the glow weight (the game's
// own stencil glow level, 0 to 1): the peak a surface that doesn't glow reaches is kBaseLift of the way there, the
// lamps and flashes the title marked go all of it. No channel goes past the peak.
const float kBaseLift = 0.35;
vec3 Expand(vec3 c, float w) {
    float peak = 1.0 + (p.z - 1.0) * mix(kBaseLift, 1.0, w);
    float mx = max(c.r, max(c.g, c.b));
    float v = mix(dot(c, vec3(0.2126, 0.7152, 0.0722)), mx, 0.4);
    if (v <= p.w) return c;
    float t = saturate((v - p.w) / (1.0 - p.w));
    float k = (v + (peak - 1.0) * t * t * (3.0 - 2.0 * t)) / v;
    return c * min(k, peak / max(mx, 1e-4));
}
vec4 encode() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    const bool scr = p.x < 0.0;  // linear extended sRGB, 1.0 the system's SDR white (Android), else PQ
    const float scale = abs(p.x);
    vec3 g = texelFetch(img, px, 0).rgb;
    vec4 u = q.y > 0.0 ? texelFetch(ui, px, 0) : vec4(0.0);
    vec3 lin = pow(saturate(u.rgb + g * (1.0 - u.a)), vec3(p.y));
    if (r.x == 4.0) {
        // a square at the peak setting with one at the most PQ carries in its middle: the display shows the two alike
        // once the setting reaches as far as it goes
        vec2 v = abs(vec2((gl_FragCoord.x - r.z * 0.5) / r.w, gl_FragCoord.y / r.w - 0.36));
        float n = all(lessThanEqual(v, vec2(0.05))) ? (scr ? 50.0 : 1.0) / scale : all(lessThanEqual(v, vec2(0.15))) ? r.y : 0.0;
        lin = pow(saturate(u.rgb), vec3(p.y)) + n * (1.0 - u.a);
    } else if (q.x > 0.0 && u.a < 1.0) {
        // k the share of the 3D left. Highlights taken from the 3D as it was and darkened after (s, linear): taken
        // from the darkened picture, a faint shadow over a light cut them off and showed as a solid dark patch
        vec4 mk = SAMPLE_LOD(aux, ls, (gl_FragCoord.xy - vp.xy) * vp.zw, 0.0);
        float k = mk.g;
        float m = saturate(k * 2.0);
        if (m > 0.0) {
            float s = pow(clamp(k, 0.5, 1.0), p.y);
            // a step of triangular dither: the 8 bit picture's steps are stretched with its highlights
            float d = (Hash(gl_FragCoord.xy + q.z) + Hash(gl_FragCoord.xy + q.z + 17.0) - 1.0) / 255.0;
            vec3 gl = pow(saturate(g + d), vec3(p.y));
            lin += (Expand(min(gl / s, vec3(1.0)), mk.b) * s - pow(saturate(g), vec3(p.y))) * ((1.0 - u.a) * m);
        }
    }
    // Rec.2020 from Rec.709, the rows as written; GLSL fills columns, so lin * to2020 is the product with the rows
    const mat3 to2020 = mat3(0.627404, 0.329283, 0.043313,
                             0.069097, 0.919540, 0.011362,
                             0.016391, 0.088013, 0.895595);
    lin = CvdLinear(lin, q.w);
    if (scr) return vec4(lin * scale, 1.0);
    return vec4(Pq((lin * to2020) * scale), 1.0);
}
vec4 mask() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    vec3 f = texelFetch(img, px, 0).rgb, c = texelFetch(aux, px, 0).rgb;
    float m = any(greaterThan(abs(f - c), vec3(0.5 / 255.0))) ? 0.0 : 1.0;
    float k = m;
    if (m == 0.0) {
        float was = max(c.r, max(c.g, c.b));
        float left = max(f.r, max(f.g, f.b)) / max(was, 1.0 / 255.0);
        if (left >= 0.5 && left < 1.0 && all(lessThan(abs(f - c * left), vec3(1.5 / 255.0)))) k = left;
    }
    if (p.x > 0.0) {
        vec2 before = texelFetch(ui, px, 0).rg;
        m = min(m, before.r);
        k *= before.g;
    }
    return vec4(m, k, p.y > 0.0 ? 1.0 : texelFetch(glow, px, 0).r, 1.0);
}
#if defined(XBE_ENTRY_encode)
void main() { frag = encode(); }
#elif defined(XBE_ENTRY_mask)
void main() { frag = mask(); }
#endif
)" GPU_FS_END R"(
)";

// the game's glow as a weight: the stencil (t1, the depth's) holds the level (1 to 15, 0 none) its draws gave what they
// drew, in the low nibble and in the high one (sub_000DB6F0). o.x 1: the title's outline marks own the top two bits
// (multiplayer), the high nibble's with them: the glow is not told apart there, every pixel counts as glowing. A level
// of 5 or more is all of it
inline const char* kGlowGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 o; };
layout(TEXB(1)) uniform utexture2D sten;
)" GPU_FS_BEGIN R"(
vec4 glow() {
    if (o.x > 0.0) return vec4(1.0);
    uint s = texelFetch(sten, ivec2(gl_FragCoord.xy), 0).x;
    return vec4(saturate(float(max(s & 15u, s >> 4)) / 5.0));
}
#if defined(XBE_ENTRY_glow)
void main() { frag = glow(); }
#endif
)" GPU_FS_END R"(
)";

// the HUD kept apart from the upscaler (VulkanBackend::HudApart): the upscaler's picture of the 3D (t0, at the output's size) with the 2D
// laid back over it. Where the mask (t2, kHdrGlsl's, at the picture's size) says the finished picture (t1) is no
// longer its 3D, the finished picture upscaled itself: Catmull-Rom from 9 bilinear taps, held to its nearest 4
// pixels' range so the text's edges don't ring. p.xy: one output pixel; p.zw: the picture's size; q.x: tint what came
// from the picture (XBE_HUD_SPLIT_VIEW); q.y: the upscaler's alone, the 2D to be drawn again over it (HudNative); q.z: the picture alone, scaled up
inline const char* kHudApartGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; };
layout(TEXB(0)) uniform texture2D up;
layout(TEXB(1)) uniform texture2D img;
layout(TEXB(2)) uniform texture2D msk;
layout(SMPB(0)) uniform sampler ls;
)" GPU_FS_BEGIN R"(
vec3 Tap(float x, float y) { return SAMPLE_LOD(img, ls, vec2(x, y), 0.0).rgb; }
vec4 hudmix() {
    vec4 u = texelFetch(up, ivec2(gl_FragCoord.xy), 0);
    vec2 uv = gl_FragCoord.xy * p.xy;
    float m = q.z > 0.0 ? 0.0 : SAMPLE_LOD(msk, ls, uv, 0.0).r;
    if (m >= 1.0 || q.y > 0.0) return u;
    vec2 size = p.zw;
    vec2 pos = uv * size - 0.5;
    vec2 tc = floor(pos);
    vec2 f = pos - tc;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 t0 = (tc - 0.5) / size;
    vec2 t3 = (tc + 2.5) / size;
    vec2 t12 = (tc + 0.5 + w2 / w12) / size;
    vec3 c = Tap(t0.x, t0.y) * (w0.x * w0.y) + Tap(t12.x, t0.y) * (w12.x * w0.y) + Tap(t3.x, t0.y) * (w3.x * w0.y) +
             Tap(t0.x, t12.y) * (w0.x * w12.y) + Tap(t12.x, t12.y) * (w12.x * w12.y) +
             Tap(t3.x, t12.y) * (w3.x * w12.y) + Tap(t0.x, t3.y) * (w0.x * w3.y) +
             Tap(t12.x, t3.y) * (w12.x * w3.y) + Tap(t3.x, t3.y) * (w3.x * w3.y);
    ivec2 b = ivec2(tc);
    ivec2 last = ivec2(size) - 1;
    vec3 a0 = texelFetch(img, clamp(b, ivec2(0), last), 0).rgb;
    vec3 a1 = texelFetch(img, clamp(b + ivec2(1, 0), ivec2(0), last), 0).rgb;
    vec3 a2 = texelFetch(img, clamp(b + ivec2(0, 1), ivec2(0), last), 0).rgb;
    vec3 a3 = texelFetch(img, clamp(b + ivec2(1, 1), ivec2(0), last), 0).rgb;
    c = clamp(c, min(min(a0, a1), min(a2, a3)), max(max(a0, a1), max(a2, a3)));
    if (q.x > 0.0) c = mix(c, vec3(1.0, 0.0, 1.0), 0.35);
    return vec4(mix(c, u.rgb, m), u.a);
}
#if defined(XBE_ENTRY_hudmix)
void main() { frag = hudmix(); }
#endif
)" GPU_FS_END R"(
)";

// a D24S8 depth buffer as the console's memory holds it, read through a 32 bit color format:
// R G B A take the bytes order picks.
// fur.x 1: the frame (t2) holds fur's mark in its alpha (ProgramShading::unsharpened), and a pixel fur mostly covers
// takes fur's depth for the depth of field: the strands at its edge and the shells between write none (the depth
// pass leaves what they cover faintly to what's behind), so the composite blurred them by the background's, sharp
// fur fading into a blurred background and blurred fur left sharp at its edge over a sharp one. Fur's depth there is
// the nearest of the covered pixels around that wrote theirs, the skin and the dense shells near it: rings out to 8
// console pixels (fur.z host pixels each), the first ring with one nearer. fur.y: frame pixels per depth pixel
inline const char* kDepthBytesGlsl = R"(#version 450
layout(CBUF(1)) uniform B {
    vec4 order;
    vec4 fur;
#ifdef DEPTH_SIZE_CONSTANT
    vec4 host_size;
#endif
};
#ifdef DEPTH_MULTISAMPLED
layout(TEXB(0)) uniform texture2DMS img;
layout(TEXB(1)) uniform utexture2DMS sten;
float DepthAt(ivec2 p) { return texelFetch(img, p, 0).x; }
#ifdef DEPTH_SIZE_CONSTANT
// OpenGL before 4.50 cannot ask a multisampled texture's size without ARB_texture_query_samples: the size rides in the
// constants (host_size: width, height) and the stencil texture's value is in its red channel
uint StencilAt(ivec2 p) { return texelFetch(sten, p, 0).x; }
ivec2 DepthSize() { return ivec2(host_size.xy); }
#else
uint StencilAt(ivec2 p) { return texelFetch(sten, p, 0).y; }
ivec2 DepthSize() { return textureSize(img); }
#endif
#else
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform utexture2D sten;
uint StencilAt(ivec2 p) { return texelFetch(sten, p, 0).x; }
float DepthAt(ivec2 p) { return texelFetch(img, p, 0).x; }
ivec2 DepthSize() { return textureSize(img, 0); }
#endif
layout(TEXB(2)) uniform texture2D mark;
)" GPU_FS_BEGIN R"(
bool furred(ivec2 p) { return texelFetch(mark, ivec2(vec2(p) * fur.y), 0).a >= 0.5; }
float depthof(ivec2 p) {
    float own = saturate(DepthAt(p));
    if (fur.x == 0.0 || !furred(p)) return own;
    ivec2 size = DepthSize();
    for (int ring = 1; ring <= 8; ring++) {
        float best = own;
        for (int t = 0; t < 8; t++) {
            float ang = (float(t) + float(ring & 1) * 0.5) * 0.7853982;
            ivec2 q = clamp(p + ivec2(roundEven(vec2(cos(ang), sin(ang)) * float(ring) * fur.z)), ivec2(0), size - 1);
            float z = saturate(DepthAt(q));
            if (z < best && furred(q)) best = z;
        }
        if (best < own) return best;
    }
    return own;
}
uint depthword() {
    uint z = uint(roundEven(depthof(ivec2(gl_FragCoord.xy)) * 16777215.0));
    // fur.w 1: the outlines' marks (g_outlines, the stencil's top two bits) left out, as the title wrote none
    return z << 8 | (StencilAt(ivec2(gl_FragCoord.xy)) & (fur.w > 0.0 ? 63u : 255u));
}
vec4 psmain() {
    uint d = depthword();
    return vec4(float((d >> (uint(order.x) * 8u)) & 255u) / 255.0, float((d >> (uint(order.y) * 8u)) & 255u) / 255.0,
                float((d >> (uint(order.z) * 8u)) & 255u) / 255.0, float((d >> (uint(order.w) * 8u)) & 255u) / 255.0);
}
#if defined(XBE_ENTRY_psmain)
void main() { frag = psmain(); }
#endif
)" GPU_FS_END R"(
)";

// the effects over the frame's 3D picture (app::Settings) past SMAA (kSmaaHeadGlsl): grade's chromatic aberration and
// film grain. px: 1 / size, size; opts: aberration, grain (0 to 1), the frame's grain seed
inline const char* kPostGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; vec4 opts; };
layout(TEXB(0)) uniform texture2D img;
layout(SMPB(0)) uniform sampler ls;
)" GPU_FS_BEGIN R"(
float hash(vec2 p) {
    vec3 p3 = fract(p.xyx * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}
vec4 grade() {
    vec4 c = SAMPLE_LOD(img, ls, uv, 0.0);
    // red and blue pulled apart along the radius, up to 0.6% of the frame at the corners
    vec2 d = (uv - 0.5) * opts.x * 0.012;
    c.r = SAMPLE_LOD(img, ls, uv + d, 0.0).r;
    c.b = SAMPLE_LOD(img, ls, uv - d, 0.0).b;
    // grain: noise per pixel, two hashes summed so it gathers around 0, new each frame, strongest in the shadows
    vec2 g = floor(gl_FragCoord.xy) + opts.z * vec2(37.13, 17.71);
    float n = 0.5 * (hash(g) + hash(g + vec2(113.7, 271.3)));
    float l = dot(c.rgb, vec3(0.299, 0.587, 0.114));
    c.rgb = saturate(c.rgb + (n - 0.5) * opts.y * 0.3 * (1.0 - 0.6 * l));
    return c;
}
#if defined(XBE_ENTRY_grade)
void main() { frag = grade(); }
#endif
)" GPU_FS_END R"(
)";

// ambient occlusion over the 3D picture, before the title's own passes read it (ApplyOcclusion). occlusion, at half
// the size, from the depth (t0 and t1): each pixel's view space position and its normal from its neighbours, then
// samples on a spiral within the reach, each occluding by the cosine of its direction to the normal, less where it lies
// farther than the reach; blurx and blury (the occlusion at t0, the depth at t1) blur it across like depths alone. Every
// depth is a texel's own, read at its centre, and a position is that centre's: a half size pixel's centre lies on the
// corner of four depth texels, where which one a lookup took flipped with the coordinate's rounding (row by row, in
// diagonal bands across the frame), and a tap's position off its texel's centre lay off the surface, both striping flat
// ground (F3 capture 093203_0);
// apply (the picture at t0, the occlusion at t1) darkens the picture by it. b1: px the picture's 1 / size, the reach,
// the strength; frame the guest size and A, B of depth = A + B / w; vp the viewport's x y scale and offset; pr and pr2
// the projection's x row (x, z, w) and y row (y, z, w); pr.w 1 turns each pixel's spiral by the gradient noise it had
// before the 4x4 tile (XBE_AO_OLD_NOISE, Vulkan), 0 otherwise; pr2.w 1 counts each tap by its cosine past 0.1 as before
// the fold threshold and the layer test (XBE_AO_OLD_FOLD, Vulkan), 0 otherwise
inline const char* kOcclusionGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; vec4 frame; vec4 vp; vec4 pr; vec4 pr2; };
layout(TEXB(0)) uniform texture2D a;
layout(TEXB(1)) uniform texture2D b;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
// the centre of the depth texel holding uv; Base: the top left texel of a half size pixel's four
vec2 Snap(vec2 uv) { return (floor(uv / px.xy) + 0.5) * px.xy; }
vec2 Base(vec4 p) { return (floor(p.xy) * 2.0 + 0.5) * px.xy; }
float DepthAt(vec2 uv) { return SAMPLE_LOD(b, ps, Snap(uv), 0.0).r; }
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
vec3 ViewAt(vec2 uv) {
    uv = Snap(uv);
    float w = ViewW(SAMPLE_LOD(b, ps, uv, 0.0).r), z = -w;
    vec2 clip = (uv * frame.xy - vp.zw) * w / vp.xy;
    return vec3((clip.x - pr.y * z - pr.z) / pr.x, (clip.y - pr2.y * z - pr2.z) / pr2.x, z);
}
// the normal at the depth texel holding uv, whose position is p, facing the camera: the neighbour on the nearer side of
// each axis, so an edge doesn't bend it
vec3 NormalAt(vec2 uv, vec3 p) {
    uv = Snap(uv);
    vec3 r = ViewAt(uv + vec2(px.x, 0.0)) - p, l = p - ViewAt(uv - vec2(px.x, 0.0));
    vec3 u = ViewAt(uv + vec2(0.0, px.y)) - p, d = p - ViewAt(uv - vec2(0.0, px.y));
    vec3 n = normalize(cross(abs(r.z) < abs(l.z) ? r : l, abs(u.z) < abs(d.z) ? u : d));
    return dot(n, p) > 0.0 ? -n : n;
}
vec4 occlusion() {
    vec2 uv = Base(gl_FragCoord);
    if (DepthAt(uv) >= 0.9999999) return vec4(1.0);
    vec3 p = ViewAt(uv);
    vec3 n = NormalAt(uv, p);
    // the reach in guest pixels; under two it would sample the pixel's own surface
    float reach = px.z, w = -p.z;
    float rpx = reach * abs(pr.x * vp.x) / w;
    if (rpx < 2.0) return vec4(1.0);
    // the spiral's turn, per pixel from a 4x4 tile: each four pixels along a row or a column hold all four quarter
    // turns, so the blur, which at a crease between two surfaces runs along it alone, evens them out there. The
    // gradient noise it had came round again every 9 pixels along a row, past the blur's reach: the crease where the
    // cave's wall goes into the river (F3 capture 172748_0) was shaded in dashes some 18 pixels apart, fixed to the
    // screen, its darkness swinging by some 18% (the passes run over the capture's depth)
    uvec2 tile = uvec2(gl_FragCoord.xy) & 3u;
    float turn = pr.w > 0.5 ? 6.2831853 * fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))))
                            : 6.2831853 * (float((((tile.x + tile.y) & 3u) * 4u + tile.x)) + 0.5) / 16.0;
    float sum = 0.0, r2 = reach * reach;
    const int kTaps = 12;
    for (int k = 0; k < kTaps; k++) {
        float f = (float(k) + 0.5) / float(kTaps), ang = f * 7.0 * 6.2831853 + turn;  // seven turns
        vec2 q = uv + rpx * f * vec2(cos(ang), sin(ang)) / frame.xy;
        vec3 t = ViewAt(q), v = t - p;
        float vv = dot(v, v), fall = max(1.0 - vv / r2, 0.0), c = dot(v, n) * inversesqrt(vv + 1e-4 * r2);
        float e = max(c - 0.5, 0.0);
        if (pr2.w > 0.5) {
            sum += fall * max(c - 0.1, 0.0);
        } else {
            if (e * fall > 0.0) {
                // a tap on a surface facing as this one does is a layer laid over it, not something standing out of
                // it: the leaves the caves lay as sheets some 19 units off their walls (F3 capture 181740_0) drew
                // their outlines on the wall round them. Under a table or a ledge the occluder faces the other way,
                // and a wall into the floor or the next facet of a fold at least 45 degrees off, so those still count
                float layer = smoothstep(0.75, 0.95, dot(NormalAt(q, t), n));
                sum += fall * e * e * 7.2 * (1.0 - layer);
            }
        }
    }
    // a tap counts by the square of how far its cosine to the normal passes 0.5, so where two flat faces of one
    // surface meet in a shallow fold, which the game shades as one smooth surface (the caves' rock, its facets folded
    // by up to some 45 degrees), the occlusion leaves it be: a fold's darkness was some 0.65 at the crease from 45
    // degrees up, as deep as a corner's, and drew the walls' facets in dark lines (F3 captures 180346_0, 180353_0).
    // Now folds to 40 degrees take none, 45 a tenth of it, corners of 65 degrees and more (a wall into the floor,
    // something stood on the ground) as much as they had, the sevenfold making up for the square
    // a linear falloff and thrice the sum: with the square of it and twice, a contact shadow darkened by a fifth at most
    float o = saturate(1.0 - px.w * 3.0 * sum / float(kTaps));
    return vec4(mix(1.0, o, saturate(rpx / 2.0 - 1.0)));
}
// the half size occlusion at its own pixels' centres (uv), the depth at their top left texels' (zuv, as the occlusion's)
vec4 Blur(vec2 uv, vec2 zuv, vec2 dir) {
    float w0 = ViewW(DepthAt(zuv)), sum = 0.0, weights = 0.0;
    for (int k = -3; k <= 3; k++) {
        float wt = exp(-float(k * k) / 8.0) * saturate(1.0 - 20.0 * abs(ViewW(DepthAt(zuv + dir * float(k))) - w0) / w0);
        sum += SAMPLE_LOD(a, ps, uv + dir * float(k), 0.0).r * wt;
        weights += wt;
    }
    return vec4(weights > 0.0 ? sum / weights : SAMPLE_LOD(a, ps, uv, 0.0).r);
}
vec4 blurx() { return Blur(uv, Base(gl_FragCoord), vec2(px.x * 2.0, 0.0)); }
vec4 blury() { return Blur(uv, Base(gl_FragCoord), vec2(0.0, px.y * 2.0)); }
vec4 apply() {
    vec4 c = SAMPLE_LOD(a, ps, uv, 0.0);
    c.rgb *= SAMPLE_LOD(b, ls, uv, 0.0).r;
    return c;
}
#if defined(XBE_ENTRY_occlusion)
void main() { frag = occlusion(); }
#elif defined(XBE_ENTRY_blurx)
void main() { frag = blurx(); }
#elif defined(XBE_ENTRY_blury)
void main() { frag = blury(); }
#elif defined(XBE_ENTRY_apply)
void main() { frag = apply(); }
#endif
)" GPU_FS_END R"(
)";

// camera motion blur over the 3D picture (ApplyPost, first of its effects): each pixel's view space position from the
// depth (t1), as the occlusion's, taken by d0..d2 to where the camera of the frame before saw it, the pixel's way
// across the screen since then; the picture (t0) averaged along it, scaled and held to a length. What lies near the
// camera (the player's character the camera follows, a weapon held up to it) stays sharp and keeps out of the blur
// around it: the camera's own motion says nothing of how it moves. b1: px the picture's 1 / size, the scale (the
// shutter's share of the time between pictures over the frame's pictures), the longest way as a share of the height;
// frame, vp, pr, pr2 as the occlusion's; d0..d2 the rows of view now to view before (row . (p, 1))
inline const char* kMotionBlurGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; vec4 frame; vec4 vp; vec4 pr; vec4 pr2; vec4 d0; vec4 d1; vec4 d2; };
layout(TEXB(0)) uniform texture2D a;
layout(TEXB(1)) uniform texture2D b;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
vec3 ViewAt(vec2 uv, float w) {
    float z = -w;
    vec2 clip = (uv * frame.xy - vp.zw) * w / vp.xy;
    return vec3((clip.x - pr.y * z - pr.z) / pr.x, (clip.y - pr2.y * z - pr2.z) / pr2.x, z);
}
vec2 UvOf(vec3 v) {
    vec2 clip = vec2(pr.x * v.x + pr.y * v.z + pr.z, pr2.x * v.y + pr2.y * v.z + pr2.z);
    return (clip / -v.z * vp.xy + vp.zw) / frame.xy;
}
// none of the blur nearer than 150 units (a metre and a half), all of it past 400
float Far(float w) { return saturate((w - 150.0) / 250.0); }
vec4 blur() {
    vec4 c = SAMPLE_LOD(a, ps, uv, 0.0);
    float w = ViewW(SAMPLE_LOD(b, ps, uv, 0.0).r);
    vec3 p = ViewAt(uv, w);
    vec3 q = vec3(dot(d0.xyz, p) + d0.w, dot(d1.xyz, p) + d1.w, dot(d2.xyz, p) + d2.w);
    if (q.z > -1.0) return c;  // behind the camera before
    vec2 way = (UvOf(q) - uv) * frame.xy * px.z * Far(w);  // guest pixels
    float len = length(way), most = px.w * frame.y;
    if (len < 0.5) return c;
    if (len > most) way *= most / len;
    vec2 stp = way / frame.xy;
    // taps across the way, centred on the pixel, each pixel's own offset into them so the steps don't band
    float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    vec4 sum = c;
    float weights = 1.0;
    const int kTaps = 16;
    for (int k = 0; k < kTaps; k++) {
        vec2 t = uv + stp * ((float(k) + jitter) / float(kTaps) - 0.5);
        float wt = Far(ViewW(SAMPLE_LOD(b, ps, t, 0.0).r));
        sum += SAMPLE_LOD(a, ls, t, 0.0) * wt;
        weights += wt;
    }
    return sum / weights;
}
#if defined(XBE_ENTRY_blur)
void main() { frag = blur(); }
#endif
)" GPU_FS_END R"(
)";

// the camera's own motion at each pixel (XBE_MOTION_STATIC), as the motion blur finds where a pixel was in the frame
// before from its depth (t1) and the rows taking view space now to the frame before's (d0 to d2): where it was, in UV
// units, less where it is, as the motion pass's draws write it (the picture before's position less this one's)
inline const char* kMotionCameraGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; vec4 frame; vec4 vp; vec4 pr; vec4 pr2; vec4 d0; vec4 d1; vec4 d2; };
layout(TEXB(0)) uniform texture2D a;
layout(TEXB(1)) uniform texture2D b;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
#if defined(XBE_ENTRY_resolve_ms) || defined(XBE_ENTRY_fill_ms)
layout(TEXB(3)) uniform texture2DMS vms;
#endif
)" GPU_FS_BEGIN R"(
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
vec3 ViewAt(vec2 uv, float w) {
    float z = -w;
    vec2 clip = (uv * frame.xy - vp.zw) * w / vp.xy;
    return vec3((clip.x - pr.y * z - pr.z) / pr.x, (clip.y - pr2.y * z - pr2.z) / pr2.x, z);
}
vec2 UvOf(vec3 v) {
    vec2 clip = vec2(pr.x * v.x + pr.y * v.z + pr.z, pr2.x * v.y + pr2.y * v.z + pr2.z);
    return (clip / -v.z * vp.xy + vp.zw) / frame.xy;
}
vec2 camera() {
    vec3 p = ViewAt(uv, ViewW(SAMPLE_LOD(b, ps, uv, 0.0).r));
    vec3 q = vec3(dot(d0.xyz, p) + d0.w, dot(d1.xyz, p) + d1.w, dot(d2.xyz, p) + d2.w);
    // behind the camera of the picture before (geometry the camera is passing or turning towards), where it has no
    // place: taken at its nearest, a far vector out of the picture, not a stand-still that history would be read from
    q.z = min(q.z, -1.0);
    return UvOf(q) - uv;
}
// MotionInDraw: the draws that moved wrote their motion into the velocity (a), the rest left what the clear put there
// (past 60000: no draw's), which is the camera's alone. resolve: as the camera moved, from the depth (b); fill: not
// known, none
vec2 drawn() {
    vec2 v = texelFetch(a, ivec2(gl_FragCoord.xy), 0).xy;
#if defined(XBE_ENTRY_resolve_ms) || defined(XBE_ENTRY_fill_ms)
    vec2 q = texelFetch(vms, ivec2(gl_FragCoord.xy), 0).xy;  // multisampled draws': the first sample
    if (q.x < 60000.0) v = q;
#endif
    return v;
}
// px.x scales it all: the picture's time against the picture shown before it (MotionScale)
#if defined(XBE_ENTRY_resolve) || defined(XBE_ENTRY_resolve_ms)
void main() {
    vec2 v = drawn();
    frag = vec4((v.x > 60000.0 ? camera() : v) * px.x, 0.0, 0.0);
}
#endif
#if defined(XBE_ENTRY_fill) || defined(XBE_ENTRY_fill_ms)
void main() {
    vec2 v = drawn();
    frag = vec4(v.x > 60000.0 ? vec2(0.0) : v * px.x, 0.0, 0.0);
}
#endif
)" GPU_FS_END R"(
)";

// XBE_MOTION_VIEW: a picture's motion vectors (t1, UV units) over it (t0), against the picture shown before it (t2).
// size: picture width and height; opts: the view, then the jitter of the picture before less this one's, in UV units.
// View 1 colours the motion by its direction, fully at 8 pixels or more, over the picture in grey; 2 takes the picture
// before along the motion and shows in red where this one is outside the colours of its 3x3 there (a jittered
// picture's edges land a sub-pixel apart, which that takes in; right motion: red only where the picture itself
// changed, light, particles, things uncovered); 3 does the same without the motion, to compare 2 with
inline const char* kMotionViewGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 size; vec4 opts; };
layout(TEXB(0)) uniform texture2D now;
layout(TEXB(1)) uniform texture2D mv;
layout(TEXB(2)) uniform texture2D before;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
vec4 view() {
    vec2 v = SAMPLE_LOD(mv, ps, uv, 0.0).xy;
    vec3 c = SAMPLE_LOD(now, ps, uv, 0.0).rgb;
    float grey = dot(c, vec3(0.3, 0.59, 0.11)) * 0.6;
    if (opts.x < 1.5) {
        vec2 px = v * size.xy;
        float len = length(px);
        vec3 dir = vec3(0.5 + 0.5 * px / max(len, 1e-6), 0.5 - 0.5 * px.x / max(len, 1e-6));
        return vec4(mix(vec3(grey), dir, saturate(len / 8.0)), 1.0);
    }
    vec2 at = uv + opts.yz + (opts.x < 2.5 ? v : vec2(0.0));
    // against the box of the picture before's 3x3 there: a jittered picture's edges fall a sub-pixel apart each time,
    // which the box takes in, so red is the picture before missed by more than a pixel, or changed
    vec3 lo = vec3(1e9), hi = vec3(-1e9);
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec3 b = SAMPLE_LOD(before, ps, at + vec2(float(x), float(y)) / size.xy, 0.0).rgb;
            lo = min(lo, b);
            hi = max(hi, b);
        }
    vec3 off = max(lo - c, vec3(0.0)) + max(c - hi, vec3(0.0));
    return vec4(mix(vec3(grey), vec3(1.0, 0.0, 0.0), saturate(length(off) * 4.0)), 1.0);
}
#if defined(XBE_ENTRY_view)
void main() { frag = view(); }
#endif
)" GPU_FS_END R"(
)";

// outlines round the marked objects (g_outlines, ApplyPost after the motion blur, before SMAA smooths them): the
// picture (t0), the stencil (t1) whose top two bits hold each pixel's mark (d3d::OutlineMark: 1 green, 2 red, 3
// light blue), and the depth (t2); STENCIL_GREEN: the stencil read from its second channel (D3D11). An unmarked
// pixel takes the line's colour where the nearest marked one (looked for on rings of 16,
// a pixel apart, out to px.z) lies within the line's width: px.z near the camera, down to 40% of it for a marked pixel
// further than px.w units (opts: the depth's frame.z and frame.w as the motion blur's, opts.z 1 when known), solid but
// for its outermost pixel, in the team colours opts.w picks (g_team_colors: 1 blue, orange and light grey). Only
// marks still in front show: no line through a wall
inline const char* kOutlineGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; vec4 opts; };
layout(TEXB(0)) uniform texture2D a;
layout(TEXB(1)) uniform utexture2D sten;
layout(TEXB(2)) uniform texture2D depth;
)" GPU_FS_BEGIN R"(
uint stencilat(ivec2 p) { return texelFetch(sten, p, 0).x; }
uint markat(ivec2 p, ivec2 size) { return (stencilat(clamp(p, ivec2(0), size - 1)) >> 6) & 3u; }
float ViewW(float d) { return opts.y / min(d - opts.x, -1e-7); }
vec4 outline() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 c = texelFetch(a, p, 0);
    ivec2 size = textureSize(sten, 0);
    if (opts.w > 1.5) return vec4(markat(p, size) != 0u ? vec3(1.0) : vec3(0.0), c.a);  // XBE_SILHOUETTE
    if (markat(p, size) != 0u) return c;
    uint mark = 0u;
    ivec2 at = p;
    float dist = 1e9;
    const int kMost = 4;
    int rings = min(int(ceil(px.z)), kMost);
    for (int r = 1; r <= rings && mark == 0u; r++) {
        for (int k = 0; k < 16; k++) {
            float ang = float(k) * 0.39269908;
            ivec2 off = ivec2(roundEven(vec2(cos(ang), sin(ang)) * float(r)));
            uint m = markat(p + off, size);
            float d = length(vec2(off));
            if (m != 0u && d < dist) {
                mark = m;
                dist = d;
                at = clamp(p + off, ivec2(0), size - 1);
            }
        }
    }
    if (mark == 0u) return c;
    float width = px.z;
    if (opts.z > 0.0) width *= clamp(px.w / ViewW(texelFetch(depth, at, 0).x), 0.4, 1.0);
    width = max(width, 1.0);
    float cover = saturate(width - dist + 1.0);
    vec3 col = opts.w > 0.5
        ? (mark == 2u ? vec3(1.0, 0.58, 0.0) : mark == 1u ? vec3(0.1, 0.5, 1.0) : vec3(0.88, 0.88, 0.88))
        : (mark == 2u ? vec3(0.92, 0.12, 0.08) : mark == 1u ? vec3(0.15, 0.88, 0.2) : vec3(0.55, 0.75, 1.0));
    return vec4(mix(c.rgb, col, cover * 0.82), c.a);
}
#if defined(XBE_ENTRY_outline)
void main() { frag = outline(); }
#endif
)" GPU_FS_END R"(
)";

// Smooth depth of field (app::Settings::smooth_depth_of_field, Vulkan): the title's composite (NoteDepthOfField's
// table, its blur at each host depth) drawn as a lens blur at the picture's size, in place of its 128x128 copy of the
// frame cross-faded in. A pixel's blur is the table's at its depth, signed: negative nearer than the focus (the least
// blur), a disc of up to dof.x half size pixels across at 1. A blurred foreground spreads over what's behind it and an
// in focus one doesn't smear into the blurred background round it (the copy's halo).
// down (t0 the depth, t1 the frame, t2 the table): half size, the colour of the four pixels and their blur in alpha,
// the nearest's when one is nearer than the focus. A pixel fur's mark covers (fur.x, the frame's alpha, as
// kDepthBytesGlsl) takes the depth of the nearest covered pixel round it that wrote one.
// nearh and nearv (t0 the half size picture, then nearh's): the most near blur reaching each half size pixel, along a
// row then a column. gather (t0 the half size picture, t1 nearv's): the disc, alpha how much of it to lay over the
// pixel. apply (t0 the frame, t1 gather's, t2 the depth, t3 the table): onto the frame, its alpha as the title's
// composite left it. b1: px 1 / size and size, hp the same at half size, dof the most blur in half size pixels, the
// focus depth, fur.x and fur.z of kDepthBytesGlsl
inline const char* kSmoothDofGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; vec4 hp; vec4 dof; };
layout(TEXB(0)) uniform texture2D a;
layout(TEXB(1)) uniform texture2D b;
layout(TEXB(2)) uniform texture2D c;
layout(TEXB(3)) uniform texture2D d;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
// the blur at a host depth from the table (its 256 bins over 0..1, t2 in down), signed by the side of the focus.
float Blur(float z) {
    float k = SAMPLE_LOD(c, ls, vec2(z, 0.5), 0.0).r;
    return z < dof.y ? -k : k;
}
bool Furred(ivec2 p) { return texelFetch(b, p, 0).a >= 0.5; }
float DepthOf(ivec2 p) {
    float own = saturate(texelFetch(a, p, 0).r);
    if (dof.z == 0.0 || !Furred(p)) return own;
    ivec2 size = ivec2(px.zw);
    for (int ring = 1; ring <= 8; ring++) {
        float best = own;
        for (int t = 0; t < 8; t++) {
            float ang = (float(t) + float(ring & 1) * 0.5) * 0.7853982;
            ivec2 q = clamp(p + ivec2(roundEven(vec2(cos(ang), sin(ang)) * float(ring) * dof.w)), ivec2(0), size - 1);
            float z = saturate(texelFetch(a, q, 0).r);
            if (z < best && Furred(q)) best = z;
        }
        if (best < own) return best;
    }
    return own;
}
vec4 down() {
    ivec2 base = ivec2(gl_FragCoord.xy) * 2, last = ivec2(px.zw) - 1;
    vec3 col = vec3(0.0);
    float nearest = 0.0, far = 0.0;
    for (int k = 0; k < 4; k++) {
        ivec2 q = min(base + ivec2(k & 1, k >> 1), last);
        col += texelFetch(b, q, 0).rgb;
        float f = Blur(DepthOf(q));
        nearest = min(nearest, f);
        far += max(f, 0.0);
    }
    return vec4(col / 4.0, nearest < 0.0 ? nearest : far / 4.0);
}
// the most near blur along an axis whose disc reaches the pixel
vec4 NearAlong(vec2 uv, vec2 stp, bool first) {
    float r = dof.x, most = 0.0;
    for (int k = -16; k <= 16; k++) {
        if (abs(float(k)) > r + 1.0) continue;
        vec4 t = SAMPLE_LOD(a, ps, uv + stp * float(k), 0.0);
        float n = first ? max(-t.a, 0.0) : t.r;
        if (n * r >= abs(float(k)) - 0.5) most = max(most, n);
    }
    return vec4(most, 0.0, 0.0, 1.0);
}
vec4 nearh() { return NearAlong(uv, vec2(hp.x, 0.0), true); }
vec4 nearv() { return NearAlong(uv, vec2(0.0, hp.y), false); }
vec4 gather() {
    vec4 own = SAMPLE_LOD(a, ps, uv, 0.0);
    float R = dof.x, rown = abs(own.a) * R;
    float r = max(rown, SAMPLE_LOD(b, ps, uv, 0.0).r * R);
    if (r < 0.5) return vec4(own.rgb, 0.0);
    // taps spread evenly over the disc, a golden angle apart, about one per two half size pixels
    int n = clamp(int(ceil(1.5708 * r * r)), 12, 96);
    vec3 sum = own.rgb;
    float total = 1.0, front = 0.0;
    for (int k = 0; k < n; k++) {
        float f = sqrt((float(k) + 0.5) / float(n)), ang = float(k) * 2.3999632;
        vec2 o = f * r * vec2(cos(ang), sin(ang));
        vec4 t = SAMPLE_LOD(a, ls, uv + o * hp.xy, 0.0);
        float reach = abs(t.a) * R, dist = f * r;
        // nearer: its own disc spreads over this pixel; else no farther than this pixel's own blur, so what is in
        // focus round a blurred pixel stays out of it
        bool nearer = t.a < own.a - 0.02;
        float w = saturate((nearer ? reach : min(reach, rown)) - dist + 1.0);
        sum += t.rgb * w;
        total += w;
        if (nearer) front += w;
    }
    float cover = max(saturate(rown - 0.5), saturate(2.0 * front / total));
    return vec4(sum / total, cover);
}
vec4 apply() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    vec4 sharp = texelFetch(a, px, 0);
    vec4 soft = SAMPLE_LOD(b, ls, uv, 0.0);
    float k = SAMPLE_LOD(d, ls, vec2(saturate(texelFetch(c, px, 0).r), 0.5), 0.0).r;
    return vec4(mix(sharp.rgb, soft.rgb, soft.a), k + sharp.a * (1.0 - k));
}
#if defined(XBE_ENTRY_down)
void main() { frag = down(); }
#elif defined(XBE_ENTRY_nearh)
void main() { frag = nearh(); }
#elif defined(XBE_ENTRY_nearv)
void main() { frag = nearv(); }
#elif defined(XBE_ENTRY_gather)
void main() { frag = gather(); }
#elif defined(XBE_ENTRY_apply)
void main() { frag = apply(); }
#endif
)" GPU_FS_END R"(
)";

// SMAA (gpu/smaa.h) in its custom shading language mode, a source per pass (SmaaGlsl). No texture is handed to a
// function: SMAA's texture arguments become unused uints and its sampling macros read the global of the argument's
// name, which the pass declares.
inline const char* kSmaaHeadGlsl = R"(layout(CBUF(1)) uniform B { vec4 px; vec4 opts; };
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
#define SMAA_CUSTOM_SL
#define SMAA_PRESET_HIGH
#define SMAA_RT_METRICS px
#define SMAATexture2D(tex) uint tex##_unused
#define SMAATexturePass2D(tex) 0u
#define SMAASampleLevelZero(tex, coord) textureLod(sampler2D(tex, ls), coord, 0.0)
#define SMAASampleLevelZeroPoint(tex, coord) textureLod(sampler2D(tex, ps), coord, 0.0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) textureLodOffset(sampler2D(tex, ls), coord, 0.0, offset)
#define SMAASample(tex, coord) textureLod(sampler2D(tex, ls), coord, 0.0)
#define SMAASamplePoint(tex, coord) textureLod(sampler2D(tex, ps), coord, 0.0)
#define SMAASampleOffset(tex, coord, offset) textureLodOffset(sampler2D(tex, ls), coord, 0.0, offset)
#define SMAA_FLATTEN
#define SMAA_BRANCH
// the porting macros of SMAA's own GLSL mode (SMAA_GLSL_3), which names HLSL's types and functions
#define lerp(a, b, t) mix(a, b, t)
#define mad(a, b, c) (a * b + c)
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define int2 ivec2
#define int3 ivec3
#define int4 ivec4
#define bool2 bvec2
#define bool3 bvec3
#define bool4 bvec4
)";

// the passes, each computing the offsets SMAA's vertex shaders would hand it
inline const char* kSmaaTailGlsl = R"(#ifdef SMAA_EDGES
vec4 edges() {
#ifdef SMAA_MASKED
    // only round what the depth marks (within 2 pixels of a pixel written in the slice just past the near plane)
    bool near = false;
    ivec2 at = ivec2(gl_FragCoord.xy), last = ivec2(px.zw) - 1;
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++)
            near = near || texelFetch(depthTex, clamp(at + ivec2(x, y), ivec2(0), last), 0).x < 1.5e-3;
    if (!near) discard;
#endif
    vec4 off[3];
    SMAAEdgeDetectionVS(uv, off);
    return vec4(SMAALumaEdgeDetectionPS(uv, off, 0u), 0.0, 0.0);
}
#if defined(XBE_ENTRY_edges)
void main() { frag = edges(); }
#endif
#endif
#ifdef SMAA_WEIGHTS
vec4 weights() {
    vec4 off[3];
    vec2 pix;
    SMAABlendingWeightCalculationVS(uv, pix, off);
    return SMAABlendingWeightCalculationPS(uv, pix, off, 0u, 0u, 0u, vec4(0.0));
}
#if defined(XBE_ENTRY_weights)
void main() { frag = weights(); }
#endif
#endif
#ifdef SMAA_BLEND
vec4 blend() {
    vec4 off;
    SMAANeighborhoodBlendingVS(uv, off);
    return SMAANeighborhoodBlendingPS(uv, off, 0u, 0u);
}
#if defined(XBE_ENTRY_blend)
void main() { frag = blend(); }
#endif
#endif
)" GPU_FS_END R"(
)";

// SMAA's pass 0 edges (colorTex at t0), 1 blending weights (edgesTex, areaTex, searchTex at t0 to t2), 2 neighbourhood
// blending (colorTex, blendTex at t0 and t1); the names a pass doesn't read, its functions' all the same, sit at t3
// pass 3: pass 0 only where the depth (t1) holds a pixel in the slice the health chocolate draws in (SmaaAgain)
inline const char* SmaaGlsl(int pass) {
    static const std::array<std::string, 4> src = [] {
        const char* names[] = {"colorTex", "edgesTex", "areaTex", "searchTex", "blendTex", "tex", "predicationTex",
                               "depthTex", "velocityTex", "currentColorTex", "previousColorTex"};
        const std::vector<std::string> used[4] = {{"colorTex"}, {"edgesTex", "areaTex", "searchTex"},
                                                  {"colorTex", "blendTex"}, {"colorTex"}};
        const char* defines[4] = {"#define SMAA_EDGES\n", "#define SMAA_WEIGHTS\n", "#define SMAA_BLEND\n",
                                  "#define SMAA_EDGES\n#define SMAA_MASKED\n"};
        std::array<std::string, 4> out;
        for (size_t p = 0; p < 4; p++) {
            std::string g = std::string("#version 450\n") + defines[p];
            if (p == 3) g += "layout(TEXB(1)) uniform texture2D depthTex;\n";
            for (const char* n : names) {
                if (p == 3 && std::string(n) == "depthTex") continue;
                auto at = std::find(used[p].begin(), used[p].end(), n);
                size_t reg = at == used[p].end() ? 3 : size_t(at - used[p].begin());
                g += "layout(TEXB(" + std::to_string(reg) + ")) uniform texture2D " + std::string(n) + ";\n";
            }
            out[p] = g + kSmaaHeadGlsl + kSmaa + kSmaaTailGlsl;
        }
        return out;
    }();
    return src[size_t(pass)].c_str();
}

// d: the rows taking view space now (n) to the frame before's (before); false for none (the camera still, or cut to
// another place: turned more than 30 degrees or moved more than 400 units, 4 m, in a frame)
inline bool CameraMotion(const std::array<float, 4> (&n)[3], const std::array<float, 4> (&before)[3], float d[12]) {
    // view now's inverse: the rotation (and any scale) part's inverse, and the offset taken back through it
    const float a = n[0][0], b = n[0][1], c = n[0][2], e = n[1][0], f = n[1][1], g = n[1][2], h = n[2][0],
                i = n[2][1], k = n[2][2];
    const float det = a * (f * k - g * i) - b * (e * k - g * h) + c * (e * i - f * h);
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) return false;
    const float inv[3][3] = {{(f * k - g * i) / det, (c * i - b * k) / det, (b * g - c * f) / det},
                             {(g * h - e * k) / det, (a * k - c * h) / det, (c * e - a * g) / det},
                             {(e * i - f * h) / det, (b * h - a * i) / det, (a * f - b * e) / det}};
    float inv_t[3];
    for (int r = 0; r < 3; r++) inv_t[r] = -(inv[r][0] * n[0][3] + inv[r][1] * n[1][3] + inv[r][2] * n[2][3]);
    // before . inverse(now)
    float most = 0;
    for (int r = 0; r < 3; r++) {
        const auto& p = before[r];
        for (int col = 0; col < 3; col++) {
            d[r * 4 + col] = p[0] * inv[0][col] + p[1] * inv[1][col] + p[2] * inv[2][col];
            most = std::max(most, std::fabs(d[r * 4 + col] - (r == col ? 1.0f : 0.0f)));
        }
        d[r * 4 + 3] = p[0] * inv_t[0] + p[1] * inv_t[1] + p[2] * inv_t[2] + p[3];
        most = std::max(most, std::fabs(d[r * 4 + 3]) * 1e-3f);
    }
    if (!std::isfinite(most) || most < 1e-5f) return false;  // still
    const float turn_cos = (d[0] + d[5] + d[10] - 1) * 0.5f;
    const float moved = std::sqrt(d[3] * d[3] + d[7] * d[7] + d[11] * d[11]);
    return turn_cos > 0.866f && moved < 400.0f;
}

}  // namespace gpu
