#pragma once

#include "gpu/cvd_glsl.h"
#include "gpu/fullscreen_glsl.h"

// AMD FidelityFX Super Resolution 1.0 (FSR 1.0)
// EASU (Edge-Adaptive Spatial Upsampling) & RCAS (Robust Contrast-Adaptive Sharpening)
// Adapted for GLSL (gpu/glsl.h), with the fur mark, SGSR 1 and the display settings added
// Based on ffx_fsr1.h from https://github.com/GPUOpen-Effects/FidelityFX-FSR
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// MIT License; full text in THIRD_PARTY.txt

namespace gpu {

inline const char* kFsrGlsl = R"FSR(#version 450
layout(CBUF(1)) uniform B {
    vec4 con0;
    vec4 con1;
    vec4 con2;  // rcas: x 1 when the fur mark is mark's alpha (DLSS's picture), not img's
    vec4 con3;
    vec4 con4;  // easu: x the share of FSR's sharpening fur takes (0..1)
};
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D lut;
layout(TEXB(2)) uniform texture2D mark;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)FSR" GPU_FS_BEGIN R"FSR(
vec4 TapAt(vec2 uv) { return SAMPLE_LOD(img, ls, uv, 0.0); }

// -----------------------------------------------------------------------------
// EASU (Edge-Adaptive Spatial Upsampling)
// -----------------------------------------------------------------------------

void FsrEasuTap(
    inout vec3 aC, inout float aW,
    vec2 off,
    vec2 dir, vec2 len,
    float lob, float clp,
    vec3 c)
{
    vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = 1.5625 * wB - 0.5625;
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

void FsrEasuSet(
    inout vec2 dir, inout float len,
    float w,
    float lA, float lB, float lC, float lD, float lE)
{
    float lenX = max(abs(lD - lC), abs(lC - lB));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) / (lenX + 1e-5), 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;

    float lenY = max(abs(lE - lC), abs(lC - lA));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) / (lenY + 1e-5), 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

vec4 easu() {
    vec2 ip = uv * con3.zw - 0.5;

    vec2 pp = ip * con0.xy + con0.zw;
    vec2 fp = floor(pp);
    pp -= fp;

    vec2 p0 = fp * con1.xy + con1.zw;
    vec2 p1 = p0 + con2.xy;
    vec2 p2 = p0 + con2.zw;
    vec2 p3 = p0 + con3.xy;

    vec4 off = vec4(-0.5, 0.5, -0.5, 0.5) * con1.xxyy;

    vec3 bC = TapAt(p0 + off.xw).rgb; float bL = bC.g + 0.5 * (bC.r + bC.b);
    vec3 cC = TapAt(p0 + off.yw).rgb; float cL = cC.g + 0.5 * (cC.r + cC.b);
    vec3 iC = TapAt(p1 + off.xw).rgb; float iL = iC.g + 0.5 * (iC.r + iC.b);
    vec3 jC = TapAt(p1 + off.yw).rgb; float jL = jC.g + 0.5 * (jC.r + jC.b);
    vec3 fC = TapAt(p1 + off.yz).rgb; float fL = fC.g + 0.5 * (fC.r + fC.b);
    vec3 eC = TapAt(p1 + off.xz).rgb; float eL = eC.g + 0.5 * (eC.r + eC.b);
    vec3 kC = TapAt(p2 + off.xw).rgb; float kL = kC.g + 0.5 * (kC.r + kC.b);
    vec3 lC = TapAt(p2 + off.yw).rgb; float lL = lC.g + 0.5 * (lC.r + lC.b);
    vec3 hC = TapAt(p2 + off.yz).rgb; float hL = hC.g + 0.5 * (hC.r + hC.b);
    vec3 gC = TapAt(p2 + off.xz).rgb; float gL = gC.g + 0.5 * (gC.r + gC.b);
    vec3 oC = TapAt(p3 + off.yz).rgb; float oL = oC.g + 0.5 * (oC.r + oC.b);
    vec3 nC = TapAt(p3 + off.xz).rgb; float nL = nC.g + 0.5 * (nC.r + nC.b);

    vec2 dir = vec2(0.0, 0.0);
    float len = 0.0;

    FsrEasuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    FsrEasuSet(dir, len,         pp.x  * (1.0 - pp.y), cL, fL, gL, hL, kL);
    FsrEasuSet(dir, len, (1.0 - pp.x) *        pp.y , fL, iL, jL, kL, nL);
    FsrEasuSet(dir, len,         pp.x  *        pp.y , gL, jL, kL, lL, oL);

    vec2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = inversesqrt(max(dirR, 1.0 / 32768.0));
    dir = zro ? vec2(1.0, 0.0) : (dir * dirR);

    len = len * 0.5;
    len *= len;

    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);

    float lob = 0.5 - 0.29 * len;
    float clp = 1.0 / lob;

    vec3 aC = vec3(0.0, 0.0, 0.0);
    float aW = 0.0;

    FsrEasuTap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, bC);
    FsrEasuTap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, cC);
    FsrEasuTap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, iC);
    FsrEasuTap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, jC);
    FsrEasuTap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, fC);
    FsrEasuTap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, eC);
    FsrEasuTap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, kC);
    FsrEasuTap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, lC);
    FsrEasuTap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, hC);
    FsrEasuTap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, gC);
    FsrEasuTap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, oC);
    FsrEasuTap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, nC);

    vec3 min4 = min(min(fC, gC), min(jC, kC));
    vec3 max4 = max(max(fC, gC), max(jC, kC));
    vec3 rgb = min(max4, max(min4, aC / max(aW, 1e-5)));
    // alpha marks what is soft by design (fur): upscaled plainly there, the mark carried on for RCAS
    vec4 plain = TapAt(uv);
    return vec4(mix(rgb, plain.rgb, plain.a * (1.0 - con4.x)), plain.a);
}

// -----------------------------------------------------------------------------
// SGSR 1 (Qualcomm Snapdragon Game Super Resolution 1, the mobile shader, green as the luma it works on, no edge
// direction): sgsr1_mobile.h of github.com/SnapdragonStudios/snapdragon-gsr, BSD-3-Clause, Copyright (c) 2023 Qualcomm
// Innovation Center, Inc.; full text in THIRD_PARTY.txt. con0: the input's texel size and size; con4: x as easu's,
// y the edge threshold (8/255), z the sharpness (0..1), w 1 for the edge direction variant
// -----------------------------------------------------------------------------

float SgsrLanczos(float x) {
    float wA = x - 4.0;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

vec2 SgsrWeight(float dx, float dy, float c, float stdv) {
    float x = (dx * dx + dy * dy) * 0.5 + clamp(abs(c) * stdv, 0.0, 1.0);
    float w = SgsrLanczos(x);
    return vec2(w, w * c);
}

vec2 SgsrWeightDir(float dx, float dy, float c, float stdv, vec2 dir) {
    float edgeDis = dx * dir.y + dy * dir.x;
    float x = (dx * dx + dy * dy) + edgeDis * edgeDis * (clamp(c * c * stdv, 0.0, 1.0) * 0.7 - 1.0);
    float w = SgsrLanczos(x);
    return vec2(w, w * c);
}

vec4 GatherGreen(vec2 at) { return textureGather(sampler2D(img, ls), at, 1); }

vec4 sgsr() {
    vec4 plain = TapAt(uv);
    vec3 rgb = plain.rgb;
    vec2 imgCoord = uv * con0.zw + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = imgCoordPixel * con0.xy;
    vec2 pl = imgCoord - imgCoordPixel;
    vec4 left = GatherGreen(coord);
    float edgeVote = abs(left.z - left.y) + abs(plain.g - left.y) + abs(plain.g - left.z);
    if (edgeVote > con4.y) {
        coord.x += con0.x;
        vec4 right = GatherGreen(coord + vec2(con0.x, 0.0));
        vec4 upDown;
        upDown.xy = GatherGreen(coord + vec2(0.0, -con0.y)).wz;
        upDown.zw = GatherGreen(coord + vec2(0.0, con0.y)).yx;

        float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left -= mean;
        right -= mean;
        upDown -= mean;
        float cur = plain.g - mean;

        float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) + abs(right.x) + abs(right.y) +
                    abs(right.z) + abs(right.w) + abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
        float sumMean = 1.014185e+01 / sum;
        float stdv = sumMean * sumMean;

        vec2 aWY;
        if (con4.w > 0.5) {
            float RxLz = right.x - left.z;
            float RwLy = right.w - left.y;
            vec2 delta = vec2(RxLz + RwLy, RxLz - RwLy);
            vec2 dir = delta * inversesqrt(delta.x * delta.x + 3.075740e-05 + delta.y * delta.y);
            aWY = SgsrWeightDir(pl.x, pl.y + 1.0, upDown.x, stdv, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y + 1.0, upDown.y, stdv, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y - 2.0, upDown.z, stdv, dir);
            aWY += SgsrWeightDir(pl.x, pl.y - 2.0, upDown.w, stdv, dir);
            aWY += SgsrWeightDir(pl.x + 1.0, pl.y - 1.0, left.x, stdv, dir);
            aWY += SgsrWeightDir(pl.x, pl.y - 1.0, left.y, stdv, dir);
            aWY += SgsrWeightDir(pl.x, pl.y, left.z, stdv, dir);
            aWY += SgsrWeightDir(pl.x + 1.0, pl.y, left.w, stdv, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y - 1.0, right.x, stdv, dir);
            aWY += SgsrWeightDir(pl.x - 2.0, pl.y - 1.0, right.y, stdv, dir);
            aWY += SgsrWeightDir(pl.x - 2.0, pl.y, right.z, stdv, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y, right.w, stdv, dir);
        } else {
            aWY = SgsrWeight(pl.x, pl.y + 1.0, upDown.x, stdv);
            aWY += SgsrWeight(pl.x - 1.0, pl.y + 1.0, upDown.y, stdv);
            aWY += SgsrWeight(pl.x - 1.0, pl.y - 2.0, upDown.z, stdv);
            aWY += SgsrWeight(pl.x, pl.y - 2.0, upDown.w, stdv);
            aWY += SgsrWeight(pl.x + 1.0, pl.y - 1.0, left.x, stdv);
            aWY += SgsrWeight(pl.x, pl.y - 1.0, left.y, stdv);
            aWY += SgsrWeight(pl.x, pl.y, left.z, stdv);
            aWY += SgsrWeight(pl.x + 1.0, pl.y, left.w, stdv);
            aWY += SgsrWeight(pl.x - 1.0, pl.y - 1.0, right.x, stdv);
            aWY += SgsrWeight(pl.x - 2.0, pl.y - 1.0, right.y, stdv);
            aWY += SgsrWeight(pl.x - 2.0, pl.y, right.z, stdv);
            aWY += SgsrWeight(pl.x - 1.0, pl.y, right.w, stdv);
        }
        float finalY = aWY.y / aWY.x;
        float max4 = max(max(left.y, left.z), max(right.x, right.w));
        float min4 = min(min(left.y, left.z), min(right.x, right.w));
        // con4.z the sharpness setting (0..1). SGSR's own edge sharpness doubles the reconstructed luma and clamps it to
        // its neighbours, which turns an anti-aliased edge back into a hard one (MSAA's, the render size's): 0 is the
        // reconstruction as it is, 0.8 SGSR's (2.0), past it the clamp lets the edge overshoot as RCAS's halo does
        float soft = clamp(finalY, min4, max4);
        float over = (max4 - min4) * 0.25 * saturate((con4.z - 0.8) * 5.0);
        finalY = mix(soft, clamp(2.0 * finalY, min4 - over, max4 + over), saturate(con4.z * 1.25));
        rgb = saturate(rgb + (finalY - cur));
    }
    // alpha marks what is soft by design (fur): left as the plain upscale there, the mark carried on for RCAS
    return vec4(mix(rgb, plain.rgb, plain.a * (1.0 - con4.x)), plain.a);
}

// -----------------------------------------------------------------------------
// RCAS (Robust Contrast-Adaptive Sharpening)
// -----------------------------------------------------------------------------

// the brightness setting: black raised to b (b > 0) or b taken down to black (b < 0), white kept
vec3 Level(vec3 c, float b) { return b >= 0.0 ? b + c * (1.0 - b) : saturate((c + b) / (1.0 + b)); }

)FSR" GPU_CVD_GLSL R"FSR(
vec4 rcas() {
    vec2 texel = con0.xy;
    float sharpness = con0.z;
    float gamma_on = con0.w;
    float power = con1.y;  // the gamma setting's, after the title's ramp (1: none)
    float level = con1.z;  // the brightness setting's (Level)

    vec4 b4 = TapAt(uv + vec2( 0.0, -1.0) * texel);
    vec4 d4 = TapAt(uv + vec2(-1.0,  0.0) * texel);
    vec4 e4 = TapAt(uv);
    vec4 f4 = TapAt(uv + vec2( 1.0,  0.0) * texel);
    vec4 h4 = TapAt(uv + vec2( 0.0,  1.0) * texel);
    vec3 b = b4.rgb, d = d4.rgb, e = e4.rgb, f = f4.rgb, h = h4.rgb;
    if (con2.x > 0.0) {
        b4.a = SAMPLE_LOD(mark, ls, uv + vec2( 0.0, -1.0) * texel, 0.0).a;
        d4.a = SAMPLE_LOD(mark, ls, uv + vec2(-1.0,  0.0) * texel, 0.0).a;
        e4.a = SAMPLE_LOD(mark, ls, uv, 0.0).a;
        f4.a = SAMPLE_LOD(mark, ls, uv + vec2( 1.0,  0.0) * texel, 0.0).a;
        h4.a = SAMPLE_LOD(mark, ls, uv + vec2( 0.0,  1.0) * texel, 0.0).a;
    }
    // alpha marks what is soft by design (fur): no sharpening there, nor of what borders it, so it draws no halo
    // (con1.x the share of it fur takes)
    sharpness *= 1.0 - saturate(max(max(max(b4.a, d4.a), max(f4.a, h4.a)), e4.a)) * (1.0 - con1.x);

    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));

    vec2 peakC = vec2(1.0, -4.0);
    vec3 hitMin = min(mn4, e) / (4.0 * mx4 + 1e-5);
    vec3 hitMax = (peakC.x - max(mx4, e)) / (4.0 * mn4 + peakC.y);

    vec3 lobeRGB = max(-hitMin, hitMax);
    // RCAS maximum negative lobe limit: 0.25 - 1/16 = 0.1875
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * sharpness;

    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    vec3 rgb = (lobe * (b + d + f + h) + e) * rcpL;

    if (gamma_on > 0.0) {
        rgb = vec3(SAMPLE_LOD(lut, ps, vec2(rgb.r, 0.5), 0.0).r,
                   SAMPLE_LOD(lut, ps, vec2(rgb.g, 0.5), 0.0).g,
                   SAMPLE_LOD(lut, ps, vec2(rgb.b, 0.5), 0.0).b);
    }
    if (level != 0.0) rgb = Level(rgb, level);
    if (power != 1.0) rgb = pow(saturate(rgb), vec3(power));
    rgb = CvdDisplay(rgb, con1.w);  // a colour vision deficiency simulated (gpu::g_cvd_sim)

    return vec4(rgb, 1.0);
}
#if defined(XBE_ENTRY_easu)
void main() { frag = easu(); }
#elif defined(XBE_ENTRY_sgsr)
void main() { frag = sgsr(); }
#elif defined(XBE_ENTRY_rcas)
void main() { frag = rcas(); }
#endif
)FSR" GPU_FS_END R"FSR(
)FSR";

}  // namespace gpu
