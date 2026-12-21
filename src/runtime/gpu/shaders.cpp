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

// The shaders are GLSL (gpu/glsl.h's dialect). What a stage hands the next goes by location, one value each:
struct Field {
    const char* name;
    const char* type;
    int location;
};

// the vertex stage's outputs, the pixel stage's inputs: shading adds x0 and x1 (a ProgramShading's shaders hand on two
// more values), motion the position as drawn and as the picture before had it, in clip space
std::vector<Field> Fields(bool shading, bool motion) {
    std::vector<Field> f = {{"d0", "vec4", 0},  {"d1", "vec4", 1},  {"b0", "vec4", 2},    {"b1", "vec4", 3},
                            {"tc0", "vec4", 4}, {"tc1", "vec4", 5}, {"tc2", "vec4", 6},   {"tc3", "vec4", 7},
                            {"fogamt", "float", 8}, {"psize", "float", 9}};
    if (shading) {
        f.push_back({"x0", "vec4", 10});
        f.push_back({"x1", "vec4", 11});
    }
    if (motion) {
        f.push_back({"mcur", "vec4", 12});
        f.push_back({"mprev", "vec4", 13});
    }
    return f;
}

// the struct the code works on, the stage's own in and out variables copied to and from it
std::string VOutStruct(const std::vector<Field>& fields) {
    std::string s = "struct VOut {\n    vec4 pos;\n";
    for (const Field& f : fields) s += F("    %s %s;\n", f.type, f.name);
    return s + "};\n";
}

// stage: "out" or "in", prefix the variables' (a geometry shader's out differ from its in)
std::string Varyings(const std::vector<Field>& fields, const char* dir, const char* prefix, const char* array = "") {
    std::string s;
    for (const Field& f : fields) s += F("layout(location = %d) %s %s %s%s%s;\n", f.location, dir, f.type, prefix, f.name, array);
    return s;
}

// the frame's pixel shader reads the varyings into its VOut
std::string ReadVaryings(const std::vector<Field>& fields, const char* prefix, const char* into, const char* index = "") {
    std::string s;
    for (const Field& f : fields) s += F("    %s.%s = %s%s%s;\n", into, f.name, prefix, f.name, index);
    return s;
}

// a motion pass's shaders (MotionVertexGlsl) hand on the position as drawn and as the picture before had it, in clip
// space, and read the constants the picture before had as cp, the fixed function's transform as mwvp
const char* kVc = "layout(CBUF(0)) uniform VC { vec4 c[192]; };\n";
const char* kMotionVc = "layout(CBUF(0)) uniform VC { vec4 c[192]; vec4 cp[192]; mat4 mwvp; };\n";
const char* kCommonMid = R"(layout(CBUF(1)) uniform DC {
    vec4 surf;
    vec4 fogp;
    vec4 fogcolor;
    vec4 misc;
    vec4 pc[18];
    vec4 tfactor;
    vec4 texsize[4];
    vec4 bumpmat[4];
    vec4 bumplum[4];
    mat4 wvp;
)";
const char* kCommonTail = R"(    vec4 spread[4];
    mat4 wv;
    mat4 wvn;
    mat4 tm[4];
    vec4 mat[5];
    vec4 amb;
    vec4 lt[56];
    vec4 pts;
    vec4 ptsk;
    vec4 ptpx;
)";

const ShaderHooks& Hooks() {
    static const ShaderHooks plain;
    return g_shader_hooks ? *g_shader_hooks : plain;
}

const ProgramShading& Shading(uint32_t shading) { return g_program_shading[shading - 1]; }

// a ProgramShading's shaders (shading set) hand on two more values and take DrawConstants::xc and xs
std::string Common(uint32_t shading = 0, bool motion = false) {
    std::string s = "#version 450\n";
    s += VOutStruct(Fields(shading != 0, motion));
    s += motion ? kMotionVc : kVc;
    s += kCommonMid + Hooks().Constants() + kCommonTail;
    if (shading) s += "    vec4 xc;\n    vec4 xs[20];\n";
    s += "};\n";
    if (shading && Shading(shading).field) s += "layout(TEXB(4)) uniform texture2D xfield;\nlayout(SMPB(4)) uniform sampler xfield_smp;\n";
    if (shading && Shading(shading).screen) s += "layout(TEXB(5)) uniform texture2D xscreen;\nlayout(SMPB(5)) uniform sampler xscreen_smp;\n";
    if (shading) s += Shading(shading).functions;
    return s;
}

// vertex programs

const char* kVsHelpers = R"(
vec4 mac_mul(vec4 a, vec4 b) {
    return vec4(a.x == 0.0 || b.x == 0.0 ? 0.0 : a.x * b.x, a.y == 0.0 || b.y == 0.0 ? 0.0 : a.y * b.y,
                a.z == 0.0 || b.z == 0.0 ? 0.0 : a.z * b.z, a.w == 0.0 || b.w == 0.0 ? 0.0 : a.w * b.w);
}
int mac_arl(float v) { return int(floor(v + 1e-3)); }
// magnitude clamped between 1 / 2^64 and 2^64, sign kept
float magclamp(float v) { float m = clamp(abs(v), 5.42101e-20, 1.84467e+19); return v < 0.0 ? -m : m; }
vec4 ilu_rcp(float v) { return vec4(1.0 / v); }
vec4 ilu_rcc(float v) { return vec4(magclamp(1.0 / v)); }
vec4 ilu_rsq(float v) { return v == 0.0 ? vec4(uintBitsToFloat(0x7F800000u)) : vec4(inversesqrt(abs(v))); }
// 2^floor(v), fraction, 2^v
vec4 ilu_exp(float v) {
    float whole = floor(v);
    return vec4(exp2(whole), v - whole, exp2(v), 1.0);
}
// exponent, mantissa, log2 of |v|; zero logs to negative infinity
vec4 ilu_log(float v) {
    float mag = abs(v), l2 = log2(mag), ex = floor(l2);
    return mag == 0.0 ? vec4(uintBitsToFloat(0xFF800000u), 1.0, uintBitsToFloat(0xFF800000u), 1.0) : vec4(ex, mag / exp2(ex), l2, 1.0);
}
// power clamped to 128 less 1/256
vec4 ilu_lit(vec4 s) {
    const float cap = 127.99609375;
    float diffuse = max(s.x, 0.0);
    float spec = exp2(clamp(s.w, -cap, cap) * log2(max(s.y, 0.0)));
    return vec4(1.0, diffuse, diffuse > 0.0 ? spec : 0.0, 1.0);
}
float fogfactor(float d) {
    if (fogp.w >= 4.0) {  // the chip's own fog unit, see ChipFogConstants
        float f = fogp.w == 4.0 ? fogp.x + d * fogp.y
                : fogp.w == 5.0 ? fogp.x + exp2(d * fogp.y * 16.0)
                                : fogp.x + exp2(-d * d * fogp.y * fogp.y * 32.0);
        return fogp.z != 0.0 ? abs(f) : f;
    }
    if (fogp.w == 3.0) return (fogp.y - d) / (fogp.y - fogp.x);
    if (fogp.w == 1.0) return exp(-d * fogp.z);
    if (fogp.w == 2.0) return exp(-(d * fogp.z) * (d * fogp.z));
    return 1.0;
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
        base = (regs >> v) & 1 ? F("i.v%u", v) : (v == 3 ? "vec4(1.0, 1.0, 1.0, 1.0)" : "vec4(0.0, 0.0, 0.0, 1.0)");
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
        case 5: return "vec4(dot(" + a + ".xyz, " + b + ".xyz))";
        case 6: return "vec4(dot(vec4(" + a + ".xyz, 1.0), " + b + "))";
        case 7: return "vec4(dot(" + a + ", " + b + "))";
        case 8: return "vec4(1.0, " + a + ".y * " + b + ".y, " + a + ".z, " + b + ".w)";
        case 9: return "min(" + a + ", " + b + ")";
        case 10: return "max(" + a + ", " + b + ")";
        case 11: return "vec4(lessThan(" + a + ", " + b + "))";
        case 12: return "vec4(greaterThanEqual(" + a + ", " + b + "))";
        case 13: return a;
        default: return "vec4(0.0)";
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
        default: return "vec4(0.0)";
    }
}

std::string RegDest(uint32_t r, const char* pre) { return r == 12 ? F("%soPos", pre) : F("%sR%u", pre, r); }

// the vertex inputs, one attribute a register, and VIn (the registers as floats) made of them. A register read raw is
// finished into a vec4 first
std::string VsInputs(uint16_t regs, uint64_t decode) {
    std::string attrs, in = "struct VIn {\n", body = "VIn LoadInputs() {\n    VIn i;\n";
    bool packed = false;
    for (int r = 0; r < 16; r++) {
        if (!((regs >> r) & 1)) continue;
        uint32_t d = decode ? uint32_t(decode >> (r * 4)) & 15 : 0;
        const char* type = d == kDecodeInt || d == kDecodeIntW1 ? "ivec4" : d == kDecodePacked ? "uint" : "vec4";
        attrs += F("layout(location = %d) in %s a_v%d;\n", r, type, r);
        in += F("    vec4 v%d;\n", r);
        packed |= d == kDecodePacked;
        switch (d) {
            case kDecodeW1: body += F("    i.v%d = vec4(a_v%d.xyz, 1.0);\n", r, r); break;
            case kDecodeInt: body += F("    i.v%d = vec4(a_v%d);\n", r, r); break;
            case kDecodeIntW1: body += F("    i.v%d = vec4(vec3(a_v%d.xyz), 1.0);\n", r, r); break;
            case kDecodePacked: body += F("    i.v%d = UnpackNp3(a_v%d);\n", r, r); break;
            case kDecodeFloat2H: body += F("    i.v%d = vec4(a_v%d.xy, 0.0, a_v%d.z);\n", r, r, r); break;
            default: body += F("    i.v%d = a_v%d;\n", r, r); break;
        }
    }
    if (!regs) {
        in += "    uint id;\n";
        body += "    i.id = uint(gl_VertexIndex);\n";
    }
    std::string s = attrs + in + "};\n";
    if (packed)
        s += "vec4 UnpackNp3(uint u) {\n"
             "    ivec3 v = ivec3(int(u << 21) >> 21, int(u << 10) >> 21, int(u) >> 22);\n"
             "    return vec4(max(vec3(v) / vec3(1023.0, 1023.0, 511.0), vec3(-1.0)), 1.0);\n"
             "}\n";
    return s + body + "    return i;\n}\n";
}

// the vertex shader's body, the function the stage's main calls (VsMain), the point both are cut at where a variant
// takes the stage's main for its own (TessCaptureGlsl)
const char* kVsBody = "//VBODY\nVOut vsbody(VIn i) {\n";
const char* kVsMainMark = "//VMAIN\n";

std::string VsMain(uint32_t shading, bool motion) {
    const std::vector<Field> fields = Fields(shading != 0, motion);
    std::string s = kVsMainMark;
    s += Varyings(fields, "out", "v_");
    s += "void main() {\n    VIn i = LoadInputs();\n    VOut o = vsbody(i);\n    gl_Position = o.pos;\n";
    for (const Field& f : fields) s += F("    v_%s = o.%s;\n", f.name, f.name);
    return s + "}\n";
}

const char* kVsEpilogue = R"(
    VOut o;
    precise vec4 p = oPos;
    p.w = magclamp(p.w);
    precise vec4 q;
    // full screen passes drawn half a pixel up-left for the console's integer pixel centers stop half a pixel short
    // of the far edges on D3D12's, which upscaled leaves the last host columns and rows undrawn
    // surf.w set: a point, which stays put since pulled out it would leave the target
    if (surf.w == 0.0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;
    if (surf.w == 0.0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;
    q.x = p.x * 2.0 / surf.x - 1.0;
    q.y = 1.0 - p.y * 2.0 / surf.y;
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
// no geometry shader (Vulkan's g_point_size): the point's size and place as PointGlsl would have drawn it
const char* kVsPointSize = R"(
#if defined(XBE_POINT_SIZE)
    // PointGlsl's quad as the API's point: as wide as the point and the half host pixel it reaches back, its middle a
    // quarter host pixel up-left. ptpx is set for points alone
    {
        float px = ptpx.x > 0.0 ? max(ptpx.x, ptpx.y) : 1.0;
        gl_PointSize = max(clamp(o.psize, pts.z, pts.w), 1.0) * px + 0.5;
        if (ptpx.x > 0.0 && ptpx.y > 0.0) o.pos.xy += vec2(-0.25, 0.25) * 2.0 * o.pos.w / surf.xy / ptpx.xy;
    }
#endif
)";
const char* kVsReturn = "    return o;\n}\n";

const char* kVsPrologue = R"(
    int a0 = 0;
    // precise: EQUAL depth passes need bit exact positions
    precise vec4 R0 = vec4(0.0), R1 = vec4(0.0), R2 = vec4(0.0), R3 = vec4(0.0), R4 = vec4(0.0), R5 = vec4(0.0), R6 = vec4(0.0), R7 = vec4(0.0), R8 = vec4(0.0), R9 = vec4(0.0), R10 = vec4(0.0), R11 = vec4(0.0);
    precise vec4 oPos = vec4(0.0);
    vec4 oD0 = vec4(0.0, 0.0, 0.0, 1.0), oD1 = vec4(0.0), oB0 = vec4(0.0, 0.0, 0.0, 1.0), oB1 = vec4(0.0), oFog = vec4(0.0), oPts = vec4(1.0);
    vec4 oT0 = vec4(0.0, 0.0, 0.0, 1.0), oT1 = vec4(0.0, 0.0, 0.0, 1.0), oT2 = vec4(0.0, 0.0, 0.0, 1.0), oT3 = vec4(0.0, 0.0, 0.0, 1.0);
)";

// the program again on the constants of the picture before, for its position alone: registers of its own (m in front)
const char* kVsMotionPrologue = R"(
    int ma0 = 0;
    precise vec4 mR0 = vec4(0.0), mR1 = vec4(0.0), mR2 = vec4(0.0), mR3 = vec4(0.0), mR4 = vec4(0.0), mR5 = vec4(0.0), mR6 = vec4(0.0), mR7 = vec4(0.0), mR8 = vec4(0.0), mR9 = vec4(0.0), mR10 = vec4(0.0), mR11 = vec4(0.0);
    precise vec4 moPos = vec4(0.0);
)";
// both positions to clip space as the epilogue takes oPos (q), without its pull of a pass's far edges
const char* kVsMotionEpilogue = R"(
    precise vec4 mp = moPos;
    mp.w = magclamp(mp.w);
    o.mcur = q;
    o.mprev = vec4((mp.x * 2.0 / surf.x - 1.0) * mp.w, (1.0 - mp.y * 2.0 / surf.y) * mp.w, 0.0, mp.w);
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
            case 0: return "vec4(0.0)";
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
                return F("%s(vec4(%s.rgb + %s.rgb, 0.0))", clamp_sum ? "saturate" : "", inv_v1 ? "(1.0 - v1)" : "v1",
                         inv_r0 ? "(1.0 - r0)" : "r0");
            case 15: return "vec4(" + e + " * " + f + ", 0.0)";
            default: return "vec4(0.0)";
        }
    }

    std::string Input(In in, bool alpha) {
        std::string r = Var(in.reg);
        if (!alpha) r += in.chan ? ".aaa" : ".rgb";
        else r += in.chan ? ".a" : ".b";
        switch (in.mod) {
            // PS_INPUTMAPPING
            case 0x00: return "max(" + r + ", 0.0)";
            case 0x20: return "(1.0 - saturate(" + r + "))";
            case 0x40: return "(2.0 * max(" + r + ", 0.0) - 1.0)";
            case 0x60: return "(-2.0 * max(" + r + ", 0.0) + 1.0)";
            case 0x80: return "(max(" + r + ", 0.0) - 0.5)";
            case 0xA0: return "(-max(" + r + ", 0.0) + 0.5)";
            case 0xC0: return r;
            default: return "-" + r;
        }
    }

    static std::string Map(const std::string& v, uint32_t m) {
        switch (m) {
            // PS_COMBINEROUTPUT bias and shift
            case 0x08: return "(" + v + " - 0.5)";
            case 0x10: return "(" + v + " * 2.0)";
            case 0x18: return "((" + v + " - 0.5) * 2.0)";
            case 0x20: return "(" + v + " * 4.0)";
            case 0x30: return "(" + v + " / 2.0)";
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
        const char* T = alpha ? "float" : "vec3";
        const char* n = alpha ? "a" : "c";
        std::string A = Input(a, alpha), B = Input(b, alpha), C = Input(c, alpha), D = Input(d, alpha);
        std::string ab = (fl & 2) ? "dot(" + A + ", " + B + ")" : "(" + A + " * " + B + ")";
        std::string cd = (fl & 1) ? "dot(" + C + ", " + D + ")" : "(" + C + " * " + D + ")";
        uint32_t map = fl & 0x38;
        code += F("%s ab%s = clamp(%s(%s), -1.0, 1.0);\n", T, n, T, Map(ab, map).c_str());
        code += F("%s cd%s = clamp(%s(%s), -1.0, 1.0);\n", T, n, T, Map(cd, map).c_str());
        std::string sum = (fl & 4) ? F("((%s) ? %s(%s) : %s(%s))",
                                       ((k.count >> 8) & 1) ? "r0.a >= 0.5" : "(uint(r0.a * 255.0) & 1u) == 1u", T,
                                       cd.c_str(), T, ab.c_str())
                                   : "(" + ab + " + " + cd + ")";
        code += F("%s ms%s = clamp(%s(%s), -1.0, 1.0);\n", T, n, T, Map(sum, map).c_str());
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
    return F("{ vec4 ub = t%d * 255.0; t%d.%s = ((ub + mix(vec4(-128.0), vec4(128.0), lessThan(ub, vec4(127.5)))) / 255.0).%s; }\n", i, i,
             m.c_str(), m.c_str());
}

// a dot stage's operand: the source stage's rgb, raw or read back as signed bytes
std::string DotInput(uint32_t map, uint32_t src) {
    switch (map) {
        case 1: return F("sbyte(t%u.rgb, 128.0, 128.0, 127.0)", src);        // offset by 128
        case 2: return F("sbyte(t%u.rgb, -0.5, 255.5, 127.5)", src);  // two's complement, (2b + 1) / 255
        case 3: return F("sbyte(t%u.rgb, 0.0, 256.0, 127.0)", src);         // two's complement
        default: return F("t%u.rgb", src);
    }
}

// the sampler stage i reads its texture with: the texture and its sampler of one register number made one
std::string Samp(const TexInfo& t, int i) {
    const char* type = t.shadow ? "sampler2DShadow" : t.kind == kTex3D ? "sampler3D" : t.kind == kTexCube ? "samplerCube" : "sampler2D";
    return F("%s(tex%d, smp%d)", type, i, i);
}

// stage i's sample at coord: with g_shader_sample_bias (a backend whose samplers have no mip bias: Metal), biased by
// DrawConstants::ext[i], which that backend fills
std::string StageSample(const TexInfo& t, int i, const std::string& coord) {
    if (g_shader_sample_bias) return F("texture(%s, %s, ext[%d])", Samp(t, i).c_str(), coord.c_str(), i);
    return F("texture(%s, %s)", Samp(t, i).c_str(), coord.c_str());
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
    auto put = [&](const std::string& v) { return F("vec4 t%d = %s;\n", i, v.c_str()); };
    // dpN, or dpNn for stage N + 1's product taken early
    auto dp = [&](int n, int coord, uint32_t map, uint32_t src) {
        return F("float dp%d%s = dot(tc%d.xyz, %s);\n", n, coord == n ? "" : "n", coord, DotInput(map, src).c_str());
    };
    auto tex2d = [&](const std::string& uv) {
        if (t.flags & kTexWide) return F("spreadtap%d(%s, spread[%d], %s)", i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
        return StageSample(t, i, uv);
    };
    auto cube = [&](const std::string& dir) {
        std::string c = Hooks().Cube(t, i, dir);
        return c.empty() ? StageSample(t, i, dir) : c;
    };
    auto sample2 = [&](const std::string& uv) {
        if (t.kind == kTex2D) return tex2d(F("(%s)%s", uv.c_str(), norm.c_str()));
        if (t.kind == kTexCube) return cube("vec3(" + uv + ", 1.0)");
        if (t.kind == kTex3D) return StageSample(t, i, F("vec3(%s, 0.0)", uv.c_str()));
        return std::string("vec4(0.0, 0.0, 0.0, 1.0)");
    };
    auto sample3 = [&](const std::string& uvw) {
        if (t.kind == kTex2D) return tex2d(F("(%s).xy%s", uvw.c_str(), norm.c_str()));
        if (t.kind == kTexCube) return cube(uvw);
        if (t.kind == kTex3D) return StageSample(t, i, uvw);
        return std::string("vec4(0.0, 0.0, 0.0, 1.0)");
    };
    auto depth = [&](const std::string& ref) {
        return put(F("shadow(tex%d, smp%d, (%s.xy / %s.w)%s, %s, %d, i.pos.xy, texsize[%d].xy)", i, i, q, q, norm.c_str(), ref.c_str(),
                     t.shadow, i));
    };
    std::string s;
    switch (mode) {
        // PS_TEXTUREMODES: 1 project2d, 2 project3d, 3 cubemap, 4 passthru, 5 clipplane, 6 and 7 bumpenvmap, 9 dot_st, 0xA dot_zw, 0xD dot_str_3d, 0xE dot_str_cube, 0xF dpndnt_ar, 0x10 dpndnt_gb, 0x11 dotproduct
        case 0: return put("vec4(0.0, 0.0, 0.0, 1.0)");
        case 1: return t.shadow ? depth("0.0") : put(sample2(F("%s.xy / %s.w", q, q)));
        case 2: return t.shadow ? depth(F("%s.z / %s.w", q, q)) : put(sample3(F("%s.xyz / %s.w", q, q)));
        case 3: return put(sample3(tc + ".xyz"));
        case 4: return put(tc);
        case 5:  // clip plane: a set compare_mode bit kills at >= 0, a clear one below 0
            s = put("vec4(0.0)");
            for (int j = 0; j < 4; j++) s += F("if (%s.%c %s 0.0) discard;\n", q, "xyzw"[j], ((k.compare_mode >> (i * 4 + j)) & 1) ? ">=" : "<");
            return s;
        case 6:
        case 7:  // bump env map: signed du dv through the 2x2 matrix, 7 scales by luminance
            s = F("vec2 duv%d = sbyte(t%u.bgr, 0.0, 256.0, 127.0).xy;\n", i, in);
            s += put(sample2(F("%s.xy + vec2(dot(bumpmat[%d].xz, duv%d), dot(bumpmat[%d].yw, duv%d))", q, i, i, i, i)));
            if (mode == 7) s += F("t%d *= bumplum[%d].x * t%u.r + bumplum[%d].y;\n", i, i, in, i);
            return s;
        case 9: return dp(i, i, dm, in) + put(sample2(F("vec2(dp%d, dp%d)", i - 1, i)));
        case 0xA:
        case 0x11: return dp(i, i, dm, in) + put("vec4(0.0)");
        case 0xB:  // reflect diffuse at stage 2: stage 3's product early for the normal
            s = dp(i, i, dm, in) + dp(i, i + 1, (k.dot_mapping >> 8) & 0xF, (k.input_texture >> 20) & 0xF);
            return s + put(sample3(F("vec3(dp%d, dp%d, dp%dn)", i - 1, i, i)));
        case 0xC:  // reflect specular at stage 3: eye from the three w
            s = dp(i, i, dm, in);
            s += F("vec3 nrm%d = vec3(dp%d, dp%d, dp%d), eye%d = vec3(tc%d.w, tc%d.w, tc%d.w);\n", i, i - 2, i - 1, i, i, i - 2,
                   i - 1, i);
            s += F("vec3 refl%d = 2.0 * nrm%d * dot(nrm%d, eye%d) / dot(nrm%d, nrm%d) - eye%d;\n", i, i, i, i, i, i, i);
            return s + put(sample3(F("refl%d", i)));
        case 0xD:
        case 0xE: return dp(i, i, dm, in) + put(sample3(F("vec3(dp%d, dp%d, dp%d)", i - 2, i - 1, i)));
        case 0xF: return put(sample2(F("t%u.ar", in)));
        case 0x10: return put(sample2(F("t%u.gb", in)));
        default: return put("vec4(0.0)");
    }
}

const char* kPsSbyte = R"(
// unorm to byte b, less lo under 128 or hi from 128, over d
vec3 sbyte(vec3 u, float lo, float hi, float d) { vec3 b = u * 255.0; return (b - mix(vec3(lo), vec3(hi), greaterThanEqual(b, vec3(128.0)))) / d; }
)";
const char* kPsTail = R"(void alphatest(float a) {
    int f = int(misc.y);
    int v = int(roundEven(a * 255.0)), r = int(misc.x);
    bool ok = f == 0 ? false : f == 1 ? v < r : f == 2 ? v == r : f == 3 ? v <= r : f == 4 ? v > r : f == 5 ? v != r : f == 6 ? v >= r : true;
    if (!ok) discard;
}
// the fog setting's Tint only (PixelKey::fog_tint): in place of the blend to the fog color by the fog factor, the color times
// the fog color's hue at unit brightness, as far as the blend would go; a fog color too dark for a hue (the black fog
// of glows) leaves it alone
vec3 fogtint(vec3 c, float amt) {
    float l = dot(fogcolor.rgb, vec3(0.2126, 0.7152, 0.0722));
    if (l < 0.02) return c;
    vec3 t = min(fogcolor.rgb / l, vec3(2.0));
    return saturate(c * mix(vec3(1.0), t, 1.0 - saturate(amt)));
}
)";

// ProgramShading::soft: a greater (or equal) test passes in full past half a pixel's change of alpha above the
// reference, fails in full as far below, and in between scales the alpha the draw blends with
const char* kPsSoftAlphaTest = R"(float softalphatest(float a) {
    int f = int(misc.y);
    if (f != 4 && f != 6) {
        alphatest(a);
        return a;
    }
    float edge = saturate((a - misc.x / 255.0) / max(fwidth(a), 1.0 / 255.0) + 0.5);
    if (edge == 0.0) discard;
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
    s += F("vec4 zw = vec4(%g, %g, %g, %g);\n", w[0], w[1], w[2], w[3]);
    s += "ivec2 zsize = textureSize(tex0, 0);\n";
    s += "ivec2 zp = ivec2(i.pos.xy);\n";
    s += "float zown = dot(roundEven(t0 * 255.0), zw), zk = max(roundEven(float(zsize.x) / texsize[0].x), 1.0);\n";
    s += "vec4 spread = outc;\n";
    s += "for (int ztap = 0; ztap < 16; ztap++) {\n";
    s += "float zr = ztap < 8 ? 1.0 : 2.0, zang = (float(ztap) + (ztap < 8 ? 0.0 : 0.5)) * 0.7853982, zwt = ztap < 8 ? 1.0 : 0.6;\n";
    s += "ivec2 zq = clamp(zp + ivec2(roundEven(vec2(cos(zang), sin(zang)) * zr * zk)), ivec2(0), zsize - 1);\n";
    s += "vec4 t0 = texelFetch(tex0, zq, 0);\n";
    s += "if (dot(roundEven(t0 * 255.0), zw) >= zown) continue;\n";
    s += combiners;
    s += "vec4 lent = outc * zwt;\n";
    s += "if (lent.a > spread.a) spread = lent;\n";
    s += "}\n";
    s += "outc = spread;\n";
    s += "}\n";
    return s;
}

// spreadtapN: stage N's kTexWide fetch, after its texture is declared
std::string SpreadTap(int i) {
    return F(R"(vec4 spreadtap%d(vec2 uv, vec4 w, float m) {
    vec4 c = vec4(0.0);
    int n = int(w.z);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            vec4 v = textureLod(sampler2D(tex%d, smp%d), uv + w.xy * (vec2(float(x), float(y)) - float(n - 1) * 0.5), 0.0);
            c += vec4(saturate(v.rgb * m), v.a);
        }
    return c / float(n * n);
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
    if (a & 0x10) v = "(1.0 - " + v + ")";
    return "(" + v + ")" + (alpha ? ".a" : ".rgb");
}

// D3DTOP
std::string FfOp(uint32_t op, const std::string& a1, const std::string& a2, const std::string& a0, int stage, bool alpha) {
    switch (op) {
        case 2: return a1;
        case 3: return a2;
        case 4: return a1 + " * " + a2;
        case 5: return a1 + " * " + a2 + " * 2.0";
        case 6: return a1 + " * " + a2 + " * 4.0";
        case 7: return a1 + " + " + a2;
        case 8: return a1 + " + " + a2 + " - 0.5";
        case 9: return "(" + a1 + " + " + a2 + " - 0.5) * 2.0";
        case 10: return a1 + " - " + a2;
        case 11: return a1 + " + " + a2 + " * (1.0 - " + a1 + ")";
        case 12: return "mix(" + a2 + ", " + a1 + ", v0.a)";
        case 13: return "mix(" + a2 + ", " + a1 + ", cur.a)";
        case 14: return F("mix(%s, %s, t%d.a)", a2.c_str(), a1.c_str(), stage);
        case 15: return "mix(" + a2 + ", " + a1 + ", tfactor.a)";
        case 16: return F("%s + %s * (1.0 - t%d.a)", a1.c_str(), a2.c_str(), stage);
        case 18: return alpha ? a1 : a1 + " + " + a2 + " * " + a1.substr(0, a1.size() - 4) + ".a";
        case 19: return alpha ? a1 : a1 + " * " + a2 + " + " + a1.substr(0, a1.size() - 4) + ".a";
        case 20: return alpha ? a1 : a1 + " + " + a2 + " * (1.0 - " + a1.substr(0, a1.size() - 4) + ".a)";
        case 21: return alpha ? a1 : "(1.0 - " + a1 + ") * " + a2 + " + " + a1.substr(0, a1.size() - 4) + ".a";
        case 22: return F("saturate(dot((%s - 0.5) * 2.0, (%s - 0.5) * 2.0))", alpha ? ("vec3(" + a1 + ", 0.0, 0.0)").c_str() : a1.c_str(),
                          alpha ? ("vec3(" + a2 + ", 0.0, 0.0)").c_str() : a2.c_str());
        case 23: return a0 + " + " + a1 + " * " + a2;
        case 24: return "mix(" + a2 + ", " + a1 + ", " + a0 + ")";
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
            if (mac) s += "        precise vec4 mr = " + MacExpr(mac, a, b, c) + ";\n";
            if (ilu) s += "        precise vec4 ir = " + IluExpr(ilu, c) + ";\n";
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

std::string ShaderHooks::Constants() const { return "    vec4 ext;\n"; }

std::string ShaderHooks::Shadow() const {
    // a macro: the texture and sampler arrive as names, which the combined sampler is made of in place
    return R"(// the sampler compares, a linear filter blends the four results like the console does
#define shadowmax(fmt) ((fmt) == 2 ? 65535.0 : 16777215.0)
#define shadow(t, s, uv, z, fmt, px, size) vec4(textureLod(sampler2DShadow(t, s), vec3((uv), clamp((z), 0.0, shadowmax(fmt)) / shadowmax(fmt)), 0.0))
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
        k.alphakill &= fetched;  // PixelGlsl's discard is a fetching stage's: another's bit would only split the key
        k.dot_mapping = m(kMPsDotMapping);
        k.input_texture = m(kMPsInputTexture);
        k.compare_mode = m(kMPsCompareMode);
        return k;
    }
    // the fixed function's output always blends by the fog factor (1 for a draw without fog)
    k.fog_tint = app::Get().fog == app::Fog::TintOnly;
    // the console's stages divide by q; a vertex program's q is its own
    bool program = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // PixelGlsl stops at the first disabled stage: its op alone is kept, its arguments, alpha kill and projection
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

std::string VertexProgramGlsl(const std::vector<uint32_t>& prog, uint16_t regs, uint64_t decode, uint32_t shading,
                              bool motion) {
    std::string s = Common(shading, motion);
    s += kVsHelpers;
    s += VsInputs(regs, decode);
    s += kVsBody;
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
    if (!fog) s += "    o.fogamt = 1.0;\n";
    // a texture_key entry's (taking whatever program draws with its texture): x0 and x1 set for its pixel shader,
    // which its vs may make more of
    if (shading && Shading(shading).texture_key) s += "    o.x0 = o.pos;\n    o.x1 = vec4(0.0);\n";
    if (shading) s += std::string(Shading(shading).vs) + "\n";
    return s + kVsReturn + VsMain(shading, motion);
}

namespace {

// a statement at the start of the vertex stage's main
void AtMainStart(std::string& s, const std::string& code) {
    const size_t at = s.find("void main() {\n");
    if (at != std::string::npos) s.insert(at + 14, code);
}

// gl_Layer and gl_ViewportIndex from the vertex stage
void NeedLayerExtension(std::string& s) {
    const std::string ext = "#extension GL_ARB_shader_viewport_layer_array : require\n";
    if (s.find(ext) != std::string::npos) return;
    const size_t at = s.find('\n');
    if (at != std::string::npos) s.insert(at + 1, ext);
}

}  // namespace

std::string MotionInstancedGlsl(std::string s) {
    const std::string vc = "layout(CBUF(0)) uniform VC { vec4 c[192]; vec4 cp[192]; mat4 mwvp; };";
    const size_t at_vc = s.find(vc), at_main = s.find("void main() {\n");
    if (at_vc == std::string::npos || at_main == std::string::npos || s.find("v_mcur") == std::string::npos ||
        s.find("mwvp", at_vc + vc.size()) != std::string::npos)
        return {};
    // the body's reads of c and cp (not pc[, tc[ and the like) into the instance's bank
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    auto ident = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
    for (size_t i = 0; i < s.size(); i++) {
        if (i >= at_vc && i < at_vc + vc.size()) {
            if (i == at_vc)
                out += F("layout(CBUF(0)) uniform VC { vec4 cb_[%u]; };\nuint mbank_c = 0u, mbank_p = 192u;", kMotionBank * 4);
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
    NeedLayerExtension(s);
    AtMainStart(s, F("    mbank_c = uint(gl_InstanceIndex) * %uu;\n    mbank_p = mbank_c + 192u;\n    gl_ViewportIndex = gl_InstanceIndex;\n",
                     kMotionBank));
    return s;
}

std::string RunConstantsGlsl(const std::string& s, const std::vector<uint16_t>& regs, uint32_t regs_binding,
                             uint32_t draws_binding) {
    const std::string vc = "layout(CBUF(0)) uniform VC { vec4 c[192]; };";
    const size_t at_vc = s.find(vc), at_main = s.find("void main() {\n");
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
            out += F("\nlayout(std430, set = 0, binding = %u) readonly buffer RC { vec4 rc[]; };\n"
                     "layout(std430, set = 0, binding = %u) readonly buffer RV { uint rv[]; };\n"
                     "uint rb = 0u;",
                     regs_binding, draws_binding);
            i += vc.size() - 1;
            continue;
        }
        if (i > at_vc && !ident(s[i - 1]) && s.compare(i, 2, "c[") == 0) {
            size_t q = i + 2, n = 0;
            while (q < s.size() && std::isdigit(static_cast<unsigned char>(s[q])) && n < 192) n = n * 10 + size_t(s[q++] - '0');
            if (q == i + 2 || q >= s.size() || s[q] != ']' || n >= 192 || slot[n] < 0) return {};
            out += F("rc[rb + %du]", slot[n]);
            i = q;
            continue;
        }
        out += s[i];
    }
    // each vertex's draw read as it is: the run's indices name its vertices only. No length of the buffer is asked:
    // MoltenVK's came short under push descriptors, the clamp gave a run's vertices its first draw's registers (the
    // title's letters at their shadow's place in frame generation's pictures). rv[0] is the last draw: on a Pixel's
    // Mali-G715 a vertex read a draw far past the registers (the device lost, Lift Tunnel), so the draw is clamped to it
    AtMainStart(out, F("    rb = min(rv[uint(gl_VertexIndex) + 1u], rv[0]) * %uu;\n", uint32_t(regs.size())));
    return out;
}

std::string MotionLayeredGlsl(std::string s, bool instanced) {
    if (s.find("v_mcur") == std::string::npos || s.find("void main() {\n") == std::string::npos) return {};
    if (!instanced) {
        const std::string vc = "vec4 cp[192]; mat4 mwvp; };";
        const size_t at_vc = s.find(vc);
        if (at_vc == std::string::npos) return {};
        s.replace(at_vc, vc.size(), "vec4 cp[192]; mat4 mwvp; vec4 mlayer_c; };");
    }
    NeedLayerExtension(s);
    AtMainStart(s, instanced ? "    gl_Layer = gl_InstanceIndex;\n" : "    gl_Layer = int(mlayer_c.x);\n");
    return s;
}

uint64_t MatchProgramShading(const std::vector<uint32_t>& prog) {
    if (g_program_shading.empty()) return 0;
    std::string s = VertexProgramGlsl(prog, 0xFFFF);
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
    std::string s = VertexProgramGlsl(prog, 0xFFFF);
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
std::string FixedVertexGlsl(uint16_t regs, bool pretransformed, uint64_t decode, const FixedKey& f, bool motion,
                            uint32_t shading) {
    motion = motion && !pretransformed;
    if (pretransformed) shading = 0;
    std::string s = Common(shading, motion);
    s += kVsHelpers;
    s += VsInputs(regs, decode);
    s += kVsBody;
    s += kVsPrologue;
    auto v = [&](int r, const char* def) { return (regs >> r) & 1 ? F("i.v%d", r) : std::string(def); };
    bool lit = !pretransformed && (f.light & 1);
    if (pretransformed) {
        s += "    vec4 rhw = " + v(0, "vec4(0.0, 0.0, 0.0, 1.0)") + ";\n";
        s += "    float w = rhw.w == 0.0 ? 1.0 : 1.0 / rhw.w;\n";
        s += "    oPos = vec4(rhw.xy, rhw.z / surf.z, w);\n";
    } else {
        s += "    vec4 ip = vec4(" + v(0, "vec4(0.0, 0.0, 0.0, 1.0)") + ".xyz, 1.0);\n";
        s += "    vec4 cp = ip * wvp;\n";
        if (motion) s += "    vec4 mcp = ip * mwvp;\n";
        s += "    vec3 vp = (ip * wv).xyz;\n";
        s += "    vec3 vn = (vec4(" + v(2, "vec4(0.0)") + ".xyz, 0.0) * wvn).xyz;\n";
        if (f.light & 8) s += "    vn = dot(vn, vn) > 0.0 ? normalize(vn) : vn;\n";
    }
    if (lit) {
        // D3DMCS: 1 the vertex diffuse, 2 its specular, else the material
        auto src = [&](int field, const char* mat) {
            uint32_t m = (f.light >> (8 + field * 2)) & 3;
            if (m == 1 && ((regs >> 3) & 1)) return std::string("i.v3");
            if (m == 2 && ((regs >> 4) & 1)) return std::string("i.v4");
            return std::string(mat);
        };
        s += "    vec4 md = " + src(0, "mat[0]") + ", ms = " + src(1, "mat[2]") + ", ma = " + src(2, "mat[1]") +
             ", me = " + src(3, "mat[3]") + ";\n";
        s += "    vec3 la = vec3(0.0), ld = vec3(0.0), ls = vec3(0.0);\n";
        s += (f.light & 4) ? "    vec3 eye = -normalize(vp);\n" : "    vec3 eye = vec3(0.0, 0.0, 1.0);\n";
        for (int n = 0; n < 8; n++) {
            uint32_t type = (f.types >> (n * 2)) & 3;  // D3DLIGHTTYPE: 1 point, 2 spot, 3 directional
            if (!type) continue;
            int b = n * 7;
            s += "    {\n        vec3 l;\n        float att = 1.0;\n";
            if (type == 3) {
                s += F("        l = -normalize(lt[%d].xyz);\n", b + 4);
            } else {
                s += F("        vec3 d = lt[%d].xyz - vp;\n        float dist = length(d);\n        l = d / max(dist, 1e-6);\n", b + 3);
                s += F("        att = dist > lt[%d].w ? 0.0 : 1.0 / max(lt[%d].x + lt[%d].y * dist + lt[%d].z * dist * dist, 1e-6);\n", b + 3, b + 5,
                       b + 5, b + 5);
                if (type == 2) {
                    s += F("        float rho = dot(-l, normalize(lt[%d].xyz));\n", b + 4);
                    s += F("        att *= rho > lt[%d].x ? 1.0 : rho <= lt[%d].y ? 0.0 : pow(saturate((rho - lt[%d].y) / (lt[%d].x - lt[%d].y)), lt[%d].w);\n",
                           b + 6, b + 6, b + 6, b + 6, b + 6, b + 4);
                }
            }
            s += F("        la += att * lt[%d].rgb;\n", b + 2);
            s += "        float nl = dot(vn, l);\n";
            s += F("        ld += att * lt[%d].rgb * max(nl, 0.0);\n", b);
            if (f.light & 2) s += F("        if (nl > 0.0) ls += att * lt[%d].rgb * pow(max(dot(vn, normalize(l + eye)), 0.0), mat[4].x);\n", b + 1);
            s += "    }\n";
        }
        s += "    oD0 = vec4(me.rgb + ma.rgb * (amb.rgb + la) + md.rgb * ld, md.a);\n";
        s += (f.light & 2) ? "    oD1 = vec4(ms.rgb * ls, ms.a);\n" : "    oD1 = vec4(0.0);\n";
    } else {
        s += "    oD0 = " + v(3, "vec4(1.0)") + ";\n";
        s += "    oD1 = " + v(4, "vec4(0.0)") + ";\n";
    }
    s += "    oB0 = oD0;\n    oB1 = oD1;\n";
    for (int t = 0; t < 4; t++) {
        uint32_t u = f.tex[t], set = u & 3, gen = (u >> 4) & 7, count = (u >> 8) & 7, size = (u >> 12) & 7;
        std::string in = v(9 + int(set), "vec4(0.0, 0.0, 0.0, 1.0)");
        if (pretransformed || (!gen && !count)) {
            s += F("    oT%d = %s;\n", t, in.c_str());
            continue;
        }
        // generated coordinates are view space; a transform takes the set with 1 after its last element
        std::string c = gen == 1 ? "vec4(vn, 1.0)" : gen == 2 ? "vec4(vp, 1.0)" : gen == 3 ? "vec4(reflect(normalize(vp), vn), 1.0)"
                        : size == 1 ? F("vec4(%s.x, 1.0, 0.0, 0.0)", in.c_str()) : size == 2 ? F("vec4(%s.xy, 1.0, 0.0)", in.c_str())
                        : size == 3 ? F("vec4(%s.xyz, 1.0)", in.c_str()) : in;
        if (!count) {
            s += F("    oT%d = %s;\n", t, c.c_str());
            continue;
        }
        s += F("    {\n        vec4 tc = %s * tm[%d];\n", c.c_str(), t);
        if (u & 0x800) s += F("        oT%d = vec4(tc.xy, tc.z, tc[%u]);\n", t, std::min<uint32_t>(count, 4) - 1);
        else s += F("        oT%d = vec4(tc.xy, %s, 1.0);\n", t, count >= 3 ? "tc.z" : "0.0");
        s += "    }\n";
    }
    s += "    oFog = " + v(5, "vec4(0.0)") + ";\n";
    // D3DRS_POINTSIZE, scaled by the eye distance under D3DRS_POINTSCALEENABLE: Vh * size * sqrt(1 / (A + B d + C d^2))
    if (pretransformed) return s + "    oPts.x = pts.x;\n" + kVsEpilogue + kVsPointSize + kVsReturn + VsMain(shading, motion);
    s += "    float de = length(vp);\n";
    s += "    oPts.x = pts.y != 0.0 ? pts.x * pts.y * inversesqrt(max(ptsk.x + ptsk.y * de + ptsk.z * de * de, 1e-20)) : pts.x;\n";
    s += R"(
    VOut o;
)";
    if (motion) s += "    o.mcur = cp;\n    o.mprev = mcp;\n";
    s += R"(
    // like the pretransformed ones, target sized passes end half a console pixel short of the far edges
    vec2 sp = (vec2(cp.x, -cp.y) / cp.w + 1.0) * 0.5 * surf.xy;
    if (surf.w == 0.0 && abs(sp.x - (surf.x - 0.5)) < 1e-3) cp.x = cp.w;
    if (surf.w == 0.0 && abs(sp.y - (surf.y - 0.5)) < 1e-3) cp.y = -cp.w;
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
    if (shading) s += "    o.x0 = vec4(vp, 1.0);\n    o.x1 = vec4(ip.xyz, 1.0);\n" + std::string(Shading(shading).fixed_vs) + "\n";
    return s + kVsReturn + VsMain(shading, motion);
}

std::string PixelGlsl(const PixelKey& k, bool motion, bool discards) {
    motion = motion && !k.quad;
    // the draw's own picture and its motion in one go, the motion at location 1 (kProjVelMoves: from the position the
    // vertex shader hands on as the picture before had it; kProjVelStill: the value the frame's velocity is cleared
    // to, which leaves the camera's motion to be filled in where it is read)
    const bool moves = (k.proj & kProjVelMoves) && !k.quad && !motion;
    const bool vel = (k.proj & (kProjVelMoves | kProjVelStill)) && !k.quad && !motion;
    const std::vector<Field> fields = Fields(k.shading != 0, motion || moves);
    std::string s = Common(k.shading, motion || moves);
    s += PsHelpers();
    bool soft = k.shading && Shading(k.shading).soft;
    if (soft) s += kPsSoftAlphaTest;
    for (int i = 0; i < 4; i++) {
        const TexInfo& t = k.tex[i];
        const char* type = t.kind == kTex3D ? "texture3D" : t.kind == kTexCube ? "textureCube" : "texture2D";
        s += F("layout(TEXB(%d)) uniform %s tex%d;\nlayout(SMPB(%d)) uniform %s smp%d;\n", i, t.shadow ? "texture2D" : type, i, i,
               t.shadow ? "samplerShadow" : "sampler", i);
        if (t.kind == kTex2D && !t.shadow && (t.flags & kTexWide)) s += SpreadTap(i);
    }
    s += Varyings(fields, "in", "v_");
    s += motion ? "layout(location = 0) out vec2 frag;\n" : "layout(location = 0) out vec4 frag;\n";
    if (vel) s += "layout(location = 1) out vec2 velocity;\n";
    s += "vec4 shade(VOut i, bool front) {\n";
    s += "    vec4 tc0 = i.tc0, tc1 = i.tc1, tc2 = i.tc2, tc3 = i.tc3;\n";
    // a point sprite's corners from the point coordinate, where no geometry shader set them (PointGlsl); ptsk.w is set
    // for points alone. On the locals: a variant's edits of the coordinates (QuadGlsl's unstretch) find the
    // line above alone
    if (k.proj & kProjPointSprite)
        s += "    if (ptsk.w == 1.0) tc3 = vec4(gl_PointCoord, 0.0, 1.0);\n"
             "    if (ptsk.w == 2.0) tc0 = vec4(gl_PointCoord, 0.0, 1.0);\n";
    s += k.two_sided ? "    vec4 v0 = front ? i.d0 : i.b0, v1 = front ? i.d1 : i.b1;\n" : "    vec4 v0 = i.d0, v1 = i.d1;\n";
    s += "    if (misc.w == 0.0) v1 = vec4(0.0, 0.0, 0.0, 1.0);\n";
    s += "    vec4 fogin = vec4(fogcolor.rgb, saturate(i.fogamt));\n";
    // the tint: the fixed function's blend by fogin keeps the color, the programmable final combiner is Unfogged
    if (k.fog_tint) s += k.fog_tint == 2 ? "    float fogt = 1.0 - fogin.a;\n    fogin.a = 1.0;\n" : "    float fogt = fogin.a;\n    fogin.a = 1.0;\n";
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
            if (fetch && ((k.alphakill >> i) & 1)) body += F("if (t%d.a == 0.0) discard;\n", i);
        }
        body += pre;
        uint32_t mode0 = k.tex_modes & 0x1F;
        std::string combiners = F("vec4 r0 = vec4(0.0, 0.0, 0.0, %s), r1 = vec4(0.0);\n", mode0 ? "t0.a" : "1.0");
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
            combiners += "vec4 outc;\n";
            combiners += "outc.rgb = " + D + " + mix(" + C + ", " + B + ", " + A + ");\n";
            combiners += "outc.a = " + G + ";\n";
        } else {
            combiners += "vec4 outc = vec4(mix(fogin.rgb, r0.rgb, fogin.a), r0.a);\n";
        }
        body += combiners;
        if ((k.tex[0].flags & kTexDepthBytes) && (k.tex_modes & 0x1F) == 1 && !k.shading)
            body += DepthSpread(k.tex[0], combiners);
    } else {
        body += pre;
        body += "vec4 cur = v0, tmp = vec4(0.0);\n";
        for (int i = 0; i < 4; i++) {
            const uint32_t* f = k.ff[i];
            if (f[0] <= 1) break;
            const TexInfo& t = k.tex[i];
            std::string norm = (t.rect ? F(" / texsize[%d].xy", i) : "") + F(" + texsize[%d].zw", i);
            std::string uv = (k.proj >> i) & 1 ? F("(tc%d.xy / tc%d.w)%s", i, i, norm.c_str()) : F("tc%d.xy%s", i, norm.c_str());
            std::string cube;
            if (t.shadow)
                body += F("vec4 t%d = shadow(tex%d, smp%d, (tc%d.xy / tc%d.w)%s, tc%d.z / tc%d.w, %d, i.pos.xy, texsize[%d].xy);\n", i, i,
                          i, i, i, norm.c_str(), i, i, t.shadow, i);
            else if (t.kind == kTex2D && (t.flags & kTexWide))
                body += F("vec4 t%d = spreadtap%d(%s, spread[%d], %s);\n", i, i, uv.c_str(), i, Hooks().ReadScale(t).c_str());
            else if (t.kind == kTex2D) body += F("vec4 t%d = %s;\n", i, StageSample(t, i, uv).c_str());
            else if (t.kind == kTexCube && !(cube = Hooks().Cube(t, i, F("tc%d.xyz", i))).empty()) body += F("vec4 t%d = %s;\n", i, cube.c_str());
            else if (t.kind) body += F("vec4 t%d = %s;\n", i, StageSample(t, i, F("tc%d.xyz", i)).c_str());
            else body += F("vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
            body += Unoffset(t, i);
            body += Hooks().Fetched(t, i);
            if ((k.alphakill >> i) & 1) body += F("if (t%d.a == 0.0) discard;\n", i);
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
            body += F("{ vec3 c3 = vec3(saturate(%s)); float c1 = saturate(%s); %s = vec4(c3, c1); }\n", rgb.c_str(), a.c_str(), dst);
        }
        body += "cur.rgb = saturate(cur.rgb + v1.rgb);\n";
        body += "vec4 outc = vec4(mix(fogin.rgb, cur.rgb, fogin.a), cur.a);\n";
    }
    if (k.fog_tint) body += "outc.rgb = fogtint(outc.rgb, fogt);\n";
    if (k.shading && *Shading(k.shading).post)
        body += std::string(Shading(k.shading).post) + "\n";
    body += soft ? "outc.a = softalphatest(outc.a);\n" : "alphatest(outc.a);\n";
    if (k.depth_pass && k.depth_pass != kDepthPassAlphaOnly)
        body += F("if (outc.a < %g) discard;\n", std::bit_cast<float>(k.depth_pass));
    body += Hooks().Output() + "return outc;\n}\n";
    s += body;
    // the pixel stage's main reads the varyings into the VOut the shading works on
    s += "void main() {\n    VOut i;\n    i.pos = gl_FragCoord;\n" + ReadVaryings(fields, "v_", "i");
    if (motion) {
        // the motion pass: the draw's shading for its discards alone (none when the depth test does their work), then
        // where the pixel was in the picture before, in UV units from where it is now (y down)
        s += discards ? "    shade(i, gl_FrontFacing);\n" : "";
        s += "    vec2 now = i.mcur.xy / i.mcur.w, before = i.mprev.xy / i.mprev.w;\n"
             "    frag = (before - now) * vec2(0.5, -0.5);\n}\n";
    } else if (vel) {
        // after the shading, whose discards leave the pixel's motion where it was; where the pixel was in the picture
        // before, as the motion pass has it (the same units, y down)
        s += "    frag = shade(i, gl_FrontFacing);\n";
        s += moves ? "    vec2 now = i.mcur.xy / i.mcur.w, before = i.mprev.xy / i.mprev.w;\n"
                     "    velocity = (before - now) * vec2(0.5, -0.5);\n}\n"
                   : "    velocity = vec2(65504.0);\n}\n";
    } else {
        s += "    frag = shade(i, gl_FrontFacing);\n}\n";
    }
    return k.quad ? QuadGlsl(std::move(s)) : s;
}

// the vertex shader hands on the pixel position as drawn and as pulled (e), the pixel shader takes the stretch back out
std::string QuadGlsl(std::string s) {
    auto sub = [&](const char* at, const char* before, const char* after) {
        size_t p = s.find(at);
        if (p != std::string::npos) s.replace(p, std::strlen(at), std::string(before) + at + after);
    };
    // noperspective: interpolated across the screen, as the console's pixel positions are
    sub("//VBODY\n", "layout(location = 15) noperspective out vec4 v_e;\n", "");
    sub("    if (surf.w == 0.0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;\n", "    v_e.xy = p.xy;\n", "");
    sub("    if (surf.w == 0.0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;\n", "", "    v_e.zw = p.xy;\n");
    sub("    o.pos = cp;\n", "    v_e = vec4(sp, (vec2(cp.x, -cp.y) / cp.w + 1.0) * 0.5 * surf.xy);\n", "");
    sub("vec4 shade(VOut i, bool front", R"(layout(location = 15) noperspective in vec4 v_e;
vec4 unstretch(vec4 t, vec4 e) {
    vec2 d = e.zw - e.xy, g = vec2(dFdx(e.x), dFdy(e.y));
    return t + (d.x != 0.0 ? d.x / g.x * dFdx(t) : vec4(0.0)) + (d.y != 0.0 ? d.y / g.y * dFdy(t) : vec4(0.0));
}
)", "");
    for (int i = 0; i < 4; i++) sub(F("i.tc%d", i).c_str(), "unstretch(", ", v_e)");
    return s;
}

// a point covers a square of its size in console pixels, more host pixels on an upscaled target: drawn as a quad of that
// size. A point sprite also spans stage 3's coordinates from 0, 0 at the top left to 1, 1, as the console's do, or stage
// 0's for the fixed function, which samples stage 3's texture there (SpriteStage).
std::string PointGlsl() {
    const std::vector<Field> fields = Fields(false, false);
    std::string s = Common();
    s += "layout(points) in;\nlayout(triangle_strip, max_vertices = 4) out;\n";
    s += Varyings(fields, "in", "v_", "[]");
    s += Varyings(fields, "out", "g_");
    s += R"(void main() {
    vec4 at = gl_in[0].gl_Position;
    float size = max(clamp(v_psize[0], pts.z, pts.w), 1.0);
    vec2 half_size = size * at.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    // a target is read half a host pixel back (ptpx.xy host pixels per console pixel): left and top reach that far
    vec2 back = (0.5 - 1e-3) * 2.0 * at.w / surf.xy / ptpx.xy;
    for (int k = 0; k < 4; k++) {
        gl_Position = at;
        gl_Position.x += (k & 1) != 0 ? half_size.x : -half_size.x - back.x;
        gl_Position.y += (k & 2) != 0 ? -half_size.y : half_size.y + back.y;
)";
    for (const Field& f : fields) s += F("        g_%s = v_%s[0];\n", f.name, f.name);
    s += R"(        vec4 corner = vec4(float(k & 1), float((k >> 1) & 1), 0.0, 1.0);
        if (ptsk.w == 1.0) g_tc3 = corner;
        if (ptsk.w == 2.0) g_tc0 = corner;
        EmitVertex();
    }
    EndPrimitive();
}
)";
    return s;
}

namespace {

// the textures a tessellated draw's shading reads, as the pixel shader names them
std::string TessTextures() {
    std::string s;
    for (int i = 0; i < 4; i++) s += F("layout(TEXB(%d)) uniform texture2D tex%d;\nlayout(SMPB(%d)) uniform sampler smp%d;\n", i, i, i, i);
    return s;
}

// the corners' values blended by the weights b, what the domain shader starts from (p the corners, o the result)
std::string TessBlend(uint32_t shading) {
    std::string s = "#define BLEND(n) o.n = p[0].n * b.x + p[1].n * b.y + p[2].n * b.z;\n    BLEND(pos)";
    for (const Field& f : Fields(shading != 0, false)) s += F(" BLEND(%s)", f.name);
    return s + "\n";
}

}  // namespace

// The edge factors depend on an edge's two ends alone, so triangles sharing one split it alike and leave no cracks; an
// edge reaching behind the eye takes the most. fractional_odd partitioning grows the pieces smoothly as an edge nears.
// A triangle wholly off one side of the screen, a quarter of it past the edge, is dropped, and one with two corners
// alike, the turns that join a strip's rows: its points lie on a line, which tess may bend into a curve, and the
// pieces between them would stand up from it as a sliver. The winding of what the tessellator makes is its own:
// KeyRasterizer culls no patches. One source for both stages: the control stage "hs", the evaluation stage "ds"
std::string TessGlsl(uint32_t shading) {
    const std::vector<Field> fields = Fields(shading != 0, false);
    std::string s = Common(shading) + kVsHelpers;
    s += "#if defined(XBE_STAGE_HS)\nlayout(vertices = 3) out;\n";
    s += Varyings(fields, "in", "v_", "[]");
    s += Varyings(fields, "out", "t_", "[]");
    s += R"(float EdgeFactor(vec4 a, vec4 b) {
    if (a.w <= 1e-3 || b.w <= 1e-3) return 16.0;
    return clamp(length((a.xy / a.w - b.xy / b.w) * surf.xy * 0.5) / 6.0, 1.0, 16.0);
}
void main() {
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
)";
    for (const Field& f : fields) s += F("    t_%s[gl_InvocationID] = v_%s[gl_InvocationID];\n", f.name, f.name);
    s += R"(    if (gl_InvocationID == 0) {
        vec4 p0 = gl_in[0].gl_Position, p1 = gl_in[1].gl_Position, p2 = gl_in[2].gl_Position;
        vec3 x = vec3(p0.x, p1.x, p2.x), y = vec3(p0.y, p1.y, p2.y);
        vec3 w = vec3(p0.w, p1.w, p2.w) * 1.25;
        bool off = all(greaterThan(w, vec3(0.0))) && (all(greaterThan(x, w)) || all(lessThan(x, -w)) || all(greaterThan(y, w)) || all(lessThan(y, -w)));
        off = off || all(lessThanEqual(w, vec3(0.0)));  // wholly behind the eye: nothing of it is seen (a corner at w <= 0 is not culled alone, it crosses the near plane)
        off = off || p0 == p1 || p1 == p2 || p2 == p0;
        float e0 = off ? 0.0 : EdgeFactor(p1, p2);
        float e1 = off ? 0.0 : EdgeFactor(p2, p0);
        float e2 = off ? 0.0 : EdgeFactor(p0, p1);
        gl_TessLevelOuter[0] = e0;
        gl_TessLevelOuter[1] = e1;
        gl_TessLevelOuter[2] = e2;
        gl_TessLevelInner[0] = max(e0, max(e1, e2));
    }
}
#elif defined(XBE_STAGE_DS)
layout(triangles, fractional_odd_spacing, cw) in;
)";
    s += TessTextures();
    s += Varyings(fields, "in", "t_", "[]");
    s += Varyings(fields, "out", "v_");
    s += "void main() {\n    VOut p[3];\n";
    for (int k = 0; k < 3; k++) {
        s += F("    p[%d].pos = gl_in[%d].gl_Position;\n", k, k);
        for (const Field& f : fields) s += F("    p[%d].%s = t_%s[%d];\n", k, f.name, f.name, k);
    }
    s += "    vec3 b = gl_TessCoord;\n    VOut o;\n" + TessBlend(shading);
    if (shading) s += std::string(Shading(shading).tess) + "\n";
    s += "    gl_Position = o.pos;\n";
    for (const Field& f : fields) s += F("    v_%s = o.%s;\n", f.name, f.name);
    return s + "}\n#endif\n";
}

// Tessellation on a GPU API with no tessellation stage that suits (Metal's wants compute factors and another function
// kind): the vertex shader runs over the draw's vertices into a buffer (TessCaptureGlsl, rasterization off), then a
// second vertex shader draws every triangle as a grid of N by N pieces (TessDomainGlsl): each vertex of it reads its
// triangle's three corners, blends them as the domain shader does and runs the program's tess code. The grid is as
// fine everywhere (the draw's N, set by the caller) rather than by screen size, which costs vertices but leaves no
// cracks between triangles; an edge is blended in its corners' order of index, so neighbours get the same points.
static const char* const kCornerStruct = R"(
struct Corner {
    vec4 pos, d0, d1, b0, b1, tc0, tc1, tc2, tc3;
    vec4 fp;  // fogamt, psize
    vec4 x0, x1;
};
)";

std::string TessCaptureGlsl(std::string vs) {
    const size_t at = vs.find(kVsMainMark);
    if (at == std::string::npos) return {};
    vs.erase(at);
    vs += kCornerStruct;
    vs += "layout(SBUF(8)) buffer Corners { Corner corners[]; };\n";
    // no output, so SPIRV-Cross writes a vertex function returning void, which a pipeline without rasterization takes
    // (a position from one left Metal without the capture's pipeline, and the water undrawn)
    vs += R"(void main() {
    VIn i = LoadInputs();
    VOut o = vsbody(i);
    Corner c;
    c.pos = o.pos; c.d0 = o.d0; c.d1 = o.d1; c.b0 = o.b0; c.b1 = o.b1;
    c.tc0 = o.tc0; c.tc1 = o.tc1; c.tc2 = o.tc2; c.tc3 = o.tc3;
    c.fp = vec4(o.fogamt, o.psize, 0.0, 0.0);
    c.x0 = vec4(0.0); c.x1 = vec4(0.0);
)";
    if (vs.find("    vec4 x0;\n") != std::string::npos) vs += "    c.x0 = o.x0; c.x1 = o.x1;\n";
    vs += "    corners[gl_VertexIndex] = c;\n}\n";
    return vs;
}

std::string TessDomainGlsl(uint32_t shading) {
    const std::vector<Field> fields = Fields(shading != 0, false);
    std::string s = Common(shading) + kVsHelpers + TessTextures() + kCornerStruct + R"(
// x: pieces a side, y: the indices' kind (0 none, 1 16 bit, 2 32 bit), z: the draw's base vertex
layout(CBUF(10)) uniform TP { ivec4 tp; };
layout(SBUF(8)) readonly buffer Corners { Corner corners[]; };
layout(SBUF(9)) readonly buffer Indices { uint indices[]; };
uint VertexOf(uint n) {
    uint v = n;
    if (tp.y == 1) {
        uint w = indices[n >> 1];
        v = (n & 1u) != 0u ? (w >> 16) : (w & 0xFFFFu);
    } else if (tp.y == 2) {
        v = indices[n];
    }
    return uint(int(v) + tp.z);
}
VOut Fetch(uint v) {
    Corner c = corners[v];
    VOut o;
    o.pos = c.pos; o.d0 = c.d0; o.d1 = c.d1; o.b0 = c.b0; o.b1 = c.b1;
    o.tc0 = c.tc0; o.tc1 = c.tc1; o.tc2 = c.tc2; o.tc3 = c.tc3;
    o.fogamt = c.fp.x; o.psize = c.fp.y;
)";
    if (shading) s += "    o.x0 = c.x0; o.x1 = c.x1;\n";
    s += "    return o;\n}\n";
    s += Varyings(fields, "out", "v_");
    s += R"(void main() {
    uint vid = uint(gl_VertexIndex), tri = uint(gl_InstanceIndex);
    int tz_N = tp.x;
    uint tz_ids[3] = uint[3](VertexOf(tri * 3u), VertexOf(tri * 3u + 1u), VertexOf(tri * 3u + 2u));
    // the corners in the order of their indices
    uvec3 tz_order = uvec3(0u, 1u, 2u);
    if (tz_ids[tz_order.y] < tz_ids[tz_order.x]) tz_order.xy = tz_order.yx;
    if (tz_ids[tz_order.z] < tz_ids[tz_order.y]) tz_order.yz = tz_order.zy;
    if (tz_ids[tz_order.y] < tz_ids[tz_order.x]) tz_order.xy = tz_order.yx;
    VOut p[3] = VOut[3](Fetch(tz_ids[tz_order.x]), Fetch(tz_ids[tz_order.y]), Fetch(tz_ids[tz_order.z]));
    // a triangle wholly off one side of the screen, a quarter of it past the edge, is not drawn: its corners alike
    vec3 tz_cx = vec3(p[0].pos.x, p[1].pos.x, p[2].pos.x), tz_cy = vec3(p[0].pos.y, p[1].pos.y, p[2].pos.y);
    vec3 tz_cw = vec3(p[0].pos.w, p[1].pos.w, p[2].pos.w) * 1.25;
    bool tz_off = all(greaterThan(tz_cw, vec3(0.0))) && (all(greaterThan(tz_cx, tz_cw)) || all(lessThan(tz_cx, -tz_cw)) || all(greaterThan(tz_cy, tz_cw)) || all(lessThan(tz_cy, -tz_cw)));
    // the piece, and which of its corners this vertex is
    int tz_piece = int(vid / 3u), tz_corner = int(vid % 3u);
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
    float tz_w[3] = float[3](float(tz_N - tz_i - tz_j) / float(tz_N), float(tz_i) / float(tz_N), float(tz_j) / float(tz_N));
    vec3 b = vec3(tz_w[tz_order.x], tz_w[tz_order.y], tz_w[tz_order.z]);
    if (tz_off) b = vec3(1.0, 0.0, 0.0);
    VOut o;
)" + TessBlend(shading) + "    if (!tz_off) {\n";
    if (shading) s += std::string(Shading(shading).tess) + "\n";
    s += "    }\n    gl_Position = o.pos;\n";
    for (const Field& f : fields) s += F("    v_%s = o.%s;\n", f.name, f.name);
    return s + "}\n";
}

}  // namespace gpu
