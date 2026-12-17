// A multiplayer match's "grenade nearby" indicator (settings.toml grenade_alert, the Multiplayer tab): around the centre
// of each view, a grenade icon (the HUD art's MPgrenade.svg) in the direction of every live grenade within kNear of
// that view's player, an arrow past it pointing the way, its colour from amber to red as it comes closer, and for a
// timed grenade an arc of the fuse left, blinking faster as it runs out.
//
// A thrown grenade is a record of the character table at [0x84A5F8] (0x6D0 bytes, 0x80 of them), made by 0x30AF80
// from the "Grenade" descriptor 0x747890 (kind 0xE at +0x64) when the throw's animation lets go (0x30AF00, queued by
// 0x31FCD0 for weapons 0x5D..0x64), on every machine (a peer's copy when its throw message comes, [W+0x314]):
//   +0x68   the model, an index into the names at 0x6A58F0: 0x301180 is the game's own grenade test (eax the model):
//           MPGrenade 0x1B, StickGrenade 0x7E, MPStun 0xC7, MPSmoke 0xC8, MPNapalm 0xC9, M16_rifle_grenade 0xCB,
//           MPMag 0xE3, GrenadeInsect 0xE4, MPgas 0xE5, GrenadeSticky 0xE6, GrenadeTrigger 0xE7, the
//           Van_Helsing_crossbow_fire_brand 0x121 and the WWII ones 0x123..0x128. The fire brand isn't shown
//   +0x78   its position, three floats
//   +0x43D  its state byte: 6 once it goes off
//   +0x52C  the fuse left in ticks ([0x7F9F5C] a second): 4 s less what the thrower held it for (the held count
//           [W+0x2C6] counts down from 4 s); the napalm's 15 s
//   +0x530  0 timed, 1 goes off where it lands (the napalm's), 2 held to a player (0x315260 finds one), 3 now
// Its tick is 0x2DDB60 (esi the record, from the thrown record's update 0x2DA170), which counts the fuse down by the
// frame's ticks [0x7FA20C] and sets the state to 6 at 0; in a match it also warns the bots within 900 of it (300 while
// it is held to a player) through 0x376550: kNear is that 900. The hook below publishes each grenade there, with the
// views' players and cameras of the moment.
//
// A view's player is the camera record's +0x3E0 whose +0x2A8 byte is the view (the table at [0x8470DC], 0x770 bytes
// each); its camera the view matrix at [0x84A13C] + view * 0x2B0 + 0x100 (rows: out = row . (p, 1)) and the
// projection at +0xC0, whose x row says which way camera x runs on screen and whose w row which way the camera looks.
// The views ([0x84A144] + 1) split the screen in halves, top then bottom, or quarters, left to right then down.
//
// XBE_GRENADE_TRACE=1 logs each grenade seen (model, mode, fuse, distance, angle) about twice a second.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "common/explosions.h"
#include "common/grenade_alert.h"
#include "core/diag.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

bool grenade_alert::g_enabled = true;

namespace {

using kernel::G;

constexpr uint32_t kMatchFlag = 0x7819D5;
constexpr uint32_t kRecords = 0x84A5F8, kRecordSize = 0x6D0, kRecordCount = 0x80;
constexpr uint32_t kKind = 0x64, kKindThrown = 0xE, kModel = 0x68, kPos = 0x78, kHealth = 0x3AE;
constexpr uint32_t kState = 0x43D, kStateGone = 6, kFuse = 0x52C, kMode = 0x530;
constexpr uint32_t kTicksPerSecond = 0x7F9F5C;
constexpr uint32_t kViewsLess1 = 0x84A144;
constexpr uint32_t kCameras = 0x8470DC, kCameraSize = 0x770, kCameraPlayer = 0x3E0, kCameraView = 0x2A8;
constexpr uint32_t kViews = 0x84A13C, kViewSize = 0x2B0, kViewMatrix = 0x100, kProjection = 0xC0;
constexpr float kNear = 900.0f;      // the game's own bot warning radius (0x2DDB60)
constexpr float kFade = 150.0f;      // fades in over the last of it
constexpr float kFuseSeconds = 4.0f; // a full fuse
constexpr int kMaxViews = 4;

bool Tracing() {
    static const bool on = [] {
        const char* e = diag::Env("XBE_GRENADE_TRACE");
        return e && *e && *e != '0';
    }();
    return on;
}

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// 0x301180's models, less the crossbow's fire brand
bool GrenadeModel(uint32_t model) {
    switch (model) {
    case 0x1B: case 0x7E: case 0xC7: case 0xC8: case 0xC9: case 0xCB:
    case 0xE3: case 0xE4: case 0xE5: case 0xE6: case 0xE7:
    case 0x123: case 0x124: case 0x125: case 0x126: case 0x127: case 0x128:
        return true;
    default:
        return false;
    }
}

struct View {
    bool valid = false;
    float pos[3] = {};      // the view's player
    float right[4] = {};    // camera-space x row of the view matrix, signed so + is screen right
    float forward[4] = {};  // camera-space z row, signed so + is ahead
};

struct Grenade {
    double at = 0;  // host seconds when its tick last ran
    uint32_t model = 0, mode = 0;
    float pos[3] = {};
    float fuse = 0;  // seconds left
};

// what Draw shows, from the game thread
struct Shown {
    std::mutex lock;
    uint32_t views = 1;
    View view[kMaxViews];
    std::unordered_map<uint32_t, Grenade> grenades;  // by record
} g_shown;

float GetF(uint32_t a) { return G<float>(a); }

View ReadView(uint32_t index) {
    View v;
    const uint32_t cams = kernel::R32(kCameras), views = kernel::R32(kViews);
    if (!cams || !views) return v;
    uint32_t player = 0;
    for (uint32_t i = 0; i < 4 && !player; i++) {
        const uint32_t cam = cams + i * kCameraSize;
        if (kernel::R32(cam + kCameraPlayer) && G<uint8_t>(cam + kCameraView) == index)
            player = kernel::R32(cam + kCameraPlayer);
    }
    if (!player || G<int16_t>(player + kHealth) <= 0) return v;
    for (int i = 0; i < 3; i++) v.pos[i] = GetF(player + kPos + 4 * i);
    const uint32_t m = views + index * kViewSize + kViewMatrix, p = views + index * kViewSize + kProjection;
    // the projection's x row: its x term's sign says whether camera x runs right; its w row's z term which way the
    // camera looks (+1 a left-handed view looking down +z, -1 a right-handed one down -z)
    const float px = GetF(p + 0), pw = GetF(p + 3 * 16 + 2 * 4);
    const float sx = px < 0 ? -1.0f : 1.0f, sz = pw < 0 ? -1.0f : 1.0f;
    for (int j = 0; j < 4; j++) {
        v.right[j] = sx * GetF(m + 0 * 16 + 4 * j);
        v.forward[j] = sz * GetF(m + 2 * 16 + 4 * j);
    }
    v.valid = std::isfinite(v.pos[0]) && std::isfinite(v.forward[3]) && std::isfinite(v.right[3]);
    return v;
}

float Dot(const float row[4], const float p[3]) { return row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3]; }

}  // namespace

// the thrown record's tick (esi the record): publish it once it has run
X86_EXTERN_FUNC(__imp__sub_002DDB60);
X86_FUNC(sub_002DDB60) {
    const uint32_t rec = ctx.esi;
    __imp__sub_002DDB60(ctx, base);
    if (!(grenade_alert::g_enabled || explosions::g_on || Tracing()) || !G<uint8_t>(kMatchFlag) || !rec) return;
    const uint32_t table = kernel::R32(kRecords);
    if (rec < table || rec >= table + kRecordCount * kRecordSize || (rec - table) % kRecordSize) return;
    const uint32_t model = kernel::R32(rec + kModel);
    if (kernel::R32(rec + kKind) != kKindThrown || !GrenadeModel(model)) return;
    const double now = Now();
    const bool gone = G<uint8_t>(rec + kState) == kStateGone || kernel::R32(rec + kMode) == 3;

    std::lock_guard lock(g_shown.lock);
    if (gone) {
        // the tick it went off on, for the explosions' effect of its kind (explosions.cpp)
        if (g_shown.grenades.erase(rec) && explosions::g_on) {
            float pos[3];
            for (int i = 0; i < 3; i++) pos[i] = GetF(rec + kPos + 4 * i);
            explosions::GrenadeWentOff(model, pos);
        }
        return;
    }
    const uint32_t views = std::min<uint32_t>(kernel::R32(kViewsLess1) + 1, kMaxViews);
    g_shown.views = views;
    for (uint32_t i = 0; i < views; i++) g_shown.view[i] = ReadView(i);
    Grenade& g = g_shown.grenades[rec];
    g.at = now;
    g.model = model;
    g.mode = kernel::R32(rec + kMode);
    for (int i = 0; i < 3; i++) g.pos[i] = GetF(rec + kPos + 4 * i);
    const float tps = GetF(kTicksPerSecond);
    g.fuse = float(int32_t(kernel::R32(rec + kFuse))) / (tps > 1.0f ? tps : 60.0f);

    if (Tracing()) {
        static double last = 0;
        if (now - last >= 0.5) {
            last = now;
            const View& v = g_shown.view[0];
            const float d[3] = {g.pos[0] - v.pos[0], g.pos[1] - v.pos[1], g.pos[2] - v.pos[2]};
            const float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            const float s = Dot(v.right, g.pos), f = Dot(v.forward, g.pos);
            LOGR("grenade: record %u model %#x mode %u state %u fuse %.2f s at (%.0f %.0f %.0f); view 0 of %u %s, "
                 "player (%.0f %.0f %.0f) distance %.0f, camera right %.0f ahead %.0f, angle %.0f deg",
                 (rec - table) / kRecordSize, model, g.mode, G<uint8_t>(rec + kState), g.fuse, g.pos[0], g.pos[1],
                 g.pos[2], views, v.valid ? "seen" : "none", v.pos[0], v.pos[1], v.pos[2], dist, s, f,
                 std::atan2(s, f) * 57.29578f);
        }
    }
}

#if __has_include(<imgui.h>) && !defined(XBE_HEADLESS)

#include <imgui.h>

#include <imgui_internal.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "common/display.h"
#include "common/hud_art.h"
#include "common/photo.h"

namespace {

// the HUD art's grenade (src/conker/common/hud_art/svg/globaleffects/modeIcons/MPgrenade.svg, white), rasterized by the
// build (tools/graphics/hud_art.py) and shrunk here to kSprite texels a side by averaging, as an ImGui texture that the backend
// uploads; drawn tinted, ImGui multiplying its texels by the vertex colour. Made again if a renderer change dropped it
constexpr int kSprite = 128;
ImTextureData* GrenadeSprite() {
    static ImTextureData* tex = nullptr;
    static std::vector<uint8_t> texels;  // kSprite x kSprite RGBA, empty if the picture is missing
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::vector<uint8_t> big;
        uint32_t w = 0, h = 0;
        if (hud_art::Picture("globaleffects\\modeIcons\\MPgrenade", big, w, h) && w >= kSprite && h >= kSprite) {
            texels.assign(size_t(kSprite) * kSprite * 4, 0);
            const uint32_t fx = w / kSprite, fy = h / kSprite;
            for (int y = 0; y < kSprite; y++)
                for (int x = 0; x < kSprite; x++) {
                    uint32_t sum[4] = {};
                    for (uint32_t v = 0; v < fy; v++)
                        for (uint32_t u = 0; u < fx; u++) {
                            const uint8_t* t = &big[((size_t(y) * fy + v) * w + size_t(x) * fx + u) * 4];
                            for (int c = 0; c < 4; c++) sum[c] += t[c];
                        }
                    for (int c = 0; c < 4; c++) texels[(size_t(y) * kSprite + x) * 4 + c] = uint8_t(sum[c] / (fx * fy));
                }
        }
        if (!texels.empty()) {
            tex = IM_NEW(ImTextureData)();
            ImGui::RegisterUserTexture(tex);
        }
    }
    if (!tex) return nullptr;
    if (tex->Status == ImTextureStatus_Destroyed) {
        tex->Create(ImTextureFormat_RGBA32, kSprite, kSprite);
        std::memcpy(tex->GetPixels(), texels.data(), texels.size());
    }
    return tex;
}

}  // namespace

void grenade_alert::Draw() {
    if (!g_enabled || display::HudHidden() || photo::Active()) return;
    const double now = Now();
    uint32_t views;
    View view[kMaxViews];
    std::vector<Grenade> grenades;
    {
        std::lock_guard lock(g_shown.lock);
        // a grenade whose tick stopped (gone, the level over, the game paused) drops out
        for (auto it = g_shown.grenades.begin(); it != g_shown.grenades.end();)
            it = now - it->second.at > 0.25 ? g_shown.grenades.erase(it) : std::next(it);
        if (g_shown.grenades.empty()) return;
        views = g_shown.views;
        for (uint32_t i = 0; i < views; i++) view[i] = g_shown.view[i];
        for (const auto& [rec, g] : g_shown.grenades) grenades.push_back(g);
    }
    if (!G<uint8_t>(kMatchFlag)) return;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    constexpr float kPi = 3.14159265f;
    auto rgba = [](int r, int g, int b, float a) { return IM_COL32(r, g, b, int(std::clamp(a, 0.0f, 1.0f) * 255.0f)); };

    for (uint32_t vi = 0; vi < views; vi++) {
        const View& v = view[vi];
        if (!v.valid) continue;
        // the view's rectangle: the whole screen, halves top then bottom, or quarters
        float x0 = 0, y0 = 0, w = display.x, h = display.y;
        if (views == 2) h *= 0.5f, y0 = h * float(vi);
        else if (views > 2) w *= 0.5f, h *= 0.5f, x0 = w * float(vi & 1), y0 = h * float(vi >> 1);
        const ImVec2 c(std::round(x0 + w * 0.5f), std::round(y0 + h * 0.5f));
        const float ring = std::round(h * 0.13f);
        const float s = std::max(6.0f, std::round(h * 0.018f));  // the icon's size: its radius 1.4 times this
        const float line = std::max(1.5f, std::round(h / 400.0f));

        for (const Grenade& g : grenades) {
            const float d[3] = {g.pos[0] - v.pos[0], g.pos[1] - v.pos[1], g.pos[2] - v.pos[2]};
            const float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!(dist < kNear)) continue;
            const float alpha = std::clamp((kNear - dist) / kFade, 0.0f, 1.0f);
            const float right = Dot(v.right, g.pos), ahead = Dot(v.forward, g.pos);
            const float angle = std::atan2(right, ahead);  // 0 ahead, + to the right
            const ImVec2 dir(std::sin(angle), -std::cos(angle));
            const ImVec2 at(c.x + dir.x * ring, c.y + dir.y * ring);

            // amber far, red close
            const float near = std::clamp(1.0f - dist / kNear, 0.0f, 1.0f);
            const int cr = 255, cg = int(190 - 150 * near), cb = int(40 - 30 * near);
            // a timed grenade blinks faster as its fuse runs out
            float blink = 1.0f;
            const bool timed = g.mode == 0 && g.fuse > 0.0f;
            if (timed) {
                const float rate = 2.0f + 10.0f * std::clamp(1.0f - g.fuse / kFuseSeconds, 0.0f, 1.0f);
                blink = 0.7f + 0.3f * std::cos(float(now) * rate * 2.0f * kPi);
            }
            const ImU32 col = rgba(cr, cg, cb, alpha * blink);
            const ImU32 dark = rgba(0, 0, 0, alpha * 0.6f);

            // the arrow, past the icon, pointing away from the centre
            const ImVec2 side(-dir.y, dir.x);
            const float a0 = s * 2.0f, a1 = s * 2.9f, aw = s * 0.75f;
            const ImVec2 tip(at.x + dir.x * a1, at.y + dir.y * a1);
            const ImVec2 l(at.x + dir.x * a0 + side.x * aw, at.y + dir.y * a0 + side.y * aw);
            const ImVec2 r(at.x + dir.x * a0 - side.x * aw, at.y + dir.y * a0 - side.y * aw);
            dl->AddTriangle(tip, l, r, dark, line + 2.0f);
            dl->AddTriangleFilled(tip, l, r, col);

            // the icon, a dark copy a little offset under it for contrast; the fuse left, an arc round it
            const float icon = s * 1.4f;  // half the sprite's side
            if (ImTextureData* tex = GrenadeSprite()) {
                const float o = std::max(1.0f, line);
                dl->AddImage(tex->GetTexRef(), ImVec2(at.x - icon + o, at.y - icon + o),
                             ImVec2(at.x + icon + o, at.y + icon + o), ImVec2(0, 0), ImVec2(1, 1), dark);
                dl->AddImage(tex->GetTexRef(), ImVec2(at.x - icon, at.y - icon), ImVec2(at.x + icon, at.y + icon),
                             ImVec2(0, 0), ImVec2(1, 1), col);
            }
            if (timed) {
                const float u = std::clamp(g.fuse / kFuseSeconds, 0.0f, 1.0f);
                const float top = -kPi * 0.5f, rr = icon + 1.5f + line;
                dl->PathArcTo(at, rr, top, top + 2.0f * kPi * u, std::max(4, int(40 * u)));
                dl->PathStroke(dark, ImDrawFlags_None, line + 2.0f);
                dl->PathArcTo(at, rr, top, top + 2.0f * kPi * u, std::max(4, int(40 * u)));
                dl->PathStroke(rgba(255, 255, 255, alpha * 0.9f), ImDrawFlags_None, line);
            }
        }
    }
}

#else  // no ImGui here (the headless harness)

void grenade_alert::Draw() {}

#endif
