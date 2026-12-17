#include "gpu/shaders.h"

#include "app/app.h"
#include "gpu/draw.h"
#include "gpu/vertex.h"

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace gpu {

namespace {

std::string F(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

// VK_LOC: a vertex input's location, its register; the Vulkan backend defines it, a backend that needs none leaves it empty
const char* kCommonHead = R"(
#ifndef VK_LOC
#define VK_LOC(n)
#endif
struct VOut {
    float4 pos : SV_Position;
    float4 d0 : COLOR0;
    float4 d1 : COLOR1;
    float4 b0 : COLOR2;
    float4 b1 : COLOR3;
    float4 tc0 : TEXCOORD0;
    float4 tc1 : TEXCOORD1;
    float4 tc2 : TEXCOORD2;
    float4 tc3 : TEXCOORD3;
    float fogamt : TEXCOORD4;
    float psize : TEXCOORD6;  // a point's size in console pixels, PointHlsl reads it
#if defined(XBE_POINT_SIZE) && defined(XBE_STAGE_VS)
    float ptsz : XBE_POINTSIZE;   // no geometry shader (Vulkan's g_point_size): the point's size in host pixels
#endif
#if defined(XBE_POINT_SPRITE) && defined(XBE_STAGE_PS)
    float2 ptco : XBE_POINTCOORD;  // ... and where in the point a pixel is, 0, 0 at the top left
#endif
)";
// a motion pass's shaders (MotionVertexHlsl) hand on the position as drawn and as the picture before had it, in clip
// space, and read the constants the picture before had as cp, the fixed function's transform as mwvp
const char* kMotionOut = "    float4 mcur : TEXCOORD8;\n    float4 mprev : TEXCOORD9;\n";
const char* kVc = "};\ncbuffer VC : register(b0) { float4 c[192]; };\n";
const char* kMotionVc = "};\ncbuffer VC : register(b0) { float4 c[192]; float4 cp[192]; float4x4 mwvp; };\n";
const char* kCommonMid = R"(cbuffer DC : register(b1) {
    float4 surf;
    float4 fogp;
    float4 fogcolor;
    float4 misc;
    float4 pc[18];
    float4 tfactor;
    float4 texsize[4];
    float4 bumpmat[4];
    float4 bumplum[4];
    float4x4 wvp;
)";
const char* kCommonTail = R"(    float4 spread[4];
    float4x4 wv;
    float4x4 wvn;
    float4x4 tm[4];
    float4 mat[5];
    float4 amb;
    float4 lt[56];
    float4 pts;
    float4 ptsk;
    float4 ptpx;
)";

const ShaderHooks& Hooks() {
    static const ShaderHooks plain;
    return g_shader_hooks ? *g_shader_hooks : plain;
}

const ProgramShading& Shading(uint32_t shading) { return g_program_shading[shading - 1]; }

// a ProgramShading's shaders (shading set) hand on two more values and take DrawConstants::xc and xs
std::string Common(uint32_t shading = 0, bool motion = false) {
    std::string s = kCommonHead;
    if (shading) s += "    float4 x0 : TEXCOORD5;\n    float4 x1 : TEXCOORD7;\n";
    if (motion) s += kMotionOut;
    s += motion ? kMotionVc : kVc;
    s += kCommonMid + Hooks().Constants() + kCommonTail;
    if (shading) s += "    float4 xc;\n    float4 xs[20];\n";
    s += "};\n";
    if (shading && Shading(shading).field) s += "Texture2D<float> xfield : register(t4);\nSamplerState xfield_smp : register(s4);\n";
    if (shading && Shading(shading).screen) s += "Texture2D xscreen : register(t5);\nSamplerState xscreen_smp : register(s5);\n";
    if (shading) s += Shading(shading).functions;
    return s;
}

// vertex programs

const char* kVsHelpers = R"(
float4 mac_mul(float4 a, float4 b) { return (a == 0 || b == 0) ? (float4)0 : a * b; }
int mac_arl(float v) { return (int)floor(v + 1e-3); }
// magnitude clamped between 1 / 2^64 and 2^64, sign kept
float magclamp(float v) { float m = clamp(abs(v), 5.42101e-20, 1.84467e+19); return v < 0 ? -m : m; }
float4 ilu_rcp(float v) { return (1.0 / v).xxxx; }
float4 ilu_rcc(float v) { return magclamp(1.0 / v).xxxx; }
float4 ilu_rsq(float v) { return v == 0 ? asfloat(0x7F800000u).xxxx : (rsqrt(abs(v))).xxxx; }
// 2^floor(v), fraction, 2^v
float4 ilu_exp(float v) {
    float whole = floor(v);
    return float4(exp2(whole), v - whole, exp2(v), 1);
}
// exponent, mantissa, log2 of |v|; zero logs to negative infinity
float4 ilu_log(float v) {
    float mag = abs(v), l2 = log2(mag), ex = floor(l2);
    return mag == 0 ? float4(asfloat(0xFF800000u), 1, asfloat(0xFF800000u), 1) : float4(ex, mag / exp2(ex), l2, 1);
}
// power clamped to 128 less 1/256
float4 ilu_lit(float4 s) {
    const float cap = 127.99609375;
    float diffuse = max(s.x, 0);
    float spec = exp2(clamp(s.w, -cap, cap) * log2(max(s.y, 0)));
    return float4(1, diffuse, diffuse > 0 ? spec : 0, 1);
}
float fogfactor(float d) {
    if (fogp.w >= 4) {  // the chip's own fog unit, see ChipFogConstants
        float f = fogp.w == 4 ? fogp.x + d * fogp.y
                : fogp.w == 5 ? fogp.x + exp2(d * fogp.y * 16.0)
                              : fogp.x + exp2(-d * d * fogp.y * fogp.y * 32.0);
        return fogp.z != 0 ? abs(f) : f;
    }
    if (fogp.w == 3) return (fogp.y - d) / (fogp.y - fogp.x);
    if (fogp.w == 1) return exp(-d * fogp.z);
    if (fogp.w == 2) return exp(-(d * fogp.z) * (d * fogp.z));
    return 1;
}
)";

struct Tok {
    const uint32_t* t;
    uint32_t f(int sub, int bit, int len) const { return (t[sub] >> bit) & ((1u << len) - 1); }
};

const char* kMask[16] = {"", "w", "z", "zw", "y", "yw", "yz", "yzw", "x", "xw", "xz", "xzw", "xy", "xyw", "xyz", "xyzw"};
const char* kLanes[5] = {"", "x", "xy", "xyz", "xyzw"};  // oFog takes one lane per mask bit, from x
const char* kOut[16] = {"oPos", "", "", "oD0", "oD1", "oFog", "oPts", "oB0", "oB1", "oT0", "oT1", "oT2", "oT3", "", "", ""};

// operand A 0, B 1, C 2; the temporaries and a0 named with pre in front, the constants read from consts
std::string Src(const Tok& k, int which, uint16_t regs, const char* pre, const char* consts) {
    uint32_t neg, sw[4], reg, mux;
    if (which == 0) {
        neg = k.f(1, 8, 1);
        sw[0] = k.f(1, 6, 2), sw[1] = k.f(1, 4, 2), sw[2] = k.f(1, 2, 2), sw[3] = k.f(1, 0, 2);
        reg = k.f(2, 28, 4), mux = k.f(2, 26, 2);
    } else if (which == 1) {
        neg = k.f(2, 25, 1);
        sw[0] = k.f(2, 23, 2), sw[1] = k.f(2, 21, 2), sw[2] = k.f(2, 19, 2), sw[3] = k.f(2, 17, 2);
        reg = k.f(2, 13, 4), mux = k.f(2, 11, 2);
    } else {
        neg = k.f(2, 10, 1);
        sw[0] = k.f(2, 8, 2), sw[1] = k.f(2, 6, 2), sw[2] = k.f(2, 4, 2), sw[3] = k.f(2, 2, 2);
        reg = k.f(2, 0, 2) << 2 | k.f(3, 30, 2), mux = k.f(3, 28, 2);
        uint32_t ilu = k.f(1, 25, 3);
        if (ilu >= 2 && ilu <= 6) sw[1] = sw[2] = sw[3] = sw[0];  // scalar ops read x
    }
    // mux: 1 temporary (R12 reads oPos), 2 input, 3 constant
    std::string base;
    if (mux == 1) {
        base = reg == 12 ? F("%soPos", pre) : F("%sR%u", pre, reg);
    } else if (mux == 2) {
        uint32_t v = k.f(1, 9, 4);
        base = (regs >> v) & 1 ? F("i.v%u", v) : (v == 3 ? "float4(1,1,1,1)" : "float4(0,0,0,1)");
    } else {
        uint32_t cr = k.f(1, 13, 8);
        base = k.f(3, 1, 1) ? F("%s[clamp(%sa0 + %u, 0, 191)]", consts, pre, cr) : F("%s[%u]", consts, cr);
    }
    const char* xyzw = "xyzw";
    std::string s = F("(%s(%s).%c%c%c%c)", neg ? "-" : "", base.c_str(), xyzw[sw[0]], xyzw[sw[1]], xyzw[sw[2]], xyzw[sw[3]]);
    return s;
}

// MAC opcodes from 1: mov mul add mad dp3 dph dp4 dst min max slt sge arl
std::string MacExpr(uint32_t op, const std::string& a, const std::string& b, const std::string& c) {
    switch (op) {
        case 1: return a;
        case 2: return "mac_mul(" + a + ", " + b + ")";
        case 3: return "(" + a + " + " + c + ")";
        case 4: return "(mac_mul(" + a + ", " + b + ") + " + c + ")";
        case 5: return "dot(" + a + ".xyz, " + b + ".xyz).xxxx";
        case 6: return "dot(float4(" + a + ".xyz, 1), " + b + ").xxxx";
        case 7: return "dot(" + a + ", " + b + ").xxxx";
        case 8: return "float4(1, " + a + ".y * " + b + ".y, " + a + ".z, " + b + ".w)";
        case 9: return "min(" + a + ", " + b + ")";
        case 10: return "max(" + a + ", " + b + ")";
        case 11: return "(float4)(" + a + " < " + b + ")";
        case 12: return "(float4)(" + a + " >= " + b + ")";
        case 13: return a;
        default: return "(float4)0";
    }
}

// ILU opcodes from 1: mov rcp rcc rsq exp log lit
std::string IluExpr(uint32_t op, const std::string& c) {
    switch (op) {
        case 1: return c;
        case 2: return "ilu_rcp(" + c + ".x)";
        case 3: return "ilu_rcc(" + c + ".x)";
        case 4: return "ilu_rsq(" + c + ".x)";
        case 5: return "ilu_exp(" + c + ".x)";
        case 6: return "ilu_log(" + c + ".x)";
        case 7: return "ilu_lit(" + c + ")";
        default: return "(float4)0";
    }
}

std::string RegDest(uint32_t r, const char* pre) { return r == 12 ? F("%soPos", pre) : F("%sR%u", pre, r); }

std::string VsInputStruct(uint16_t regs) {
    std::string s = "struct VIn {\n";
    for (int r = 0; r < 16; r++)
        if ((regs >> r) & 1) s += F("    VK_LOC(%d) float4 v%d : ATTR%d;\n", r, r, r);
    if (!regs) s += "    uint id : SV_VertexID;\n";
    return s + "};\n";
}

// the input struct and the head of main: elements read raw are finished into float4 i.vN first
std::string VsInputs(uint16_t regs, uint64_t decode) {
    if (!decode) return VsInputStruct(regs) + "VOut main(VIn i) {\n";
    std::string raw = "struct VRaw {\n", in = "struct VIn {\n", body;
    bool packed = false;
    for (int r = 0; r < 16; r++) {
        if (!((regs >> r) & 1)) continue;
        uint32_t d = uint32_t(decode >> (r * 4)) & 15;
        const char* type = d == kDecodeInt || d == kDecodeIntW1 ? "int4" : d == kDecodePacked ? "uint" : "float4";
        raw += F("    VK_LOC(%d) %s v%d : ATTR%d;\n", r, type, r, r);
        in += F("    float4 v%d;\n", r);
        packed |= d == kDecodePacked;
        switch (d) {
            case kDecodeW1: body += F("    i.v%d = float4(ri.v%d.xyz, 1);\n", r, r); break;
            case kDecodeInt: body += F("    i.v%d = float4(ri.v%d);\n", r, r); break;
            case kDecodeIntW1: body += F("    i.v%d = float4(float3(ri.v%d.xyz), 1);\n", r, r); break;
            case kDecodePacked: body += F("    i.v%d = UnpackNp3(ri.v%d);\n", r, r); break;
            case kDecodeFloat2H: body += F("    i.v%d = float4(ri.v%d.xy, 0, ri.v%d.z);\n", r, r, r); break;
            default: body += F("    i.v%d = ri.v%d;\n", r, r); break;
        }
    }
    std::string s = raw + "};\n" + in + "};\n";
    if (packed)
        s += "float4 UnpackNp3(uint u) {\n"
             "    int3 v = int3(int(u << 21) >> 21, int(u << 10) >> 21, int(u) >> 22);\n"
             "    return float4(max(float3(v) / float3(1023, 1023, 511), -1), 1);\n"
             "}\n";
    return s + "VOut main(VRaw ri) {\n    VIn i;\n" + body;
}

const char* kVsEpilogue = R"(
    VOut o;
    precise float4 p = oPos;
    p.w = magclamp(p.w);
    precise float4 q;
    // full screen passes drawn half a pixel up-left for the console's integer pixel centers stop half a pixel short
    // of the far edges on D3D12's, which upscaled leaves the last host columns and rows undrawn
    // surf.w set: a point, which stays put since pulled out it would leave the target
    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;
    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;
    q.x = p.x * 2 / surf.x - 1;
    q.y = 1 - p.y * 2 / surf.y;
    q.z = p.z * surf.z;
    q.xyz *= p.w;
    q.w = p.w;
    o.pos = q;
    o.d0 = saturate(oD0);
    o.d1 = saturate(oD1);
    o.b0 = saturate(oB0);
    o.b1 = saturate(oB1);
    o.tc0 = oT0;
    o.tc1 = oT1;
    o.tc2 = oT2;
    o.tc3 = oT3;
    o.fogamt = fogfactor(oFog.x);
    o.psize = oPts.x;
)";
// no geometry shader (Vulkan's g_point_size): the point's size and place as PointHlsl would have drawn it
const char* kVsPointSize = R"(
#if defined(XBE_POINT_SIZE) && defined(XBE_STAGE_VS)
    // PointHlsl's quad as the API's point: as wide as the point and the half host pixel it reaches back, its middle a
    // quarter host pixel up-left. ptpx is set for points alone
    {
        float px = ptpx.x > 0 ? max(ptpx.x, ptpx.y) : 1;
        o.ptsz = max(clamp(o.psize, pts.z, pts.w), 1) * px + 0.5;
        if (ptpx.x > 0 && ptpx.y > 0) o.pos.xy += float2(-0.25, 0.25) * 2 * o.pos.w / surf.xy / ptpx.xy;
    }
#endif
)";
const char* kVsReturn = "    return o;\n}\n";

const char* kVsPrologue = R"(
    int a0 = 0;
    // precise: EQUAL depth passes need bit exact positions
    precise float4 R0 = 0, R1 = 0, R2 = 0, R3 = 0, R4 = 0, R5 = 0, R6 = 0, R7 = 0, R8 = 0, R9 = 0, R10 = 0, R11 = 0;
    precise float4 oPos = 0;
    float4 oD0 = float4(0, 0, 0, 1), oD1 = 0, oB0 = float4(0, 0, 0, 1), oB1 = 0, oFog = 0, oPts = 1;
    float4 oT0 = float4(0, 0, 0, 1), oT1 = float4(0, 0, 0, 1), oT2 = float4(0, 0, 0, 1), oT3 = float4(0, 0, 0, 1);
)";

// the program again on the constants of the picture before, for its position alone: registers of its own (m in front)
const char* kVsMotionPrologue = R"(
    int ma0 = 0;
    precise float4 mR0 = 0, mR1 = 0, mR2 = 0, mR3 = 0, mR4 = 0, mR5 = 0, mR6 = 0, mR7 = 0, mR8 = 0, mR9 = 0, mR10 = 0, mR11 = 0;
    precise float4 moPos = 0;
)";
// both positions to clip space as the epilogue takes oPos (q), without its pull of a pass's far edges
const char* kVsMotionEpilogue = R"(
    precise float4 mp = moPos;
    mp.w = magclamp(mp.w);
    o.mcur = q;
    o.mprev = float4((mp.x * 2 / surf.x - 1) * mp.w, (1 - mp.y * 2 / surf.y) * mp.w, 0, mp.w);
)";

// combiners

struct In {
    uint32_t reg, chan, mod;
};
In ParseIn(uint32_t v) { return {v & 0xF, v & 0x10, v & 0xE0}; }

struct Ps {
    const PixelKey& k;
    int stage = 0;
    std::string e, f;  // final combiner E F for EF_PROD
    bool clamp_sum = false, inv_v1 = false, inv_r0 = false;
    std::string code;

    std::string Var(uint32_t reg) {
        uint32_t flags = k.count >> 8;  // PS_COMBINERCOUNT flags: 0x10 unique C0 per stage, 0x100 unique C1
        switch (reg) {
            case 0: return "float4(0,0,0,0)";
            case 1: return F("pc[%d]", stage == 8 ? 16 : ((flags & 0x10) ? stage * 2 : 0));
            case 2: return F("pc[%d]", stage == 8 ? 17 : ((flags & 0x100) ? stage * 2 + 1 : 1));
            case 3: return "fogin";
            case 4: return "v0";
            case 5: return "v1";
            case 8: return "t0";
            case 9: return "t1";
            case 10: return "t2";
            case 11: return "t3";
            case 12: return "r0";
            case 13: return "r1";
            case 14:
                return F("%s(float4(%s.rgb + %s.rgb, 0))", clamp_sum ? "saturate" : "", inv_v1 ? "(1 - v1)" : "v1",
                         inv_r0 ? "(1 - r0)" : "r0");
            case 15: return "float4(" + e + " * " + f + ", 0)";
            default: return "float4(0,0,0,0)";
        }
    }

    std::string Input(In in, bool alpha) {
        std::string r = Var(in.reg);
        if (!alpha) r += in.chan ? ".aaa" : ".rgb";
        else r += in.chan ? ".a" : ".b";
        switch (in.mod) {
            // PS_INPUTMAPPING
            case 0x00: return "max(" + r + ", 0)";
            case 0x20: return "(1 - saturate(" + r + "))";
            case 0x40: return "(2 * max(" + r + ", 0) - 1)";
            case 0x60: return "(-2 * max(" + r + ", 0) + 1)";
            case 0x80: return "(max(" + r + ", 0) - 0.5)";
            case 0xA0: return "(-max(" + r + ", 0) + 0.5)";
            case 0xC0: return r;
            default: return "-" + r;
        }
    }

    static std::string Map(const std::string& v, uint32_t m) {
        switch (m) {
            // PS_COMBINEROUTPUT bias and shift
            case 0x08: return "(" + v + " - 0.5)";
            case 0x10: return "(" + v + " * 2)";
            case 0x18: return "((" + v + " - 0.5) * 2)";
            case 0x20: return "(" + v + " * 4)";
            case 0x30: return "(" + v + " / 2)";
            default: return v;
        }
    }

    static const char* Dest(uint32_t reg) {
        switch (reg) {
            case 4: return "v0";
            case 5: return "v1";
            case 8: return "t0";
            case 9: return "t1";
            case 10: return "t2";
            case 11: return "t3";
            case 12: return "r0";
            case 13: return "r1";
            default: return nullptr;
        }
    }

    // rgb and alpha halves read the registers before either writes, so the writes come back to the caller
    std::string Stage(uint32_t inputs, uint32_t output, bool alpha) {
        In d = ParseIn(inputs & 0xFF), c = ParseIn((inputs >> 8) & 0xFF), b = ParseIn((inputs >> 16) & 0xFF),
           a = ParseIn(inputs >> 24);
        // fl: 1 cd dot, 2 ab dot, 4 mux, 0x38 mapping, 0x40 and 0x80 blue to alpha
        uint32_t cd_dst = output & 0xF, ab_dst = (output >> 4) & 0xF, sum_dst = (output >> 8) & 0xF, fl = output >> 12;
        const char* m = alpha ? "a" : "rgb";
        const char* T = alpha ? "float" : "float3";
        const char* n = alpha ? "a" : "c";
        std::string A = Input(a, alpha), B = Input(b, alpha), C = Input(c, alpha), D = Input(d, alpha);
        std::string ab = (fl & 2) ? "dot(" + A + ", " + B + ")" : "(" + A + " * " + B + ")";
        std::string cd = (fl & 1) ? "dot(" + C + ", " + D + ")" : "(" + C + " * " + D + ")";
        uint32_t map = fl & 0x38;
        code += F("%s ab%s = clamp((%s)%s, -1, 1);\n", T, n, T, Map(ab, map).c_str());
        code += F("%s cd%s = clamp((%s)%s, -1, 1);\n", T, n, T, Map(cd, map).c_str());
        std::string sum = (fl & 4) ? F("((%s) ? (%s)%s : (%s)%s)",
                                       ((k.count >> 8) & 1) ? "r0.a >= 0.5" : "(uint(r0.a * 255) & 1) == 1", T,
                                       cd.c_str(), T, ab.c_str())
                                   : "(" + ab + " + " + cd + ")";
        code += F("%s ms%s = clamp((%s)%s, -1, 1);\n", T, n, T, Map(sum, map).c_str());
        std::string post;
        if (const char* r = Dest(ab_dst)) {
            post += F("%s.%s = ab%s;\n", r, m, n);
            if (!alpha && (fl & 0x80)) post += F("%s.a = abc.b;\n", r);
        }
        if (const char* r = Dest(cd_dst)) {
            post += F("%s.%s = cd%s;\n", r, m, n);
            if (!alpha && (fl & 0x40)) post += F("%s.a = cdc.b;\n", r);
        }
        if (const char* r = Dest(sum_dst)) post += F("%s.%s = ms%s;\n", r, m, n);
        return post;
    }
};

// a fetch's signed channels back to the console's bytes, filtered as signed: from 127.5 down a blend of -1 and 0 reads
// just under 256 (or just under 0), which sbyte takes as the small negative it is
std::string Unoffset(const TexInfo& t, int i) {
    if (!t.sign) return {};
    std::string m;
    for (int c = 0; c < 4; c++)
        if (t.sign >> c & 1) m += "rgba"[c];
    return F("{ float4 o = t%d * 255; t%d.%s = ((o + (o < 127.5 ? 128 : -128)) / 255).%s; }\n", i, i, m.c_str(), m.c_str());
}

// a dot stage's operand: the source stage's rgb, raw or read back as signed bytes
std::string DotInput(uint32_t map, uint32_t src) {
    switch (map) {
        case 1: return F("sbyte(t%u.rgb, 128, 128, 127)", src);        // offset by 128
        case 2: return F("sbyte(t%u.rgb, -0.5, 255.5, 127.5)", src);  // two's complement, (2b + 1) / 255
        case 3: return F("sbyte(t%u.rgb, 0, 256, 127)", src);         // two's complement
        default: return F("t%u.rgb", src);
    }
}

// stage i's sample at coord: with g_shader_sample_bias (a backend whose samplers have no mip bias: Metal), biased by
// DrawConstants::ext[i], which that backend fills
std::string StageSample(int i, const std::string& coord) {
    if (g_shader_sample_bias) return F("tex%d.SampleBias(smp%d, %s, ext[%d])", i, i, coord.c_str(), i);
    return F("tex%d.Sample(smp%d, %s)", i, i, coord.c_str());
}

// texture shader stage i, per its mode
std::string TexFetch(const PixelKey& k, int i) {
    uint32_t mode = (k.tex_modes >> (i * 5)) & 0x1F;
    const TexInfo& t = k.tex[i];
    uint32_t in = i == 1 ? 0 : i == 2 ? (k.input_texture >> 16) & 0xF : (k.input_texture >> 20) & 0xF;
    uint32_t dm = i == 0 ? 0 : (k.dot_mapping >> ((i - 1) * 4)) & 0xF;
    const std::string tc = F("tc%d", i);
    const char* q = tc.c_str();
    std::string norm = (t.rect ? F(" / texsize[%d].xy", i) : "") + F(" + texsize[%d].zw", i);
    auto put = [&](const std::string& v) { return F("float4 t%d = %s;\n", i, v.c_str()); };
    // dpN, or dpNn for stage N + 1's product taken early
    auto dp = [&](int n, int coord, uint32_t map, uint32_t src) {
        return F("float dp%d%s = dot(tc%d.xyz, %s);\n", n, coord == n ? "" : "n", coord, DotInput(map, src).c_str());
    };
    auto tex2d = [&](const std::string& uv) {
        if (t.flags & kTexWide) return F("spreadtap%d(%s, spread[%d], %s)", i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
        return StageSample(i, uv);
    };
    auto cube = [&](const std::string& dir) {
        std::string c = Hooks().Cube(t, i, dir);
        return c.empty() ? StageSample(i, dir) : c;
    };
    auto sample2 = [&](const std::string& uv) {
        if (t.kind == kTex2D) return tex2d(F("(%s)%s", uv.c_str(), norm.c_str()));
        if (t.kind == kTexCube) return cube("float3(" + uv + ", 1)");
        if (t.kind == kTex3D) return StageSample(i, F("float3(%s, 0)", uv.c_str()));
        return std::string("float4(0,0,0,1)");
    };
    auto sample3 = [&](const std::string& uvw) {
        if (t.kind == kTex2D) return tex2d(F("(%s).xy%s", uvw.c_str(), norm.c_str()));
        if (t.kind == kTexCube) return cube(uvw);
        if (t.kind == kTex3D) return StageSample(i, uvw);
        return std::string("float4(0,0,0,1)");
    };
    auto depth = [&](const std::string& ref) {
        return put(F("shadow(tex%d, smp%d, (%s.xy / %s.w)%s, %s, %d, i.pos.xy, texsize[%d].xy)", i, i, q, q, norm.c_str(), ref.c_str(),
                     t.shadow, i));
    };
    std::string s;
    switch (mode) {
        // PS_TEXTUREMODES: 1 project2d, 2 project3d, 3 cubemap, 4 passthru, 5 clipplane, 6 and 7 bumpenvmap, 9 dot_st, 0xA dot_zw, 0xD dot_str_3d, 0xE dot_str_cube, 0xF dpndnt_ar, 0x10 dpndnt_gb, 0x11 dotproduct
        case 0: return put("float4(0,0,0,1)");
        case 1: return t.shadow ? depth("0") : put(sample2(F("%s.xy / %s.w", q, q)));
        case 2: return t.shadow ? depth(F("%s.z / %s.w", q, q)) : put(sample3(F("%s.xyz / %s.w", q, q)));
        case 3: return put(sample3(tc + ".xyz"));
        case 4: return put(tc);
        case 5:  // clip plane: a set compare_mode bit kills at >= 0, a clear one below 0
            s = put("0");
            for (int j = 0; j < 4; j++) s += F("if (%s.%c %s 0) discard;\n", q, "xyzw"[j], ((k.compare_mode >> (i * 4 + j)) & 1) ? ">=" : "<");
            return s;
        case 6:
        case 7:  // bump env map: signed du dv through the 2x2 matrix, 7 scales by luminance
            s = F("float2 duv%d = sbyte(t%u.bgr, 0, 256, 127).xy;\n", i, in);
            s += put(sample2(F("%s.xy + float2(dot(bumpmat[%d].xz, duv%d), dot(bumpmat[%d].yw, duv%d))", q, i, i, i, i)));
            if (mode == 7) s += F("t%d *= bumplum[%d].x * t%u.r + bumplum[%d].y;\n", i, i, in, i);
            return s;
        case 9: return dp(i, i, dm, in) + put(sample2(F("float2(dp%d, dp%d)", i - 1, i)));
        case 0xA:
        case 0x11: return dp(i, i, dm, in) + put("0");
        case 0xB:  // reflect diffuse at stage 2: stage 3's product early for the normal
            s = dp(i, i, dm, in) + dp(i, i + 1, (k.dot_mapping >> 8) & 0xF, (k.input_texture >> 20) & 0xF);
            return s + put(sample3(F("float3(dp%d, dp%d, dp%dn)", i - 1, i, i)));
        case 0xC:  // reflect specular at stage 3: eye from the three w
            s = dp(i, i, dm, in);
            s += F("float3 nrm%d = float3(dp%d, dp%d, dp%d), eye%d = float3(tc%d.w, tc%d.w, tc%d.w);\n", i, i - 2, i - 1, i, i, i - 2,
                   i - 1, i);
            s += F("float3 refl%d = 2 * nrm%d * dot(nrm%d, eye%d) / dot(nrm%d, nrm%d) - eye%d;\n", i, i, i, i, i, i, i);
            return s + put(sample3(F("refl%d", i)));
        case 0xD:
        case 0xE: return dp(i, i, dm, in) + put(sample3(F("float3(dp%d, dp%d, dp%d)", i - 2, i - 1, i)));
        case 0xF: return put(sample2(F("t%u.ar", in)));
        case 0x10: return put(sample2(F("t%u.gb", in)));
        default: return put("0");
    }
}

const char* kPsSbyte = R"(
// unorm to byte b, less lo under 128 or hi from 128, over d
float3 sbyte(float3 u, float lo, float hi, float d) { float3 b = u * 255; return (b - (b >= 128 ? hi : lo)) / d; }
)";
const char* kPsTail = R"(void alphatest(float a) {
    int f = (int)misc.y;
    int v = (int)round(a * 255), r = (int)misc.x;
    bool ok = f == 0 ? false : f == 1 ? v < r : f == 2 ? v == r : f == 3 ? v <= r : f == 4 ? v > r : f == 5 ? v != r : f == 6 ? v >= r : true;
    if (!ok) discard;
}
// the fog setting's Tint only (PixelKey::fog_tint): in place of the blend to the fog color by the fog factor, the color times
// the fog color's hue at unit brightness, as far as the blend would go; a fog color too dark for a hue (the black fog
// of glows) leaves it alone
float3 fogtint(float3 c, float amt) {
    float l = dot(fogcolor.rgb, float3(0.2126, 0.7152, 0.0722));
    if (l < 0.02) return c;
    float3 t = min(fogcolor.rgb / l, 2.0);
    return saturate(c * lerp(1, t, 1 - saturate(amt)));
}
)";

// ProgramShading::soft: a greater (or equal) test passes in full past half a pixel's change of alpha above the
// reference, fails in full as far below, and in between scales the alpha the draw blends with
const char* kPsSoftAlphaTest = R"(float softalphatest(float a) {
    int f = (int)misc.y;
    if (f != 4 && f != 6) {
        alphatest(a);
        return a;
    }
    float edge = saturate((a - misc.x / 255) / max(fwidth(a), 1.0 / 255) + 0.5);
    if (edge == 0) discard;
    return a * edge;
}
)";

std::string PsHelpers() { return kPsSbyte + Hooks().Shadow() + kPsTail; }

// A depth of field's composite (kTexDepthBytes on stage 0) works out each pixel's blur from its own depth alone, so
// what lies behind an out of focus foreground shows through its gaps sharp: the grey squirrel's tail, its fur shells
// drawn strand by strand, leaves the in focus body behind it crisp between the strands, a pixel or two on the
// console, plain holes upscaled. A lens spreads the near blur over what's behind it: the combiners run again for depth
// taps on two rings, 1 and 2 console pixels out, and a nearer tap's output (its blur, over this pixel's blurred
// color) replaces the pixel's when it blurs more, the outer ring's at 60%. An in focus foreground blurs nothing, so
// the background beside it stays as it was. The depth bytes are the target's size: i.pos is the texel.
std::string DepthSpread(const TexInfo& t, const std::string& combiners) {
    float order[4];
    DepthLayoutOrder(t.flags >> kTexDepthLayoutShift, order);
    float w[4];
    for (int c = 0; c < 4; c++) w[c] = order[c] == 3 ? 65536.0f : order[c] == 2 ? 256.0f : order[c] == 1 ? 1.0f : 0.0f;
    std::string s = "{\n";
    s += F("float4 zw = float4(%g, %g, %g, %g);\n", w[0], w[1], w[2], w[3]);
    s += "uint2 zsize; tex0.GetDimensions(zsize.x, zsize.y);\n";
    s += "int2 zp = int2(i.pos.xy);\n";
    s += "float zown = dot(round(t0 * 255), zw), zk = max(round(zsize.x / texsize[0].x), 1);\n";
    s += "float4 spread = outc;\n";
    s += "[unroll] for (int ztap = 0; ztap < 16; ztap++) {\n";
    s += "float zr = ztap < 8 ? 1 : 2, zang = (ztap + (ztap < 8 ? 0 : 0.5)) * 0.7853982, zwt = ztap < 8 ? 1 : 0.6;\n";
    s += "int2 zq = clamp(zp + int2(round(float2(cos(zang), sin(zang)) * zr * zk)), 0, int2(zsize) - 1);\n";
    s += "float4 t0 = tex0.Load(int3(zq, 0));\n";
    s += "if (dot(round(t0 * 255), zw) >= zown) continue;\n";
    s += combiners;
    s += "float4 lent = outc * zwt;\n";
    s += "if (lent.a > spread.a) spread = lent;\n";
    s += "}\n";
    s += "outc = spread;\n";
    s += "}\n";
    return s;
}

// spreadtapN: stage N's kTexWide fetch, after its texture is declared. It reads tex N and smp N itself: a texture
// passed to a function is not valid SPIR-V until a legalizing pass the Vulkan renderer doesn't run
std::string SpreadTap(int i) {
    return F(R"(float4 spreadtap%d(float2 uv, float4 w, float m) {
    float4 c = 0;
    int n = (int)w.z;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float4 v = tex%d.SampleLevel(smp%d, uv + w.xy * (float2(x, y) - (n - 1) * 0.5), 0);
            c += float4(saturate(v.rgb * m), v.a);
        }
    return c / (n * n);
}
)", i, i, i);
}

// fixed function texture stage arguments, D3DTA
std::string FfArg(uint32_t a, int stage, bool alpha) {
    std::string v;
    switch (a & 0xF) {
        case 0: v = "v0"; break;
        case 1: v = "cur"; break;
        case 2: v = F("t%d", stage); break;
        case 3: v = "tfactor"; break;
        case 4: v = "v1"; break;
        case 5: v = "tmp"; break;
        default: v = "cur"; break;
    }
    if (a & 0x20) v = "(" + v + ").aaaa";
    if (a & 0x10) v = "(1 - " + v + ")";
    return "(" + v + ")" + (alpha ? ".a" : ".rgb");
}

// D3DTOP
std::string FfOp(uint32_t op, const std::string& a1, const std::string& a2, const std::string& a0, int stage, bool alpha) {
    switch (op) {
        case 2: return a1;
        case 3: return a2;
        case 4: return a1 + " * " + a2;
        case 5: return a1 + " * " + a2 + " * 2";
        case 6: return a1 + " * " + a2 + " * 4";
        case 7: return a1 + " + " + a2;
        case 8: return a1 + " + " + a2 + " - 0.5";
        case 9: return "(" + a1 + " + " + a2 + " - 0.5) * 2";
        case 10: return a1 + " - " + a2;
        case 11: return a1 + " + " + a2 + " * (1 - " + a1 + ")";
        case 12: return "lerp(" + a2 + ", " + a1 + ", v0.a)";
        case 13: return "lerp(" + a2 + ", " + a1 + ", cur.a)";
        case 14: return F("lerp(%s, %s, t%d.a)", a2.c_str(), a1.c_str(), stage);
        case 15: return "lerp(" + a2 + ", " + a1 + ", tfactor.a)";
        case 16: return F("%s + %s * (1 - t%d.a)", a1.c_str(), a2.c_str(), stage);
        case 18: return alpha ? a1 : a1 + " + " + a2 + " * " + a1.substr(0, a1.size() - 4) + ".a";
        case 19: return alpha ? a1 : a1 + " * " + a2 + " + " + a1.substr(0, a1.size() - 4) + ".a";
        case 20: return alpha ? a1 : a1 + " + " + a2 + " * (1 - " + a1.substr(0, a1.size() - 4) + ".a)";
        case 21: return alpha ? a1 : "(1 - " + a1 + ") * " + a2 + " + " + a1.substr(0, a1.size() - 4) + ".a";
        case 22: return F("saturate(dot((%s - 0.5) * 2, (%s - 0.5) * 2))", alpha ? ("float3(" + a1 + ",0,0)").c_str() : a1.c_str(),
                          alpha ? ("float3(" + a2 + ",0,0)").c_str() : a2.c_str());
        case 23: return a0 + " + " + a1 + " * " + a2;
        case 24: return "lerp(" + a2 + ", " + a1 + ", " + a0 + ")";
        default: return alpha ? "cur.a" : "cur.rgb";
    }
}

// the program's instructions: temporaries and a0 named with pre in front, constants read from consts; outputs false
// writes oPos (pre's) alone. fog: whether it writes oFog
std::string ProgramBody(const std::vector<uint32_t>& prog, uint16_t regs, const char* pre, const char* consts,
                        bool outputs, bool& fog) {
    std::string s;
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        uint32_t mac = k.f(1, 21, 4), ilu = k.f(1, 25, 3);
        if (mac || ilu) {
            std::string a = Src(k, 0, regs, pre, consts), b = Src(k, 1, regs, pre, consts),
                        c = Src(k, 2, regs, pre, consts);
            s += "    {\n";
            if (mac) s += "        precise float4 mr = " + MacExpr(mac, a, b, c) + ";\n";
            if (ilu) s += "        precise float4 ir = " + IluExpr(ilu, c) + ";\n";
            uint32_t r = k.f(3, 20, 4), omask = k.f(3, 12, 4);
            if (mac == 13) {
                s += F("        %sa0 = mac_arl(mr.x);\n", pre);
            } else if (mac) {
                uint32_t m = k.f(3, 24, 4);
                if (ilu && r == 1) m = 0;
                if (m && r <= 12) s += F("        %s.%s = mr.%s;\n", RegDest(r, pre).c_str(), kMask[m], kMask[m]);
            }
            if (ilu) {
                uint32_t m = k.f(3, 16, 4), ir = mac ? 1 : r;
                if (m && ir <= 12) s += F("        %s.%s = ir.%s;\n", RegDest(ir, pre).c_str(), kMask[m], kMask[m]);
            }
            bool use_ilu = k.f(3, 2, 1) == 1;
            if (omask && k.f(3, 11, 1) && ((use_ilu && ilu) || (!use_ilu && mac && mac != 13))) {
                uint32_t o = k.f(3, 3, 8) & 0xF;
                const char* src = use_ilu ? "ir" : "mr";
                fog |= o == 5;
                if (kOut[o][0] && (outputs || o == 0)) {
                    const char* msk = o == 5 ? kLanes[std::popcount(omask)] : kMask[omask];
                    s += F("        %s%s.%s = %s.%s;\n", o == 0 ? pre : "", kOut[o], msk, src, msk);
                }
            }
            s += "    }\n";
        }
        if (k.f(3, 0, 1)) break;  // last instruction
    }
    return s;
}

}  // namespace

bool PixelKey::operator==(const PixelKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }

std::string ShaderHooks::Constants() const { return "    float4 ext;\n"; }

std::string ShaderHooks::Shadow() const {
    // a macro: a texture passed to a function is not valid SPIR-V until a legalizing pass the Vulkan renderer doesn't
    // run (see SpreadTap)
    return R"(// the sampler compares, a linear filter blends the four results like the console does
#define shadowmax(fmt) ((fmt) == 2 ? 65535.0 : 16777215.0)
#define shadow(t, s, uv, z, fmt, px, size) ((t).SampleCmpLevelZero((s), (uv), clamp((z), 0, shadowmax(fmt)) / shadowmax(fmt)).xxxx)
)";
}

std::string ShaderHooks::Output() const { return "outc.rgb = saturate(outc.rgb);\n"; }

uint64_t Hash(const void* p, size_t n, uint64_t h) {
    // 16 bytes a step through a 64 x 64 -> 128 bit multiply: it runs over textures every frame and keys every draw
    constexpr uint64_t k0 = 0x9E3779B97F4A7C15ull, k1 = 0xE7037ED1A0B428DBull;
    auto mix = [](uint64_t a, uint64_t b) {
        unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
        return uint64_t(r) ^ uint64_t(r >> 64);
    };
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t seed = h ^ k0;
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint64_t x, y;
        std::memcpy(&x, b + i, 8);
        std::memcpy(&y, b + i + 8, 8);
        seed = mix(x ^ k1, y ^ seed);
    }
    if (size_t r = n - i) {
        uint64_t x = 0, y = 0;
        if (r >= 8) {
            std::memcpy(&x, b + i, 8);
            std::memcpy(&y, b + n - 8, 8);
        } else {
            std::memcpy(&x, b + i, r);
        }
        seed = mix(x ^ k1, y ^ seed ^ r);
    }
    return mix(seed ^ k0, uint64_t(n) ^ k1);
}

// Hash over memory that is only compared within a run (a texture's signature): four independent lanes of the same step,
// 64 bytes a pass, where Hash's one chain waits on each multiply. Not for anything kept (record ids, pack keys)
uint64_t BulkHash(const void* p, size_t n, uint64_t h) {
    if (n < 128) return Hash(p, n, h);
    constexpr uint64_t k0 = 0x9E3779B97F4A7C15ull, k1 = 0xE7037ED1A0B428DBull;
    auto mix = [](uint64_t a, uint64_t b) {
        unsigned __int128 r = static_cast<unsigned __int128>(a) * b;
        return uint64_t(r) ^ uint64_t(r >> 64);
    };
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t s0 = h ^ k0, s1 = h ^ k1, s2 = ~h ^ k0, s3 = ~h ^ k1;
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint64_t x[8];
        std::memcpy(x, b + i, 64);
        s0 = mix(x[0] ^ k1, x[1] ^ s0);
        s1 = mix(x[2] ^ k1, x[3] ^ s1);
        s2 = mix(x[4] ^ k1, x[5] ^ s2);
        s3 = mix(x[6] ^ k1, x[7] ^ s3);
    }
    uint64_t seed = mix(s0 ^ k0, s1) ^ mix(s2 ^ k1, s3);
    return Hash(b + i, n - i, seed ^ uint64_t(n));
}

namespace {

// The fog setting off: a final combiner D + lerp(C, B, A) that blends to the fog color by the fog factor, A the fog
// register, gets the constant A that keeps the other side. The library's own reads the factor as D3D does (A fog.a,
// B R0, C fog: 1 unfogged), Conker's raw one the other way round (A fog.a, B fog, C R0: 0 unfogged), so the zeroed
// fog constants alone would turn the latter's draws flat fog color.
uint32_t Unfogged(uint32_t abcd) {
    constexpr uint32_t kFogReg = 3, kZero = 0x00, kOne = 0x20;  // the zero register, unsigned inverted for 1
    auto reg = [&](int shift) { return (abcd >> shift) & 0xF; };
    if (reg(24) != kFogReg) return abcd;
    if (reg(16) == kFogReg) return (abcd & 0x00FFFFFF) | kZero << 24;
    if (reg(8) == kFogReg) return (abcd & 0x00FFFFFF) | kOne << 24;
    return abcd;
}

}  // namespace

PixelKey MakePixelKey(const State& s, const TexInfo tex[4]) {
    PixelKey k;
    std::memset(&k, 0, sizeof(k));
    for (int i = 0; i < 4; i++) {
        k.tex[i] = tex[i];
        if (s.tss[size_t(i)][kTssAlphaKill] == 4) k.alphakill |= 1u << i;  // D3DTALPHAKILL_ENABLE
    }
    k.flat = s.simple[kMShadeMode >> 2] == 0x1D00;  // D3DSHADE_FLAT
    k.two_sided = s.rs[kRsTwoSidedLighting] != 0;
    if (s.ps) {
        // The combiner registers as the chip holds them: SetPixelShader loads its definition there the way the XDK
        // pushes it, and a title that inlines the library writes the same methods itself, so whichever wrote last
        // is what runs.
        auto m = [&](uint32_t method) { return s.simple[method >> 2]; };
        k.programmable = 1;
        k.count = m(kMPsCombinerCount);
        for (uint32_t i = 0; i < 8; i++) {
            k.a_in[i] = m(kMPsAlphaInputs + i * 4);
            k.a_out[i] = m(kMPsAlphaOutputs + i * 4);
            k.rgb_in[i] = m(kMPsRgbInputs + i * 4);
            k.rgb_out[i] = m(kMPsRgbOutputs + i * 4);
        }
        k.final_abcd = m(kMPsFinalAbcd);
        k.final_efg = m(kMPsFinalEfgh);
        if (app::Get().fog != app::Fog::Enabled) {
            uint32_t fogged = k.final_abcd;
            k.final_abcd = Unfogged(fogged);
            // Conker's raw final combiner (B the fog) blends by the share of fog color, D3D's (C the fog) by the share kept
            if (app::Get().fog == app::Fog::TintOnly && k.final_abcd != fogged) k.fog_tint = ((fogged >> 16) & 0xF) == 3 ? 2 : 1;
        }
        // the stage modes follow the bound textures, as D3D's lazy shader stage setup does
        uint32_t modes = s.rs[kRsPsTextureModes], fetched = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t m = (modes >> (i * 5)) & 0x1F;
            const TexInfo& t = tex[i];
            if (!t.kind && m != 4 && m != 5 && m != 0xA && m != 0x11) m = 0;
            else if (m >= 1 && m <= 3) m = t.kind == kTexCube ? 3 : (t.kind == kTex3D || t.shadow) ? 2 : 1;
            else if (m == 0xD || m == 0xE) m = t.kind == kTexCube ? 0xE : 0xD;
            k.tex_modes |= m << (i * 5);
            if (m && m != 4 && m != 5 && m != 0xA && m != 0x11) fetched |= 1u << i;
        }
        k.alphakill &= fetched;  // PixelHlsl's discard is a fetching stage's: another's bit would only split the key
        k.dot_mapping = m(kMPsDotMapping);
        k.input_texture = m(kMPsInputTexture);
        k.compare_mode = m(kMPsCompareMode);
        return k;
    }
    // the fixed function's output always blends by the fog factor (1 for a draw without fog)
    k.fog_tint = app::Get().fog == app::Fog::TintOnly;
    // the console's stages divide by q; a vertex program's q is its own
    bool program = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // PixelHlsl stops at the first disabled stage: its op alone is kept, its arguments, alpha kill and projection
    // (what the title left there) would only split the key
    uint32_t used = 0;
    for (int i = 0; i < 4; i++) {
        const auto& t = s.tss[size_t(i)];
        if (t[kTssColorOp] <= 1) {
            k.ff[i][0] = t[kTssColorOp];
            break;
        }
        uint32_t v[9] = {t[kTssColorOp], t[kTssColorArg1], t[kTssColorArg2], t[kTssColorArg0], t[kTssAlphaOp],
                         t[kTssAlphaArg1],  t[kTssAlphaArg2], t[kTssAlphaArg0], t[kTssResultArg]};
        std::memcpy(k.ff[i], v, sizeof(v));
        if (program || (t[kTssTextureTransformFlags] & 0x100)) k.proj |= 1u << i;  // D3DTTFF_PROJECTED
        used |= 1u << i;
    }
    k.alphakill &= used;
    return k;
}

std::string VertexProgramHlsl(const std::vector<uint32_t>& prog, uint16_t regs, uint64_t decode, uint32_t shading,
                              bool motion) {
    std::string s = Common(shading, motion);
    s += kVsHelpers;
    s += VsInputs(regs, decode);
    s += kVsPrologue;
    bool fog = false;  // the program writes oFog
    s += ProgramBody(prog, regs, "", "c", true, fog);
    if (motion) {
        bool unused = false;
        s += kVsMotionPrologue;
        s += ProgramBody(prog, regs, "m", "cp", false, unused);
    }
    s += kVsEpilogue;
    s += kVsPointSize;
    if (motion) s += kVsMotionEpilogue;
    // a program that never writes oFog leaves its draws unfogged: Conker's blood drops (point sprites) are drawn with
    // the vertex fog the library pushes for D3DFOG_NONE, which on a zero oFog came out flat fog color
    if (!fog) s += "    o.fogamt = 1;\n";
    // a texture_key entry's (taking whatever program draws with its texture): x0 and x1 set for its pixel shader,
    // which its vs may make more of
    if (shading && Shading(shading).texture_key) s += "    o.x0 = o.pos;\n    o.x1 = 0;\n";
    if (shading) s += std::string(Shading(shading).vs) + "\n";
    return s + kVsReturn;
}

std::string MotionInstancedHlsl(std::string s) {
    const std::string vc = "cbuffer VC : register(b0) { float4 c[192]; float4 cp[192]; float4x4 mwvp; };";
    const std::string head = "VOut main(VRaw ri) {";
    const std::string ret = kVsReturn;
    const size_t at_vc = s.find(vc), at_out = s.find(kMotionOut), at_main = s.find(head), at_ret = s.rfind(ret);
    if (at_vc == std::string::npos || at_out == std::string::npos || at_main == std::string::npos ||
        at_ret == std::string::npos || s.find("mwvp", at_vc + vc.size()) != std::string::npos)
        return {};
    // the body's reads of c and cp (not pc[, tc[ and the like) into the instance's bank
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    auto ident = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
    for (size_t i = 0; i < s.size(); i++) {
        if (i >= at_vc && i < at_vc + vc.size()) {
            if (i == at_vc)
                out += F("cbuffer VC : register(b0) { float4 cb_[%u]; };\nstatic uint mbank_c = 0, mbank_p = 192;",
                         kMotionBank * 4);
            continue;
        }
        // after the bank's declaration: a shading's functions before main read c too
        const bool start = i > at_vc && !ident(s[i - 1]);
        if (start && s.compare(i, 2, "c[") == 0) {
            out += "cb_[mbank_c + ";
            i += 1;
        } else if (start && s.compare(i, 3, "cp[") == 0) {
            out += "cb_[mbank_p + ";
            i += 2;
        } else {
            out += s[i];
        }
    }
    s = std::move(out);
    auto replace_first = [&](const std::string& from, const std::string& to) {
        const size_t at = s.find(from);
        if (at != std::string::npos) s.replace(at, from.size(), to);
    };
    replace_first(kMotionOut, std::string(kMotionOut) + "    uint mvp : SV_ViewportArrayIndex;\n");
    replace_first(head, head + F("\n    mbank_c = mbank_i * %u;\n    mbank_p = mbank_c + 192;", kMotionBank));
    replace_first(head, "VOut main(VRaw ri, uint mbank_i : SV_InstanceID) {");
    const size_t r = s.rfind(ret);
    s.replace(r, ret.size(), "    o.mvp = mbank_i;\n" + ret);
    return s;
}

std::string RunConstantsHlsl(const std::string& s, const std::vector<uint16_t>& regs, uint32_t regs_binding,
                             uint32_t draws_binding) {
    const std::string vc = "cbuffer VC : register(b0) { float4 c[192]; };";
    // the inputs as read, or decoded first (VsInputs)
    std::string head = "VOut main(VIn i) {", input = "VIn i";
    if (s.find(head) == std::string::npos) head = "VOut main(VRaw ri) {", input = "VRaw ri";
    const size_t at_vc = s.find(vc), at_main = s.find(head);
    if (at_vc == std::string::npos || at_main == std::string::npos || regs.empty()) return {};
    int slot[192];
    std::fill(std::begin(slot), std::end(slot), -1);
    for (size_t k = 0; k < regs.size(); k++)
        if (regs[k] < 192) slot[regs[k]] = int(k);
    auto ident = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (size_t i = 0; i < s.size(); i++) {
        if (i == at_vc) {
            out += vc;
            out += F("\n[[vk::binding(%u)]] StructuredBuffer<float4> rc;\n[[vk::binding(%u)]] StructuredBuffer<uint> rv;\n"
                     "static uint rb = 0;",
                     regs_binding, draws_binding);
            i += vc.size() - 1;
            continue;
        }
        if (i > at_vc && !ident(s[i - 1]) && s.compare(i, 2, "c[") == 0) {
            size_t q = i + 2, n = 0;
            while (q < s.size() && std::isdigit(static_cast<unsigned char>(s[q])) && n < 192) n = n * 10 + size_t(s[q++] - '0');
            if (q == i + 2 || q >= s.size() || s[q] != ']' || n >= 192 || slot[n] < 0) return {};
            out += F("rc[rb + %d]", slot[n]);
            i = q;
            continue;
        }
        out += s[i];
    }
    const size_t at = out.find(head);
    if (at == std::string::npos) return {};
    out.replace(at, head.size(),
                // each vertex's draw read as it is: the run's indices name its vertices only. No GetDimensions:
                // MoltenVK's buffer length came short under push descriptors, the clamp gave a run's vertices its
                // first draw's registers (the title's letters at their shadow's place in frame generation's pictures).
                // rv[0] is the last draw: on a Pixel's Mali-G715 a vertex read a draw far past the registers (the
                // device lost, Lift Tunnel), so the draw is clamped to it
                F("VOut main(%s, uint run_vid : SV_VertexID) {\n    rb = min(rv[run_vid + 1], rv[0]) * %u;",
                  input.c_str(), uint32_t(regs.size())));
    return out;
}

std::string MotionLayeredHlsl(std::string s, bool instanced) {
    const size_t at_out = s.find(kMotionOut), at_ret = s.rfind("    return o;");
    if (at_out == std::string::npos || at_ret == std::string::npos) return {};
    s.insert(at_ret, instanced ? "    o.mlayer = mbank_i;\n" : "    o.mlayer = (uint)mlayer_c.x;\n");
    s.insert(at_out + std::strlen(kMotionOut), "    uint mlayer : SV_RenderTargetArrayIndex;\n");
    if (!instanced) {
        const std::string vc = "float4 cp[192]; float4x4 mwvp; };";
        const size_t at_vc = s.find(vc);
        if (at_vc == std::string::npos) return {};
        s.replace(at_vc, vc.size(), "float4 cp[192]; float4x4 mwvp; float4 mlayer_c; };");
    }
    return s;
}

uint64_t MatchProgramShading(const std::vector<uint32_t>& prog) {
    if (g_program_shading.empty()) return 0;
    std::string s = VertexProgramHlsl(prog, 0xFFFF);
    uint64_t m = 0;
    for (size_t i = 0; i < g_program_shading.size() && i < 64; i++) {
        const ProgramShading& e = g_program_shading[i];
        if (e.texture_key) continue;  // fixed function draws by their texture (DrawShading)
        bool all = s.find(e.match) != std::string::npos;
        for (const char* a : e.also)
            if (a && s.find(a) == std::string::npos) all = false;
        if (e.without && s.find(e.without) != std::string::npos) all = false;
        if (all) m |= 1ull << i;
    }
    return m;
}

uint64_t MatchProgramWatch(const std::vector<uint32_t>& prog) {
    if (g_program_watch.empty()) return 0;
    std::string s = VertexProgramHlsl(prog, 0xFFFF);
    uint64_t bits = 0;
    for (size_t i = 0; i < g_program_watch.size() && i < 64; i++) {
        const ProgramWatch& w = g_program_watch[i];
        if (s.find(w.match) != std::string::npos && s.find(w.also) != std::string::npos) bits |= uint64_t(1) << i;
    }
    return bits;
}

std::bitset<192> ProgramReads(const std::vector<uint32_t>& prog) {
    std::bitset<192> r;
    for (size_t i = 0; i + 4 <= prog.size(); i += 4) {
        Tok k{&prog[i]};
        // mux 3 is a constant; an instruction reads one, whichever operands take it
        if (k.f(2, 26, 2) == 3 || k.f(2, 11, 2) == 3 || k.f(3, 28, 2) == 3) {
            uint32_t cr = k.f(1, 13, 8);
            if (k.f(3, 1, 1)) {
                for (uint32_t c = cr; c < 192; c++) r.set(c);
            } else if (cr < 192) {
                r.set(cr);
            }
        }
        if (k.f(3, 0, 1)) break;  // the last instruction
    }
    return r;
}

bool ProgramCopiesTexcoords(const std::vector<uint32_t>& prog) {
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        uint32_t mac = k.f(1, 21, 4), ilu = k.f(1, 25, 3);
        bool use_ilu = k.f(3, 2, 1) == 1;
        uint32_t o = k.f(3, 3, 8) & 0xF;
        bool writes = k.f(3, 12, 4) && k.f(3, 11, 1) && ((use_ilu && ilu) || (!use_ilu && mac && mac != 13));
        if (writes && o >= 9 && o <= 12) {
            // a mov of an input, unnegated, its x and y in place
            bool copy = !use_ilu && mac == 1 && k.f(2, 26, 2) == 2 && !k.f(1, 8, 1) && k.f(1, 6, 2) == 0 &&
                        k.f(1, 4, 2) == 1;
            if (!copy) return false;
        }
        if (k.f(3, 0, 1)) break;  // last instruction
    }
    return true;
}

uint32_t ProgramConstantSpan(const std::vector<uint32_t>& prog) {
    uint32_t span = 0;
    for (size_t i = 0; i + 4 <= prog.size(); i += 4) {
        Tok k{&prog[i]};
        if (k.f(2, 26, 2) == 3 || k.f(2, 11, 2) == 3 || k.f(3, 28, 2) == 3) {
            if (k.f(3, 1, 1)) return 192;
            span = std::max(span, k.f(1, 13, 8) + 1);
        }
        if (k.f(3, 0, 1)) break;  // the last instruction
    }
    return std::min<uint32_t>(span, 192);
}

uint32_t ProgramRelativeBase(const std::vector<uint32_t>& prog) {
    uint32_t base = 192;
    for (size_t i = 0; i + 4 <= prog.size(); i += 4) {
        Tok k{&prog[i]};
        if ((k.f(2, 26, 2) == 3 || k.f(2, 11, 2) == 3 || k.f(3, 28, 2) == 3) && k.f(3, 1, 1))
            base = std::min(base, k.f(1, 13, 8));
        if (k.f(3, 0, 1)) break;  // the last instruction
    }
    return base;
}

int PositionWSource(const std::vector<uint32_t>& prog) {
    // what each temporary's w lane holds, R12 being oPos
    int w[13];
    std::fill(std::begin(w), std::end(w), kPosWUnknown);
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        Tok k{&prog[n]};
        uint32_t mac = k.f(1, 21, 4), ilu = k.f(1, 25, 3);
        if (mac || ilu) {
            // the MAC result's w: dp4 or dph with the constant operand, or a mov of an input or a temporary's w
            int mw = kPosWUnknown;
            uint32_t a_mux = k.f(2, 26, 2), b_mux = k.f(2, 11, 2), a_reg = k.f(2, 28, 4);
            if ((mac == 6 || mac == 7) && !k.f(3, 1, 1) && (a_mux == 3 || b_mux == 3)) mw = int(k.f(1, 13, 8));
            else if (mac == 1 && a_mux == 2) mw = kPosWInput;
            else if (mac == 1 && a_mux == 1 && k.f(1, 0, 2) == 3 && a_reg <= 12) mw = w[a_reg];
            uint32_t r = k.f(3, 20, 4);
            if (mac && mac != 13) {
                uint32_t m = k.f(3, 24, 4);
                if (ilu && r == 1) m = 0;
                if ((m & 1) && r <= 12) w[r] = mw;
            }
            if (ilu) {
                uint32_t m = k.f(3, 16, 4), ir = mac ? 1 : r;
                if ((m & 1) && ir <= 12) w[ir] = kPosWUnknown;
            }
            bool use_ilu = k.f(3, 2, 1) == 1;
            if ((k.f(3, 12, 4) & 1) && k.f(3, 11, 1) && (k.f(3, 3, 8) & 0xF) == 0 &&
                ((use_ilu && ilu) || (!use_ilu && mac && mac != 13)))
                w[12] = use_ilu ? kPosWUnknown : mw;
        }
        if (k.f(3, 0, 1)) break;  // last instruction
    }
    return w[12];
}

FixedKey MakeFixedKey(const State& s) {
    FixedKey f;
    if (s.rs[kRsLighting]) {
        f.light = 1 | (s.rs[kRsSpecularEnable] ? 2 : 0) | (s.rs[kRsLocalViewer] ? 4 : 0) | (s.rs[kRsNormalizeNormals] ? 8 : 0);
        if (s.rs[kRsColorVertex])
            f.light |= (s.rs[kRsDiffuseMaterialSource] & 3) << 8 | (s.rs[kRsSpecularMaterialSource] & 3) << 10 |
                       (s.rs[kRsAmbientMaterialSource] & 3) << 12 | (s.rs[kRsEmissiveMaterialSource] & 3) << 14;
        for (int i = 0; i < 8; i++)
            if ((s.light_enable >> i) & 1) f.types |= (s.lights[size_t(i)][0] & 3) << (i * 2);
    }
    for (int t = 0; t < 4; t++) {
        uint32_t tci = s.tss[size_t(t)][kTssTexCoordIndex], ttf = s.tss[size_t(t)][kTssTextureTransformFlags];
        uint32_t set = tci & 3, size = 2;
        if (s.vs && (s.vs_handle & 1)) {
            uint32_t ty = s.vs->inputs[9 + set].type;
            size = ty == 0x16 ? 3 : std::min<uint32_t>(ty >> 4, 4);  // 0x16 NORMPACKED3
            if (ty >> 4 > 4) size = 3;
            if (!size) size = 2;
        } else {
            uint32_t code = (s.vs_handle >> (16 + set * 2)) & 3;
            size = code == 0 ? 2 : code == 1 ? 3 : code == 2 ? 4 : 1;
        }
        f.tex[t] = set | ((tci >> 16) & 7) << 4 | (ttf & 7) << 8 | (ttf & 0x100 ? 0x800 : 0) | size << 12;
    }
    return f;
}

// D3D's fixed function vertex pipeline: transform, lighting in view space, texture coordinate generation and transforms
std::string FixedVertexHlsl(uint16_t regs, bool pretransformed, uint64_t decode, const FixedKey& f, bool motion,
                            uint32_t shading) {
    motion = motion && !pretransformed;
    if (pretransformed) shading = 0;
    std::string s = Common(shading, motion);
    s += kVsHelpers;
    s += VsInputs(regs, decode);
    s += kVsPrologue;
    auto v = [&](int r, const char* def) { return (regs >> r) & 1 ? F("i.v%d", r) : std::string(def); };
    bool lit = !pretransformed && (f.light & 1);
    if (pretransformed) {
        s += "    float4 rhw = " + v(0, "float4(0,0,0,1)") + ";\n";
        s += "    float w = rhw.w == 0 ? 1 : 1 / rhw.w;\n";
        s += "    oPos = float4(rhw.xy, rhw.z / surf.z, w);\n";
    } else {
        s += "    float4 ip = float4(" + v(0, "float4(0,0,0,1)") + ".xyz, 1);\n";
        s += "    float4 cp = mul(ip, wvp);\n";
        if (motion) s += "    float4 mcp = mul(ip, mwvp);\n";
        s += "    float3 vp = mul(ip, wv).xyz;\n";
        s += "    float3 vn = mul(float4(" + v(2, "float4(0,0,0,0)") + ".xyz, 0), wvn).xyz;\n";
        if (f.light & 8) s += "    vn = dot(vn, vn) > 0 ? normalize(vn) : vn;\n";
    }
    if (lit) {
        // D3DMCS: 1 the vertex diffuse, 2 its specular, else the material
        auto src = [&](int field, const char* mat) {
            uint32_t m = (f.light >> (8 + field * 2)) & 3;
            if (m == 1 && ((regs >> 3) & 1)) return std::string("i.v3");
            if (m == 2 && ((regs >> 4) & 1)) return std::string("i.v4");
            return std::string(mat);
        };
        s += "    float4 md = " + src(0, "mat[0]") + ", ms = " + src(1, "mat[2]") + ", ma = " + src(2, "mat[1]") +
             ", me = " + src(3, "mat[3]") + ";\n";
        s += "    float3 la = 0, ld = 0, ls = 0;\n";
        s += (f.light & 4) ? "    float3 eye = -normalize(vp);\n" : "    float3 eye = float3(0, 0, 1);\n";
        for (int n = 0; n < 8; n++) {
            uint32_t type = (f.types >> (n * 2)) & 3;  // D3DLIGHTTYPE: 1 point, 2 spot, 3 directional
            if (!type) continue;
            int b = n * 7;
            s += "    {\n        float3 l;\n        float att = 1;\n";
            if (type == 3) {
                s += F("        l = -normalize(lt[%d].xyz);\n", b + 4);
            } else {
                s += F("        float3 d = lt[%d].xyz - vp;\n        float dist = length(d);\n        l = d / max(dist, 1e-6);\n", b + 3);
                s += F("        att = dist > lt[%d].w ? 0 : 1 / max(lt[%d].x + lt[%d].y * dist + lt[%d].z * dist * dist, 1e-6);\n", b + 3, b + 5,
                       b + 5, b + 5);
                if (type == 2) {
                    s += F("        float rho = dot(-l, normalize(lt[%d].xyz));\n", b + 4);
                    s += F("        att *= rho > lt[%d].x ? 1 : rho <= lt[%d].y ? 0 : pow(saturate((rho - lt[%d].y) / (lt[%d].x - lt[%d].y)), lt[%d].w);\n",
                           b + 6, b + 6, b + 6, b + 6, b + 6, b + 4);
                }
            }
            s += F("        la += att * lt[%d].rgb;\n", b + 2);
            s += "        float nl = dot(vn, l);\n";
            s += F("        ld += att * lt[%d].rgb * max(nl, 0);\n", b);
            if (f.light & 2) s += F("        if (nl > 0) ls += att * lt[%d].rgb * pow(max(dot(vn, normalize(l + eye)), 0), mat[4].x);\n", b + 1);
            s += "    }\n";
        }
        s += "    oD0 = float4(me.rgb + ma.rgb * (amb.rgb + la) + md.rgb * ld, md.a);\n";
        s += (f.light & 2) ? "    oD1 = float4(ms.rgb * ls, ms.a);\n" : "    oD1 = float4(0,0,0,0);\n";
    } else {
        s += "    oD0 = " + v(3, "float4(1,1,1,1)") + ";\n";
        s += "    oD1 = " + v(4, "float4(0,0,0,0)") + ";\n";
    }
    s += "    oB0 = oD0;\n    oB1 = oD1;\n";
    for (int t = 0; t < 4; t++) {
        uint32_t u = f.tex[t], set = u & 3, gen = (u >> 4) & 7, count = (u >> 8) & 7, size = (u >> 12) & 7;
        std::string in = v(9 + int(set), "float4(0,0,0,1)");
        if (pretransformed || (!gen && !count)) {
            s += F("    oT%d = %s;\n", t, in.c_str());
            continue;
        }
        // generated coordinates are view space; a transform takes the set with 1 after its last element
        std::string c = gen == 1 ? "float4(vn, 1)" : gen == 2 ? "float4(vp, 1)" : gen == 3 ? "float4(reflect(normalize(vp), vn), 1)"
                        : size == 1 ? F("float4(%s.x, 1, 0, 0)", in.c_str()) : size == 2 ? F("float4(%s.xy, 1, 0)", in.c_str())
                        : size == 3 ? F("float4(%s.xyz, 1)", in.c_str()) : in;
        if (!count) {
            s += F("    oT%d = %s;\n", t, c.c_str());
            continue;
        }
        s += F("    {\n        float4 tc = mul(%s, tm[%d]);\n", c.c_str(), t);
        if (u & 0x800) s += F("        oT%d = float4(tc.xy, tc.z, tc[%u]);\n", t, std::min<uint32_t>(count, 4) - 1);
        else s += F("        oT%d = float4(tc.xy, %s, 1);\n", t, count >= 3 ? "tc.z" : "0");
        s += "    }\n";
    }
    s += "    oFog = " + v(5, "float4(0,0,0,0)") + ";\n";
    // D3DRS_POINTSIZE, scaled by the eye distance under D3DRS_POINTSCALEENABLE: Vh * size * sqrt(1 / (A + B d + C d^2))
    if (pretransformed) return s + "    oPts.x = pts.x;\n" + kVsEpilogue + kVsPointSize + kVsReturn;
    s += "    float de = length(vp);\n";
    s += "    oPts.x = pts.y ? pts.x * pts.y * rsqrt(max(ptsk.x + ptsk.y * de + ptsk.z * de * de, 1e-20)) : pts.x;\n";
    s += R"(
    VOut o;
)";
    if (motion) s += "    o.mcur = cp;\n    o.mprev = mcp;\n";
    s += R"(
    // like the pretransformed ones, target sized passes end half a console pixel short of the far edges
    float2 sp = (float2(cp.x, -cp.y) / cp.w + 1) * 0.5 * surf.xy;
    if (surf.w == 0 && abs(sp.x - (surf.x - 0.5)) < 1e-3) cp.x = cp.w;
    if (surf.w == 0 && abs(sp.y - (surf.y - 0.5)) < 1e-3) cp.y = -cp.w;
    o.pos = cp;
    o.d0 = saturate(oD0);
    o.d1 = saturate(oD1);
    o.b0 = o.d0;
    o.b1 = o.d1;
    o.tc0 = oT0;
    o.tc1 = oT1;
    o.tc2 = oT2;
    o.tc3 = oT3;
    o.fogamt = fogfactor(abs(cp.z));
    o.psize = oPts.x;
)";
    s += kVsPointSize;
    // a ProgramShading's texture_key entry: the positions its pixel shader works in, then its own hook
    if (shading) s += "    o.x0 = float4(vp, 1);\n    o.x1 = float4(ip.xyz, 1);\n" + std::string(Shading(shading).fixed_vs) + "\n";
    return s + kVsReturn;
    return s;
}

std::string PixelHlsl(const PixelKey& k, bool motion, bool discards) {
    motion = motion && !k.quad;
    std::string s = (k.proj & kProjPointSprite) ? "#define XBE_POINT_SPRITE\n" : "";
    s += Common(k.shading, motion);
    s += PsHelpers();
    bool soft = k.shading && Shading(k.shading).soft;
    if (soft) s += kPsSoftAlphaTest;
    for (int i = 0; i < 4; i++) {
        const TexInfo& t = k.tex[i];
        const char* type = t.shadow ? "Texture2D<float>" : t.kind == kTex3D ? "Texture3D" : t.kind == kTexCube ? "TextureCube" : "Texture2D";
        s += F("%s tex%d : register(t%d);\n%s smp%d : register(s%d);\n", type, i, i, t.shadow ? "SamplerComparisonState" : "SamplerState", i, i);
        if (t.kind == kTex2D && !t.shadow && (t.flags & kTexWide)) s += SpreadTap(i);
    }
    s += motion ? "float4 shade(VOut i, bool front) {\n" : "float4 main(VOut i, bool front : SV_IsFrontFace) : SV_Target {\n";
    s += "    float4 tc0 = i.tc0, tc1 = i.tc1, tc2 = i.tc2, tc3 = i.tc3;\n";
    // a point sprite's corners from the point coordinate, where no geometry shader set them (PointHlsl); ptsk.w is set
    // for points alone. On the locals: a variant's edits of the coordinates (QuadHlsl's unstretch) find the
    // line above alone
    if (k.proj & kProjPointSprite)
        s += "#if defined(XBE_POINT_SPRITE) && defined(XBE_STAGE_PS)\n"
             "    if (ptsk.w == 1) tc3 = float4(i.ptco, 0, 1);\n"
             "    if (ptsk.w == 2) tc0 = float4(i.ptco, 0, 1);\n"
             "#endif\n";
    s += k.two_sided ? "    float4 v0 = front ? i.d0 : i.b0, v1 = front ? i.d1 : i.b1;\n" : "    float4 v0 = i.d0, v1 = i.d1;\n";
    s += "    if (misc.w == 0) v1 = float4(0, 0, 0, 1);\n";
    s += "    float4 fogin = float4(fogcolor.rgb, saturate(i.fogamt));\n";
    // the tint: the fixed function's blend by fogin keeps the color, the programmable final combiner is Unfogged
    if (k.fog_tint) s += k.fog_tint == 2 ? "    float fogt = 1 - fogin.a;\n    fogin.a = 1;\n" : "    float fogt = fogin.a;\n    fogin.a = 1;\n";
    // DEPTH_PASS is 1 in depth_alpha's (and a g_surface_depth surface's) depth pass, 0 otherwise, for all its hooks
    if (k.shading) s += F("#define DEPTH_PASS %d\n", k.depth_pass ? 1 : 0);
    if (k.shading) s += F("#define PS_VARIANT %u\n", Shading(k.shading).variant ? Shading(k.shading).variant(k) : 0u);
    if (k.shading && *Shading(k.shading).coords) s += std::string(Shading(k.shading).coords) + "\n";
    std::string body;
    std::string pre;
    if (k.shading && *Shading(k.shading).pre) {
        pre = F("#define PS_TWO_SIDED %d\n#define PS_PROGRAMMABLE %d\n", k.two_sided ? 1 : 0, k.programmable ? 1 : 0);
        for (int i = 0; i < 4; i++) pre += F("#define STAGE%d_MODE %u\n", i, (k.tex_modes >> (i * 5)) & 0x1F);
        pre += Shading(k.shading).pre;
        pre += "\n#undef PS_TWO_SIDED\n#undef PS_PROGRAMMABLE\n";
        for (int i = 0; i < 4; i++) pre += F("#undef STAGE%d_MODE\n", i);
    }
    if (k.programmable) {
        for (int i = 0; i < 4; i++) {
            body += TexFetch(k, i);
            body += Unoffset(k.tex[i], i);
            body += Hooks().Fetched(k.tex[i], i);
            if (k.tex[i].flags & kTexFurGlow) body += F("t%d.a = min(t%d.a, %g);\n", i, i, kFurGlowAlpha);
        }
        for (int i = 0; i < 4; i++) {
            uint32_t m = (k.tex_modes >> (i * 5)) & 0x1F;
            bool fetch = m && m != 4 && m != 5 && m != 0xA && m != 0x11;
            if (fetch && ((k.alphakill >> i) & 1)) body += F("if (t%d.a == 0) discard;\n", i);
        }
        body += pre;
        uint32_t mode0 = k.tex_modes & 0x1F;
        std::string combiners = F("float4 r0 = float4(0, 0, 0, %s), r1 = 0;\n", mode0 ? "t0.a" : "1");
        Ps ps{k};
        uint32_t n = std::min<uint32_t>(k.count & 0xFF, 8);
        for (uint32_t st = 0; st < n; st++) {
            ps.stage = int(st);
            ps.code += "{\n";
            std::string wc = ps.Stage(k.rgb_in[st], k.rgb_out[st], false);
            std::string wa = ps.Stage(k.a_in[st], k.a_out[st], true);
            ps.code += wc + wa + "}\n";
        }
        combiners += ps.code;
        if (k.shading) {
            for (int i = 0; i < 4; i++) combiners += F("#define STAGE%d_MODE %u\n", i, (k.tex_modes >> (i * 5)) & 0x1F);
            combiners += std::string(Shading(k.shading).ps) + "\n";
        }
        if (k.final_abcd || k.final_efg) {
            ps.stage = 8;
            uint32_t fl = k.final_efg & 0xFF;
            ps.clamp_sum = fl & 0x80;
            ps.inv_v1 = fl & 0x40;
            ps.inv_r0 = fl & 0x20;
            ps.e = ps.Input(ParseIn(k.final_efg >> 24), false);
            ps.f = ps.Input(ParseIn((k.final_efg >> 16) & 0xFF), false);
            std::string A = ps.Input(ParseIn(k.final_abcd >> 24), false), B = ps.Input(ParseIn((k.final_abcd >> 16) & 0xFF), false),
                        C = ps.Input(ParseIn((k.final_abcd >> 8) & 0xFF), false), D = ps.Input(ParseIn(k.final_abcd & 0xFF), false),
                        G = ps.Input(ParseIn((k.final_efg >> 8) & 0xFF), true);
            combiners += "float4 outc;\n";
            combiners += "outc.rgb = " + D + " + lerp(" + C + ", " + B + ", " + A + ");\n";
            combiners += "outc.a = " + G + ";\n";
        } else {
            combiners += "float4 outc = float4(lerp(fogin.rgb, r0.rgb, fogin.a), r0.a);\n";
        }
        body += combiners;
        if ((k.tex[0].flags & kTexDepthBytes) && (k.tex_modes & 0x1F) == 1 && !k.shading)
            body += DepthSpread(k.tex[0], combiners);
    } else {
        body += pre;
        body += "float4 cur = v0, tmp = 0;\n";
        for (int i = 0; i < 4; i++) {
            const uint32_t* f = k.ff[i];
            if (f[0] <= 1) break;
            const TexInfo& t = k.tex[i];
            std::string norm = (t.rect ? F(" / texsize[%d].xy", i) : "") + F(" + texsize[%d].zw", i);
            std::string uv = (k.proj >> i) & 1 ? F("(tc%d.xy / tc%d.w)%s", i, i, norm.c_str()) : F("tc%d.xy%s", i, norm.c_str());
            std::string cube;
            if (t.shadow)
                body += F("float4 t%d = shadow(tex%d, smp%d, (tc%d.xy / tc%d.w)%s, tc%d.z / tc%d.w, %d, i.pos.xy, texsize[%d].xy);\n", i, i,
                          i, i, i, norm.c_str(), i, i, t.shadow, i);
            else if (t.kind == kTex2D && (t.flags & kTexWide))
                body += F("float4 t%d = spreadtap%d(%s, spread[%d], %s);\n", i, i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
            else if (t.kind == kTex2D) body += F("float4 t%d = %s;\n", i, StageSample(i, uv).c_str());
            else if (t.kind == kTexCube && !(cube = Hooks().Cube(t, i, F("tc%d.xyz", i))).empty()) body += F("float4 t%d = %s;\n", i, cube.c_str());
            else if (t.kind) body += F("float4 t%d = %s;\n", i, StageSample(i, F("tc%d.xyz", i)).c_str());
            else body += F("float4 t%d = float4(0,0,0,1);\n", i);
            body += Unoffset(t, i);
            body += Hooks().Fetched(t, i);
            if ((k.alphakill >> i) & 1) body += F("if (t%d.a == 0) discard;\n", i);
            const char* dst = f[8] == 5 ? "tmp" : "cur";
            // an op that reads the texture of a stage without one leaves the current color as it was, as on the
            // console: Conker's peephole bars select it over black vertices and draw black, the Hello terminal's
            // cursor modulates it with its green ones and draws green
            auto reads_tex = [&](int op) {
                auto tex = [&](int arg) { return (f[op + arg] & 0xF) == 2; };  // D3DTA_TEXTURE
                uint32_t o = f[op];  // SELECTARG1 reads arg 1, SELECTARG2 arg 2, MULTIPLYADD and LERP arg 0 as well
                return o == 14 || o == 16 || (o != 3 && tex(1)) || (o != 2 && tex(2)) || (o >= 23 && tex(3));
            };
            bool empty = !t.kind && !t.shadow;
            std::string rgb = empty && reads_tex(0) ? std::string("cur.rgb")
                              : FfOp(f[0], FfArg(f[1], i, false), FfArg(f[2], i, false), FfArg(f[3], i, false), i, false);
            std::string a = f[4] <= 1 || (empty && reads_tex(4))
                                ? std::string("cur.a")
                                : FfOp(f[4], FfArg(f[5], i, true), FfArg(f[6], i, true), FfArg(f[7], i, true), i, true);
            body += F("{ float3 c3 = saturate(%s); float c1 = saturate(%s); %s = float4(c3, c1); }\n", rgb.c_str(), a.c_str(), dst);
        }
        body += "cur.rgb = saturate(cur.rgb + v1.rgb);\n";
        body += "float4 outc = float4(lerp(fogin.rgb, cur.rgb, fogin.a), cur.a);\n";
    }
    if (k.fog_tint) body += "outc.rgb = fogtint(outc.rgb, fogt);\n";
    if (k.shading && *Shading(k.shading).post)
        body += std::string(Shading(k.shading).post) + "\n";
    body += soft ? "outc.a = softalphatest(outc.a);\n" : "alphatest(outc.a);\n";
    if (k.depth_pass && k.depth_pass != kDepthPassAlphaOnly)
        body += F("if (outc.a < %g) discard;\n", std::bit_cast<float>(k.depth_pass));
    body += Hooks().Output() + "return outc;\n}\n";
    s += body;
    // the motion pass: the draw's shading for its discards alone (none when the depth test does their work), then where
    // the pixel was in the picture before, in UV units from where it is now (y down)
    if (motion)
        s += std::string(R"(float2 main(VOut i, bool front : SV_IsFrontFace) : SV_Target {
)") + (discards ? "    shade(i, front);\n" : "") + R"(    float2 now = i.mcur.xy / i.mcur.w, before = i.mprev.xy / i.mprev.w;
    return (before - now) * float2(0.5, -0.5);
}
)";
    return k.quad ? QuadHlsl(std::move(s)) : s;
}

// the vertex shader hands on the pixel position as drawn and as pulled (e), the pixel shader takes the stretch back out
std::string QuadHlsl(std::string s) {
    auto sub = [&](const char* at, const char* before, const char* after) {
        size_t p = s.find(at);
        if (p != std::string::npos) s.replace(p, std::strlen(at), std::string(before) + at + after);
    };
    sub("    float fogamt : TEXCOORD4;\n", "", "    noperspective float4 e : TEXCOORD5;\n");
    sub("    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;\n", "    o.e.xy = p.xy;\n", "");
    sub("    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;\n", "", "    o.e.zw = p.xy;\n");
    sub("    o.pos = cp;\n", "    o.e = float4(sp, (float2(cp.x, -cp.y) / cp.w + 1) * 0.5 * surf.xy);\n", "");
    sub("float4 main(VOut i, bool front", R"(float4 unstretch(float4 t, float4 e) {
    float2 d = e.zw - e.xy, g = float2(ddx(e.x), ddy(e.y));
    return t + (d.x ? d.x / g.x * ddx(t) : 0) + (d.y ? d.y / g.y * ddy(t) : 0);
}
)", "");
    for (int i = 0; i < 4; i++) sub(F("i.tc%d", i).c_str(), "unstretch(", ", i.e)");
    return s;
}

// a point covers a square of its size in console pixels, more host pixels on an upscaled target: drawn as a quad of that
// size. A point sprite also spans stage 3's coordinates from 0, 0 at the top left to 1, 1, as the console's do, or stage
// 0's for the fixed function, which samples stage 3's texture there (SpriteStage).
std::string PointHlsl() {
    return Common() + R"(
[maxvertexcount(4)]
void main(point VOut v[1], inout TriangleStream<VOut> strip) {
    float size = max(clamp(v[0].psize, pts.z, pts.w), 1);
    float2 half_size = size * v[0].pos.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    // a target is read half a host pixel back (ptpx.xy host pixels per console pixel): left and top reach that far
    float2 back = (0.5 - 1e-3) * 2 * v[0].pos.w / surf.xy / ptpx.xy;
    // Native D3D11 on HD 4000 corrupts the dynamically emitted corner UVs.
    // Four static emissions preserve the independent coordinates of each corner.
    [unroll]
    for (int i = 0; i < 4; i++) {
        VOut o = v[0];
        o.pos.x += (i & 1) ? half_size.x : -half_size.x - back.x;
        o.pos.y += (i & 2) ? -half_size.y : half_size.y + back.y;
        float4 corner = float4(i & 1, (i >> 1) & 1, 0, 1);
        if (ptsk.w == 1) o.tc3 = corner;
        if (ptsk.w == 2) o.tc0 = corner;
        strip.Append(o);
    }
}
)";
}

// the corners' values blended by the weights b, what the domain shader starts from (p the corners, o the result)
static const char* const kTessBlend = R"(#define BLEND(n) o.n = p[0].n * b.x + p[1].n * b.y + p[2].n * b.z;
    BLEND(pos) BLEND(d0) BLEND(d1) BLEND(b0) BLEND(b1) BLEND(tc0) BLEND(tc1) BLEND(tc2) BLEND(tc3) BLEND(fogamt)
    BLEND(psize) BLEND(x0) BLEND(x1)
)";

// The edge factors depend on an edge's two ends alone, so triangles sharing one split it alike and leave no cracks; an
// edge reaching behind the eye takes the most. fractional_odd partitioning grows the pieces smoothly as an edge nears.
// A triangle wholly off one side of the screen, a quarter of it past the edge, is dropped, and one with two corners
// alike, the turns that join a strip's rows: its points lie on a line, which tess may bend into a curve, and the
// pieces between them would stand up from it as a sliver. The winding of what the tessellator makes is its own:
// KeyRasterizer culls no patches.
std::string TessHlsl(uint32_t shading) {
    std::string s = Common(shading) + kVsHelpers + R"(
Texture2D tex0 : register(t0);
SamplerState smp0 : register(s0);
Texture2D tex1 : register(t1);
SamplerState smp1 : register(s1);
Texture2D tex2 : register(t2);
SamplerState smp2 : register(s2);
Texture2D tex3 : register(t3);
SamplerState smp3 : register(s3);
struct Factors {
    float edge[3] : SV_TessFactor;
    float inside : SV_InsideTessFactor;
};
float EdgeFactor(float4 a, float4 b) {
    if (a.w <= 1e-3 || b.w <= 1e-3) return 16;
    return clamp(length((a.xy / a.w - b.xy / b.w) * surf.xy * 0.5) / 6, 1, 16);
}
Factors factors(InputPatch<VOut, 3> p) {
    Factors f;
    float3 x = float3(p[0].pos.x, p[1].pos.x, p[2].pos.x), y = float3(p[0].pos.y, p[1].pos.y, p[2].pos.y);
    float3 w = float3(p[0].pos.w, p[1].pos.w, p[2].pos.w) * 1.25;
    bool off = all(w > 0) && (all(x > w) || all(x < -w) || all(y > w) || all(y < -w));
    off = off || all(w <= 0);  // wholly behind the eye: nothing of it is seen (a corner at w <= 0 is not culled alone, it crosses the near plane)
    off = off || all(p[0].pos == p[1].pos) || all(p[1].pos == p[2].pos) || all(p[2].pos == p[0].pos);
    f.edge[0] = off ? 0 : EdgeFactor(p[1].pos, p[2].pos);
    f.edge[1] = off ? 0 : EdgeFactor(p[2].pos, p[0].pos);
    f.edge[2] = off ? 0 : EdgeFactor(p[0].pos, p[1].pos);
    f.inside = max(f.edge[0], max(f.edge[1], f.edge[2]));
    return f;
}
[domain("tri")]
[partitioning("fractional_odd")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("factors")]
VOut hs(InputPatch<VOut, 3> p, uint i : SV_OutputControlPointID) { return p[i]; }

[domain("tri")]
VOut ds(Factors f, float3 b : SV_DomainLocation, const OutputPatch<VOut, 3> p) {
    VOut o;
)" + std::string(kTessBlend);
    if (shading) s += std::string(Shading(shading).tess) + "\n";
    return s + "    return o;\n}\n";
}

// Tessellation on a GPU API with no tessellation stage that suits (Metal's wants compute factors and another function
// kind): the vertex shader runs over the draw's vertices into a buffer (TessCaptureHlsl, rasterization off), then a
// second vertex shader draws every triangle as a grid of N by N pieces (TessDomainHlsl): each vertex of it reads its
// triangle's three corners, blends them as the domain shader does and runs the program's tess code. The grid is as
// fine everywhere (the draw's N, set by the caller) rather than by screen size, which costs vertices but leaves no
// cracks between triangles; an edge is blended in its corners' order of index, so neighbours get the same points.
static const char* const kCornerStruct = R"(
struct Corner {
    float4 pos, d0, d1, b0, b1, tc0, tc1, tc2, tc3;
    float4 fp;  // fogamt, psize
    float4 x0, x1;
};
)";

std::string TessCaptureHlsl(std::string vs, bool raw) {
    const size_t at = vs.find("VOut main(");
    if (at == std::string::npos) return {};
    vs.replace(at + 5, 4, "corner");
    vs += kCornerStruct;
    vs += "RWStructuredBuffer<Corner> corners : register(u8);\n";
    // void: no output, so SPIRV-Cross writes a vertex function returning void, which a pipeline without rasterization
    // takes (a float4 position from one left Metal without the capture's pipeline, and the water undrawn)
    vs += F("void capture(%s, uint vid : SV_VertexID) {\n", raw ? "VRaw ri" : "VIn i");
    vs += F("    VOut o = corner(%s);\n", raw ? "ri" : "i");
    vs += R"(    Corner c;
    c.pos = o.pos; c.d0 = o.d0; c.d1 = o.d1; c.b0 = o.b0; c.b1 = o.b1;
    c.tc0 = o.tc0; c.tc1 = o.tc1; c.tc2 = o.tc2; c.tc3 = o.tc3;
    c.fp = float4(o.fogamt, o.psize, 0, 0);
    c.x0 = o.x0; c.x1 = o.x1;
    corners[vid] = c;
}
)";
    return vs;
}

std::string TessDomainHlsl(uint32_t shading) {
    std::string s = Common(shading) + kVsHelpers + R"(
Texture2D tex0 : register(t0);
SamplerState smp0 : register(s0);
Texture2D tex1 : register(t1);
SamplerState smp1 : register(s1);
Texture2D tex2 : register(t2);
SamplerState smp2 : register(s2);
Texture2D tex3 : register(t3);
SamplerState smp3 : register(s3);
)" + kCornerStruct + R"(
// x: pieces a side, y: the indices' kind (0 none, 1 16 bit, 2 32 bit), z: the draw's base vertex
cbuffer TP : register(b10) { int4 tp; };
StructuredBuffer<Corner> corners : register(t8);
ByteAddressBuffer indices : register(t9);
uint VertexOf(uint n) {
    uint v = n;
    if (tp.y == 1) {
        uint w = indices.Load((n >> 1) * 4);
        v = (n & 1) ? (w >> 16) : (w & 0xFFFF);
    } else if (tp.y == 2) {
        v = indices.Load(n * 4);
    }
    return uint(int(v) + tp.z);
}
VOut Fetch(uint v) {
    Corner c = corners[v];
    VOut o = (VOut)0;
    o.pos = c.pos; o.d0 = c.d0; o.d1 = c.d1; o.b0 = c.b0; o.b1 = c.b1;
    o.tc0 = c.tc0; o.tc1 = c.tc1; o.tc2 = c.tc2; o.tc3 = c.tc3;
    o.fogamt = c.fp.x; o.psize = c.fp.y;
    o.x0 = c.x0; o.x1 = c.x1;
    return o;
}
VOut main(uint vid : SV_VertexID, uint tri : SV_InstanceID) {
    int tz_N = tp.x;
    uint tz_ids[3] = {VertexOf(tri * 3), VertexOf(tri * 3 + 1), VertexOf(tri * 3 + 2)};
    // the corners in the order of their indices
    uint3 tz_order = uint3(0, 1, 2);
    if (tz_ids[tz_order.y] < tz_ids[tz_order.x]) tz_order.xy = tz_order.yx;
    if (tz_ids[tz_order.z] < tz_ids[tz_order.y]) tz_order.yz = tz_order.zy;
    if (tz_ids[tz_order.y] < tz_ids[tz_order.x]) tz_order.xy = tz_order.yx;
    VOut p[3] = {Fetch(tz_ids[tz_order.x]), Fetch(tz_ids[tz_order.y]), Fetch(tz_ids[tz_order.z])};
    // a triangle wholly off one side of the screen, a quarter of it past the edge, is not drawn: its corners alike
    float3 tz_cx = float3(p[0].pos.x, p[1].pos.x, p[2].pos.x), tz_cy = float3(p[0].pos.y, p[1].pos.y, p[2].pos.y);
    float3 tz_cw = float3(p[0].pos.w, p[1].pos.w, p[2].pos.w) * 1.25;
    bool tz_off = all(tz_cw > 0) && (all(tz_cx > tz_cw) || all(tz_cx < -tz_cw) || all(tz_cy > tz_cw) || all(tz_cy < -tz_cw));
    // the piece, and which of its corners this vertex is
    int tz_piece = int(vid / 3), tz_corner = int(vid % 3);
    int tz_i = 0, tz_j = 0;
    int tz_up = tz_N * (tz_N + 1) / 2;
    if (tz_piece < tz_up) {
        while (tz_piece >= tz_N - tz_j) { tz_piece -= tz_N - tz_j; tz_j++; }
        tz_i = tz_piece;
        if (tz_corner == 1) tz_i++;
        if (tz_corner == 2) tz_j++;
    } else {
        tz_piece -= tz_up;
        while (tz_piece >= tz_N - 1 - tz_j) { tz_piece -= tz_N - 1 - tz_j; tz_j++; }
        tz_i = tz_piece;
        if (tz_corner == 0) tz_i++;
        if (tz_corner == 1) { tz_i++; tz_j++; }
        if (tz_corner == 2) tz_j++;
    }
    // the point's weights on the triangle's corners (k, i, j over N), taken to the sorted order
    float tz_w[3] = {float(tz_N - tz_i - tz_j) / tz_N, float(tz_i) / tz_N, float(tz_j) / tz_N};
    float3 b = float3(tz_w[tz_order.x], tz_w[tz_order.y], tz_w[tz_order.z]);
    if (tz_off) b = float3(1, 0, 0);
    VOut o;
)" + std::string(kTessBlend) + "    if (tz_off) return o;\n";
    if (shading) s += std::string(Shading(shading).tess) + "\n";
    return s + "    return o;\n}\n";
}

}  // namespace gpu
