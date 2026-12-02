// The Heist's Berri (BeriMatrix, model 151) runs with her arms up as if holding a rifle at the bank's entrance, where
// she has no gun: her model has one run clip, characters\berimatrix\run (0.8 s, 49 frames), made for the bank inside,
// where she carries her guns. The original does the same. In BankEntrance (57), BankEntranceAtNight (74) and the
// vault's ante-room BankEnd (58, no guns of hers either, whatever its package holds), her
// arms in that clip are replaced by those of her own walk (characters\berimatrix\walk, 1.333 s, 81 frames, the same
// 52-bone skeleton, no gun), taken at the same point of the stride, so they swing with her legs.
//
// 0x3CD5A0 (esi an animation instance) samples a clip into the instance's local pose: [inst] the clip, [inst+4] the
// pose, one track per bone of [inst+0x168] floats (quaternion xyzw, then position and scale), [inst+0xCC] the time
// as a fraction of the clip. After the codec's sampler (call at 0x3CD679) and before 0x3CD710 swaps the left and
// right tracks of a mirrored instance ([inst+0xEC] == 1), the arms are copied in from the walk, sampled by running
// 0x3CD5A0 itself on a copy of the instance with the walk clip and a pose of its own.
//
// The clips are found by name in the resource table at 0x84D458 (0x61ED0: 0x65 buckets of 8 bytes from +8, chain
// nodes at resource + 0x10, the next at [node+4], the name at [resource+8], the clip at [resource+0x18] once
// [resource+4], a load's status, is clear). Walked here rather than through 0x61ED0, which adds what it can't find.
//
// Which point of the walk's stride matches a point of the run's is measured once per pair of clips: the hips'
// (bones 4 and 5) left-right difference over the cycle, against the walk's at the same fraction and half a cycle on.
// The walk's swing is then exaggerated about its average (kSwing), a run's being wider,
// and the elbows bent further (kElbowDegrees) about the hinge the run's own forearms turn on.
// The gains and turns were set by eye.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <strings.h>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

using kernel::R32;

constexpr uint32_t kLevel = 0x7FA1F8, kBankEntrance = 57, kBankEnd = 58, kBankEntranceAtNight = 74;
constexpr uint32_t kResources = 0x84D458, kBuckets = 0x65;
constexpr uint32_t kSample = 0x3CD5A0;
constexpr uint32_t kInstanceBytes = 0x200, kPoseBytes = 0x4000;
constexpr uint16_t kTracks = 52;
constexpr const char* kRun = "aid\\anim\\characters\\berimatrix\\run\\default.rba";
constexpr const char* kWalk = "aid\\anim\\characters\\berimatrix\\walk\\default.rba";

// both arms from the shoulder: upper arm, forearm, hand, fingers and their tips, thumb and its tip
constexpr uint32_t kArmBones[] = {17, 22, 34, 41, 42, 46, 47, 18, 23, 35, 43, 44, 48, 49};
constexpr uint32_t kHipL = 4, kHipR = 5;

// A walk's swing is small for a run: each joint's turn away from its average over the walk's cycle is scaled by
// a gain each, 1 the walk's swing as it is. Each arm: 17 the upper arm (turning at the shoulder, on the chest 3), 22
// the forearm (at the elbow), 34 the hand (at the wrist, the thumb 42 on it); 18, 23, 35 the other arm's
struct Swing {
    uint32_t bone;
    float gain;
};
constexpr Swing kSwing[] = {{17, 2.2f}, {18, 2.2f}, {22, 1.8f}, {23, 1.8f}};

uint32_t g_instance = 0, g_pose = 0;  // guest scratch
bool g_busy = false;
float g_mean[kTracks][4];  // the walk's average turn of each swung joint over its cycle

// A run's elbows are bent: each forearm is turned further about its elbow's hinge, in the upper arm's frame. Every
// track rests at the identity, the arms out along x, so the hinge lies across the arm (no x); which way across is
// the run's own, whose gun pose bends the elbows hard: the right forearm's average turn less any twist along the
// arm, mirrored for the left (whose gun pose folds it across her body, not at a hinge you'd run with).
// Should that come out empty, the forearm bends towards +z, the model's front (her toes, the chest's front bones).
constexpr uint32_t kForearms[2] = {22, 23};
constexpr float kElbowDegrees = 60;
float g_hinge[2][3];

// A walk swings the arms from the elbow more than the shoulder, and scaling a small turn keeps it small: each upper
// arm also swings forward and back about the model's x (side to side, in the chest's frame) by up to
// kShoulderDegrees, following the walk's own turn about x at that joint (its share of the most it reaches), so in
// time and the same way.
constexpr uint32_t kUpperArms[2] = {17, 18};
constexpr float kShoulderDegrees = 28;
float g_shoulder_most[2];  // the walk's largest turn about x away from its mean, the x of the quaternion

// Last, turns in degrees about the parent's x, then y, then z (the model's axes as the parent has them: every bone
// rests at no turn): the upper arms brought in toward her sides a little
struct Set {
    uint32_t bone;
    float degrees[3];
};
constexpr Set kSet[] = {{17, {0, 0, -10}}, {18, {0, 0, 10}}};

float F32(uint32_t va) { return std::bit_cast<float>(R32(va)); }


constexpr float kRadians = 3.14159265f / 180;

void Mul(const float a[4], const float b[4], float out[4]);

// q's turn from mean about the parent's x: the x of q * mean^-1, its w kept positive
float TurnX(const float q[4], const float mean[4]) {
    const float inv[4] = {-mean[0], -mean[1], -mean[2], mean[3]};
    float d[4];
    Mul(q, inv, d);
    return d[3] < 0 ? -d[0] : d[0];
}


void Mul(const float a[4], const float b[4], float out[4]) {  // xyzw
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

// q's turn from the mean, times gain: mean * (mean^-1 q)^gain
void Exaggerate(const float mean[4], float q[4], float gain) {
    const float inv[4] = {-mean[0], -mean[1], -mean[2], mean[3]};
    float d[4];
    Mul(inv, q, d);
    if (d[3] < 0) d[0] = -d[0], d[1] = -d[1], d[2] = -d[2], d[3] = -d[3];
    const float s = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (s < 1e-6f) return;
    const float half = std::atan2(s, d[3]) * gain;
    const float k = std::sin(half) / s;
    const float e[4] = {d[0] * k, d[1] * k, d[2] * k, std::cos(half)};
    Mul(mean, e, q);
}

uint32_t FindClip(const char* name) {
    for (uint32_t b = 0; b < kBuckets; b++) {
        uint32_t node = R32(kResources + 8 + b * 8);
        for (int guard = 0; node && guard < 4096; guard++, node = R32(node + 4)) {
            const uint32_t r = node - 0x10, s = R32(r + 8);
            if (!s || strcasecmp(reinterpret_cast<const char*>(kernel::g_base + s), name)) continue;
            return R32(r + 4) ? 0 : R32(r + 0x18);
        }
    }
    return 0;
}

// The instance's pose for another clip at a fraction of it, into g_pose; esi is put back by the caller
bool SampleInto(X86Context& ctx, uint32_t instance, uint32_t clip, float at) {
    if (!g_instance) {
        g_instance = mem::AllocHostSystem(kInstanceBytes, 16);
        g_pose = mem::AllocHostSystem(kPoseBytes, 16);
        if (!g_instance || !g_pose) return false;
    }
    const uint32_t floats = R32(instance + 0x168) & 0xFFFF;
    if (floats < 4 || floats * kTracks * 4 + 0x400 > kPoseBytes) return false;
    std::memcpy(kernel::g_base + g_instance, kernel::g_base + instance, kInstanceBytes);
    kernel::W32(g_instance, clip);
    kernel::W32(g_instance + 4, g_pose);
    kernel::W32(g_instance + 0xCC, std::bit_cast<uint32_t>(at - std::floor(at)));
    kernel::W32(g_instance + 0xEC, 0);  // not mirrored: the run's own mirror comes after
    ctx.esi = g_instance;
    kernel::CallGuest(ctx, kSample, nullptr, 0);
    return true;
}

// Half a cycle's offset of the walk against the run, or none: 0 or 0.5, -1 while unmeasured
float MeasureOffset(X86Context& ctx, uint32_t instance, uint32_t run, uint32_t walk) {
    const uint32_t floats = R32(instance + 0x168) & 0xFFFF;
    constexpr int kSteps = 16;
    float run_diff[kSteps][4];
    float forearm[2][4] = {};
    for (int k = 0; k < kSteps; k++) {
        if (!SampleInto(ctx, instance, run, float(k) / kSteps)) return -1;
        for (int c = 0; c < 4; c++)
            run_diff[k][c] = F32(g_pose + (kHipL * floats + c) * 4) - F32(g_pose + (kHipR * floats + c) * 4);
        for (int a = 0; a < 2; a++) {
            float q[4];
            for (int c = 0; c < 4; c++) q[c] = F32(g_pose + (kForearms[a] * floats + c) * 4);
            if (q[3] < 0) q[0] = -q[0], q[1] = -q[1], q[2] = -q[2], q[3] = -q[3];
            for (int c = 0; c < 4; c++) forearm[a][c] += q[c];
        }
    }
    {
        // the right forearm's (the trigger hand's) alone; the left's reaches across her for the barrel
        const float y = forearm[0][1], z = forearm[0][2], n = std::sqrt(y * y + z * z);
        const bool measured = n > 1e-3f * kSteps;
        g_hinge[0][0] = 0;
        g_hinge[0][1] = measured ? y / n : 1.0f;  // the right arm lies along -x
        g_hinge[0][2] = measured ? z / n : 0.0f;
        // the left's mirrored across x = 0: a turn's axis keeps its x and flips the rest
        g_hinge[1][0] = 0, g_hinge[1][1] = -g_hinge[0][1], g_hinge[1][2] = -g_hinge[0][2];
        const float ly = forearm[1][1], lz = forearm[1][2], ln = std::sqrt(ly * ly + lz * lz);
        LOGR("characters: Berri's elbow hinge (0 %.3f %.3f)%s, the run's left (0 %.3f %.3f)", g_hinge[0][1],
             g_hinge[0][2], measured ? "" : ", none in the run", ln > 0 ? ly / ln : 0.0f, ln > 0 ? lz / ln : 0.0f);
    }
    float score[2] = {};
    std::memset(g_mean, 0, sizeof(g_mean));
    float upper[kSteps][2][4];
    for (int o = 0; o < 2; o++) {
        for (int k = 0; k < kSteps; k++) {
            if (!SampleInto(ctx, instance, walk, float(k) / kSteps + 0.5f * float(o))) return -1;
            for (int c = 0; c < 4; c++) {
                const float d = F32(g_pose + (kHipL * floats + c) * 4) - F32(g_pose + (kHipR * floats + c) * 4);
                score[o] += d * run_diff[k][c];
            }
            if (o) continue;  // the mean over the whole cycle is the same either way
            for (int a = 0; a < 2; a++)
                for (int c = 0; c < 4; c++) upper[k][a][c] = F32(g_pose + (kUpperArms[a] * floats + c) * 4);
            for (const Swing& s : kSwing) {
                float q[4], dot = 0;
                for (int c = 0; c < 4; c++) q[c] = F32(g_pose + (s.bone * floats + c) * 4), dot += q[c] * g_mean[s.bone][c];
                for (int c = 0; c < 4; c++) g_mean[s.bone][c] += dot < 0 ? -q[c] : q[c];
            }
        }
    }
    for (const Swing& s : kSwing) {
        float* m = g_mean[s.bone];
        const float n = std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2] + m[3] * m[3]);
        if (n > 1e-6f) m[0] /= n, m[1] /= n, m[2] /= n, m[3] /= n;
        else m[0] = m[1] = m[2] = 0, m[3] = 1;
    }
    for (int a = 0; a < 2; a++) {
        g_shoulder_most[a] = 0;
        for (int k = 0; k < kSteps; k++)
            g_shoulder_most[a] = std::max(g_shoulder_most[a], std::fabs(TurnX(upper[k][a], g_mean[kUpperArms[a]])));
    }
    LOGR("characters: Berri's walk swings her shoulders %.1f / %.1f degrees about x",
         std::asin(std::min(g_shoulder_most[0], 1.0f)) * 2 * 57.29578f,
         std::asin(std::min(g_shoulder_most[1], 1.0f)) * 2 * 57.29578f);
    const float offset = score[1] > score[0] ? 0.5f : 0.0f;
    LOGR("characters: Berri's run takes her walk's arms, half a cycle on %s (hips %.3f / %.3f)",
         offset ? "yes" : "no", score[0], score[1]);
    return offset;
}

// a turn about x, then y, then z (degrees), all in the parent's frame
void Euler(const float deg[3], float q[4]) {
    float r[4] = {0, 0, 0, 1};
    for (int axis = 0; axis < 3; axis++) {
        if (deg[axis] == 0) continue;
        const float h = deg[axis] * kRadians / 2;
        float e[4] = {0, 0, 0, std::cos(h)}, out[4];
        e[axis] = std::sin(h);
        Mul(e, r, out);
        std::memcpy(r, out, sizeof(r));
    }
    std::memcpy(q, r, sizeof(r));
}

void Read4(uint32_t at, float q[4]) {
    for (int c = 0; c < 4; c++) q[c] = F32(at + c * 4);
}
void Write4(uint32_t at, const float q[4]) {
    for (int c = 0; c < 4; c++) kernel::W32(at + c * 4, std::bit_cast<uint32_t>(q[c]));
}

}  // namespace

// [[hook]] at 0x3CD67E (in 0x3CD5A0, esi the instance), the clip sampled, before a mirrored one's swap
void ConkerBerriRunArms(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (g_busy) return;
    const uint32_t level = R32(kLevel);
    if (level != kBankEntrance && level != kBankEnd && level != kBankEntranceAtNight) return;
    const uint32_t instance = ctx.esi, clip = instance ? R32(instance) : 0;
    if (!clip || kernel::G<uint16_t>(clip + 4) != kTracks) return;  // her skeleton's alone in these levels
    const uint32_t run = FindClip(kRun);
    if (!run || run != clip) return;
    const uint32_t walk = FindClip(kWalk);
    if (!walk || kernel::G<uint16_t>(walk + 4) != kTracks) return;

    static uint32_t measured_run = 0, measured_walk = 0;
    static float offset = -1;
    const uint32_t floats = R32(instance + 0x168) & 0xFFFF, pose = R32(instance + 4);
    const uint32_t esi = ctx.esi;
    g_busy = true;
    if (measured_run != run || measured_walk != walk) {
        offset = MeasureOffset(ctx, instance, run, walk);
        measured_run = run, measured_walk = walk;
    }
    const bool sampled = offset >= 0 && SampleInto(ctx, instance, walk, F32(instance + 0xCC) + offset);
    g_busy = false;
    ctx.esi = esi;
    if (!sampled) return;

    float shoulder[2] = {};  // the walk's swing at each shoulder now, -1..1, before it is exaggerated
    for (int a = 0; a < 2; a++) {
        if (g_shoulder_most[a] < 1e-4f) continue;
        float q[4];
        Read4(g_pose + kUpperArms[a] * floats * 4, q);
        shoulder[a] = std::clamp(TurnX(q, g_mean[kUpperArms[a]]) / g_shoulder_most[a], -1.0f, 1.0f);
    }
    for (const Swing& s : kSwing) {
        float q[4];
        Read4(g_pose + s.bone * floats * 4, q);
        Exaggerate(g_mean[s.bone], q, s.gain);
        Write4(g_pose + s.bone * floats * 4, q);
    }
    for (int a = 0; a < 2; a++) {
        const uint32_t at = g_pose + kUpperArms[a] * floats * 4;
        const float h = kShoulderDegrees * kRadians * shoulder[a] / 2;
        const float swing[4] = {std::sin(h), 0, 0, std::cos(h)};
        float q[4], out[4];
        Read4(at, q);
        Mul(swing, q, out);
        Write4(at, out);
    }
    const float half = kElbowDegrees * kRadians / 2, sh = std::sin(half);
    for (int a = 0; a < 2; a++) {
        const uint32_t at = g_pose + kForearms[a] * floats * 4;
        const float bend[4] = {g_hinge[a][0] * sh, g_hinge[a][1] * sh, g_hinge[a][2] * sh, std::cos(half)};
        float q[4], out[4];
        Read4(at, q);
        Mul(bend, q, out);
        Write4(at, out);
    }
    for (uint32_t bone : kArmBones)
        std::memcpy(kernel::g_base + pose + bone * floats * 4, kernel::g_base + g_pose + bone * floats * 4, floats * 4);

    for (const Set& set : kSet) {  // last, on top of it all
        float e[4], q[4], out[4];
        Euler(set.degrees, e);
        Read4(pose + set.bone * floats * 4, q);
        Mul(e, q, out);
        Write4(pose + set.bone * floats * 4, out);
    }
}
