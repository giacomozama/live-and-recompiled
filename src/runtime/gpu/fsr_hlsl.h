#pragma once

#include "gpu/cvd_hlsl.h"

// AMD FidelityFX Super Resolution 1.0 (FSR 1.0)
// EASU (Edge-Adaptive Spatial Upsampling) & RCAS (Robust Contrast-Adaptive Sharpening)
// Adapted for HLSL 5.0 / Vulkan SPIR-V 1.6
// Based on ffx_fsr1.h from https://github.com/GPUOpen-Effects/FidelityFX-FSR
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// MIT License; full text in THIRD_PARTY.txt

namespace gpu {

inline const char* kFsrHlsl = R"FSR(
cbuffer B : register(b1) {
    float4 con0;
    float4 con1;
    float4 con2;  // rcas: x 1 when the fur mark is mark's alpha (DLSS's picture), not img's; y the fade (D3D11)
    float4 con3;
    float4 con4;  // easu: x the share of FSR's sharpening fur takes (0..1)
};

Texture2D img : register(t0);
Texture2D lut : register(t1);
Texture2D mark : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);

struct O {
    float4 p : SV_Position;
    float2 uv : TEXCOORD0;
};

O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

// -----------------------------------------------------------------------------
// EASU (Edge-Adaptive Spatial Upsampling)
// -----------------------------------------------------------------------------

void FsrEasuTap(
    inout float3 aC, inout float aW,
    float2 off,
    float2 dir, float2 len,
    float lob, float clp,
    float3 c)
{
    float2 v = float2(dot(off, dir), dot(off, float2(-dir.y, dir.x))) * len;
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
    inout float2 dir, inout float len,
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

float4 easu(O i) : SV_Target {
    float2 ip = i.uv * con3.zw - 0.5;

    float2 pp = ip * con0.xy + con0.zw;
    float2 fp = floor(pp);
    pp -= fp;

    float2 p0 = fp * con1.xy + con1.zw;
    float2 p1 = p0 + con2.xy;
    float2 p2 = p0 + con2.zw;
    float2 p3 = p0 + con3.xy;

    float4 off = float4(-0.5, 0.5, -0.5, 0.5) * con1.xxyy;

    float3 bC = img.SampleLevel(ls, p0 + off.xw, 0).rgb; float bL = bC.g + 0.5 * (bC.r + bC.b);
    float3 cC = img.SampleLevel(ls, p0 + off.yw, 0).rgb; float cL = cC.g + 0.5 * (cC.r + cC.b);
    float3 iC = img.SampleLevel(ls, p1 + off.xw, 0).rgb; float iL = iC.g + 0.5 * (iC.r + iC.b);
    float3 jC = img.SampleLevel(ls, p1 + off.yw, 0).rgb; float jL = jC.g + 0.5 * (jC.r + jC.b);
    float3 fC = img.SampleLevel(ls, p1 + off.yz, 0).rgb; float fL = fC.g + 0.5 * (fC.r + fC.b);
    float3 eC = img.SampleLevel(ls, p1 + off.xz, 0).rgb; float eL = eC.g + 0.5 * (eC.r + eC.b);
    float3 kC = img.SampleLevel(ls, p2 + off.xw, 0).rgb; float kL = kC.g + 0.5 * (kC.r + kC.b);
    float3 lC = img.SampleLevel(ls, p2 + off.yw, 0).rgb; float lL = lC.g + 0.5 * (lC.r + lC.b);
    float3 hC = img.SampleLevel(ls, p2 + off.yz, 0).rgb; float hL = hC.g + 0.5 * (hC.r + hC.b);
    float3 gC = img.SampleLevel(ls, p2 + off.xz, 0).rgb; float gL = gC.g + 0.5 * (gC.r + gC.b);
    float3 oC = img.SampleLevel(ls, p3 + off.yz, 0).rgb; float oL = oC.g + 0.5 * (oC.r + oC.b);
    float3 nC = img.SampleLevel(ls, p3 + off.xz, 0).rgb; float nL = nC.g + 0.5 * (nC.r + nC.b);

    float2 dir = float2(0.0, 0.0);
    float len = 0.0;

    FsrEasuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    FsrEasuSet(dir, len,         pp.x  * (1.0 - pp.y), cL, fL, gL, hL, kL);
    FsrEasuSet(dir, len, (1.0 - pp.x) *        pp.y , fL, iL, jL, kL, nL);
    FsrEasuSet(dir, len,         pp.x  *        pp.y , gL, jL, kL, lL, oL);

    float2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = rsqrt(max(dirR, 1.0 / 32768.0));
    dir = zro ? float2(1.0, 0.0) : (dir * dirR);

    len = len * 0.5;
    len *= len;

    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);

    float lob = 0.5 - 0.29 * len;
    float clp = 1.0 / lob;

    float3 aC = float3(0.0, 0.0, 0.0);
    float aW = 0.0;

    FsrEasuTap(aC, aW, float2( 0, -1) - pp, dir, len2, lob, clp, bC);
    FsrEasuTap(aC, aW, float2( 1, -1) - pp, dir, len2, lob, clp, cC);
    FsrEasuTap(aC, aW, float2(-1,  1) - pp, dir, len2, lob, clp, iC);
    FsrEasuTap(aC, aW, float2( 0,  1) - pp, dir, len2, lob, clp, jC);
    FsrEasuTap(aC, aW, float2( 0,  0) - pp, dir, len2, lob, clp, fC);
    FsrEasuTap(aC, aW, float2(-1,  0) - pp, dir, len2, lob, clp, eC);
    FsrEasuTap(aC, aW, float2( 1,  1) - pp, dir, len2, lob, clp, kC);
    FsrEasuTap(aC, aW, float2( 2,  1) - pp, dir, len2, lob, clp, lC);
    FsrEasuTap(aC, aW, float2( 2,  0) - pp, dir, len2, lob, clp, hC);
    FsrEasuTap(aC, aW, float2( 1,  0) - pp, dir, len2, lob, clp, gC);
    FsrEasuTap(aC, aW, float2( 1,  2) - pp, dir, len2, lob, clp, oC);
    FsrEasuTap(aC, aW, float2( 0,  2) - pp, dir, len2, lob, clp, nC);

    float3 min4 = min(min(fC, gC), min(jC, kC));
    float3 max4 = max(max(fC, gC), max(jC, kC));
    float3 rgb = min(max4, max(min4, aC / max(aW, 1e-5)));
    // alpha marks what is soft by design (fur): upscaled plainly there, the mark carried on for RCAS
    float4 plain = img.SampleLevel(ls, i.uv, 0);
    return float4(lerp(rgb, plain.rgb, plain.a * (1.0 - con4.x)), plain.a);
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

float2 SgsrWeight(float dx, float dy, float c, float std) {
    float x = (dx * dx + dy * dy) * 0.5 + clamp(abs(c) * std, 0.0, 1.0);
    float w = SgsrLanczos(x);
    return float2(w, w * c);
}

float2 SgsrWeightDir(float dx, float dy, float c, float std, float2 dir) {
    float edgeDis = dx * dir.y + dy * dir.x;
    float x = (dx * dx + dy * dy) + edgeDis * edgeDis * (clamp(c * c * std, 0.0, 1.0) * 0.7 - 1.0);
    float w = SgsrLanczos(x);
    return float2(w, w * c);
}

float4 sgsr(O i) : SV_Target {
    float4 plain = img.SampleLevel(ls, i.uv, 0);
    float3 rgb = plain.rgb;
    float2 imgCoord = i.uv * con0.zw + float2(-0.5, 0.5);
    float2 imgCoordPixel = floor(imgCoord);
    float2 coord = imgCoordPixel * con0.xy;
    float2 pl = imgCoord - imgCoordPixel;
    float4 left = img.GatherGreen(ls, coord);
    float edgeVote = abs(left.z - left.y) + abs(plain.g - left.y) + abs(plain.g - left.z);
    if (edgeVote > con4.y) {
        coord.x += con0.x;
        float4 right = img.GatherGreen(ls, coord + float2(con0.x, 0.0));
        float4 upDown;
        upDown.xy = img.GatherGreen(ls, coord + float2(0.0, -con0.y)).wz;
        upDown.zw = img.GatherGreen(ls, coord + float2(0.0, con0.y)).yx;

        float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left -= mean;
        right -= mean;
        upDown -= mean;
        float cur = plain.g - mean;

        float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) + abs(right.x) + abs(right.y) +
                    abs(right.z) + abs(right.w) + abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
        float sumMean = 1.014185e+01 / sum;
        float std = sumMean * sumMean;

        float2 aWY;
        if (con4.w > 0.5) {
            float RxLz = right.x - left.z;
            float RwLy = right.w - left.y;
            float2 delta = float2(RxLz + RwLy, RxLz - RwLy);
            float2 dir = delta * rsqrt(delta.x * delta.x + 3.075740e-05 + delta.y * delta.y);
            aWY = SgsrWeightDir(pl.x, pl.y + 1.0, upDown.x, std, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y + 1.0, upDown.y, std, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y - 2.0, upDown.z, std, dir);
            aWY += SgsrWeightDir(pl.x, pl.y - 2.0, upDown.w, std, dir);
            aWY += SgsrWeightDir(pl.x + 1.0, pl.y - 1.0, left.x, std, dir);
            aWY += SgsrWeightDir(pl.x, pl.y - 1.0, left.y, std, dir);
            aWY += SgsrWeightDir(pl.x, pl.y, left.z, std, dir);
            aWY += SgsrWeightDir(pl.x + 1.0, pl.y, left.w, std, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y - 1.0, right.x, std, dir);
            aWY += SgsrWeightDir(pl.x - 2.0, pl.y - 1.0, right.y, std, dir);
            aWY += SgsrWeightDir(pl.x - 2.0, pl.y, right.z, std, dir);
            aWY += SgsrWeightDir(pl.x - 1.0, pl.y, right.w, std, dir);


        } else {
            aWY = SgsrWeight(pl.x, pl.y + 1.0, upDown.x, std);
            aWY += SgsrWeight(pl.x - 1.0, pl.y + 1.0, upDown.y, std);
            aWY += SgsrWeight(pl.x - 1.0, pl.y - 2.0, upDown.z, std);
            aWY += SgsrWeight(pl.x, pl.y - 2.0, upDown.w, std);
            aWY += SgsrWeight(pl.x + 1.0, pl.y - 1.0, left.x, std);
            aWY += SgsrWeight(pl.x, pl.y - 1.0, left.y, std);
            aWY += SgsrWeight(pl.x, pl.y, left.z, std);
            aWY += SgsrWeight(pl.x + 1.0, pl.y, left.w, std);
            aWY += SgsrWeight(pl.x - 1.0, pl.y - 1.0, right.x, std);
            aWY += SgsrWeight(pl.x - 2.0, pl.y - 1.0, right.y, std);
            aWY += SgsrWeight(pl.x - 2.0, pl.y, right.z, std);
            aWY += SgsrWeight(pl.x - 1.0, pl.y, right.w, std);


        }
        float finalY = aWY.y / aWY.x;
        float max4 = max(max(left.y, left.z), max(right.x, right.w));
        float min4 = min(min(left.y, left.z), min(right.x, right.w));
        // con4.z the sharpness setting (0..1). SGSR's own edge sharpness doubles the reconstructed luma and clamps it to
        // its neighbours, which turns an anti-aliased edge back into a hard one (MSAA's, the render size's): 0 is the
        // reconstruction as it is, 0.8 SGSR's (2.0), past it the clamp lets the edge overshoot as RCAS's halo does
        float smooth = clamp(finalY, min4, max4);
        float over = (max4 - min4) * 0.25 * saturate((con4.z - 0.8) * 5.0);
        finalY = lerp(smooth, clamp(2.0 * finalY, min4 - over, max4 + over), saturate(con4.z * 1.25));
        rgb = saturate(rgb + (finalY - cur));
    }
    // alpha marks what is soft by design (fur): left as the plain upscale there, the mark carried on for RCAS
    return float4(lerp(rgb, plain.rgb, plain.a * (1.0 - con4.x)), plain.a);
}

// -----------------------------------------------------------------------------
// RCAS (Robust Contrast-Adaptive Sharpening)
// -----------------------------------------------------------------------------

// the brightness setting: black raised to b (b > 0) or b taken down to black (b < 0), white kept
float3 Level(float3 c, float b) { return b >= 0 ? b + c * (1 - b) : saturate((c + b) / (1 + b)); }

)FSR" GPU_CVD_HLSL R"FSR(
float4 rcas(O i) : SV_Target {
    float2 texel = con0.xy;
    float sharpness = con0.z;
    float gamma_on = con0.w;
    float power = con1.y;  // the gamma setting's, after the title's ramp (1: none)
    float level = con1.z;  // the brightness setting's (Level)

    float4 b4 = img.SampleLevel(ls, i.uv + float2( 0, -1) * texel, 0);
    float4 d4 = img.SampleLevel(ls, i.uv + float2(-1,  0) * texel, 0);
    float4 e4 = img.SampleLevel(ls, i.uv, 0);
    float4 f4 = img.SampleLevel(ls, i.uv + float2( 1,  0) * texel, 0);
    float4 h4 = img.SampleLevel(ls, i.uv + float2( 0,  1) * texel, 0);
    float3 b = b4.rgb, d = d4.rgb, e = e4.rgb, f = f4.rgb, h = h4.rgb;
    if (con2.x > 0.0) {
        b4.a = mark.SampleLevel(ls, i.uv + float2( 0, -1) * texel, 0).a;
        d4.a = mark.SampleLevel(ls, i.uv + float2(-1,  0) * texel, 0).a;
        e4.a = mark.SampleLevel(ls, i.uv, 0).a;
        f4.a = mark.SampleLevel(ls, i.uv + float2( 1,  0) * texel, 0).a;
        h4.a = mark.SampleLevel(ls, i.uv + float2( 0,  1) * texel, 0).a;
    }
    // alpha marks what is soft by design (fur): no sharpening there, nor of what borders it, so it draws no halo
    // (con1.x the share of it fur takes)
    sharpness *= 1.0 - saturate(max(max(max(b4.a, d4.a), max(f4.a, h4.a)), e4.a)) * (1.0 - con1.x);

    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));

    float2 peakC = float2(1.0, -4.0);
    float3 hitMin = min(mn4, e) / (4.0 * mx4 + 1e-5);
    float3 hitMax = (peakC.x - max(mx4, e)) / (4.0 * mn4 + peakC.y);

    float3 lobeRGB = max(-hitMin, hitMax);
    // RCAS maximum negative lobe limit: 0.25 - 1/16 = 0.1875
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * sharpness;

    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    float3 rgb = (lobe * (b + d + f + h) + e) * rcpL;

    if (gamma_on > 0.0) {
        rgb = float3(lut.SampleLevel(ps, float2(rgb.r, 0.5), 0).r,
                     lut.SampleLevel(ps, float2(rgb.g, 0.5), 0).g,
                     lut.SampleLevel(ps, float2(rgb.b, 0.5), 0).b);
    }
#ifdef FSR_PRESENTATION_FADE
    // the D3D11 renderer's presentation fade: con2.y the picture's share, over black
    rgb = saturate(pow(saturate(rgb), power) * con2.y + level);
#else
    if (level != 0.0) rgb = Level(rgb, level);
    if (power != 1.0) rgb = pow(saturate(rgb), power);
#endif
    rgb = CvdDisplay(rgb, con1.w);  // a colour vision deficiency simulated (gpu::g_cvd_sim)

    return float4(rgb, 1.0);
}
)FSR";

}  // namespace gpu
