#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "gpu/cvd_hlsl.h"
#include "gpu/smaa_hlsl.h"

namespace gpu {

// Full-screen passes shared by the native renderers.
// the frame as an SDR display shows it (gamma p.y, Rec.709) into HDR10: Rec.2020, PQ, white at p.x x 10000 nits.
// encode: the game's picture (t0) under the overlay (t2, premultiplied over transparent, when q.y), its highlights
// taken up to p.z x white above p.w where the mask (t1 when q.x, the picture's 3D, vp its viewport) has them.
// r.x 4: the calibration's peak pattern (g_calibrate) in the picture's place, r.y its square in white's times, r.zw
// the window
// mask: r 1 where the finished picture (t0) is still the 3D picture as the 2D came to draw over it (t1), else 0.
// g also where it is that picture only darkened, by at most half (black drawn see-through: a speech bubble's shadow),
// the share of it left; the highlights follow it, scaled. When p.x, both no more than the mask so far (t2, HdrTrack)
inline const char* kHdrHlsl = R"(
cbuffer B : register(b1) { float4 p; float4 vp; float4 q; float4 r; };
Texture2D img : register(t0);
Texture2D aux : register(t1);
Texture2D ui : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = t;
    return o;
}
float3 Pq(float3 y) {
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 ym = pow(saturate(y), m1);
    return pow((c1 + c2 * ym) / (1 + c3 * ym), m2);
}
float Hash(float2 v) { return frac(sin(dot(v, float2(12.9898, 78.233))) * 43758.5453); }
)" GPU_CVD_HLSL R"(
// the brightest channel above the knee p.w bent up to p.z at white, as steep as below at the knee; the hue kept
float3 Expand(float3 c) {
    float x = max(c.r, max(c.g, c.b));
    if (x <= p.w) return c;
    float t = (x - p.w) / (1 - p.w);
    return c * ((x + (p.z - 1) * t * t) / x);
}
float4 encode(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    const bool scr = p.x < 0;  // linear extended sRGB, 1.0 the system's SDR white (Android), else PQ
    const float scale = abs(p.x);
    float3 g = img.Load(int3(px, 0)).rgb;
    float4 u = q.y > 0 ? ui.Load(int3(px, 0)) : float4(0, 0, 0, 0);
    float3 lin = pow(saturate(u.rgb + g * (1 - u.a)), p.y);
    if (r.x == 4) {
        // a square at the peak setting with one at the most PQ carries in its middle: the display shows the two alike
        // once the setting reaches as far as it goes
        float2 v = abs(float2((i.p.x - r.z * 0.5) / r.w, i.p.y / r.w - 0.36));
        float n = all(v <= 0.05) ? (scr ? 50.0 : 1) / scale : all(v <= 0.15) ? r.y : 0;
        lin = pow(saturate(u.rgb), p.y) + n * (1 - u.a);
    } else if (q.x > 0 && u.a < 1) {
        // k the share of the 3D left. Highlights taken from the 3D as it was and darkened after (s, linear): taken
        // from the darkened picture, a faint shadow over a light cut them off and showed as a solid dark patch
        float k = aux.SampleLevel(ls, (i.p.xy - vp.xy) * vp.zw, 0).g;
        float m = saturate(k * 2);
        if (m > 0) {
            float s = pow(clamp(k, 0.5, 1.0), p.y);
            // a step of triangular dither: the 8 bit picture's steps are stretched with its highlights
            float d = (Hash(i.p.xy + q.z) + Hash(i.p.xy + q.z + 17.0) - 1) / 255.0;
            float3 gl = pow(saturate(g + d), p.y);
            lin += (Expand(min(gl / s, 1.0)) * s - pow(saturate(g), p.y)) * ((1 - u.a) * m);
        }
    }
    const float3x3 to2020 = {0.627404, 0.329283, 0.043313,
                             0.069097, 0.919540, 0.011362,
                             0.016391, 0.088013, 0.895595};
    lin = CvdLinear(lin, q.w);
    if (scr) return float4(lin * scale, 1);
    return float4(Pq(mul(to2020, lin) * scale), 1);
}
float4 mask(O i) : SV_Target {
    int3 px = int3(int2(i.p.xy), 0);
    float3 f = img.Load(px).rgb, c = aux.Load(px).rgb;
    float m = any(abs(f - c) > 0.5 / 255.0) ? 0 : 1;
    float k = m;
    if (m == 0) {
        float was = max(c.r, max(c.g, c.b));
        float left = max(f.r, max(f.g, f.b)) / max(was, 1.0 / 255.0);
        if (left >= 0.5 && left < 1 && all(abs(f - c * left) < 1.5 / 255.0)) k = left;
    }
    if (p.x > 0) {
        float2 before = ui.Load(px).rg;
        m = min(m, before.r);
        k *= before.g;
    }
    return float4(m, k, 0, 1);
}
)";

// the HUD kept apart from the upscaler (VulkanBackend::HudApart): the upscaler's picture of the 3D (t0, at the output's size) with the 2D
// laid back over it. Where the mask (t2, kHdrHlsl's, at the picture's size) says the finished picture (t1) is no
// longer its 3D, the finished picture upscaled itself: Catmull-Rom from 9 bilinear taps, held to its nearest 4
// pixels' range so the text's edges don't ring. p.xy: one output pixel; p.zw: the picture's size; q.x: tint what came
// from the picture (XBE_HUD_SPLIT_VIEW); q.y: the upscaler's alone, the 2D to be drawn again over it (HudNative); q.z: the picture alone, scaled up
inline const char* kHudApartHlsl = R"(
cbuffer B : register(b1) { float4 p; float4 q; };
Texture2D up : register(t0);
Texture2D img : register(t1);
Texture2D msk : register(t2);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = t;
    return o;
}
float3 Tap(float x, float y) { return img.SampleLevel(ls, float2(x, y), 0).rgb; }
float4 hudmix(O i) : SV_Target {
    float4 u = up.Load(int3(int2(i.p.xy), 0));
    float2 uv = i.p.xy * p.xy;
    float m = q.z > 0 ? 0 : msk.SampleLevel(ls, uv, 0).r;
    if (m >= 1 || q.y > 0) return u;
    float2 size = p.zw;
    float2 pos = uv * size - 0.5;
    float2 tc = floor(pos);
    float2 f = pos - tc;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t0 = (tc - 0.5) / size;
    float2 t3 = (tc + 2.5) / size;
    float2 t12 = (tc + 0.5 + w2 / w12) / size;
    float3 c = Tap(t0.x, t0.y) * (w0.x * w0.y) + Tap(t12.x, t0.y) * (w12.x * w0.y) + Tap(t3.x, t0.y) * (w3.x * w0.y) +
               Tap(t0.x, t12.y) * (w0.x * w12.y) + Tap(t12.x, t12.y) * (w12.x * w12.y) +
               Tap(t3.x, t12.y) * (w3.x * w12.y) + Tap(t0.x, t3.y) * (w0.x * w3.y) +
               Tap(t12.x, t3.y) * (w12.x * w3.y) + Tap(t3.x, t3.y) * (w3.x * w3.y);
    int2 b = int2(tc);
    int2 last = int2(size) - 1;
    float3 a0 = img.Load(int3(clamp(b, 0, last), 0)).rgb;
    float3 a1 = img.Load(int3(clamp(b + int2(1, 0), 0, last), 0)).rgb;
    float3 a2 = img.Load(int3(clamp(b + int2(0, 1), 0, last), 0)).rgb;
    float3 a3 = img.Load(int3(clamp(b + int2(1, 1), 0, last), 0)).rgb;
    c = clamp(c, min(min(a0, a1), min(a2, a3)), max(max(a0, a1), max(a2, a3)));
    if (q.x > 0) c = lerp(c, float3(1, 0, 1), 0.35);
    return float4(lerp(c, u.rgb, m), u.a);
}
)";

// a D24S8 depth buffer as the console's memory holds it, read through a 32 bit color format:
// R G B A take the bytes order picks.
// fur.x 1: the frame (t2) holds fur's mark in its alpha (ProgramShading::unsharpened), and a pixel fur mostly covers
// takes fur's depth for the depth of field: the strands at its edge and the shells between write none (the depth
// pass leaves what they cover faintly to what's behind), so the composite blurred them by the background's, sharp
// fur fading into a blurred background and blurred fur left sharp at its edge over a sharp one. Fur's depth there is
// the nearest of the covered pixels around that wrote theirs, the skin and the dense shells near it: rings out to 8
// console pixels (fur.z host pixels each), the first ring with one nearer. fur.y: frame pixels per depth pixel
inline const char* kDepthBytesHlsl = R"(
cbuffer B : register(b1) { float4 order; float4 fur; };
#ifdef DEPTH_MULTISAMPLED
Texture2DMS<float> img : register(t0);
Texture2DMS<uint2> sten : register(t1);
float DepthAt(int2 p) { return img.Load(p,0); }
uint StencilAt(int2 p) { return sten.Load(p,0).y; }
uint2 DepthSize() { uint2 s; uint samples; img.GetDimensions(s.x,s.y,samples); return s; }
#else
Texture2D<float> img : register(t0);
#ifdef DEPTH_STENCIL_GREEN
Texture2D<uint2> sten : register(t1);
uint StencilAt(int2 p) { return sten.Load(int3(p,0)).y; }
#else
Texture2D<uint> sten : register(t1);
uint StencilAt(int2 p) { return sten.Load(int3(p,0)); }
#endif
float DepthAt(int2 p) { return img.Load(int3(p,0)); }
uint2 DepthSize() { uint2 s; img.GetDimensions(s.x,s.y); return s; }
#endif
Texture2D mark : register(t2);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
bool furred(int2 p) { return mark.Load(int3(int2(p * fur.y), 0)).a >= 0.5; }
float depthof(int2 p) {
    float own = saturate(DepthAt(p));
    if (fur.x == 0 || !furred(p)) return own;
    uint2 size = DepthSize();
    [loop] for (int ring = 1; ring <= 8; ring++) {
        float best = own;
        [unroll] for (int t = 0; t < 8; t++) {
            float ang = (t + (ring & 1) * 0.5) * 0.7853982;
            int2 q = clamp(p + int2(round(float2(cos(ang), sin(ang)) * ring * fur.z)), 0, int2(size) - 1);
            float z = saturate(DepthAt(q));
            if (z < best && furred(q)) best = z;
        }
        if (best < own) return best;
    }
    return own;
}
uint depthword(O i) {
    uint z = (uint)round(depthof(int2(i.p.xy)) * 16777215.0);
    // fur.w 1: the outlines' marks (g_outlines, the stencil's top two bits) left out, as the title wrote none
    return z << 8 | (StencilAt(int2(i.p.xy)) & (fur.w > 0 ? 63 : 255));
}
float4 psmain(O i) : SV_Target {
    uint d = depthword(i);
    return float4(((d >> ((uint)order.x * 8)) & 255) / 255.0, ((d >> ((uint)order.y * 8)) & 255) / 255.0,
                  ((d >> ((uint)order.z * 8)) & 255) / 255.0, ((d >> ((uint)order.w * 8)) & 255) / 255.0);
}
)";

// the effects over the frame's 3D picture (app::Settings) past SMAA (kSmaaHeadHlsl): grade's chromatic aberration and
// film grain. px: 1 / size, size; opts: aberration, grain (0 to 1), the frame's grain seed
inline const char* kPostHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 opts; };
Texture2D img : register(t0);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float hash(float2 p) {
    float3 p3 = frac(p.xyx * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}
float4 grade(O i) : SV_Target {
    float4 c = img.SampleLevel(ls, i.uv, 0);
    // red and blue pulled apart along the radius, up to 0.6% of the frame at the corners
    float2 d = (i.uv - 0.5) * opts.x * 0.012;
    c.r = img.SampleLevel(ls, i.uv + d, 0).r;
    c.b = img.SampleLevel(ls, i.uv - d, 0).b;
    // grain: noise per pixel, two hashes summed so it gathers around 0, new each frame, strongest in the shadows
    float2 g = floor(i.p.xy) + opts.z * float2(37.13, 17.71);
    float n = 0.5 * (hash(g) + hash(g + float2(113.7, 271.3)));
    float l = dot(c.rgb, float3(0.299, 0.587, 0.114));
    c.rgb = saturate(c.rgb + (n - 0.5) * opts.y * 0.3 * (1 - 0.6 * l));
    return c;
}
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
inline const char* kOcclusionHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 frame; float4 vp; float4 pr; float4 pr2; };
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
// the centre of the depth texel holding uv; Base: the top left texel of a half size pixel's four
float2 Snap(float2 uv) { return (floor(uv / px.xy) + 0.5) * px.xy; }
float2 Base(float4 p) { return (floor(p.xy) * 2 + 0.5) * px.xy; }
float DepthAt(float2 uv) { return b.SampleLevel(ps, Snap(uv), 0).r; }
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
float3 ViewAt(float2 uv) {
    uv = Snap(uv);
    float w = ViewW(b.SampleLevel(ps, uv, 0).r), z = -w;
    float2 clip = (uv * frame.xy - vp.zw) * w / vp.xy;
    return float3((clip.x - pr.y * z - pr.z) / pr.x, (clip.y - pr2.y * z - pr2.z) / pr2.x, z);
}
// the normal at the depth texel holding uv, whose position is p, facing the camera: the neighbour on the nearer side of
// each axis, so an edge doesn't bend it
float3 NormalAt(float2 uv, float3 p) {
    uv = Snap(uv);
    float3 r = ViewAt(uv + float2(px.x, 0)) - p, l = p - ViewAt(uv - float2(px.x, 0));
    float3 u = ViewAt(uv + float2(0, px.y)) - p, d = p - ViewAt(uv - float2(0, px.y));
    float3 n = normalize(cross(abs(r.z) < abs(l.z) ? r : l, abs(u.z) < abs(d.z) ? u : d));
    return dot(n, p) > 0 ? -n : n;
}
float4 occlusion(O i) : SV_Target {
    float2 uv = Base(i.p);
    if (DepthAt(uv) >= 0.9999999) return 1;
    float3 p = ViewAt(uv);
    float3 n = NormalAt(uv, p);
    // the reach in guest pixels; under two it would sample the pixel's own surface
    float reach = px.z, w = -p.z;
    float rpx = reach * abs(pr.x * vp.x) / w;
    if (rpx < 2) return 1;
    // the spiral's turn, per pixel from a 4x4 tile: each four pixels along a row or a column hold all four quarter
    // turns, so the blur, which at a crease between two surfaces runs along it alone, evens them out there. The
    // gradient noise it had came round again every 9 pixels along a row, past the blur's reach: the crease where the
    // cave's wall goes into the river (F3 capture 172748_0) was shaded in dashes some 18 pixels apart, fixed to the
    // screen, its darkness swinging by some 18% (the passes run over the capture's depth)
    uint2 q = uint2(i.p.xy) & 3;
    float turn = pr.w > 0.5 ? 6.2831853 * frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))))
                            : 6.2831853 * ((((q.x + q.y) & 3) * 4 + q.x) + 0.5) / 16;
    float sum = 0, r2 = reach * reach;
    const int kTaps = 12;
    [unroll] for (int k = 0; k < kTaps; k++) {
        float f = (k + 0.5) / kTaps, ang = f * 7 * 6.2831853 + turn;  // seven turns
        float2 q = uv + rpx * f * float2(cos(ang), sin(ang)) / frame.xy;
        float3 t = ViewAt(q), v = t - p;
        float vv = dot(v, v), fall = max(1 - vv / r2, 0), c = dot(v, n) * rsqrt(vv + 1e-4 * r2);
        float e = max(c - 0.5, 0);
        if (pr2.w > 0.5) {
            sum += fall * max(c - 0.1, 0);
        } else {
            [branch] if (e * fall > 0) {
                // a tap on a surface facing as this one does is a layer laid over it, not something standing out of
                // it: the leaves the caves lay as sheets some 19 units off their walls (F3 capture 181740_0) drew
                // their outlines on the wall round them. Under a table or a ledge the occluder faces the other way,
                // and a wall into the floor or the next facet of a fold at least 45 degrees off, so those still count
                float layer = smoothstep(0.75, 0.95, dot(NormalAt(q, t), n));
                sum += fall * e * e * 7.2 * (1 - layer);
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
    float o = saturate(1 - px.w * 3 * sum / kTaps);
    return lerp(1, o, saturate(rpx / 2 - 1));
}
// the half size occlusion at its own pixels' centres (uv), the depth at their top left texels' (zuv, as the occlusion's)
float4 Blur(float2 uv, float2 zuv, float2 dir) {
    float w0 = ViewW(DepthAt(zuv)), sum = 0, weights = 0;
    [unroll] for (int k = -3; k <= 3; k++) {
        float wt = exp(-k * k / 8.0) * saturate(1 - 20 * abs(ViewW(DepthAt(zuv + dir * k)) - w0) / w0);
        sum += a.SampleLevel(ps, uv + dir * k, 0).r * wt;
        weights += wt;
    }
    return weights > 0 ? sum / weights : a.SampleLevel(ps, uv, 0).r;
}
float4 blurx(O i) : SV_Target { return Blur(i.uv, Base(i.p), float2(px.x * 2, 0)); }
float4 blury(O i) : SV_Target { return Blur(i.uv, Base(i.p), float2(0, px.y * 2)); }
float4 apply(O i) : SV_Target {
    float4 c = a.SampleLevel(ps, i.uv, 0);
    c.rgb *= b.SampleLevel(ls, i.uv, 0).r;
    return c;
}
)";

// camera motion blur over the 3D picture (ApplyPost, first of its effects): each pixel's view space position from the
// depth (t1), as the occlusion's, taken by d0..d2 to where the camera of the frame before saw it, the pixel's way
// across the screen since then; the picture (t0) averaged along it, scaled and held to a length. What lies near the
// camera (the player's character the camera follows, a weapon held up to it) stays sharp and keeps out of the blur
// around it: the camera's own motion says nothing of how it moves. b1: px the picture's 1 / size, the scale (the
// shutter's share of the time between pictures over the frame's pictures), the longest way as a share of the height;
// frame, vp, pr, pr2 as the occlusion's; d0..d2 the rows of view now to view before (row . (p, 1))
inline const char* kMotionBlurHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 frame; float4 vp; float4 pr; float4 pr2; float4 d0; float4 d1; float4 d2; };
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
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
float3 ViewAt(float2 uv, float w) {
    float z = -w;
    float2 clip = (uv * frame.xy - vp.zw) * w / vp.xy;
    return float3((clip.x - pr.y * z - pr.z) / pr.x, (clip.y - pr2.y * z - pr2.z) / pr2.x, z);
}
float2 UvOf(float3 v) {
    float2 clip = float2(pr.x * v.x + pr.y * v.z + pr.z, pr2.x * v.y + pr2.y * v.z + pr2.z);
    return (clip / -v.z * vp.xy + vp.zw) / frame.xy;
}
// none of the blur nearer than 150 units (a metre and a half), all of it past 400
float Far(float w) { return saturate((w - 150) / 250); }
float4 blur(O i) : SV_Target {
    float2 uv = i.uv;
    float4 c = a.SampleLevel(ps, uv, 0);
    float w = ViewW(b.SampleLevel(ps, uv, 0).r);
    float3 p = ViewAt(uv, w);
    float3 q = float3(dot(d0.xyz, p) + d0.w, dot(d1.xyz, p) + d1.w, dot(d2.xyz, p) + d2.w);
    if (q.z > -1) return c;  // behind the camera before
    float2 way = (UvOf(q) - uv) * frame.xy * px.z * Far(w);  // guest pixels
    float len = length(way), most = px.w * frame.y;
    if (len < 0.5) return c;
    if (len > most) way *= most / len;
    float2 step = way / frame.xy;
    // taps across the way, centred on the pixel, each pixel's own offset into them so the steps don't band
    float jitter = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    float4 sum = c;
    float weights = 1;
    const int kTaps = 16;
    [unroll] for (int k = 0; k < kTaps; k++) {
        float2 t = uv + step * ((k + jitter) / kTaps - 0.5);
        float wt = Far(ViewW(b.SampleLevel(ps, t, 0).r));
        sum += a.SampleLevel(ls, t, 0) * wt;
        weights += wt;
    }
    return sum / weights;
}
)";

// the camera's own motion at each pixel (XBE_MOTION_STATIC), as the motion blur finds where a pixel was in the frame
// before from its depth (t1) and the rows taking view space now to the frame before's (d0 to d2): where it was, in UV
// units, less where it is, as the motion pass's draws write it (the picture before's position less this one's)
inline const char* kMotionCameraHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 frame; float4 vp; float4 pr; float4 pr2; float4 d0; float4 d1; float4 d2; };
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
float ViewW(float d) { return frame.w / min(d - frame.z, -1e-7); }
float3 ViewAt(float2 uv, float w) {
    float z = -w;
    float2 clip = (uv * frame.xy - vp.zw) * w / vp.xy;
    return float3((clip.x - pr.y * z - pr.z) / pr.x, (clip.y - pr2.y * z - pr2.z) / pr2.x, z);
}
float2 UvOf(float3 v) {
    float2 clip = float2(pr.x * v.x + pr.y * v.z + pr.z, pr2.x * v.y + pr2.y * v.z + pr2.z);
    return (clip / -v.z * vp.xy + vp.zw) / frame.xy;
}
float2 camera(O i) : SV_Target {
    float2 uv = i.uv;
    float3 p = ViewAt(uv, ViewW(b.SampleLevel(ps, uv, 0).r));
    float3 q = float3(dot(d0.xyz, p) + d0.w, dot(d1.xyz, p) + d1.w, dot(d2.xyz, p) + d2.w);
    if (q.z > -1) return float2(0, 0);
    return UvOf(q) - uv;
}
)";

// outlines round the marked objects (g_outlines, ApplyPost after the motion blur, before SMAA smooths them): the
// picture (t0), the stencil (t1) whose top two bits hold each pixel's mark (d3d::OutlineMark: 1 green, 2 red, 3
// light blue), and the depth (t2); STENCIL_GREEN: the stencil read from its second channel (D3D11). An unmarked
// pixel takes the line's colour where the nearest marked one (looked for on rings of 16,
// a pixel apart, out to px.z) lies within the line's width: px.z near the camera, down to 40% of it for a marked pixel
// further than px.w units (opts: the depth's frame.z and frame.w as the motion blur's, opts.z 1 when known), solid but
// for its outermost pixel, in the team colours opts.w picks (g_team_colors: 1 blue, orange and light grey). Only
// marks still in front show: no line through a wall
inline const char* kOutlineHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 opts; };
Texture2D a : register(t0);
#ifdef STENCIL_GREEN
Texture2D<uint2> sten : register(t1);  // D3D11's X24_TYPELESS_G8_UINT view: the stencil in its second channel
uint stencilat(int2 p) { return sten.Load(int3(p, 0)).y; }
#else
Texture2D<uint> sten : register(t1);
uint stencilat(int2 p) { return sten.Load(int3(p, 0)); }
#endif
Texture2D<float> depth : register(t2);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
uint markat(int2 p, int2 size) { return (stencilat(clamp(p, 0, size - 1)) >> 6) & 3; }
float ViewW(float d) { return opts.y / min(d - opts.x, -1e-7); }
float4 outline(O i) : SV_Target {
    int2 p = int2(i.p.xy);
    float4 c = a.Load(int3(p, 0));
    uint2 dim;
    sten.GetDimensions(dim.x, dim.y);
    int2 size = int2(dim);
    if (opts.w > 1.5) return float4(markat(p, size) != 0 ? float3(1, 1, 1) : float3(0, 0, 0), c.a);  // XBE_SILHOUETTE
    if (markat(p, size) != 0) return c;
    uint mark = 0;
    int2 at = p;
    float dist = 1e9;
    const int kMost = 4;
    int rings = min(int(ceil(px.z)), kMost);
    [loop] for (int r = 1; r <= rings && mark == 0; r++) {
        [unroll] for (int k = 0; k < 16; k++) {
            float ang = k * 0.39269908;
            int2 off = int2(round(float2(cos(ang), sin(ang)) * r));
            uint m = markat(p + off, size);
            float d = length(float2(off));
            if (m != 0 && d < dist) {
                mark = m;
                dist = d;
                at = clamp(p + off, 0, size - 1);
            }
        }
    }
    if (mark == 0) return c;
    float width = px.z;
    if (opts.z > 0) width *= clamp(px.w / ViewW(depth.Load(int3(at, 0))), 0.4, 1.0);
    width = max(width, 1.0);
    float cover = saturate(width - dist + 1.0);
    float3 col = opts.w > 0.5
        ? (mark == 2 ? float3(1.0, 0.58, 0.0) : mark == 1 ? float3(0.1, 0.5, 1.0) : float3(0.88, 0.88, 0.88))
        : (mark == 2 ? float3(0.92, 0.12, 0.08) : mark == 1 ? float3(0.15, 0.88, 0.2) : float3(0.55, 0.75, 1.0));
    return float4(lerp(c.rgb, col, cover * 0.82), c.a);
}
)";

// SMAA (gpu/smaa_hlsl.h) in its custom shading language mode, a source per pass (SmaaHlsl). No texture is handed to a
// function: SMAA's texture arguments become unused uints and its sampling macros read the global of the argument's
// name, which the pass declares.
inline const char* kSmaaHeadHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 opts; };
SamplerState ls : register(s0);
SamplerState ps : register(s1);
#define SMAA_CUSTOM_SL
#define SMAA_PRESET_HIGH
#define SMAA_RT_METRICS px
#define SMAATexture2D(tex) uint tex##_unused
#define SMAATexturePass2D(tex) 0u
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(ls, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(ps, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(ls, coord, 0, offset)
#define SMAASample(tex, coord) tex.SampleLevel(ls, coord, 0)
#define SMAASamplePoint(tex, coord) tex.SampleLevel(ps, coord, 0)
#define SMAASampleOffset(tex, coord, offset) tex.SampleLevel(ls, coord, 0, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
)";

// the passes, each computing the offsets SMAA's vertex shaders would hand it
inline const char* kSmaaTailHlsl = R"(
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
#ifdef SMAA_EDGES
float4 edges(O i) : SV_Target {
#ifdef SMAA_MASKED
    // only round what the depth marks (within 2 pixels of a pixel written in the slice just past the near plane)
    bool near = false;
    int2 at = int2(i.p.xy), last = int2(px.zw) - 1;
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++)
            near = near || depthTex.Load(int3(clamp(at + int2(x, y), 0, last), 0)) < 1.5e-3;
    if (!near) discard;
#endif
    float4 off[3];
    SMAAEdgeDetectionVS(i.uv, off);
    return float4(SMAALumaEdgeDetectionPS(i.uv, off, 0u), 0, 0);
}
#endif
#ifdef SMAA_WEIGHTS
float4 weights(O i) : SV_Target {
    float4 off[3];
    float2 pix;
    SMAABlendingWeightCalculationVS(i.uv, pix, off);
    return SMAABlendingWeightCalculationPS(i.uv, pix, off, 0u, 0u, 0u, float4(0, 0, 0, 0));
}
#endif
#ifdef SMAA_BLEND
float4 blend(O i) : SV_Target {
    float4 off;
    SMAANeighborhoodBlendingVS(i.uv, off);
    return SMAANeighborhoodBlendingPS(i.uv, off, 0u, 0u);
}
#endif
)";

// SMAA's pass 0 edges (colorTex at t0), 1 blending weights (edgesTex, areaTex, searchTex at t0 to t2), 2 neighbourhood
// blending (colorTex, blendTex at t0 and t1); the names a pass doesn't read, its functions' all the same, sit at t3
// pass 3: pass 0 only where the depth (t1) holds a pixel in the slice the health chocolate draws in (SmaaAgain)
inline const char* SmaaHlsl(int pass) {
    static const std::array<std::string, 4> src = [] {
        const char* names[] = {"colorTex", "edgesTex", "areaTex", "searchTex", "blendTex", "tex", "predicationTex",
                               "depthTex", "velocityTex", "currentColorTex", "previousColorTex"};
        const std::vector<std::string> used[4] = {{"colorTex"}, {"edgesTex", "areaTex", "searchTex"},
                                                  {"colorTex", "blendTex"}, {"colorTex"}};
        const char* defines[4] = {"#define SMAA_EDGES\n", "#define SMAA_WEIGHTS\n", "#define SMAA_BLEND\n",
                                  "#define SMAA_EDGES\n#define SMAA_MASKED\n"};
        std::array<std::string, 4> out;
        for (size_t p = 0; p < 4; p++) {
            std::string g = defines[p];
            if (p == 3) g += "Texture2D<float> depthTex : register(t1);\n";
            for (const char* n : names) {
                if (p == 3 && std::string(n) == "depthTex") continue;
                auto at = std::find(used[p].begin(), used[p].end(), n);
                size_t reg = at == used[p].end() ? 3 : size_t(at - used[p].begin());
                g += "Texture2D " + std::string(n) + " : register(t" + std::to_string(reg) + ");\n";
            }
            out[p] = g + kSmaaHeadHlsl + kSmaaHlsl + kSmaaTailHlsl;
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

// Smooth depth of field (app::Settings::smooth_depth_of_field, Vulkan): the title's composite (NoteDepthOfField's
// table, its blur at each host depth) drawn as a lens blur at the picture's size, in place of its 128x128 copy of the
// frame cross-faded in. A pixel's blur is the table's at its depth, signed: negative nearer than the focus (the least
// blur), a disc of up to dof.x half size pixels across at 1. A blurred foreground spreads over what's behind it and an
// in focus one doesn't smear into the blurred background round it (the copy's halo).
// down (t0 the depth, t1 the frame, t2 the table): half size, the colour of the four pixels and their blur in alpha,
// the nearest's when one is nearer than the focus. A pixel fur's mark covers (fur.x, the frame's alpha, as
// kDepthBytesHlsl) takes the depth of the nearest covered pixel round it that wrote one.
// nearh and nearv (t0 the half size picture, then nearh's): the most near blur reaching each half size pixel, along a
// row then a column. gather (t0 the half size picture, t1 nearv's): the disc, alpha how much of it to lay over the
// pixel. apply (t0 the frame, t1 gather's, t2 the depth, t3 the table): onto the frame, its alpha as the title's
// composite left it. b1: px 1 / size and size, hp the same at half size, dof the most blur in half size pixels, the
// focus depth, fur.x and fur.z of kDepthBytesHlsl
inline const char* kSmoothDofHlsl = R"(
cbuffer B : register(b1) { float4 px; float4 hp; float4 dof; };
Texture2D a : register(t0);
Texture2D b : register(t1);
Texture2D c : register(t2);
Texture2D d : register(t3);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// the blur at a host depth from the table (its 256 bins over 0..1, t2 in down), signed by the side of the focus.
// No texture passed to a function: not valid SPIR-V without a legalizing pass (SpreadTap)
float Blur(float z) {
    float k = c.SampleLevel(ls, float2(z, 0.5), 0).r;
    return z < dof.y ? -k : k;
}
bool Furred(int2 p) { return b.Load(int3(p, 0)).a >= 0.5; }
float DepthOf(int2 p) {
    float own = saturate(a.Load(int3(p, 0)).r);
    if (dof.z == 0 || !Furred(p)) return own;
    int2 size = int2(px.zw);
    [loop] for (int ring = 1; ring <= 8; ring++) {
        float best = own;
        [unroll] for (int t = 0; t < 8; t++) {
            float ang = (t + (ring & 1) * 0.5) * 0.7853982;
            int2 q = clamp(p + int2(round(float2(cos(ang), sin(ang)) * ring * dof.w)), 0, size - 1);
            float z = saturate(a.Load(int3(q, 0)).r);
            if (z < best && Furred(q)) best = z;
        }
        if (best < own) return best;
    }
    return own;
}
float4 down(O i) : SV_Target {
    int2 base = int2(i.p.xy) * 2, last = int2(px.zw) - 1;
    float3 col = 0;
    float nearest = 0, far = 0;
    [unroll] for (int k = 0; k < 4; k++) {
        int2 q = min(base + int2(k & 1, k >> 1), last);
        col += b.Load(int3(q, 0)).rgb;
        float f = Blur(DepthOf(q));
        nearest = min(nearest, f);
        far += max(f, 0);
    }
    return float4(col / 4, nearest < 0 ? nearest : far / 4);
}
// the most near blur along an axis whose disc reaches the pixel
float4 NearAlong(float2 uv, float2 step, bool first) {
    float r = dof.x, most = 0;
    [loop] for (int k = -16; k <= 16; k++) {
        if (abs(k) > r + 1) continue;
        float4 t = a.SampleLevel(ps, uv + step * k, 0);
        float n = first ? max(-t.a, 0) : t.r;
        if (n * r >= abs(k) - 0.5) most = max(most, n);
    }
    return float4(most, 0, 0, 1);
}
float4 nearh(O i) : SV_Target { return NearAlong(i.uv, float2(hp.x, 0), true); }
float4 nearv(O i) : SV_Target { return NearAlong(i.uv, float2(0, hp.y), false); }
float4 gather(O i) : SV_Target {
    float4 own = a.SampleLevel(ps, i.uv, 0);
    float R = dof.x, rown = abs(own.a) * R;
    float r = max(rown, b.SampleLevel(ps, i.uv, 0).r * R);
    if (r < 0.5) return float4(own.rgb, 0);
    // taps spread evenly over the disc, a golden angle apart, about one per two half size pixels
    int n = clamp(int(ceil(1.5708 * r * r)), 12, 96);
    float3 sum = own.rgb;
    float total = 1, front = 0;
    [loop] for (int k = 0; k < n; k++) {
        float f = sqrt((k + 0.5) / n), ang = k * 2.3999632;
        float2 o = f * r * float2(cos(ang), sin(ang));
        float4 t = a.SampleLevel(ls, i.uv + o * hp.xy, 0);
        float reach = abs(t.a) * R, dist = f * r;
        // nearer: its own disc spreads over this pixel; else no farther than this pixel's own blur, so what is in
        // focus round a blurred pixel stays out of it
        bool nearer = t.a < own.a - 0.02;
        float w = saturate((nearer ? reach : min(reach, rown)) - dist + 1);
        sum += t.rgb * w;
        total += w;
        if (nearer) front += w;
    }
    float cover = max(saturate(rown - 0.5), saturate(2 * front / total));
    return float4(sum / total, cover);
}
float4 apply(O i) : SV_Target {
    float4 sharp = a.Load(int3(int2(i.p.xy), 0));
    float4 soft = b.SampleLevel(ls, i.uv, 0);
    float k = d.SampleLevel(ls, float2(saturate(c.Load(int3(int2(i.p.xy), 0)).r), 0.5), 0).r;
    return float4(lerp(sharp.rgb, soft.rgb, soft.a), k + sharp.a * (1 - k));
}
)";

}  // namespace gpu
