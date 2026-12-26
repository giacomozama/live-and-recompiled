// The multiplayer menus without Xbox Live: the frontend's multiplayer menu drops its Xbox Live item and calls System
// Link Online, and the pause menu of a match drops Xbox Live and its Controller item becomes Options, which opens
// the settings menu. The mouse works the game's menu lists.
#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "app/savestate.h"
#include "core/serial.h"
#include "app/app.h"
#include "app/touch.h"
#include "core/diag.h"
#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

#include "common/photo.h"
#include "common/eject.h"
#include "common/parachute.h"
#include "common/touch_wheel.h"
#include "common/bat_combo.h"
#include "common/display.h"
#include "common/game_fonts.h"
#include "common/gamepad.h"
#include "common/hud_art.h"
#include "common/loading.h"
#include "common/keyboard.h"
#include "common/menus.h"
#include "common/subtitles.h"
#include "common/mouse.h"
#include "common/prompts.h"
#include "common/ui.h"
#include "common/warp.h"
#include "gpu/openxr.h"

namespace {

using kernel::R32;
using kernel::W32;

// a UTF-16 string in guest memory from UTF-8 (the basic plane), written once
uint32_t GuestText(const char* s) {
    std::u16string text;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p;) {
        char16_t c = *p++;
        if (c >= 0xE0 && p[0] && p[1]) c = char16_t((c & 0x0F) << 12 | (p[0] & 0x3F) << 6 | (p[1] & 0x3F)), p += 2;
        else if (c >= 0xC0 && p[0]) c = char16_t((c & 0x1F) << 6 | (p[0] & 0x3F)), p += 1;
        text += c;
    }
    const uint32_t va = mem::AllocHostKeyed(std::string("menus.text.") + s, uint32_t(text.size() + 1) * 2);
    for (size_t i = 0; i <= text.size(); i++) kernel::G<uint16_t>(va + uint32_t(i) * 2) = text.c_str()[i];
    return va;
}

// The language the game picked at boot (0x2A7840: XC_LANGUAGE 2 to 6, else English as 1), the folder of
// aid/text it reads; the labels this file gives the menus come in it, the game's own label kept for Japanese
enum : uint32_t { kEnglish = 1, kJapanese, kGerman, kFrench, kSpanish, kItalian };
uint32_t GameLanguage() { return R32(0x7FA1DC); }
// en, de, fr, es, it; null for Japanese
const char* InLanguage(const char* en, const char* de, const char* fr, const char* es, const char* it) {
    switch (GameLanguage()) {
        case kJapanese: return nullptr;
        case kGerman: return de;
        case kFrench: return fr;
        case kSpanish: return es;
        case kItalian: return it;
        default: return en;
    }
}

}  // namespace

// The frontend's multiplayer menu (0x236030, title "Welcome") runs the item list 0x2401F0 takes: 12 bytes an item, the
// slot of its label in the frontend's strings ([0x849800], a pointer each, resolved from the key names at 0x6BDAB0),
// its handler and a condition, up to an item of slot 0. 0x75E760 is Xbox Live (slot 0xC9), System Link (0xC8),
// Dumbots (0xC7) and Profiles (0x2FD); 0x75E718 the same with one more item. Xbox Live's item goes from both, and
// System Link's slot points at "Online/LAN", as does the slot of its own menu's title (0x118, the menu 0x23A2E3 runs,
// only reached from this one).
X86_EXTERN_FUNC(__imp__sub_00236030);
X86_FUNC(sub_00236030) {
    constexpr uint32_t kLists[] = {0x75E760, 0x75E718}, kStrings = 0x849800;
    constexpr uint32_t kXboxLive = 0xC9, kSystemLink = 0xC8, kSystemLinkTitle = 0x118;
    for (uint32_t list : kLists) {
        if (R32(list) != kXboxLive) continue;
        uint32_t i = 0;
        do {
            for (uint32_t k = 0; k < 12; k += 4) W32(list + i * 12 + k, R32(list + (i + 1) * 12 + k));
        } while (R32(list + i++ * 12));
    }
    static const uint32_t online = GuestText("Online/LAN");  // the same in every language
    if (const uint32_t strings = R32(kStrings)) {
        W32(strings + kSystemLink * 4, online);
        W32(strings + kSystemLinkTitle * 4, online);
    }
    __imp__sub_00236030(ctx, base);
}

// 0x1F9EB0: the frontend's attract timer, run from 0x1F9DA0 and at the end of 0x1FA7D0. With no pad held
// (0x1F9E60: no button and every stick axis within 20) it adds the frame's seconds ([0x7FA21C]) to [0x8756A8], and
// past 120 (0x648EA0) puts the frontend in state 0x10 ([0x776574]), which plays frontend\attract.xmv (0x1F9F80), and
// returns 1. menus::g_attract off: the timer stays at 0 and it returns 0, so the menu waits however long it is left.
bool menus::g_attract;
bool menus::g_skip_intro;
namespace {
bool g_booted = false;  // the main menu has run: the launch movies are behind
}
bool menus::SkipIntro() { return g_skip_intro && !g_booted; }
X86_EXTERN_FUNC(__imp__sub_001F9EB0);
X86_FUNC(sub_001F9EB0) {
    g_booted = true;
    if (menus::g_attract) {
        __imp__sub_001F9EB0(ctx, base);
        return;
    }
    constexpr uint32_t kIdleSeconds = 0x8756A8;
    W32(kIdleSeconds, 0);
    kernel::Return(ctx, 0, 0);
}

// [[hook]] after the stores at 0x23605A and 0x23607F, where the menu puts its cursor back on the item a game left from
// (System Link 1, Xbox Live 0, Dumbots 2): one up, for the item gone
void ConkerMpMenuCursor(X86Context& ctx, uint8_t* base) {
    (void)ctx;
    constexpr uint32_t kCursor = 0x8757FD;
    if (base[kCursor] > 0) base[kCursor]--;
}

// The Online menu (System Link's, 0x23A2B0) runs the list 0x75E578: Play (slot 0x11A) and Host (0x119), with
// another list right after it. A copy with Options (FT_Options, slot 0x38) after them takes its place: [[hook]] after
// the push of 0x75E578 at 0x23A2DE. Options has no handler of its own: ConkerOnlineOptions takes its A.
namespace {
constexpr uint32_t kOnlineItems = 0x75E578;
constexpr uint32_t kOnlineOptionsSlot = 0x38;
uint32_t g_online_items = 0;  // the copy, in guest memory
}  // namespace

void ConkerOnlineItems(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (!g_online_items) {
        uint32_t n = 0;
        while (R32(kOnlineItems + n * 12)) n++;
        const uint32_t list = mem::AllocHostKeyed("menus.online_items", (n + 2) * 12);
        for (uint32_t k = 0; k < n * 12; k += 4) W32(list + k, R32(kOnlineItems + k));
        const uint32_t options = list + n * 12;
        W32(options, kOnlineOptionsSlot);
        W32(options + 4, 0);
        W32(options + 8, 0);
        for (uint32_t k = 0; k < 12; k += 4) W32(options + 12 + k, 0);
        g_online_items = list;
    }
    if (R32(ctx.esp) == kOnlineItems) W32(ctx.esp, g_online_items);
}

// [[hook]] before 0x240517, where the item list 0x2401F0 runs calls the handler of the item A picked (eax the item):
// the Online menu's Options opens the settings menu on its Multiplayer tab instead (any pad drives it, out of a
// match), and the call is skipped (0x24051A)
bool ConkerOnlineOptions(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (!g_online_items || R32(ctx.eax) != kOnlineOptionsSlot || ctx.eax < g_online_items ||
        ctx.eax >= g_online_items + 0x100)
        return false;
    ui::Show(ui::Tab::Multiplayer);
    return true;
}

// A match's pause menu (0x1F77C0) builds its items each frame, UTF-16 key names at 0x87C828: Continue, Quit, Xbox Live,
// Controller, then Change Class, Change Team and Restart when they apply. ebp is their count, [esp+0x28 + item] set
// skips an item (greyed), and the indices of the last three are [esp+0x1C], [esp+0x20] and ebx (-1 when absent);
// Xbox Live and Controller are the fixed 2 and 3. [[hook]] before 0x1F8CEC, the main page's input and draw: Xbox Live,
// which there is none of, shows FT_Options' label ("Options") in its place, never greyed.
void ConkerPauseItems(X86Context& ctx, uint8_t* base) {
    constexpr uint32_t kItems = 0x87C828, kXboxLiveKey = 0x5F74CC;
    if (int32_t(ctx.ebp) < 4 || R32(kItems + 8) != kXboxLiveKey) return;
    static const uint32_t options = GuestText("FT_Options");
    W32(kItems + 8, options);
    base[ctx.esp + 0x28 + 2] = 0;
    // and no Controller (item 3): its page is the profile's Normal / Inverted, which the settings menu has instead. The
    // items after it move up, with their skip flags and the three indices (the game takes 3 for Controller: 0x1F8E1C)
    const int count = int32_t(ctx.ebp);
    for (int i = 3; i < count - 1; ++i) {
        W32(kItems + 4 * i, R32(kItems + 4 * (i + 1)));
        base[ctx.esp + 0x28 + i] = base[ctx.esp + 0x28 + i + 1];
    }
    ctx.ebp = uint32_t(count - 1);
    for (uint32_t slot : {ctx.esp + 0x1C, ctx.esp + 0x20}) {
        if (int32_t(R32(slot)) > 3) W32(slot, R32(slot) - 1);
    }
    if (int32_t(ctx.ebx) > 3) ctx.ebx -= 1;
}

// [[hook]] before 0x1F8E1C, an item taken for Controller (3), which there is none of: on to the tests for the last three
bool ConkerPauseNoController(X86Context&, uint8_t*) { return true; }

// [[hook]] before 0x1F8DEB, A on an item other than Continue and Quit, eax the item: Options (Xbox Live's 2) opens the
// settings menu for the pausing player's pad ([0x776558], a player a port), with the select sound (0x1F8E97); the
// rest go on to the game's Controller test (0x1F8E1C), so Controller opens its own page
bool ConkerPauseOptions(X86Context& ctx, uint8_t* base) {
    constexpr uint32_t kPlayer = 0x776558;
    if (ctx.eax != 2) return false;
    const int player = base[kPlayer];
    ui::Show(ui::Tab::Last, player < input::kPorts ? player : -1);
    return true;
}

// A multiplayer profile's controller page (frontend state 0x23, 0x273FF0): the scheme to choose (< Emily >), Invert Y Look
// and Rumble. The last two are the settings menu's now (invert camera, mouse invert, vibration; see 0x4D1F0 in
// gamepad.cpp), so the page keeps its first row. Its cursor is [0x862D11] (0 to 2), moved by the pad bits of
// [0x862D10] (1 down, 2 up) before the same call draws the list, so the bits are held back and the cursor stays on 0;
// [[hook]] before 0x2742E3, the call to 0x20C570 that builds the list (page eax, [esp] the items, [esp+4] their count,
// [esp+8] the row with the cursor), makes the list one item long.
X86_EXTERN_FUNC(__imp__sub_00273FF0);
X86_FUNC(sub_00273FF0) {
    constexpr uint32_t kPad = 0x862D10, kCursor = 0x862D11;
    const uint8_t pad = base[kPad];
    base[kPad] = pad & ~3;
    base[kCursor] = 0;
    __imp__sub_00273FF0(ctx, base);
    base[kPad] = pad;
    base[kCursor] = 0;
}

void ConkerProfileRows(X86Context& ctx, uint8_t* base) {
    W32(ctx.esp + 4, 1);
    W32(ctx.esp + 8, 0);
}

// The game's menu lists: 0x20C200 draws one of key names and 0x20C3B0 one of strings (a match's pause menu, the Xbox
// Live screens, prompts), and 0x2401F0 and 0x240570 run the frontend's item lists (the multiplayer menus, whose screen
// is not the pub's). Each frame one runs, the cursor is free (mouse::InMenu).
X86_EXTERN_FUNC(__imp__sub_0020C200);
X86_FUNC(sub_0020C200) {
    mouse::InMenu();
    __imp__sub_0020C200(ctx, base);
}

// A list shows up to [0x6BD4C8] rows (5 from 0x2079EA, 1 from 0x207B56: a match's menus outside the pause, the spawn
// choice among them), an item with a second line (+0x100) taking two, and past them it scrolls. A match's pause menu
// has up to six items, so in a match the lists show every row, up to kAllRows (longer ones, the class choice's seven,
// scroll): the cap is lifted while the list is set up (0x20C3B0, the count its second argument, its items one line
// each), which runs on into placing its cursor (0x216DF0, reached only by jumps), and while it draws (0x20C870).
namespace {

constexpr uint32_t kRowCap = 0x6BD4C8;
constexpr int kAllRows = 6;  // the most rows the list's texture holds (seven run past its edge: the class choice)

// the rows of the list set up: [0x7768D4] items at [0x849924], 0x398 bytes each
int ListRows() {
    const uint32_t items = R32(0x849924);
    const int count = int32_t(R32(0x7768D4));
    if (!items || count <= 0) return 0;
    int rows = count;
    for (int i = 0; i < count && rows <= kAllRows; i++) rows += mem::Base()[items + i * 0x398 + 0x100] != 0;
    return rows;
}

// the cap lifted to the rows for its life, in a match while they fit
struct AllRows {
    uint32_t was = 0, set = 0;
    explicit AllRows(int rows) {
        if (!warp::Multiplayer() || rows > kAllRows) return;
        was = R32(kRowCap);
        if (int32_t(was) >= rows) return;
        set = uint32_t(rows);
        W32(kRowCap, set);
    }
    ~AllRows() {
        if (set && R32(kRowCap) == set) W32(kRowCap, was);
    }
};

}  // namespace

X86_EXTERN_FUNC(__imp__sub_0020C3B0);
X86_FUNC(sub_0020C3B0) {
    mouse::InMenu();
    AllRows rows(int32_t(R32(ctx.esp + 8)));
    __imp__sub_0020C3B0(ctx, base);
}

namespace {
void PanelBegin();
void PanelEnd();
void ScrollDraw();
void ScrollDrawn();
uint32_t JumpBegin(X86Context& ctx);
void JumpEnd(uint32_t added);
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0020C870);
X86_FUNC(sub_0020C870) {
    mouse::InMenu();  // a list set up once and drawn on (the map choice) keeps the cursor free too
    AllRows rows(ListRows());
    PanelBegin();  // the mouse: the panel it puts the list on
    ScrollDraw();  // a finger's scroll: where the text is
    __imp__sub_0020C870(ctx, base);
    ScrollDrawn();
    PanelEnd();
}

X86_EXTERN_FUNC(__imp__sub_002401F0);
X86_FUNC(sub_002401F0) {
    mouse::InMenu();
    const uint32_t added = JumpBegin(ctx);  // the mouse's item, a step away
    __imp__sub_002401F0(ctx, base);
    JumpEnd(added);
}

X86_EXTERN_FUNC(__imp__sub_00240570);
X86_FUNC(sub_00240570) {
    mouse::InMenu();
    const uint32_t added = JumpBegin(ctx);
    __imp__sub_00240570(ctx, base);
    JumpEnd(added);
}

// The mouse on the menu lists. 0x20C200 and 0x20C3B0 set the list up: its items at [0x849924], 0x398 bytes each
// (+0 the text, +0x103 set greyed), [0x7768D4] of them, and the item the menu has its cursor on at [0x849910]
// (0x216DF0, from the menu's own each frame). 0x20C870 draws it into a 256 by 256 texture through the camera at
// 0x776710 (-128..128 each way), then puts that texture on a bent panel in front of the game's own camera.
//
// The text: each item's by 0x3D3E60 at 0x20D4F9, whose glyphs 0x3D30C0 places; at 0x3D343A, before it culls one
// against the clip rect, xmm2 and xmm3 hold the glyph's left and right and xmm0 and xmm1 its top and bottom, in the
// texture's units around its middle, y down. ConkerListItem and ConkerListGlyph keep the union of each item's glyphs,
// and once the last is drawn the list is shown (g_shown).
//
// The panel: 0x2170E0 builds it a quad at a time (a quad list), each vertex 0x30 bytes from esp+0x3C as it was
// entered (the position, then at +0x10 the texture's coordinates) and sends them at 0x2175B2, through the vertex
// shader with the camera's ([0x84B868]) view at +0x10 and projection at +0x90, each transposed (0x20D768, 0x20D79D).
// ConkerPanelQuad keeps each quad the list's draw sends (g_panel_capture), and its end shows them with the list.
//
// menus::Pad, on the menu's player's polls: the cursor (the window letterboxes the back buffer to app::FrameAspect)
// goes through the quad under it back to the texture, where it hits an item or not. The cursor moved over an item
// turns the list's cursor to it by presses of up or down, one at a time while the list's cursor answers (a frontend
// list's goes there in one frame, JumpBegin), a left click on one does the same and then presses A, and each notch of the wheel presses up or down (menus::Wheel). With
// no list, in the pub, each notch presses left (away from the player) or right, from picture to picture (zoomed into
// Chapters, up or down through a page's scenes first, ChapterStep), and a click presses A on the one in front; on a
// game's page asking Play or Erase, or Yes or No, the wheel and the cursor move between the words and a click on one
// answers with it (ShownSlotChoice), the dialog's list's cursor set to the word (ListSelect). XBE_TRACE_MENU_MOUSE logs the list and its panel as they change, and
// each click.
namespace {

constexpr uint32_t kListItems = 0x849924, kListCount = 0x7768D4, kListCursor = 0x849910;
constexpr uint32_t kItemSize = 0x398, kItemGreyed = 0x103;
constexpr int kMaxItems = 32, kMaxQuads = 64;
constexpr float kTexture = 256.0f;  // the list's texture, a side
constexpr int64_t kShownUs = 150000;  // a list or prompt not drawn for this long is gone
constexpr float kSlack = 4.0f;  // units around an item's text (the texture's) or a prompt (pixels) that still hit it

struct Item {
    float x0, y0, x1, y1;  // the texture's units around its middle; x0 > x1 when no glyph was drawn
    bool greyed;
};
struct Vertex {
    float x, y, z;  // the panel's, before the camera
    float u, v;     // into the list's texture
};
struct Quad {
    Vertex v[4];
};
struct List {
    Item items[kMaxItems];
    int count = 0;
    int cursor = -1;
    int64_t shown_us = 0;
    Quad quads[kMaxQuads];
    int quad_count = 0;
    float camera[16] = {};  // world to clip, row vectors
    float view[16] = {}, projection[16] = {};  // what it is made of, for the trace
};

std::mutex g_list_lock;
List g_building, g_shown;  // under g_list_lock
int g_item = -1;  // the item whose text is drawing, game thread
bool g_panel_capture = false;  // the list's draw runs, game thread

int64_t NowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

float F32(uint32_t va) {
    const uint32_t v = R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

bool TraceMouse() {
    static const bool on = diag::Env("XBE_TRACE_MENU_MOUSE") != nullptr;
    return on;
}

// the back buffer's size: the device's ([0x5499E8] + 0x1A14), its Size at +0x10
bool BackBuffer(float& w, float& h) {
    constexpr uint32_t kDevice = 0x5499E8, kDevBackBuffer = 0x1A14;
    const uint32_t dev = R32(kDevice);
    const uint32_t surface = dev ? R32(dev + kDevBackBuffer) : 0;
    if (!surface) return false;
    const uint32_t size = R32(surface + 0x10);
    w = float((size & 0xFFF) + 1), h = float((size >> 12 & 0xFFF) + 1);
    return true;
}

// a panel vertex in the back buffer's pixels, false behind the camera
bool Screen(const float* m, const Vertex& p, float bw, float bh, float& sx, float& sy) {
    const float cx = p.x * m[0] + p.y * m[4] + p.z * m[8] + m[12];
    const float cy = p.x * m[1] + p.y * m[5] + p.z * m[9] + m[13];
    const float cw = p.x * m[3] + p.y * m[7] + p.z * m[11] + m[15];
    if (!(cw > 1e-6f)) return false;
    sx = (cx / cw + 1) * 0.5f * bw;
    sy = (1 - cy / cw) * 0.5f * bh;
    return true;
}

void LogList(const List& l, const char* why) {
    LOGR("menu mouse: %s, %d items, cursor %d, %d panel quads", why, l.count, l.cursor, l.quad_count);
    for (int i = 0; i < l.count; i++) {
        const Item& it = l.items[i];
        LOGR("menu mouse:   %d: %.1f,%.1f to %.1f,%.1f%s", i, it.x0, it.y0, it.x1, it.y1, it.greyed ? " greyed" : "");
    }
    float bw = 640, bh = 480;
    BackBuffer(bw, bh);
    for (int q = 0; q < l.quad_count; q += std::max(1, l.quad_count - 1)) {
        for (const Vertex& v : l.quads[q].v) {
            float sx = -1, sy = -1;
            const bool front = Screen(l.camera, v, bw, bh, sx, sy);
            LOGR("menu mouse:   quad %d: %.2f,%.2f,%.2f uv %.3f,%.3f on screen %.1f,%.1f%s", q, v.x, v.y, v.z, v.u, v.v,
                 sx, sy, front ? "" : " (behind)");
        }
    }
    auto log = [](const char* name, const float* m) {
        LOGR("menu mouse:   %s %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f", name,
             m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    };
    log("view", l.view);
    log("projection", l.projection);
}

// the list's draw: its panel's quads from the start
void PanelBegin() {
    g_panel_capture = true;
    std::lock_guard lock(g_list_lock);
    g_building.quad_count = 0;
}

// and at its end, the panel goes with the list it drew
void PanelEnd() {
    g_panel_capture = false;
    std::lock_guard lock(g_list_lock);
    if (!g_building.quad_count) return;
    const bool changed = g_shown.quad_count != g_building.quad_count;
    g_shown.quad_count = g_building.quad_count;
    std::memcpy(g_shown.quads, g_building.quads, sizeof(Quad) * size_t(g_building.quad_count));
    std::memcpy(g_shown.camera, g_building.camera, sizeof g_shown.camera);
    std::memcpy(g_shown.view, g_building.view, sizeof g_shown.view);
    std::memcpy(g_shown.projection, g_building.projection, sizeof g_shown.projection);
    if (TraceMouse() && changed) LogList(g_shown, "panel");
}

// A popup's buttons ("Delete this profile?", a match's "Quit?"): 0x224170 takes each one's face from 0x200EE0 (eax 1 to
// 4: A, B, X, Y), then draws its icon (0x2237B0: by 0x21D4B0, its middle at edx and half its sides on the stack, in
// pixels) and its label (0x223370: glyphs, ConkerListGlyph's units) each into a 256 by 256 texture, which 0x21AE40 lays
// on a quad in front of the UI's camera. The button's area is what was drawn into the texture, placed on that quad
struct Area {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    bool Empty() const { return x0 > x1 || y0 > y1; }
    void Add(float x, float y) {
        x0 = std::min(x0, x), y0 = std::min(y0, y);
        x1 = std::max(x1, x), y1 = std::max(y1, y);
    }
};
struct PopupButton {
    Area area;  // the back buffer's pixels, before the squeeze to 4:3 of a centred one
    int face = -1;
    bool centred = false;
    int64_t seen_us = 0;
};
constexpr int kMaxPopupButtons = 16;  // four players' popups
std::mutex g_popup_lock;
PopupButton g_popup[kMaxPopupButtons];  // under g_popup_lock
bool g_popup_drawing = false;           // 0x224170 runs, game thread
PopupButton g_popup_now;                // the button it is drawing
Area g_popup_texture;                   // what was drawn for the next quad, in fractions of its texture

bool PopupShown(int64_t now) {
    std::lock_guard lock(g_popup_lock);
    for (const PopupButton& b : g_popup)
        if (now - b.seen_us <= kShownUs) return true;
    return false;
}

// the button drawn is complete: over the one of its face in the same place, else the longest unseen
void KeepPopupButton() {
    const PopupButton now = std::exchange(g_popup_now, {});
    if (now.face < 0 || now.area.Empty()) return;
    std::lock_guard lock(g_popup_lock);
    PopupButton* to = &g_popup[0];
    for (PopupButton& b : g_popup) {
        if (b.face == now.face && b.area.x0 < now.area.x1 && now.area.x0 < b.area.x1 && b.area.y0 < now.area.y1 &&
            now.area.y0 < b.area.y1) {
            to = &b;
            break;
        }
        if (b.seen_us < to->seen_us) to = &b;
    }
    *to = now;
    to->seen_us = NowUs();
}

// where a popup button is clicked and outlined on the display, in the back buffer's pixels: what was drawn, a little
// around it, and squeezed into the middle's 4:3 if its popup is
Area PopupOnDisplay(const PopupButton& b, float bw) {
    const float wider = app::FrameAspect() * 0.75f, pad = (b.area.y1 - b.area.y0) * 0.25f;
    Area a = {b.area.x0 - pad, b.area.y0 - pad, b.area.x1 + pad, b.area.y1 + pad};
    if (b.centred && wider >= 1.01f) a.x0 = (a.x0 - bw / 2) / wider + bw / 2, a.x1 = (a.x1 - bw / 2) / wider + bw / 2;
    return a;
}

// the popup button under the point (the display's), in out; false with none
bool PopupButtonAt(float x, float y, float bw, int64_t now, PopupButton& out) {
    std::lock_guard lock(g_popup_lock);
    for (const PopupButton& b : g_popup) {
        const Area a = PopupOnDisplay(b, bw);
        if (now - b.seen_us <= kShownUs && x >= a.x0 && x <= a.x1 && y >= a.y0 && y <= a.y1) {
            out = b;
            return true;
        }
    }
    return false;
}

}  // namespace

void menus::PopupButtons(bool on, bool centred) {
    if (!on) KeepPopupButton();
    g_popup_drawing = on;
    g_popup_now = {};
    g_popup_now.centred = centred;
    g_popup_texture = {};
    if (on) mouse::InMenu();
}

X86_EXTERN_FUNC(__imp__sub_00200EE0);
X86_FUNC(sub_00200EE0) {
    if (g_popup_drawing) {
        const bool centred = g_popup_now.centred;
        KeepPopupButton();
        g_popup_now.centred = centred;
        g_popup_now.face = ctx.eax >= 1 && ctx.eax <= 4 ? int(ctx.eax) - 1 : -1;
    }
    __imp__sub_00200EE0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0021D4B0);
X86_FUNC(sub_0021D4B0) {
    if (g_popup_drawing) {
        const float x = F32(ctx.edx), y = F32(ctx.edx + 4), w = F32(ctx.esp + 4), h = F32(ctx.esp + 8);
        g_popup_texture.Add((x - w) / kTexture, (y - h) / kTexture);
        g_popup_texture.Add((x + w) / kTexture, (y + h) / kTexture);
    }
    __imp__sub_0021D4B0(ctx, base);
}

// [[hook]] before 0x21B4DF, in 0x21AE40, the textured quad's corners placed: at esp+0x20, 0x30 bytes apart, the top
// left, top right, bottom right and bottom left, seen by the camera at [0x84B868]
void ConkerPopupQuad(X86Context& ctx, uint8_t* base) {
    (void)base;
    constexpr uint32_t kCamera = 0x84B868, kCameraView = 0x10, kCameraProjection = 0x90;
    if (!g_popup_drawing) return;
    const Area drawn = std::exchange(g_popup_texture, {});
    const uint32_t camera = R32(kCamera);
    float bw = 640, bh = 480;
    if (g_popup_now.face < 0 || drawn.Empty() || !camera || !BackBuffer(bw, bh)) return;
    float matrix[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float sum = 0;
            for (int k = 0; k < 4; k++)
                sum += F32(camera + kCameraView + uint32_t(r * 4 + k) * 4) *
                       F32(camera + kCameraProjection + uint32_t(k * 4 + c) * 4);
            matrix[r * 4 + c] = sum;
        }
    Vertex v[4];
    for (int i = 0; i < 4; i++) {
        const uint32_t at = ctx.esp + 0x20 + uint32_t(i) * 0x30;
        v[i] = {F32(at), F32(at + 4), F32(at + 8), 0, 0};
    }
    for (int i = 0; i < 4; i++) {
        const float u = i == 1 || i == 2 ? drawn.x1 : drawn.x0, t = i >= 2 ? drawn.y1 : drawn.y0;
        const Vertex p = {v[0].x + u * (v[1].x - v[0].x) + t * (v[3].x - v[0].x),
                          v[0].y + u * (v[1].y - v[0].y) + t * (v[3].y - v[0].y),
                          v[0].z + u * (v[1].z - v[0].z) + t * (v[3].z - v[0].z), 0, 0};
        float sx, sy;
        if (Screen(matrix, p, bw, bh, sx, sy)) g_popup_now.area.Add(sx, sy);
    }
}

// [[hook]] before 0x20D4F9, an item's text (edi the item's offset): its glyphs are this item's
void ConkerListItem(X86Context& ctx, uint8_t* base) {
    const uint32_t items = R32(kListItems);
    const int index = int(ctx.edi / kItemSize);
    if (!items || index >= kMaxItems) {
        g_item = -1;
        return;
    }
    g_item = index;
    std::lock_guard lock(g_list_lock);
    if (index == 0) g_building.count = 0;
    g_building.items[index] = {1e9f, 1e9f, -1e9f, -1e9f, base[items + ctx.edi + kItemGreyed] != 0};
}

// [[hook]] before 0x20D4FE, after it: the list is shown once its last item is
void ConkerListItemDrawn(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    if (g_item < 0) return;
    const int count = int32_t(R32(kListCount));
    std::lock_guard lock(g_list_lock);
    g_building.count = g_item + 1;
    if (g_building.count >= std::min(count, kMaxItems)) {
        g_building.cursor = int32_t(R32(kListCursor));
        g_building.shown_us = NowUs();
        const bool changed = g_building.count != g_shown.count || g_building.cursor != g_shown.cursor;
        g_shown.count = g_building.count;
        std::memcpy(g_shown.items, g_building.items, sizeof(Item) * size_t(g_building.count));
        g_shown.cursor = g_building.cursor;
        g_shown.shown_us = g_building.shown_us;
        if (TraceMouse() && changed) LogList(g_shown, "shown");
    }
    g_item = -1;
}

// [[hook]] before 0x3D343A, a glyph placed: into the item drawing
void ConkerListGlyph(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (g_popup_drawing) {  // a popup button's label
        g_popup_texture.Add(ctx.xmm[2].f[0] / kTexture + 0.5f, ctx.xmm[0].f[0] / kTexture + 0.5f);
        g_popup_texture.Add(ctx.xmm[3].f[0] / kTexture + 0.5f, ctx.xmm[1].f[0] / kTexture + 0.5f);
    }
    if (g_item < 0) return;
    const float l = ctx.xmm[2].f[0], r = ctx.xmm[3].f[0], t = ctx.xmm[0].f[0], b = ctx.xmm[1].f[0];
    std::lock_guard lock(g_list_lock);
    Item& it = g_building.items[g_item];
    it.x0 = std::min({it.x0, l, r});
    it.x1 = std::max({it.x1, l, r});
    it.y0 = std::min({it.y0, t, b});
    it.y1 = std::max({it.y1, t, b});
}

// [[hook]] before 0x2175B2, a panel quad sent (two pushes since its vertices were entered at esp+0x3C): one of the
// list's, while its draw runs
void ConkerPanelQuad(X86Context& ctx, uint8_t* base) {
    (void)base;
    constexpr uint32_t kCamera = 0x84B868, kCameraView = 0x10, kCameraProjection = 0x90;
    if (!g_panel_capture) return;
    std::lock_guard lock(g_list_lock);
    if (g_building.quad_count >= kMaxQuads) return;
    Quad& q = g_building.quads[g_building.quad_count++];
    for (int i = 0; i < 4; i++) {
        const uint32_t v = ctx.esp + 8 + 0x3C + uint32_t(i) * 0x30;
        q.v[i] = {F32(v), F32(v + 4), F32(v + 8), F32(v + 0x10), F32(v + 0x14)};
    }
    const uint32_t camera = R32(kCamera);
    if (!camera) return;
    float* v = g_building.view;
    float* p = g_building.projection;
    for (int i = 0; i < 16; i++) {
        v[i] = F32(camera + kCameraView + uint32_t(i) * 4);
        p[i] = F32(camera + kCameraProjection + uint32_t(i) * 4);
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float sum = 0;
            for (int k = 0; k < 4; k++) sum += v[r * 4 + k] * p[k * 4 + c];
            g_building.camera[r * 4 + c] = sum;
        }
}

// A multiplayer menu's page hints ("R Configure" over its list, the page under it below) are bent panels 0x217970
// draws in 32 strips, each by its own vertex alpha: the byte of its 17th argument plus rand() % 11 (0x217C3C), a
// flicker that waves across the strips. Its call at 0x216D4D passes 0x10 (pushed at 0x216CDA), which leaves the text
// at about a fifth over the menu behind; the menu's title, the other call (0x20E526), passes 0x40 and reads.
// [[hook]] before 0x216D4D: the hints' alpha the title's, with menus::g_bright_hints
bool menus::g_bright_hints;
// Where each hint panel falls on the back buffer, for a tap on one (the topmost is "X Configure"). The same call's
// arguments (at esp: the offset's address, the radius, the height, the arc, the strips across and down, ... the matrix
// at +0x20) give the bent strip's corners, as 0x217970 builds them, and the camera's view and projection (0x84B868, as
// the list's panel has them) put them on the screen. Calls a frame apart are told by a gap in time.
namespace {
struct HintBox {
    float x0, y0, x1, y1;
    bool upper;  // in the screen's top half: Configure is over the list, the page's Back under it
};
std::mutex g_hint_lock;
HintBox g_hints_building[4], g_hints_shown[4];
int g_hint_building = 0, g_hint_shown = 0;
int64_t g_hint_us = 0;

void KeepHintPanel(X86Context& ctx) {
    constexpr uint32_t kCamera = 0x84B868, kCameraView = 0x10, kCameraProjection = 0x90;
    constexpr uint32_t kOne = 0x648D14, kBendScale = 0x648D10, kLow = 0x648D34, kAngle = 0x648D88;
    const uint32_t camera = R32(kCamera);
    float bw = 640, bh = 480;
    if (!camera || !BackBuffer(bw, bh)) return;
    const uint32_t at = R32(ctx.esp);
    const float radius = F32(ctx.esp + 4), height = F32(ctx.esp + 8), arc = F32(ctx.esp + 0xC);
    const int cols = int(R32(ctx.esp + 0x10)), rows = int(R32(ctx.esp + 0x14));
    const uint32_t matrix = R32(ctx.esp + 0x20);
    if (!at || cols <= 0 || cols > 64 || rows <= 0) return;
    const float one = F32(kOne), low = F32(kLow), scale = F32(kAngle);
    const float shift = (one - arc) * F32(kBendScale) + arc;
    float view[16], proj[16], cam[16];
    for (int i = 0; i < 16; i++) view[i] = F32(camera + kCameraView + uint32_t(i) * 4), proj[i] = F32(camera + kCameraProjection + uint32_t(i) * 4);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float sum = 0;
            for (int k = 0; k < 4; k++) sum += view[r * 4 + k] * proj[k * 4 + c];
            cam[r * 4 + c] = sum;
        }
    HintBox box{1e9f, 1e9f, -1e9f, -1e9f, false};
    for (int row = 0; row < 2; row++) {
        const float yf = std::clamp(one - float(row ? rows : 0) / float(rows), 0.0f, one);
        for (int i = 0; i <= cols; i++) {
            const float a = std::clamp(float(i) / float(cols) * arc - shift, low, one) * scale;
            Vertex v{std::cos(a) * radius, yf * height, -std::sin(a) * radius, 0, 0};
            if (matrix) {
                auto m = [&](int k) { return F32(matrix + uint32_t(k) * 4); };
                const Vertex t{v.x * m(0) + v.y * m(4) + v.z * m(8) + m(12), v.x * m(1) + v.y * m(5) + v.z * m(9) + m(13),
                               v.x * m(2) + v.y * m(6) + v.z * m(10) + m(14), 0, 0};
                v = t;
            }
            v.x += F32(at), v.y += F32(at + 4), v.z += F32(at + 8);
            float sx, sy;
            if (!Screen(cam, v, bw, bh, sx, sy)) return;
            box = {std::min(box.x0, sx), std::min(box.y0, sy), std::max(box.x1, sx), std::max(box.y1, sy), false};
        }
    }
    box.upper = (box.y0 + box.y1) * 0.5f < bh * 0.5f;
    const int64_t now = NowUs();
    std::lock_guard lock(g_hint_lock);
    if (now - g_hint_us > 4000) {  // a new frame's first panel: the last frame's are the ones shown
        std::memcpy(g_hints_shown, g_hints_building, sizeof(g_hints_building));
        g_hint_shown = g_hint_building;
        g_hint_building = 0;
    }
    g_hint_us = now;
    if (g_hint_building < 4) g_hints_building[g_hint_building++] = box;
    if (TraceMouse())
        LOGR("menu mouse: hint panel %d at %.1f,%.1f to %.1f,%.1f of %.0fx%.0f", g_hint_building - 1, box.x0, box.y0, box.x1, box.y1, bw, bh);
}

// the topmost hint panel drawn lately, the point (the back buffer's pixels) in it
bool InConfigureHint(float x, float y, int64_t now, Area* area = nullptr) {
    std::lock_guard lock(g_hint_lock);
    if (now - g_hint_us > kShownUs) return false;
    const bool last = g_hint_shown > 0;  // the frame before's, whole; else the one being drawn
    const HintBox* from = last ? g_hints_shown : g_hints_building;
    const int count = last ? g_hint_shown : g_hint_building;
    const HintBox* best = nullptr;
    for (int i = 0; i < count; i++)
        if (from[i].upper && (!best || from[i].y0 < best->y0)) best = &from[i];
    const bool in = best && x >= best->x0 - kSlack && x <= best->x1 + kSlack && y >= best->y0 - kSlack && y <= best->y1 + kSlack;
    if (in && area) *area = {best->x0 - kSlack, best->y0 - kSlack, best->x1 + kSlack, best->y1 + kSlack};
    return in;
}
}  // namespace

void ConkerPageHintAlpha(X86Context& ctx, uint8_t* base) {
    (void)base;
    KeepHintPanel(ctx);
    if (!menus::g_bright_hints) return;
    constexpr uint32_t kArgAlpha = 16 * 4, kTitleAlpha = 0x40;
    W32(ctx.esp + kArgAlpha, kTitleAlpha);
}

// The prompts of single player's pause screen ("A Quit?", "B Resume", "Y Options") are the pause UI's: each button's
// icon an image the sprite routines (0x356000..0x35A000) draw as a quad already in the back buffer's pixels, by
// DrawVerticesUP from one of kSpriteDraws (the vertices on the stack: count, then data and stride). The icons are the
// UI's own copies of a_butt, b_butt, x_butt and y_butt, told apart by the names they were loaded under (Button).
// ConkerSpriteDraw keeps the box of each quad drawn with one of them on stage 0, the shadow's drawn just before it in
// with it; a prompt reaches from its icon to the next icon right of it, its label between. menus::Paused, from the
// pause screen's input each frame, says the screen is up.
namespace {

struct Prompt {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int64_t seen_us = 0;
};
std::mutex g_prompt_lock;
Prompt g_prompts[4];  // by face button: A B X Y, under g_prompt_lock
std::atomic<int64_t> g_pause_us{0};
constexpr int64_t kSameFrameUs = 8000;  // the shadow and the icon over it, drawn moments apart

// the glyphs the pause screen drew lately (a ring, under g_prompt_lock): a prompt's label is the run of them right of its icon
struct PauseGlyph {
    float x0, y0, x1, y1;
    int64_t seen_us = 0;
};
PauseGlyph g_pause_glyphs[192];
int g_pause_glyph_next = 0;

// where the label right of an icon ends: the glyphs on its row, each starting about where the last ended (a space or
// two); 0 if none were seen. Under g_prompt_lock.
float LabelEnd(const Prompt& pr, float limit, int64_t now) {
    const float h = pr.y1 - pr.y0, mid = (pr.y0 + pr.y1) / 2;
    float end = pr.x1;
    bool any = false;
    for (bool grew = true; grew;) {
        grew = false;
        for (const PauseGlyph& g : g_pause_glyphs) {
            if (now - g.seen_us > kShownUs || g.x0 >= limit || g.x1 <= end) continue;
            if (mid < g.y0 || mid > g.y1 || g.x0 < pr.x1 || g.x0 > end + h * 1.5f) continue;
            end = g.x1, any = true, grew = true;
        }
    }
    return any ? end : 0;
}

// the face button whose prompt is under the point, -1 none; its area (icon and label) in area if given
int PromptAt(float x, float y, int64_t now, Area* area = nullptr) {
    std::lock_guard lock(g_prompt_lock);
    int best = -1;
    for (int b = 0; b < 4; b++) {
        const Prompt& pr = g_prompts[b];
        if (now - pr.seen_us > kShownUs) continue;
        // its label runs right to the next icon, or as far again as its icon is wide for the last
        float right = pr.x1 + (pr.x1 - pr.x0) * 2.5f;
        for (int o = 0; o < 4; o++)
            if (o != b && now - g_prompts[o].seen_us <= kShownUs && g_prompts[o].x0 > pr.x0)
                right = std::min(right, g_prompts[o].x0 - kSlack);
        if (const float label = LabelEnd(pr, right, now); label > 0) right = std::min(right, label + kSlack);
        const float pad = (pr.y1 - pr.y0) * 0.25f;
        if (x >= pr.x0 - kSlack && x <= right && y >= pr.y0 - pad && y <= pr.y1 + pad) {
            best = b;
            if (area) *area = {pr.x0 - kSlack, pr.y0 - pad, right, pr.y1 + pad};
        }
    }
    return best;
}

Prompt g_words[2];  // the quit prompt's Yes and No, under g_prompt_lock

// face: the button clicked, -1 none, -2 Yes, -3 No
void LogPrompts(float x, float y, int face, int64_t now) {
    LOGR("menu mouse: pause click at %.1f,%.1f on button %d", x, y, face);
    constexpr const char* kNames[] = {"A", "B", "X", "Y", "Yes", "No"};
    std::lock_guard lock(g_prompt_lock);
    for (int b = 0; b < 6; b++) {
        const Prompt& pr = b < 4 ? g_prompts[b] : g_words[b - 4];
        LOGR("menu mouse:   %s: %.1f,%.1f to %.1f,%.1f, %lld ms ago", kNames[b], pr.x0, pr.y0, pr.x1, pr.y1,
             (long long)((now - pr.seen_us) / 1000));
    }
}

}  // namespace

// The face buttons' icons, known by the name each was loaded under: every texture resource the game uses comes from
// 0x75E90 (cdecl: the name at [esp+4], a bare one like "a_butt" from a table or a path like
// "..\\frontend\\pause\\a_butt"; the resource written to the word at [esp+8]; 0x75D90 is its cached front). A resource
// holds its D3D texture at +0x24 (A_BUTT's resource 0xA32F60, the texture the sprite draws 0xA32F84). An icon is
// a_butt, b_butt, x_butt or y_butt, wherever it lives; any other load at the same address drops the address, and a
// texture whose texels moved since is not taken either, so a freed icon's memory reused by some other picture is
// not drawn as a key
namespace {
struct ButtonIcon {
    int face;        // 0 A, 1 B, 2 X, 3 Y
    uint32_t texels;  // the texture's data word (+4) when loaded
};
std::mutex g_button_icon_lock;
std::unordered_map<uint32_t, ButtonIcon> g_button_icons;  // by the D3D texture, under g_button_icon_lock
// a save state: the icons as they were where the state was saved
[[maybe_unused]] const bool g_button_icons_saved =
    (savestate::Register(
         "BICN",
         [](serial::Writer& w) {
             std::lock_guard lock(g_button_icon_lock);
             w.Pod(uint32_t(g_button_icons.size()));
             for (auto& [tex, icon] : g_button_icons) w.Pod(tex), w.Pod(icon.face), w.Pod(icon.texels);
         },
         [](serial::Reader& r) {
             std::unordered_map<uint32_t, ButtonIcon> icons;
             for (uint32_t n = r.Pod<uint32_t>(), i = 0; i < n && r.ok(); i++) {
                 const uint32_t tex = r.Pod<uint32_t>();
                 ButtonIcon& icon = icons[tex];
                 r.Pod(icon.face), r.Pod(icon.texels);
             }
             if (!r.ok()) return false;
             std::lock_guard lock(g_button_icon_lock);
             g_button_icons = std::move(icons);
             return true;
         }),
     true);
constexpr uint32_t kResourceTexture = 0x24;

// the face button an icon's resource name is (its last path part, before any extension, any case), -1 none
int FaceOfName(std::string_view name) {
    if (const size_t slash = name.find_last_of("\\/"); slash != std::string_view::npos) name.remove_prefix(slash + 1);
    if (const size_t dot = name.find('.'); dot != std::string_view::npos) name = name.substr(0, dot);
    if (name.size() != 6) return -1;
    char lower[6];
    for (int i = 0; i < 6; i++) lower[i] = char(std::tolower(static_cast<unsigned char>(name[i])));
    if (std::string_view(lower + 1, 5) != "_butt") return -1;
    switch (lower[0]) {
        case 'a': return 0;
        case 'b': return 1;
        case 'x': return 2;
        case 'y': return 3;
        default: return -1;
    }
}
}  // namespace

namespace {
// a resource res loaded under the name at name_va: its texture tagged as a face button's icon, or untagged
void TagIcon(uint32_t name_va, uint32_t res) {
    if (!name_va || !res) return;
    const uint32_t tex = res + kResourceTexture;
    const char* s = static_cast<const char*>(kernel::HostPtr(name_va));
    const int face = FaceOfName(std::string_view(s, strnlen(s, 256)));
    std::lock_guard lock(g_button_icon_lock);
    if (face < 0) {
        g_button_icons.erase(tex);
        return;
    }
    g_button_icons[tex] = {face, R32(tex + 4)};
    if (TraceMouse()) LOGR("menu mouse: button %d icon %s, texture %08X", face, s, tex);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00075E90);
X86_FUNC(sub_00075E90) {
    const uint32_t name = R32(ctx.esp + 4), out = R32(ctx.esp + 8);
    __imp__sub_00075E90(ctx, base);
    if (out) TagIcon(name, R32(out));
}

namespace {

// The resource table 0x84D458 holds every resource loaded by path, whichever way: 0x75E90's requests and the loads
// that go to its loader 0x63680 directly (the pause UI's icons among them, loaded so before any 0x75E90). 0x65
// buckets of 8 bytes from +8, each the first entry's link; an entry (0x61ED0, made by 0x63550) has its path at +8
// (a string), its hash at +0xC, its link at +0x10 (the next entry's link at +0x14) and its resource at +0x18 (what
// 0x75E90 returns), whose D3D texture is at +0x24.
// The path of the resource whose texture tex is, empty if none in the table
std::string ResourcePath(uint32_t tex) {
    constexpr uint32_t kTable = 0x84D458, kBuckets = 0x65, kLinkNext = 4, kEntryPath = 8, kEntryLink = 0x10;
    constexpr uint32_t kEntryResource = 0x18;
    if (tex < kResourceTexture) return {};
    const uint32_t res = tex - kResourceTexture;
    int left = 20000;  // links walked at most
    for (uint32_t b = 0; b < kBuckets; b++) {
        for (uint32_t link = R32(kTable + 8 + b * 8); link && left-- > 0; link = R32(link + kLinkNext)) {
            if (!mem::IsCommitted(link) || !mem::IsCommitted(link + 7)) break;
            const uint32_t entry = link - kEntryLink;
            if (R32(entry + kEntryResource) != res) continue;
            const uint32_t path = R32(entry + kEntryPath);
            std::string out;
            for (uint32_t i = 0; path && i < 256 && mem::IsCommitted(path + i); i++) {
                const char c = char(mem::Base()[path + i]);
                if (!c) return out;
                out += c;
            }
            return {};
        }
    }
    return {};
}

// the face button a texture is the icon of (0 A, 1 B, 2 X, 3 Y), -1 for any other (ButtonIcon). An icon the loader
// hook did not see is known by its path in the resource table (ResourcePath, looked up once while its texels stay)
int Button(uint32_t tex) {
    std::lock_guard lock(g_button_icon_lock);
    const uint32_t texels = R32(tex + 4);
    if (const auto it = g_button_icons.find(tex); it != g_button_icons.end()) {
        if (texels == it->second.texels) return it->second.face;
        g_button_icons.erase(it);
    }
    const std::string path = ResourcePath(tex);
    // the path is aid\texture\<folder>\<name>\default.xpr (0x5E4E0): the name the part before the last, or the last
    // if it is the name
    std::string_view parent = path;
    if (const size_t last = parent.find_last_of("\\/"); last != std::string_view::npos) parent = parent.substr(0, last);
    int face = path.empty() ? -1 : FaceOfName(path);
    if (face < 0 && !parent.empty() && parent.size() < path.size()) face = FaceOfName(parent);
    if (TraceMouse()) LOGR("menu mouse: texture %08X resource path '%s', face %d", tex, path.c_str(), face);
    g_button_icons[tex] = {face, texels};  // -1 kept too, so the table is walked once a texture
    return face;
}

}  // namespace

// A frontend options page's value rows ("Number of Lives", "Timer") have the triggers' icons either side of the value,
// drawn by 0x20C6E0's tail: the icon's resource from 0x1F5310 (LT: l_butt, or g_butt, s_butt or i_butt by the
// console's language) and 0x1F53B0 (RT: r_butt or d_butt), each drawn by 0x21D4B0 through the sprite routines. On the
// keyboard the value steps by the move left and right keys (the stick), so while player 1 plays with the keyboard the
// icons are drawn as those keys: TriggerIcon names the action whose key the sprite routines draw until the icon is done.
namespace {
int g_trigger_icon = -1;  // keyboard::Action, -1 none; game thread
}  // namespace

// [[hook]] after 0x20C7D3 (0x1F5310) and 0x20C848 (0x1F53B0): the trigger's icon is drawn next
void ConkerTriggerIconL(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    g_trigger_icon = keyboard::kMoveLeft;
}
void ConkerTriggerIconR(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    g_trigger_icon = keyboard::kMoveRight;
}

// [[hook]] at 0x20C7EB and 0x20C860, 0x21D4B0's returns: the icon drawn
void ConkerTriggerIconDone(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    g_trigger_icon = -1;
}

// [[hook]] at 0x15D59D, 0x15D280's DrawVerticesUP of a screen quad (redrawn HUD art: vertexSight's among them): 48-byte vertices, the
// texture coordinates the sight's stage reads at 16
void ConkerScreenQuadDraw(X86Context& ctx, uint8_t* base) {
    (void)base;
    hud_art::QuadDraw(ctx, 16);
}

// [[hook]] before each of the sprite routines' DrawVerticesUP calls (kSpriteDraws in game.toml): a button's icon, while
// the pause screen is up
void ConkerSpriteDraw(X86Context& ctx, uint8_t* base) {
    (void)base;
    subtitles::BubbleIconQuad(ctx);
    hud_art::QuadDraw(ctx, -1);  // before the mouse's part reads the vertices
    const int64_t now = NowUs();
    const int page = menus::KeyPage();
    if (page < 0) return;
    uint32_t tex;
    {
        std::lock_guard lock(d3d::Lock());
        tex = d3d::State().textures[0];
    }
    if (!tex) return;
    // a frontend option row's trigger icons (TriggerIcon): the keys that step its value, the move left and right ones
    // The icon's quad is as wide as the trigger's art (48 by about 21 of the panel's 256 texels), so the key, about
    // square, is drawn on a square of the quad's height about its middle instead of stretched across it
    if (const int action = g_trigger_icon; action >= 0 && page == menus::kMenuList)
        if (const uint32_t key = prompts::ActionIcon(0, action)) {
            d3d::TextureForNextDraw(0, key);
            const uint32_t count = R32(ctx.esp + 4), data = R32(ctx.esp + 8), stride = R32(ctx.esp + 12);
            if (count && count <= 8 && stride >= 8 && data) {
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (uint32_t i = 0; i < count; i++) {
                    const float x = F32(data + i * stride), y = F32(data + i * stride + 4);
                    x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
                }
                const float mid = (x0 + x1) * 0.5f, half = (y1 - y0) * 0.5f;
                if (x1 - x0 > 2 * half && half > 0)
                    for (uint32_t i = 0; i < count; i++) {
                        const float x = F32(data + i * stride);
                        W32(data + i * stride, std::bit_cast<uint32_t>(x < mid ? mid - half : mid + half));
                    }
            }
        }
    const int b = Button(tex);
    // the icon as a key, while player 1 plays with the keyboard (its shadow too, drawn first): the fixed key
    // keyboard::Pad takes for the button there (the pause screen's on its quit prompt too, whose prompts stay on
    // show), else the bound one
    if (b >= 0) {
        const int fixed = page == menus::kMenuList ? menus::PauseKeys(page, b)[0] : menus::PauseKey(b);
        const uint32_t key =
            menus::FaceFixed(page, b) && fixed ? prompts::KeySprite(0, fixed) : prompts::KeyIcon(0, b);
        if (key) d3d::TextureForNextDraw(0, key);
    }
    if (now - g_pause_us.load(std::memory_order_relaxed) > kShownUs) return;  // the mouse's part: the pause screen
    const uint32_t count = R32(ctx.esp + 4), data = R32(ctx.esp + 8), stride = R32(ctx.esp + 12);
    if (!count || count > 64 || stride < 8 || !data) return;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (uint32_t i = 0; i < count; i++) {
        const float x = F32(data + i * stride), y = F32(data + i * stride + 4);
        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    if (TraceMouse()) {  // each texture the pause screen's sprites use, once
        static std::set<uint32_t> seen;
        if (seen.insert(tex).second)
            LOGR("menu mouse: pause sprite texture %08X (texels %08X) at %.1f,%.1f to %.1f,%.1f, button %d", tex,
                 R32(tex + 4), x0, y0, x1, y1, b);
    }
    if (b < 0) return;
    std::lock_guard lock(g_prompt_lock);
    Prompt& pr = g_prompts[b];
    if (now - pr.seen_us <= kSameFrameUs) {
        pr.x0 = std::min(pr.x0, x0), pr.y0 = std::min(pr.y0, y0);
        pr.x1 = std::max(pr.x1, x1), pr.y1 = std::max(pr.y1, y1);
    } else {
        pr = {x0, y0, x1, y1, now};
    }
    pr.seen_us = now;
}

// A match's weapon panel (0x1CC030, drawn by the HUD 0x1C7C60) shows the buttons as pictures. Its left piece
// (userInterface\invSelectL, drawn from 0x1CC116) has X's icon by the item inside the texture, the right one
// (invSelectR, from 0x1CC1CC) Y's by the weapon, and the box between them is the left trigger's icon on its own
// (userInterface\triggerL, G, I or S by the console's language, 0x1CC620 drawing it from 0x1CC744). Each is a quad of
// 0x1CAD90: four corners at [esp+4]..[esp+0x10] (each an x and a y: top left, top right, bottom left, bottom right),
// the texture at +0x14 and the color at +0x18. It sets the texture (D3DDevice_SetTexture 0x539960, the stage in eax,
// unless [0x771764] says it is set already) and draws by 0x1CA7F0 (the corners pushed, al a shadow first, ebx the
// color), which writes the vertices into the push buffer. While the player whose HUD it is last used the keyboard or
// mouse, the trigger's box is drawn as its key (the texture swapped for the draw, on a smaller square in the box's
// middle), and each piece of the panel has its key drawn over its icon after it, by the same two calls. The keys go at twice the panel's alpha (the panel is
// drawn at about half), so the icon does not show through them.
namespace {
constexpr uint32_t kSetTexture = 0x539960, kHudQuad = 0x1CA7F0;
constexpr uint32_t kTriggerQuad = 0x1CC749;  // 0x1CAD90's return in 0x1CC620, drawing the trigger's box
struct PanelIcon {
    uint32_t ret;  // 0x1CAD90's return, drawing the piece
    int button;  // keyboard::Button
    float u, v, size;  // the icon's centre in the piece's texture (0..1) and the square its key covers
};
// on the pieces' 128 by 128 texels: X's icon spans 95..111 by 48..63, Y's 61..75 by 24..39
constexpr PanelIcon kPanelIcons[] = {
    {0x1CC11B, keyboard::kButtonX, 103.5f / 128, 56.0f / 128, 20.5f / 128},
    {0x1CC1D1, keyboard::kButtonY, 68.5f / 128, 32.0f / 128, 20.5f / 128},
};
constexpr float kTriggerKey = 0.6f;  // the trigger's key, of its box's side
int g_hud_port = -1;             // whose HUD 0x1C7C60 draws, -1 outside it. Game thread
uint32_t g_trigger_texture = 0;  // the trigger's box's own texture, while its key's sprite stands in
uint32_t g_art_texture = 0;      // a quad's own texture, while redrawn art's larger picture stands in
uint32_t g_corners = 0;          // a panel key's four corners in guest memory
uint32_t g_trigger_corners = 0;  // the trigger key's

void SetTexture(X86Context& ctx, uint32_t tex) {
    ctx.eax = 0;
    kernel::CallGuest(ctx, kSetTexture, {tex});
}

uint32_t KeyAlpha(uint32_t color) { return std::min(0xFFu, (color >> 24) * 2) << 24 | (color & 0xFFFFFF); }

// a key's square of side size (of the quad's) centred at u, v on the quad with these corners (top left, top right,
// bottom left), written as four corners to out (allocated the first time)
void KeySquare(uint8_t* base, uint32_t& out, uint32_t tl, uint32_t tr, uint32_t bl, float u, float v, float size) {
    if (!out) out = mem::AllocHostSystem(32);
    const float x = F32(tl), y = F32(tl + 4);
    const float ux = F32(tr) - x, uy = F32(tr + 4) - y, vx = F32(bl) - x, vy = F32(bl + 4) - y;
    const float h = size / 2;
    const float corners[4][2] = {{u - h, v - h}, {u + h, v - h}, {u - h, v + h}, {u + h, v + h}};
    for (int c = 0; c < 4; c++) {
        const float at[2] = {x + ux * corners[c][0] + vx * corners[c][1], y + uy * corners[c][0] + vy * corners[c][1]};
        std::memcpy(base + out + c * 8, at, 8);
    }
}
}  // namespace

void menus::HudPlayer(uint32_t hud) {
    g_hud_port = -1;
    constexpr uint32_t kInventory = 0x38, kOwner = 0x0C, kActionsIndex = 0x60;
    if (!hud || !mem::IsCommitted(hud + kInventory)) return;
    const uint32_t inventory = R32(hud + kInventory);
    if (!inventory || !mem::IsCommitted(inventory + kOwner)) return;
    const uint32_t player = R32(inventory + kOwner);
    if (!player || !mem::IsCommitted(player + kActionsIndex)) return;
    const uint16_t port = kernel::G<uint16_t>(player + kActionsIndex);
    if (port < input::kPorts) g_hud_port = port;
}

// [[hook]] at 0x1CB031, 0x1CAD90 about to draw its quad (its texture set): redrawn HUD art larger than its square drawn
// so (hud_art::HudQuad), or the trigger's box as its key
void ConkerHudQuad(X86Context& ctx, uint8_t* base) {
    if ((g_art_texture = hud_art::HudQuad(ctx))) return;
    if (g_hud_port < 0 || R32(ctx.esp + 8) != kTriggerQuad) return;
    const uint32_t key = prompts::ButtonIcon(g_hud_port, keyboard::kButtonLT);
    if (!key) return;
    g_trigger_texture = R32(ctx.esp + 0x1C);
    SetTexture(ctx, key);
    W32(ctx.esp + 0x20, KeyAlpha(R32(ctx.esp + 0x20)));  // the color, read into ebx next
    // the corners, read next: the key's smaller square in their place
    KeySquare(base, g_trigger_corners, R32(ctx.esp + 0xC), R32(ctx.esp + 0x10), R32(ctx.esp + 0x14), 0.5f, 0.5f,
              kTriggerKey);
    for (uint32_t c = 0; c < 4; c++) W32(ctx.esp + 0xC + c * 4, g_trigger_corners + c * 8);
    static bool told = false;
    if (!std::exchange(told, true)) LOGI("prompts: the weapon panel's trigger shows its key");
}

// [[hook]] at 0x1CB052, 0x1CAD90's quad drawn (its corners still pushed, ebx the color, esi the texture): the trigger's
// texture back (or the redrawn art's), or a panel piece's key over its icon
void ConkerHudQuadDrawn(X86Context& ctx, uint8_t* base) {
    const uint32_t eax = ctx.eax, ebx = ctx.ebx;
    if (g_art_texture) {
        SetTexture(ctx, g_art_texture);
        g_art_texture = 0;
        ctx.eax = eax;
        return;
    }
    if (g_trigger_texture) {
        SetTexture(ctx, g_trigger_texture);
        g_trigger_texture = 0;
        ctx.eax = eax;
        return;
    }
    if (g_hud_port < 0) return;
    const uint32_t ret = R32(ctx.esp + 0x18);
    for (const PanelIcon& icon : kPanelIcons) {
        if (icon.ret != ret) continue;
        const uint32_t key = prompts::ButtonIcon(g_hud_port, icon.button);
        if (!key) return;
        KeySquare(base, g_corners, R32(ctx.esp), R32(ctx.esp + 4), R32(ctx.esp + 8), icon.u, icon.v, icon.size);
        SetTexture(ctx, key);
        ctx.eax = 0;  // no shadow
        ctx.ebx = KeyAlpha(ebx);
        kernel::CallGuest(ctx, kHudQuad, {g_corners, g_corners + 8, g_corners + 16, g_corners + 24});
        SetTexture(ctx, ctx.esi);
        ctx.eax = eax, ctx.ebx = ebx;
        static bool told = false;
        if (!std::exchange(told, true)) LOGI("prompts: the weapon panel's icons show their keys");
        return;
    }
}

// A match's HUD prompts A where a player can act ("exit" on a vehicle): 0x1C7C60 draws up to five through 0x1C9DF0,
// each fading by its own value. 0x1C9DF0 draws A's icon (texture 0x226, through 0x1CAAA0, which sets it by 0x761F0
// and draws by 0x1CA7F0) pulsing about (320, 100), its half side 26.5 + 4 cos(5t), and its label (0x1F25F0 from
// 0x1C9FBD) 1.4 times 24 right of the icon's middle. With its byte at [esp+0x10] set, for a split screen's view, the
// floats at ecx scale and offset its x, the ones at eax its y, and [esp+0x14] scales the icon. ActionPrompt hands it
// that always, so the icon and label go centred as a pair: the middle moved left by half of what the label adds past
// the icon, the label's width as the text list last drew it (HudTextDrawn; one frame late for a new label, which
// fades in from nothing). While the player last used the keyboard, the icon is drawn as A's key.
namespace {
constexpr float kPromptHalf = 26.5f, kPromptLabel = 24 * 1.4f;  // the icon's mean half side; the label's offset
bool g_action_prompt = false;  // 0x1C9DF0 draws. Game thread
uint32_t g_prompt_key = 0;     // A's key's sprite, drawn for the icon; 0 none
uint32_t g_prompt_pairs = 0;   // 0x1C9DF0's x scale and offset, then its y's (16 bytes of guest memory)
std::unordered_map<std::u16string, float> g_label_width;  // a label's width in the back buffer's pixels
std::set<uint32_t> g_labels;   // text entries the prompts made, not drawn yet
uint32_t g_label_drawing = 0;  // the HUD prompt's label the text list draws, 0 none (HudTextDrawing)
float g_label_x0 = 1e9f, g_label_x1 = -1e9f;  // its glyphs' sides so far

std::u16string Label(uint32_t va) {
    std::u16string s;
    for (uint32_t i = 0; va && i < 128; i++) {
        const uint16_t c = kernel::G<uint16_t>(va + i * 2);
        if (!c) break;
        s.push_back(char16_t(c));
    }
    return s;
}

void WF32(uint32_t va, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    W32(va, v);
}
}  // namespace

void menus::ActionPrompt(X86Context& ctx, uint8_t* base, void (*draw)(X86Context&, uint8_t*)) {
    const uint32_t esp = ctx.esp;
    float sx = 1, ox = 0, sy = 1, oy = 0, scale = 1;
    if (base[esp + 0x10]) {  // a split screen's view
        sx = F32(ctx.ecx), ox = F32(ctx.ecx + 4), sy = F32(ctx.eax), oy = F32(ctx.eax + 4), scale = F32(esp + 0x14);
    }
    float width = 0;
    if (const auto it = g_label_width.find(Label(R32(esp + 0xC))); it != g_label_width.end()) width = it->second;
    // from the icon's left side to the label's right, about the icon's middle
    const float shift = (kPromptLabel + width - kPromptHalf * scale) / 2;
    if (!g_prompt_pairs) g_prompt_pairs = mem::AllocHostSystem(16);
    WF32(g_prompt_pairs, sx), WF32(g_prompt_pairs + 4, ox - shift);
    WF32(g_prompt_pairs + 8, sy), WF32(g_prompt_pairs + 12, oy);
    ctx.ecx = g_prompt_pairs, ctx.eax = g_prompt_pairs + 8;
    W32(esp + 0x10, 1);
    WF32(esp + 0x14, scale);
    g_prompt_key = g_hud_port >= 0 ? prompts::ButtonIcon(g_hud_port, keyboard::kButtonA) : 0;
    g_action_prompt = true;
    draw(ctx, base);
    g_action_prompt = false;
    g_prompt_key = 0;
}

void menus::HudTextMade(uint32_t entry) {
    if (!g_action_prompt) return;
    if (g_labels.size() > 64) g_labels.clear();  // made and never drawn
    g_labels.insert(entry);
}

void menus::HudTextDrawing(uint32_t entry) {
    if (!g_labels.erase(entry)) return;
    g_label_drawing = entry;
    g_label_x0 = 1e9f, g_label_x1 = -1e9f;
}

void menus::HudTextDrawn() {
    const uint32_t entry = std::exchange(g_label_drawing, 0);
    if (!entry || g_label_x1 < g_label_x0) return;
    if (g_label_width.size() > 256) g_label_width.clear();
    g_label_width[Label(entry + 0x28)] = g_label_x1 - g_label_x0;
}

// [[hook]] at 0x1CAD60 in 0x1CAAA0, its texture set (esi) and its quad next: a HUD prompt's A icon as its key
void ConkerHudPromptQuad(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (!g_action_prompt || !g_prompt_key) return;
    const uint32_t eax = ctx.eax, ecx = ctx.ecx, edx = ctx.edx;
    SetTexture(ctx, g_prompt_key);
    ctx.eax = eax, ctx.ecx = ecx, ctx.edx = edx;
    static bool told = false;
    if (!std::exchange(told, true)) LOGR("prompts: the HUD's A prompt shows its key");
}

// [[hook]] at 0x1CAD81, the quad drawn: the icon's texture back, which 0x1CAAA0 keeps as set ([0x771764])
void ConkerHudPromptQuadDrawn(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (!g_action_prompt || !g_prompt_key) return;
    const uint32_t eax = ctx.eax, ecx = ctx.ecx, edx = ctx.edx;
    SetTexture(ctx, ctx.esi);
    ctx.eax = eax, ctx.ecx = ecx, ctx.edx = edx;
}

// The quit prompt (page 2 of the pause screen) asks with the words Yes and No, which the pause UI highlights by the
// pad's down and up; on A, 0x203C87 takes the larger value of its layers 7 and 3, 0 for No (back to the page
// before) and else Yes (0x1F9AB0, quit). Every string is drawn by 0x3D3D00 (the text at [esp+4], from character ecx),
// each glyph a quad of four 28-byte vertices at 0x807230 sent at 0x3D3981; on the pause screen they are in the text's
// own units, which the vertex shader takes through c0..c3 and then the viewport's scale and offset (c-38, c-37).
// While Yes or No draws, ConkerTextQuad keeps its glyphs' box in the back buffer's pixels. The cursor moved over one
// selects it in the prompt's list (ListSelect), and a click on one presses A once it is selected.
namespace {

int g_word = 0;  // the string drawing is Yes (1) or No (2), game thread
std::atomic<int> g_quit_choice{-1};  // the quit keys' answer (AnswerQuit): 1 Yes, 0 No, -1 none
std::atomic<int64_t> g_quit_choice_us{0};
constexpr int64_t kChoiceUs = 500000;  // an answer waits this long for the prompt's A, a chosen word for its list

// a string to match the prompt's words by: its spaces aside, ASCII letters in lower case, up to 16 characters
std::u16string WordKey(uint32_t va) {
    std::u16string w;
    for (uint32_t i = 0; i < 16; i++) {
        char16_t c = kernel::G<uint16_t>(va + i * 2);
        if (!c) break;
        if (c == u' ') continue;
        if (c >= u'A' && c <= u'Z') c = char16_t(c + 32);
        w += c;
    }
    return w;
}

// the prompt's Yes and No in the language the game runs in: the text the string lookup (0x3F9CB0) found for the
// keys YES and NO, the English words until it has
std::mutex g_yes_no_lock;
std::u16string g_yes_no[2] = {u"yes", u"no"};

void KeepYesNo(int word, uint32_t text) {
    std::lock_guard hold(g_yes_no_lock);
    g_yes_no[word] = WordKey(text);
}

// Yes 1, No 2, else 0: the string at va, its spaces aside, in any case
int Word(uint32_t va) {
    const std::u16string w = WordKey(va);
    if (w.empty()) return 0;
    std::lock_guard hold(g_yes_no_lock);
    return w == g_yes_no[0] ? 1 : w == g_yes_no[1] ? 2 : 0;
}

// the word under the point, 0 none
int WordAt(float x, float y, int64_t now) {
    std::lock_guard lock(g_prompt_lock);
    for (int w = 0; w < 2; w++) {
        const Prompt& pr = g_words[w];
        if (now - pr.seen_us <= kShownUs && x >= pr.x0 - kSlack && x <= pr.x1 + kSlack && y >= pr.y0 - kSlack &&
            y <= pr.y1 + kSlack)
            return w + 1;
    }
    return 0;
}

// The frontend's UI page ([[0x85E550]]: [page+0x14] the elements' ids, to [page+0x18], [page+4] the elements): the
// element of the id, 0 none
uint32_t UiElement(int id) {
    constexpr uint32_t kUi = 0x85E550;
    const uint32_t ui = R32(kUi);
    if (!ui) return 0;
    const uint32_t page = R32(ui), ids = R32(page + 0x14), ids_end = R32(page + 0x18), elements = R32(page + 4);
    for (uint32_t at = ids; at && elements && at < ids_end && at - ids < 64 * 4; at += 4)
        if (int32_t(R32(at)) == id) return R32(elements + (at - ids));
    return 0;
}

// A game's picture in the pub zoomed into ([0x776220] past [0x648D10], [0x776278] 0, picture [0x77625E] 3 to 5), run
// by 0x1FB430 by its page's state [0x849874], which is also the id of the UI element holding the page's choice, at
// +0x14 (0x205130). A saved game asks Play or Erase (state 0x1B, a game in progress, the slot's type +0xC 5; 0x14
// for type 4), Erase then Erase Game? Yes or No (0x1A). Play is left of Erase, Yes left of No. The words are the
// frontend's strings PLAY, ERASE, ERASE_YES and ERASE_NO (UIFrontend), kept from the string lookup 0x3F9CB0.
enum SlotWord { kSlotPlay, kSlotErase, kSlotYes, kSlotNo, kSlotWords };
std::u16string g_slot_text[kSlotWords] = {u"play", u"erase", u"yes", u"no"};  // under g_yes_no_lock
Prompt g_slot_boxes[kSlotWords];  // under g_prompt_lock
int g_slot_word = -1;  // the string drawing is this word, game thread

struct SlotChoice {
    int state = 0;
    int left = -1, right = -1;  // the words, -1 when the page asks neither choice
};

SlotChoice ShownSlotChoice() {
    constexpr int kFrontend = 29;
    constexpr uint32_t kZoom = 0x776220, kZoomIn = 0x648D10, kZoomState = 0x776278, kPicture = 0x77625E;
    constexpr uint32_t kState = 0x849874;
    constexpr int kPlayErase = 0x14, kPlayEraseSaved = 0x1B, kEraseConfirm = 0x1A;
    SlotChoice c;
    const uint8_t* b = mem::Base();
    const int picture = int8_t(b[kPicture]);
    if (warp::CurrentLevel() != kFrontend || b[kZoomState] || picture < 3 || picture > 5 ||
        kernel::G<float>(kZoom) < kernel::G<float>(kZoomIn))
        return c;
    c.state = int32_t(R32(kState));
    if (c.state == kPlayErase || c.state == kPlayEraseSaved) c.left = kSlotPlay, c.right = kSlotErase;
    else if (c.state == kEraseConfirm) c.left = kSlotYes, c.right = kSlotNo;
    else {
        static int told = -1;
        if (TraceMouse() && std::exchange(told, c.state) != c.state) LOGR("menu mouse: game page %02X", c.state);
        return c;
    }
    return c;
}

// the word of the page's two under the point, -1 none
int SlotWordAt(const SlotChoice& c, float x, float y, int64_t now) {
    std::lock_guard lock(g_prompt_lock);
    for (const int w : {c.left, c.right}) {
        if (w < 0) continue;
        const Prompt& pr = g_slot_boxes[w];
        if (now - pr.seen_us <= kShownUs && x >= pr.x0 - kSlack && x <= pr.x1 + kSlack && y >= pr.y0 - kSlack &&
            y <= pr.y1 + kSlack)
            return w;
    }
    return -1;
}

bool SlotWordsSeen(const SlotChoice& c, int64_t now) {
    std::lock_guard lock(g_prompt_lock);
    return c.left >= 0 && now - g_slot_boxes[c.left].seen_us <= kShownUs &&
           now - g_slot_boxes[c.right].seen_us <= kShownUs;
}

// The dialogs' words are the items of a UI list (0x249980's: the items' pointers from [list+0x18] to [list+0x1C], each
// its text at +0x14, the cursor at +0x24, which lights its item). The mouse's word is held here until the list with it
// has its cursor there (ListSelect, from the list's input each frame), or for kChoiceUs
std::mutex g_select_lock;
std::u16string g_select;  // the word wanted, empty none; under g_select_lock, as the two below
int64_t g_select_us = 0;
bool g_selected = false;  // the list's cursor got there

void Select(const std::u16string& word) {
    std::lock_guard lock(g_select_lock);
    g_select = word, g_select_us = NowUs(), g_selected = false;
}

bool Selected() {
    std::lock_guard lock(g_select_lock);
    return g_selected;
}

// Yes 0, No 1, as the pause screen's list has them
std::u16string YesNo(int word) {
    std::lock_guard lock(g_yes_no_lock);
    return g_yes_no[word];
}

std::u16string SlotText(int word) {
    std::lock_guard lock(g_yes_no_lock);
    return g_slot_text[word];
}

}  // namespace

int menus::ListSelect(uint32_t list) {
    constexpr uint32_t kItems = 0x18, kItemsEnd = 0x1C, kCursor = 0x24, kText = 0x14;
    std::lock_guard lock(g_select_lock);
    if (g_select.empty() || NowUs() - g_select_us > kChoiceUs) return 0;
    const uint32_t items = R32(list + kItems), end = R32(list + kItemsEnd);
    if (!items || end <= items || end - items > 4 * kMaxItems) return 0;
    for (uint32_t i = 0; i < (end - items) / 4; i++) {
        const uint32_t item = R32(items + i * 4);
        const uint32_t text = item ? R32(item + kText) : 0;
        if (!text || WordKey(text) != g_select) continue;
        const int cursor = int32_t(R32(list + kCursor));
        if (cursor != int(i)) return int(i) > cursor ? 1 : -1;
        g_select.clear();
        g_selected = true;
        return 0;
    }
    return 0;
}

X86_EXTERN_FUNC(__imp__sub_003D3D00);
X86_FUNC(sub_003D3D00) {
    const uint32_t text = R32(ctx.esp + 4);
    const bool pause = NowUs() - g_pause_us.load(std::memory_order_relaxed) <= kShownUs;
    g_word = pause && text ? Word(text + ctx.ecx * 2) : 0;
    g_slot_word = -1;
    if (!pause && text) {
        if (const SlotChoice c = ShownSlotChoice(); c.left >= 0) {
            const std::u16string w = WordKey(text + ctx.ecx * 2);
            std::lock_guard hold(g_yes_no_lock);
            for (const int s : {c.left, c.right})
                if (!w.empty() && w == g_slot_text[s]) g_slot_word = s;
        }
    }
    game_fonts::StringStart();
    __imp__sub_003D3D00(ctx, base);
    g_word = 0;
    g_slot_word = -1;
}

// the glyph's quad being sent (0x3D3981): each vertex in the back buffer's pixels; false if it can't be placed
bool menus::GlyphScreen(float sx[4], float sy[4]) {
    constexpr uint32_t kQuad = 0x807230, kVertex = 0x1C;
    constexpr size_t kC0 = 96, kScale = 96 - 38, kOffset = 96 - 37;  // c0, c-38, c-37 in hardware order
    d3d::FlushPending();
    std::lock_guard lock(d3d::Lock());
    const gpu::State& st = d3d::State();
    const bool programmable = st.vs_handle & 1;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t v = kQuad + i * kVertex;
        float x = F32(v), y = F32(v + 4);
        if (programmable) {
            const float z = F32(v + 8);
            float c[4];
            for (int r = 0; r < 4; r++) {
                const auto& m = st.vsc[kC0 + size_t(r)];
                c[r] = x * m[0] + y * m[1] + z * m[2] + m[3];
            }
            if (!(std::fabs(c[3]) > 1e-6f)) return false;
            x = c[0] / c[3] * st.vsc[kScale][0] + st.vsc[kOffset][0];
            y = c[1] / c[3] * st.vsc[kScale][1] + st.vsc[kOffset][1];
        }
        sx[i] = x, sy[i] = y;
    }
    return true;
}

namespace {
// the glyph's quad being sent (0x3D3981) in the back buffer's pixels; false if it can't be placed
bool GlyphBox(float& x0, float& y0, float& x1, float& y1) {
    float sx[4], sy[4];
    if (!menus::GlyphScreen(sx, sy)) return false;
    x0 = std::min({sx[0], sx[1], sx[2], sx[3]}), x1 = std::max({sx[0], sx[1], sx[2], sx[3]});
    y0 = std::min({sy[0], sy[1], sy[2], sy[3]}), y1 = std::max({sy[0], sy[1], sy[2], sy[3]});
    return true;
}

}  // namespace

// [[hook]] before 0x3D3981, a glyph's quad sent: into Yes's or No's box, or the HUD prompt's label's
void ConkerTextQuad(X86Context& ctx, uint8_t* base) {
    (void)ctx, (void)base;
    display::BriefSubtitleGlyph();  // before the others read the quad
    game_fonts::GlyphQuad();
    display::PlayerMarkerQuad();
    subtitles::BubbleGlyph();
    const bool paused = NowUs() - g_pause_us.load(std::memory_order_relaxed) <= kShownUs;
    if (!paused && !g_word && !g_label_drawing && g_slot_word < 0) return;
    constexpr uint32_t kQuad = 0x807230;
    float x0, y0, x1, y1;
    if (!GlyphBox(x0, y0, x1, y1)) return;
    if (paused) {
        std::lock_guard lock(g_prompt_lock);
        g_pause_glyphs[g_pause_glyph_next] = {x0, y0, x1, y1, NowUs()};
        g_pause_glyph_next = (g_pause_glyph_next + 1) % int(std::size(g_pause_glyphs));
    }
    if (!g_word && !g_label_drawing && g_slot_word < 0) return;
    if (g_slot_word >= 0) {  // a game's page's Play, Erase, Yes or No
        const int64_t now = NowUs();
        std::lock_guard lock(g_prompt_lock);
        Prompt& pr = g_slot_boxes[g_slot_word];
        if (now - pr.seen_us <= kSameFrameUs) {
            pr.x0 = std::min(pr.x0, x0), pr.y0 = std::min(pr.y0, y0);
            pr.x1 = std::max(pr.x1, x1), pr.y1 = std::max(pr.y1, y1);
        } else {
            pr = {x0, y0, x1, y1, now};
        }
        pr.seen_us = now;
        return;
    }
    if (g_label_drawing) {
        g_label_x0 = std::min(g_label_x0, x0), g_label_x1 = std::max(g_label_x1, x1);
        if (!g_word) return;
    }
    const int64_t now = NowUs();
    std::lock_guard lock(g_prompt_lock);
    Prompt& pr = g_words[g_word - 1];
    if (now - pr.seen_us <= kSameFrameUs) {
        pr.x0 = std::min(pr.x0, x0), pr.y0 = std::min(pr.y0, y0);
        pr.x1 = std::max(pr.x1, x1), pr.y1 = std::max(pr.y1, y1);
    } else {
        pr = {x0, y0, x1, y1, now};
    }
    pr.seen_us = now;
}

// [[hook]] before 0x203CE9, the quit prompt's A: eax the value it goes by (0 No), AnswerQuit's instead
void ConkerQuitChoice(X86Context& ctx, uint8_t* base) {
    (void)base;
    const int choice = g_quit_choice.exchange(-1);
    if (choice < 0 || NowUs() - g_quit_choice_us.load() > kChoiceUs) return;
    ctx.eax = uint32_t(choice);
}

namespace {

constexpr uint16_t kPadUp = 1 << 0, kPadDown = 1 << 1, kPadLeft = 1 << 2, kPadRight = 1 << 3;
constexpr int64_t kPressUs = 70000, kGapUs = 70000;  // a press held, then let go, long enough for a frame to see each
constexpr int64_t kRetryHoldUs = 35000, kRetryUs = 400000;  // a step to the mouse's item unanswered: let go, again

struct Pointer {
    float x = -1, y = -1;  // the cursor in the window when last seen
    bool button = false;  // the left button, as last seen
    int target = -1;  // the item the list's cursor goes to
    bool pick = false;  // and A once it is there
    uint16_t press = 0;  // the d-pad press held, or 0 with face
    int face = -1;  // the face button held (its analog: A B X Y), or -1
    int64_t press_us = 0;  // the press's start
    int from = -1;  // the list's cursor when it was pressed
    bool paced = false;  // a step to the mouse's item, held and let go by the list's draws (kPressUs a cap)
    bool released = false;  // and let go, since release_us
    int64_t release_us = 0;
    int64_t step_us = 0;  // the step's first press
    int64_t choose_us = 0;  // a click on a dialog's word, A once its list has it (Selected), 0 none
    int jump = -1;  // the item a frontend list was sent to (g_jump), -1 none
    int64_t jump_us = 0;  // when
    int64_t swipe_us = 0;  // when a finger's swipe last stepped a list
    int64_t miss_us = 0;  // a finger's tap off every item of a list, when (a second one soon after is A), 0 none
    float drag = 0;  // a frontend screen without a list: the mouse's motion up (-) or down not stepped yet, 480 high
    float drag_y = -1;  // and the cursor's y in the frame when last seen there, -1 none
};
Pointer g_pointer;  // game thread
std::atomic<int> g_swipe{0};  // menus::Wheel's swipe of the turn last added
std::atomic<int> g_wheel{0};  // the wheel's turn not stepped yet, 120 a notch
constexpr int kNotch = 120;

// The frontend's item lists (0x2401F0, 0x240570; the multiplayer menus) take the cursor to the mouse's item in the
// frame it points at it, not a press at a time: the list's cursor (a byte, its second argument) is put a step short of
// the item and the step's bit (1 up, 2 down) added to the menu's presses ([0x776238]) for the list's call, so the list
// takes that one step as its own, the move's sound with it. The prongs beside the list ease to the item on a spring
// (0x2B0760 on [0x7768F0] and its speed [0x7768EC], toward [0x7768F4], from 0x2080B0), vel += (gap * 6 - vel) * 14 * dt,
// about half a second to settle; after a move of the mouse's, until the pad steps a list again, they spring at
// kProngGap and kProngSpeed, settled in about a sixth of one.
constexpr uint32_t kMenuPresses = 0x776238, kStepUp = 1, kStepDown = 2;
constexpr int64_t kJumpUs = 150000;  // a jump not taken by then is dropped
std::atomic<int> g_jump{-1};  // the item the next frontend list goes to, from menus::Pad
std::atomic<int64_t> g_jump_us{0};  // when it was asked for
std::atomic<int64_t> g_frontend_us{0};  // a frontend list last ran
bool g_fast_prongs = false;  // game thread
constexpr uint32_t kProngs = 0x7768F0;
constexpr float kProngGap = 18.0f, kProngSpeed = 30.0f;

uint32_t JumpBegin(X86Context& ctx) {
    const int64_t now = NowUs();
    g_frontend_us.store(now);
    const int target = g_jump.exchange(-1);
    const uint32_t presses = R32(kMenuPresses);
    if (presses & (kStepUp | kStepDown)) {  // the pad steps it
        g_fast_prongs = false;
        return 0;
    }
    if (target < 0 || now - g_jump_us.load() > kJumpUs) return 0;
    const uint32_t items = R32(ctx.esp + 4), cursor = R32(ctx.esp + 8);
    if (!items || !cursor) return 0;
    int count = 0;  // 12 bytes an item, up to one of slot 0
    while (count < 64 && R32(items + uint32_t(count) * 12)) count++;
    const int at = int8_t(mem::Base()[cursor]);
    if (target >= count || at == target) return 0;
    const uint32_t step = target > at ? kStepDown : kStepUp;
    mem::Base()[cursor] = uint8_t(int8_t(step == kStepDown ? target - 1 : target + 1));
    W32(kMenuPresses, presses | step);
    g_fast_prongs = true;
    if (TraceMouse()) LOGR("menu mouse: frontend list from %d to %d of %d", at, target, count);
    return step;
}

void JumpEnd(uint32_t added) {
    if (added) W32(kMenuPresses, R32(kMenuPresses) & ~added);
}

// A finger's drag scrolls a list longer than its window (count and headings past [0x6BD4C8]): the text follows the finger,
// runs on from a fling and comes to rest on an item. The draw (0x20C870) eases the text's place [0x849918] (speed
// [0x849920]) toward the cursor's item's [0x84991C], or puts it there outright; after that, at 0x20D143, the place (a
// local at esp+0xC too) is the scroll's instead (ConkerListScroll), and the cursor is sent after it (menus::Pad), the
// item nearest. As the swipes' steps, a drag up goes up the list.
constexpr uint32_t kTextAt = 0x849918, kTextSpeed = 0x849920, kTextTarget = 0x84991C;
constexpr uint32_t kRowHeight = 0x6BD4C4, kRowSpacing = 0x648F10, kHeadingGap = 0x648D10, kListRows = 0x6BD4C8;
constexpr uint32_t kListOpen = 0x6BD4CC, kListScreen = 0x6BD4BC, kFixedScreen = 0x26;
constexpr float kRow = 1.0f / 10;      // a finger's travel for one item, of the window's height
constexpr float kCoast = 0.3f;         // a fling's time constant: it goes its speed's worth of this on
constexpr float kTopSpeed = 40.0f;     // items a second
constexpr float kSettle = 0.1f;        // the time constant to the nearest item from a finger that had stopped
constexpr int64_t kStopTapUs = 250000;  // a tap that stops a fling is not a click, this long after its lift

struct Scroll {
    uint32_t items = 0, screen = 0;  // the list it is of
    int count = 0;
    uint32_t serial = 0;  // the finger's last landing seen (touch::Drag)
    bool scrollable = false, active = false, held = false;
    bool based = false;   // base is the last draw's: the text's place of an item less its own offset
    float base = 0;
    float pos = 0, start = 0;  // the item at the middle, and where it was as the finger landed
    float from = 0, to = 0, tau = kSettle;  // the run on after a lift
    int64_t lift_us = 0, stop_tap_us = 0;
    bool stopped = false;  // the finger landed on a running list
    bool placed = false;   // this draw's text goes at place
    float place = 0;
};
Scroll g_scroll;  // game thread
std::atomic<int> g_scroll_item{-1};  // the item the scroll is at, for the cursor, -1 none

bool Heading(int i) { return mem::Base()[R32(kListItems) + uint32_t(i) * kItemSize + 0x100] != 0; }

// an item's place in the text, against the first's (the draw's [0x84991C])
float ItemOffset(int i) {
    const float h = kernel::G<float>(kRowHeight), pitch = h * kernel::G<float>(kRowSpacing);
    int headings = 0;
    for (int k = 0; k < i; k++) headings += Heading(k);
    return -(float(i) * pitch + float(headings) * h + (Heading(i) ? h * kernel::G<float>(kHeadingGap) : 0.0f));
}

void ScrollStop() {
    g_scroll.active = g_scroll.held = false;
    g_scroll_item.store(-1);
}

void ScrollDraw() {
    Scroll& s = g_scroll;
    s.placed = false;
    const uint32_t items = R32(kListItems), screen = R32(kListScreen);
    const int count = int32_t(R32(kListCount)), cursor = int32_t(R32(kListCursor));
    if (items != s.items || screen != s.screen || count != s.count) {
        ScrollStop();
        s.items = items, s.screen = screen, s.count = count;
        s.based = false;
    }
    int headings = 0;
    for (int i = 0; items && count <= kMaxItems && i < count; i++) headings += Heading(i);
    s.scrollable = items && count > 1 && count <= kMaxItems && cursor >= 0 && cursor < count &&
                   count + headings > int32_t(R32(kListRows)) && screen != kFixedScreen && kernel::G<float>(kListOpen) == 1.0f;
    const touch::MenuDrag d = touch::Drag();
    const bool landed = d.serial != s.serial;
    if (!s.scrollable) {
        ScrollStop();
        s.serial = d.serial;
        return;
    }
    const int64_t now = NowUs();
    const float last = float(count - 1);
    if (landed) {
        s.serial = d.serial;
        s.stopped = s.active && std::fabs(s.to - s.pos) > 0.5f;
        // a touch on a list all but at rest is that touch and no more
        if (s.active && !s.stopped) ScrollStop();
        s.start = s.active ? s.pos : float(cursor);
        s.held = true;
    }
    if (s.held) {
        if (d.vertical) s.active = true;
        if (s.active) {
            float pos = s.start + d.dy / kRow;
            // past an end it gives a little
            if (pos < 0) pos = std::max(pos * 0.3f, -0.4f);
            if (pos > last) pos = last + std::min((pos - last) * 0.3f, 0.4f);
            s.pos = pos;
        }
        if (!d.down && !d.past && !s.stopped) {  // a tap: the list goes back as it was, and the click is the menu's
            ScrollStop();
        } else if (!d.down) {
            s.held = false;
            const float speed = d.vertical ? std::clamp(d.speed / kRow, -kTopSpeed, kTopSpeed) : 0.0f;
            if (s.stopped && !d.vertical) s.stop_tap_us = now + kStopTapUs;
            s.from = s.pos, s.lift_us = now;
            s.to = std::clamp(std::round(s.pos + speed * kCoast), 0.0f, last);
            // its first speed the finger's, where the way to the item allows
            const float way = s.to - s.from;
            s.tau = std::fabs(speed) > 2 && way * speed > 0 ? std::clamp(way / speed, 0.08f, 0.45f) : kSettle;
        }
    } else if (s.active) {
        s.pos = s.to - (s.to - s.from) * std::exp(-float(now - s.lift_us) * 1e-6f / s.tau);
        const bool there = std::fabs(s.to - s.pos) < 0.02f && cursor == int(s.to);
        // (a second past the rest, a cursor that never got there is left)
        if (now >= s.stop_tap_us && (there || now - s.lift_us > int64_t((s.tau * 8 + 1) * 1e6f))) ScrollStop();
    }
    if (!s.active) return;
    const float at = std::clamp(s.pos, 0.0f, last);
    g_scroll_item.store(int(std::lround(at)));
    if (!s.based) return;
    // between two items, and past an end by the row's own pitch
    const int i = std::min(int(at), count - 2);
    const float a = ItemOffset(i), b = ItemOffset(i + 1);
    s.place = s.base + a + (b - a) * (s.pos - float(i));
    s.placed = true;
}

void ScrollDrawn() {
    Scroll& s = g_scroll;
    const int cursor = int32_t(R32(kListCursor));
    if (!s.scrollable || cursor < 0 || cursor >= s.count) return;
    s.base = kernel::G<float>(kTextTarget) - ItemOffset(cursor);
    s.based = true;
}

}  // namespace

// [[hook]] before 0x20D143: the text's place, the game's ease done
void ConkerListScroll(X86Context& ctx, uint8_t* base) {
    (void)base;
    const Scroll& s = g_scroll;
    if (!s.placed) return;
    kernel::G<float>(ctx.esp + 0xC) = s.place;
    kernel::G<float>(kTextAt) = s.place;
    kernel::G<float>(kTextSpeed) = 0;
}

// the spring: xmm0 the frame's seconds, edx the value, ecx its speed, then on the stack the target, the gap's weight
// and the speed's rate (the caller's pushes, popped by it)
X86_EXTERN_FUNC(__imp__sub_002B0760);
X86_FUNC(sub_002B0760) {
    if (ctx.edx == kProngs && g_fast_prongs) {
        uint32_t gap, speed;
        std::memcpy(&gap, &kProngGap, 4);
        std::memcpy(&speed, &kProngSpeed, 4);
        W32(ctx.esp + 8, gap);
        W32(ctx.esp + 12, speed);
    }
    __imp__sub_002B0760(ctx, base);
}

namespace {

// the port whose pad works the menu: a paused match's player ([0x776558]), else a player's with a mouse, else 1's
int MenuPort() {
    constexpr uint32_t kMatchPaused = 0x862D90, kPausing = 0x776558;
    if (mem::Base()[kMatchPaused] && mem::Base()[kPausing] < input::kPorts) return mem::Base()[kPausing];
    for (int p = 0; p < input::kPorts; p++)
        if (input::Has(p, input::Kind::Mouse)) return p;
    return 0;
}

// The pub's Chapters picture, zoomed into ([0x776220] past [0x648D10], [0x776278] 0, picture [0x77625E] 2): 0x1FAF70
// runs it, a page a chapter (byte [0x8498B2], 0 to 8), left and right turning the page ([0x77655F] 0xFF when none is
// turning). The page's scenes are the UI page's element whose id ([ui+0x14] ids, [ui+4] elements, ui = [[0x85E550]])
// is the chapter + 7, its cursor at +0x14 counting only the unlocked scenes (0x1FAE70; 0x1FAEE0 fills it): a
// chapter's scenes are [0x59B3A8 + chapter] - 1 entries of 4 bytes at [0x74CD44 + chapter * 4], each unlocked while
// the progress bit of its word +2 is set ([0x84B290]). The rows of + above and below are past the list's ends.
// A notch of the wheel steps the list up (away) or down, and past its first or last scene turns the page left or right;
// 0 while a page turns (the notch waits), -1 when the chapters are not shown, -2 a drag along the list past its end (nothing to do)
int ChapterStep(bool up, int swipe) {
    constexpr uint32_t kZoom = 0x776220, kZoomIn = 0x648D10, kZoomState = 0x776278, kPicture = 0x77625E;
    constexpr uint32_t kChapter = 0x8498B2, kTurning = 0x77655F, kUi = 0x85E550;
    constexpr uint32_t kSceneCounts = 0x59B3A8, kScenes = 0x74CD44, kProgress = 0x84B290;
    constexpr int kChapters = 9, kPictureChapters = 2, kPageId = 7;
    const uint8_t* b = mem::Base();
    const uint32_t ui = R32(kUi);
    if (!ui || b[kZoomState] || int8_t(b[kPicture]) != kPictureChapters ||
        kernel::G<float>(kZoom) < kernel::G<float>(kZoomIn))
        return -1;
    if (b[kTurning] != 0xFF) return 0;
    const int chapter = int8_t(b[kChapter]);
    if (chapter < 0 || chapter >= kChapters) return -1;
    const int side = up ? kPadLeft : kPadRight;
    // the scenes unlocked
    const uint32_t scenes = R32(kScenes + uint32_t(chapter) * 4), progress = R32(kProgress);
    const int entries = int8_t(b[kSceneCounts + uint32_t(chapter)]) - 1;
    int unlocked = 0;
    for (int i = 0; i < entries && scenes && progress; i++) {
        const uint16_t bit = kernel::G<uint16_t>(scenes + uint32_t(i) * 4 + 2);
        if (b[progress + (bit >> 3)] & (1 << (bit & 7))) unlocked++;
    }
    // the list's cursor
    const uint32_t element = UiElement(chapter + kPageId);
    const int cursor = element ? int32_t(R32(element + 0x14)) : -1;
    if (swipe == 2) return side;  // across: the page, whatever the list
    if (cursor < 0 || cursor >= unlocked) return swipe == 1 ? -2 : side;
    if (swipe == 1 && (up ? cursor == 0 : cursor >= unlocked - 1)) return -2;  // down the list stops at its ends
    const int step = up ? (cursor > 0 ? kPadUp : side) : (cursor < unlocked - 1 ? kPadDown : side);
    if (TraceMouse())
        LOGR("menu mouse: chapter %d scene %d of %d, wheel %s", chapter, cursor, unlocked,
             step == kPadUp ? "up" : step == kPadDown ? "down" : step == kPadLeft ? "left" : "right");
    return step;
}

// the cursor in the back buffer's pixels, false when it is off the picture
bool CursorInFrame(float& x, float& y, float& wx, float& wy, float& bw, float& bh) {
    float ww, wh;
    if (!app::Cursor(wx, wy, ww, wh) || ww <= 0 || wh <= 0 || !BackBuffer(bw, bh)) return false;
    const float aspect = app::FrameAspect();
    const float vw = std::min(ww, wh * aspect), vh = vw / aspect;
    x = (wx - (ww - vw) / 2) / vw * bw;
    y = (wy - (wh - vh) / 2) / vh * bh;
    const bool in = x >= 0 && y >= 0 && x < bw && y < bh;
    // a match's pause menu is drawn 4:3 in the middle: the point on the frame the title drew
    if (const float wider = aspect * 0.75f; wider >= 1.01f && display::MatchPauseCentred())
        x = (x - bw / 2) * wider + bw / 2;
    return in;
}

// the point in the panel's texture, in its units around its middle with y down the screen: through the quad under it,
// its texture coordinates weighed by where in the quad's triangles it falls. The coordinates are a fraction of the
// texture's side, or texels for one past 1.5; which way each runs on the screen comes from the first quad.
bool InTexture(const List& l, float px, float py, float bw, float bh, float& tx, float& ty, int& quad) {
    if (!l.quad_count) return false;
    float sx[4], sy[4];
    bool flip_u = false, flip_v = false, texels = false;
    {
        const Quad& q = l.quads[0];
        float mu = 0, mv = 0, mx = 0, my = 0;
        for (int i = 0; i < 4; i++) {
            if (!Screen(l.camera, q.v[i], bw, bh, sx[i], sy[i])) return false;
            mu += q.v[i].u / 4, mv += q.v[i].v / 4, mx += sx[i] / 4, my += sy[i] / 4;
            texels = texels || std::fabs(q.v[i].u) > 1.5f || std::fabs(q.v[i].v) > 1.5f;
        }
        float cu = 0, cv = 0;
        for (int i = 0; i < 4; i++) cu += (q.v[i].u - mu) * (sx[i] - mx), cv += (q.v[i].v - mv) * (sy[i] - my);
        flip_u = cu < 0, flip_v = cv < 0;
    }
    for (int k = 0; k < l.quad_count; k++) {
        const Quad& q = l.quads[k];
        bool front = true;
        for (int i = 0; i < 4 && front; i++) front = Screen(l.camera, q.v[i], bw, bh, sx[i], sy[i]);
        if (!front) continue;
        constexpr int kTriangles[2][3] = {{0, 1, 2}, {0, 2, 3}};
        for (const auto& t : kTriangles) {
            const int a = t[0], b = t[1], c = t[2];
            const float d = (sy[b] - sy[c]) * (sx[a] - sx[c]) + (sx[c] - sx[b]) * (sy[a] - sy[c]);
            if (std::fabs(d) < 1e-6f) continue;
            const float wa = ((sy[b] - sy[c]) * (px - sx[c]) + (sx[c] - sx[b]) * (py - sy[c])) / d;
            const float wb = ((sy[c] - sy[a]) * (px - sx[c]) + (sx[a] - sx[c]) * (py - sy[c])) / d;
            const float wc = 1 - wa - wb;
            if (wa < 0 || wb < 0 || wc < 0) continue;
            const float scale = texels ? 1 / kTexture : 1;
            float u = (wa * q.v[a].u + wb * q.v[b].u + wc * q.v[c].u) * scale;
            float v = (wa * q.v[a].v + wb * q.v[b].v + wc * q.v[c].v) * scale;
            if (flip_u) u = 1 - u;
            if (flip_v) v = 1 - v;
            tx = (u - 0.5f) * kTexture, ty = (v - 0.5f) * kTexture;
            quad = k;
            return true;
        }
    }
    return false;
}

int Hit(const List& l, float x, float y) {
    for (int i = 0; i < l.count; i++) {
        const Item& it = l.items[i];
        if (it.x0 <= it.x1 && x >= it.x0 - kSlack && x <= it.x1 + kSlack && y >= it.y0 - kSlack && y <= it.y1 + kSlack)
            return i;
    }
    return -1;
}

}  // namespace

// the game ignores Start (0x1F77F9): a cutscene script switched pausing off ([0x849870], op 0x62), or it is the level 0x18
// cutscene with [0x7655D7] set
bool PauseOff() {
    const uint8_t* m = mem::Base();
    return m[0x849870] || (m[0x7FA1F8] == 0x18 && m[0x76F0E0] == 1 && m[0x76F0DC] == 1 && m[0x7655D7]);
}

// the touch controller is gone, taps still read, over the launch movies, a load and the frontend's attract video
[[maybe_unused]] const bool g_touch_cover_query = (touch::SetCoverQuery([] {
    constexpr uint32_t kFrontendState = 0x776574;
    constexpr uint8_t kAttract = 0x10;
    if (loading::Active()) return 2;
    if (!g_booted) return 1;
    // a cutscene (4: one where the game ignores Pause): no controller drawn, a finger held is a button held (the hold to skip)
    // (the flags drop for a few frames between back-to-back cutscenes: held for a moment so the controller stays hidden)
    static std::atomic<int64_t> last_cutscene_us{0};
    constexpr int64_t kCutsceneGapUs = 600000;
    const int64_t now = NowUs();
    // the pause screen is up (it is drawn each frame it runs): its Back and Options are wanted, cutscene or not
    if (now - g_pause_us.load(std::memory_order_relaxed) <= kShownUs || mem::Base()[0x862D90])
        return !g_booted || (warp::Frontend() && mem::Base()[kFrontendState] == kAttract) ? 1 : 0;
    if (mem::Base()[0x76EC82] == 1 || mem::Base()[0x76F0E0] == 1) {
        last_cutscene_us.store(now, std::memory_order_relaxed);
        return PauseOff() ? 4 : 3;
    }
    const int64_t last = last_cutscene_us.load(std::memory_order_relaxed);
    if (last && now - last < kCutsceneGapUs) return PauseOff() ? 4 : 3;
    return !g_booted || (warp::Frontend() && mem::Base()[kFrontendState] == kAttract) ? 1 : 0;
}), true);

// the touch controller steps back to Back and Menu where drags and taps drive the menu: the frontend, single player's
// pause screen (drawn each frame it runs) and a match's pause menu
[[maybe_unused]] const bool g_touch_query = (touch::SetMenuQuery([] {
    constexpr uint32_t kMatchPaused = 0x862D90;
    // (a match's other menus, the spawn point choice among them, are the game's own list menus: mouse::GameMenu)
    return (warp::CurrentLevel() >= 0 && warp::Frontend()) || mem::Base()[kMatchPaused] || (warp::Multiplayer() && mouse::GameMenu()) ||
           NowUs() - g_pause_us.load(std::memory_order_relaxed) <= kShownUs;
}), true);

// the photo button: single player in play (no menu, cutscene, movie or load), and photo mode's own controls while it is on
[[maybe_unused]] const bool g_touch_photo_query = (touch::SetPhotoQuery([] {
    if (photo::Active()) return 2;
    return warp::CurrentLevel() >= 0 && !warp::Frontend() && !warp::Multiplayer() && !mem::Base()[0x7819D5] ? 1 : 0;
}, photo::Toggle), true);

// Black and White show in a match only
[[maybe_unused]] const bool g_touch_match_query = (touch::SetMatchQuery([] { return mem::Base()[0x7819D5] != 0; }), true);

// a tap is a swing while the bat or a sword is in hand
[[maybe_unused]] const bool g_touch_melee_combat_query = (touch::SetMeleeCombatQuery([] { return bat_combo::MeleeCombat(); }), true);
[[maybe_unused]] const bool g_touch_melee_query = (touch::SetMeleeQuery([] { return bat_combo::Melee(); }), true);

// standing on a context-sensitive pad: 0x2CAE00 (the player's record in ecx, the zone in eax) runs every tick while the
// player overlaps one, so Combat is a lightbulb for a moment after its last call
namespace {
std::atomic<int64_t> g_pad_us{-1000000};
}
X86_EXTERN_FUNC(__imp__sub_002CAE00);
X86_FUNC(sub_002CAE00) {
    if (ctx.ecx && ctx.ecx == R32(0x84A5F8)) g_pad_us.store(NowUs(), std::memory_order_relaxed);
    __imp__sub_002CAE00(ctx, base);
}
[[maybe_unused]] const bool g_touch_pad_query = (touch::SetPadQuery([] {
    return NowUs() - g_pad_us.load(std::memory_order_relaxed) < 200000;
}), true);

// The controllable barrel (Haunted Barrel Roll): 0x2F1620 starts a clip (edx its id) on an object ([esp+4]); the first
// player's barrel clips (770, 771, 2015) set the flag, any other clip it starts clears it, and a level change does too.
namespace {
std::atomic<bool> g_barrel{false};
std::atomic<int> g_barrel_level{-1};
}
X86_EXTERN_FUNC(__imp__sub_002F1620);
X86_FUNC(sub_002F1620) {
    if (R32(ctx.esp + 4) && R32(ctx.esp + 4) == R32(0x84A5F8)) {
        const uint32_t clip = ctx.edx;
        g_barrel.store(clip == 770 || clip == 771 || clip == 2015, std::memory_order_relaxed);
        g_barrel_level.store(warp::CurrentLevel(), std::memory_order_relaxed);
    }
    __imp__sub_002F1620(ctx, base);
}
[[maybe_unused]] const bool g_touch_barrel_query = (touch::SetBarrelQuery([] {
    return g_barrel.load(std::memory_order_relaxed) && g_barrel_level.load(std::memory_order_relaxed) == warp::CurrentLevel();
}), true);

// X is Reload: drawn while the equipped weapon has a magazine
[[maybe_unused]] const bool g_touch_gun_query = (touch::SetGunQuery([] { return bat_combo::Reloadable(); }), true);
[[maybe_unused]] const bool g_touch_tank_query = (touch::SetTankQuery([] { return mouse::InTank(0); }), true);
// the alien fight, from the game's own checkpoints. EndArena (level 64) runs "End Arena" (180) until Conker pulls the lever,
// "Fight The Alien" without the suit (181, task FightTheAlienNoSuit) through the door's cutscene and the walk to the suits, and
// "Fight The Alien" (182, task FightTheAlien) from the cutscene that puts him in the suit on. The task table 0x74D008 names
// each checkpoint's task by its number (pairs of pointers: 182 is FightTheAlien, 181 NoSuit). A task's record exists only
// while its checkpoint runs (0x35D010 makes it when a script or the level start asks for it, 0x35D1D0 lists it by
// checkpoint), so a checkpoint runs while its record is in the task list [0x801904] (count the word [0x801900], next at +0x34,
// the checkpoint in the low 10 bits of +0, its level at +4) and no progress bit ([0x84B290]) says it is over.
namespace {
bool CheckpointRunning(int checkpoint, int level) {
    constexpr uint32_t kTaskCount = 0x801900, kTaskList = 0x801904, kNext = 0x34, kCheckpointBits = 0x84B290;
    if (mem::Base()[0x7819D5] || warp::Frontend() || warp::CurrentLevel() != level) return false;
    const uint32_t bits = R32(kCheckpointBits);
    if (bits && mem::IsCommitted(bits + (checkpoint >> 3)) && (mem::Base()[bits + (checkpoint >> 3)] >> (checkpoint & 7) & 1)) return false;
    const int n = int(R32(kTaskCount) & 0xFFFF);
    uint32_t rec = R32(kTaskList);
    for (int i = 0; i < n && i < 512 && rec && mem::IsCommitted(rec) && mem::IsCommitted(rec + kNext + 3); i++, rec = R32(rec + kNext))
        if ((R32(rec) & 0x3FF) == uint32_t(checkpoint) && R32(rec + 4) == uint32_t(level)) return true;
    return false;
}
constexpr int kEndArena = 64;
}  // namespace
// the mech suit is on while checkpoint 182 runs
bool menus::InMechSuit() { return CheckpointRunning(182, kEndArena); }
// the alien is there and the suit not yet on: checkpoint 181. The original's combat button does nothing there but stop a
// running Conker in place, so the pad's B is dropped (keyboard::Pad) and Combat is not drawn
bool menus::AlienNoSuit() { return CheckpointRunning(181, kEndArena); }
[[maybe_unused]] const bool g_touch_alien_query = (touch::SetAlienQuery([] { return menus::InMechSuit(); }), true);
[[maybe_unused]] const bool g_xr_single_player_query = (gpu::xr::SetSinglePlayerQuery([] { return !warp::Multiplayer(); }), true);
[[maybe_unused]] const bool g_touch_nocombat_query = (touch::SetNoCombatQuery([] { return menus::AlienNoSuit(); }), true);
// the lava race, from the race task's own script (the task asset of "Ugga Lava Race", checkpoint 131 of VolcanoRace, level 50,
// run by the task VM 0x35E210). The level begins on foot; the task's per-frame stage tests (script lines 0xE5..0xC3) whether
// the player stands on the board ([player+0x568]+0x66, the script's query 0x30 on the player) or the race has begun already,
// and the first frame it does it sets its variable at byte 184 (the record's variables are at [record+0x14] from the record)
// to 1 and starts the race: the track's zone, the racers, the timer. Nothing clears it until the record is made again (a
// death loads the level again). The record is the running checkpoint's, found as the achievements do (list [0x801904], count
// the word [0x801900], next at +0x34, the checkpoint in the low 10 bits of +0, its level at +4, +0xC the variables' size).
// The race ends with the task's completion, so a set bit for checkpoint 131 ([0x84B290]) is no race either.
[[maybe_unused]] const bool g_touch_race_query = (touch::SetRaceQuery([] {
    constexpr int kVolcanoRace = 50, kRaceTask = 131;
    constexpr uint32_t kTaskCount = 0x801900, kTaskList = 0x801904, kNext = 0x34, kVars = 0x14, kSize = 0xC, kStarted = 184;
    constexpr uint32_t kCheckpointBits = 0x84B290;
    if (mem::Base()[0x7819D5] || warp::Frontend() || warp::CurrentLevel() != kVolcanoRace) return false;
    const uint32_t bits = R32(kCheckpointBits);
    if (bits && mem::IsCommitted(bits + (kRaceTask >> 3)) && (mem::Base()[bits + (kRaceTask >> 3)] >> (kRaceTask & 7) & 1)) return false;
    const int n = int(R32(kTaskCount) & 0xFFFF);
    uint32_t rec = R32(kTaskList);
    for (int i = 0; i < n && i < 512 && rec && mem::IsCommitted(rec) && mem::IsCommitted(rec + kNext + 3); i++, rec = R32(rec + kNext)) {
        if ((R32(rec) & 0x3FF) != kRaceTask || R32(rec + 4) != kVolcanoRace) continue;
        const uint32_t vars = rec + R32(rec + kVars);
        return R32(rec + kSize) >= kStarted + 4 && mem::IsCommitted(vars + kStarted + 3) && R32(vars + kStarted) != 0;
    }
    return false;
}), true);
// swimming, from the game's own flags: the player's record (the first of those at [0x84A5F8], 0x6D0 bytes each) has +0x1B5
// at 1 in water, and the byte at +0x2D of the state it points to (+0x568) is clear under the surface and set on it (0x2D3CC0
// tests exactly this, outside a match; 0x2D3CF0, the underwater controls, runs only while it is clear, reading B held as
// up and A held as down: +30 and -30 on the vertical speed, constants 0x648E5C and 0x649388).
// On the surface the game lets him under (0x2D6570, which clears +0x2D) only where all of this holds, besides the B press
// that asks: no match, a level but 0x29, the record's +0x564 set with [[+0x564]+0xC0] not 0x100, bit 0 of the state's +0x2C
// clear, and bit 0 of [0x801A00] set (the save's, 0x35DA10 sets it from [[0x84B290]+0xF]). Where any fails B does not dive.
// 0 not swimming, 1 on the surface where he can dive, 2 under it, 3 on the surface where he cannot dive
[[maybe_unused]] const bool g_touch_swim_query = (touch::SetSwimQuery([] {
    constexpr uint32_t kPlayers = 0x84A5F8, kInWater = 0x1B5, kState = 0x568, kOnSurface = 0x2D, kNoDive = 0x2C;
    constexpr uint32_t kHolder = 0x564, kHolderKind = 0xC0, kHolderNoDive = 0x100, kSaved = 0x801A00;
    constexpr int kNoDiveLevel = 0x29;
    if (mem::Base()[0x7819D5] || warp::Frontend()) return 0;
    const uint32_t player = R32(kPlayers);
    if (!player || !mem::IsCommitted(player + kInWater) || !mem::IsCommitted(player + kState + 3) ||
        !mem::IsCommitted(player + kHolder + 3))
        return 0;
    if (mem::Base()[player + kInWater] != 1) return 0;
    const uint32_t state = R32(player + kState);
    if (!state || !mem::IsCommitted(state + kOnSurface)) return 0;
    if (!mem::Base()[state + kOnSurface]) return 2;
    const uint32_t holder = R32(player + kHolder);
    const bool dive = warp::CurrentLevel() != kNoDiveLevel && holder && mem::IsCommitted(holder + kHolderKind + 3) &&
                      R32(holder + kHolderKind) != kHolderNoDive && !(mem::Base()[state + kNoDive] & 1) &&
                      (mem::Base()[kSaved] & 1);
    return dive ? 1 : 3;
}), true);
// a match's wheels (touch_wheel.cpp): the touch controller's columns ask how many items one lists and choose among them
[[maybe_unused]] const bool g_touch_wheel_query = (touch::SetWheelQuery(touch_wheel::Count), touch::SetWheelSelect(touch_wheel::Select), true);
// in a vehicle the three buttons under the wheels give way: the steed keeps its weapon mode, the others lose all
[[maybe_unused]] const bool g_touch_vehicle_query = (touch::SetVehicleQuery(touch_wheel::Vehicle), true);
[[maybe_unused]] const bool g_touch_chute_query = (touch::SetChuteQuery(parachute::Touch), touch::SetEjectQuery(eject::Ready), true);
[[maybe_unused]] const bool g_touch_posture_query = (touch::SetPostureQuery(touch_wheel::CanPosture), touch::SetZoomQuery(touch_wheel::CanZoom), true);
// off the ground: 0x2D5340 takes the character as standing on it when the height above it, [player+0xDC] (0x2ED170 writes it
// each tick: the height less the ground under, and zero once within 0.1 of it), is at most the float at 0x648CE4 (10.0)
[[maybe_unused]] const bool g_touch_air_query = (touch::SetAirQuery([] {
    constexpr uint32_t kPlayers = 0x84A5F8, kHeight = 0xDC, kStanding = 0x648CE4;
    if (mem::Base()[0x7819D5] || warp::Frontend()) return false;
    const uint32_t player = R32(kPlayers);
    if (!player || !mem::IsCommitted(player + kHeight + 3)) return false;
    return kernel::G<float>(player + kHeight) > kernel::G<float>(kStanding);
}), true);
// a match's camera is zoomed in on foot (a sniper's scope): the view's aim-mode flag is set and the weapon camera's mode is 2, as
// mouse::TankAim tests it; the touch camera thumb drags then, the game's zoomed aim turning slowly by a stick
[[maybe_unused]] const bool g_touch_scope_query = (touch::SetScopeQuery([] {
    constexpr uint32_t kPlayers = 0x84A5F8, kView = 0x04, kAimMode = 0x8CF, kCamera = 0x3E4, kAiming = 0x2B0, kVehicle = 0x135;
    if (!mem::Base()[0x7819D5]) return false;
    const uint32_t player = R32(kPlayers);
    if (!player || !mem::IsCommitted(player + kCamera + 3) || !mem::IsCommitted(player + kVehicle)) return false;
    const uint32_t view = R32(player + kView), cam = R32(player + kCamera);
    if (!view || !cam || !mem::IsCommitted(view + kAimMode) || !mem::IsCommitted(cam + kAiming + 3)) return false;
    return mem::Base()[view + kAimMode] && R32(cam + kAiming) == 2 && !mem::Base()[player + kVehicle];
}), true);
// a match's buttons by the first player's profile scheme (Emily, Victoria, Samantha, Elspeth): which pad buttons jump, reload and
// zoom, and whether the sticks are swapped. keyboard's Button numbers become the touch controller's (a pad bit below 8, else
// 8 plus the analog index)
[[maybe_unused]] const bool g_touch_controls_query = (touch::SetMatchControlsQuery([](touch::MatchControls& c) {
    const int scheme = keyboard::Scheme(0);
    auto id = [](int b) {
        if (b == keyboard::kButtonLS) return 6;
        if (b == keyboard::kButtonRS) return 7;
        return b >= 0 && b <= keyboard::kButtonRT ? 8 + b : -1;
    };
    if (const int b = id(keyboard::Drives(scheme, keyboard::kJump)); b >= 0) c.jump = b;
    if (const int b = id(keyboard::Drives(scheme, keyboard::kReload)); b >= 0) c.reload = b;
    if (const int b = id(keyboard::Drives(scheme, keyboard::kAim)); b >= 0) c.zoom = b;
    c.southpaw = keyboard::Southpaw(scheme);
}), true);
[[maybe_unused]] const bool g_touch_aim_query = (touch::SetAimQuery([] { return bat_combo::Aiming() || touch_wheel::SingleTap(); }), true);
// the modes a context-sensitive pad starts, which B leaves (bat_combo::Aiming)
[[maybe_unused]] const bool g_touch_toggle_query = (touch::SetToggleQuery([] { return bat_combo::Aiming(true); }), true);
[[maybe_unused]] const bool g_touch_ranged_query = (touch::SetRangedQuery([] { return bat_combo::Ranged(); }), true);

// the pub with no picture zoomed into and no list up: its row of pictures, where Back asks to quit
[[maybe_unused]] const bool g_touch_back_query = (touch::SetBackQuery([] {
    constexpr uint32_t kZoom = 0x776220, kZoomIn = 0x648D10, kFrontendUi = 0x85E550;
    constexpr int kFrontend = 29;
    if (warp::CurrentLevel() != kFrontend || !R32(kFrontendUi)) return false;
    if (kernel::G<float>(kZoom) >= kernel::G<float>(kZoomIn)) return false;
    std::lock_guard lock(g_list_lock);
    return NowUs() - g_shown.shown_us > kShownUs;
}), true);

void menus::Wheel(int turn, int swipe) {
    if (!ui::Open()) g_swipe.store(swipe), g_wheel.fetch_add(turn);  // the settings menu keeps its own wheel turns
}

void menus::Paused() { g_pause_us.store(NowUs(), std::memory_order_relaxed); }

int menus::KeyPage() {
    using menus::kMenuList;
    // 0 the pause screen, 2 the quit prompt over it, which keeps its prompts on show (sub_00203B50 in gamepad.cpp)
    constexpr uint32_t kPage = 0x849AF8, kMatchPaused = 0x862D90;
    const int64_t now = NowUs();
    if (now - g_pause_us.load(std::memory_order_relaxed) <= kShownUs) {
        const uint32_t page = R32(kPage);
        return page == 0 || page == 2 ? int(page) : -1;
    }
    // a menu list (the frontend's multiplayer menus, A Select and B Back); anywhere in the frontend too, whose screens
    // without such a list (the multiplayer character choice) prompt A and B as well, the pub's pictures aside, where
    // Escape stays the console's Start and opens the settings menu (gamepad::Pad); and a match's pause menu and its
    // quit prompt (A Yes, B No) while player 1 ([0x776558], the port) paused it, the keys being port 0's
    constexpr uint32_t kPausing = 0x776558;
    if (mem::Base()[kMatchPaused]) return mem::Base()[kPausing] == 0 ? kMenuList : -1;
    if (warp::Frontend() && !gamepad::Pub()) return kMenuList;
    std::lock_guard lock(g_list_lock);
    return now - g_shown.shown_us <= kShownUs ? kMenuList : -1;
}

bool menus::PauseScreen() {
    const int page = KeyPage();
    return page == 0 || page == 2;
}

int menus::PauseKey(int face) {
    constexpr int kKeys[4] = {'Q', 0x1B, 0, 'E'};  // A, B (Escape), X, Y
    return face >= 0 && face < 4 ? kKeys[face] : 0;
}

std::array<int, 2> menus::PauseKeys(int page, int face) {
    if (face < 0 || face >= 4) return {};
    if (page == 2) {  // the quit prompt: Space and Enter answer with the word lit (Q and Escape: QuitBackKeys)
        constexpr std::array<int, 2> kQuit[4] = {{0x20, 0x0D}, {}, {}, {}};
        return kQuit[face];
    }
    if (page == kMenuList) {  // Space selects, Escape or the right mouse button goes back
        constexpr std::array<int, 2> kList[4] = {{0x20, 0}, {0x1B, 0x02}, {}, {}};  // 0x02 the right mouse button
        return kList[face];
    }
    return {PauseKey(face), 0};
}

bool menus::PauseKeysTakeStart(int page) { return page == 2; }

bool menus::FaceFixed(int page, int face) { return page == kMenuList ? face == 0 || face == 1 : page >= 0; }

std::array<int, 2> menus::QuitBackKeys() { return {'Q', 0x1B}; }

void menus::AnswerQuit(bool yes) {
    g_quit_choice_us.store(NowUs());
    g_quit_choice.store(yes ? 1 : 0);
}

void menus::Pad(int port, input::Pad& pad) {
    if (input::t_presence || port != MenuPort()) return;
    Pointer& p = g_pointer;
    const int64_t now = NowUs();
    List l;
    {
        std::lock_guard lock(g_list_lock);
        l = g_shown;
    }
    // no list: the pub's pictures, while the frontend shows them (its UI at [0x85E550])
    constexpr int kFrontend = 29;
    constexpr uint32_t kFrontendUi = 0x85E550;
    const bool list = now - l.shown_us <= kShownUs;
    const bool pub = !list && warp::CurrentLevel() == kFrontend && R32(kFrontendUi);
    const bool pause = !list && !pub && now - g_pause_us.load(std::memory_order_relaxed) <= kShownUs;
    // a frontend screen with none of those (the multiplayer character choice's army and class carousels): the wheel
    // steps it up or down as the d-pad does, and nothing else
    const bool wheel_only = !list && !pub && !pause && warp::Frontend();
    // ... except on the class carousel (the port's stage [0x862D32 + port] 1, 0x28EBD0), which steps left or right
    // (its presses' bits 4 and 8) and takes A to pick the class: there the wheel steps it left or right, a left click
    // presses A, and the mouse's motion does nothing
    constexpr uint32_t kCharStage = 0x862D32;
    const uint8_t char_stage = mem::Base()[kCharStage + uint32_t(port)];
    const bool carousel = wheel_only && char_stage == 1;
    // ... and the team roster after it (stage 3, the class picked), whose Ready is A too (Space): a left click
    // presses A there as well
    const bool roster = wheel_only && char_stage == 3;
    // the on-screen keyboard over a list takes the mouse itself (sub_002563E0)
    const bool popup = PopupShown(now);
    if (ui::Open() || app::Background() || Typing() || (!list && !pub && !pause && !wheel_only && !popup)) {
        p = {};
        p.button = app::KeyDown(1);  // the click that shut the settings menu is not one here
        g_wheel.store(0);
        return;
    }

    // a step to the mouse's item: held until the list is drawn with its cursor moved, then let go until it is drawn
    // again, which the game's poll saw, so a step takes two frames rather than kPressUs and kGapUs. A list that takes
    // no step for a while after one (the class choice, 130 to 200 ms, and only a fresh press then) is pressed again a
    // couple of frames at a time until it does, for up to kRetryUs
    if (p.press && p.paced) {
        if (!p.released) {
            const bool answered = l.shown_us > p.press_us && l.cursor != p.from;
            if (!answered && now - p.press_us < kRetryHoldUs) {
                pad.buttons |= p.press;
                return;
            }
            if (TraceMouse())
                LOGR("menu mouse: step %s from %d, %s after %lld ms (cursor %d, target %d)",
                     p.press == kPadDown ? "down" : "up", p.from, answered ? "answered" : "no answer",
                     (long long)((now - p.press_us) / 1000), l.cursor, p.target);
            p.released = true, p.release_us = now;
            return;
        }
        if (l.shown_us <= p.release_us && now - p.release_us < kGapUs) return;
        if (TraceMouse())
            LOGR("menu mouse: step let go for %lld ms, cursor %d", (long long)((now - p.release_us) / 1000), l.cursor);
        if (l.cursor == p.from && p.target >= 0 && p.target < l.count && p.target != l.cursor &&
            now - p.step_us < kRetryUs) {  // pressed again
            p.press_us = now, p.released = false;
            pad.buttons |= p.press;
            return;
        }
        if (l.cursor == p.from) p.target = -1, p.pick = false;  // the list did not answer the step
        p.press = 0, p.paced = false, p.released = false;
    }

    // a press runs its course: held, then let go
    if (p.press || p.face >= 0) {
        if (now - p.press_us < kPressUs) {
            if (p.face >= 0) pad.analog[p.face] = 0xFF;
            else pad.buttons |= p.press;
            return;
        }
        if (now - p.press_us < kPressUs + kGapUs) return;
        // the list's cursor did not answer the step: leave it where it is
        if (p.press && l.cursor == p.from) p.target = -1, p.pick = false;
        p.press = 0, p.face = -1;
    }

    // a popup is over everything else: a click on one of its buttons presses the button's face, and nothing else
    // of the mouse's does anything
    if (popup) {
        float x = -1, y = -1, wx = -1, wy = -1, bw = 640, bh = 480;
        const bool button = app::KeyDown(1), clicked = button && !p.button;
        p.button = button;
        p.target = -1, p.pick = false, p.choose_us = 0, p.drag_y = -1, p.drag = 0;
        g_wheel.store(0);
        if (!clicked || !CursorInFrame(x, y, wx, wy, bw, bh)) return;
        // CursorInFrame's point is the title's frame under a match's centred pause menu: back to the display's
        if (const float wider = app::FrameAspect() * 0.75f; wider >= 1.01f && display::MatchPauseCentred())
            x = (x - bw / 2) / wider + bw / 2;
        PopupButton over;
        const bool in = PopupButtonAt(x, y, bw, now, over);
        if (TraceMouse()) LOGR("menu mouse: popup click at %.1f,%.1f on button %d", x, y, in ? over.face : -1);
        if (!in) return;
        p.face = over.face;
        p.press_us = now;
        pad.analog[over.face] = 0xFF;
        return;
    }

    // a finger's scroll of a long list: the drag's notches are its own, and the cursor goes to the item it is at
    const int scrolled = list ? g_scroll_item.load() : -1;
    if (g_swipe.load() == 1 && list && g_scroll.scrollable && touch::Drag().vertical) g_wheel.store(0);
    if (scrolled >= 0 && (touch::Drag().past || g_scroll.stopped)) {  // (within a tap's reach it may yet be one)
        g_wheel.store(0);
        p.button = app::KeyDown(1);  // no click while it moves
        p.target = -1, p.pick = false;
        if (scrolled == l.cursor || scrolled >= l.count) return;
        if (now - g_frontend_us.load() <= kShownUs) {  // it goes there in one frame (JumpBegin)
            if (scrolled == p.jump && now - p.jump_us < kJumpUs) return;
            p.jump = scrolled, p.jump_us = now;
            g_jump_us.store(now);
            g_jump.store(scrolled);
            return;
        }
        p.target = scrolled;  // a step at a time, as to the mouse's item
        p.press = scrolled > l.cursor ? kPadDown : kPadUp;
        p.from = l.cursor;
        p.paced = true, p.released = false, p.step_us = now, p.press_us = now;
        pad.buttons |= p.press;
        return;
    }

    // a notch of the wheel: a step, over where the cursor points
    // (on the Chapters picture: through its scenes, then to the next page, ChapterStep)
    // (on a game's page asking Play or Erase, or Yes or No: away to the left one, toward to the right one)
    if (const int w = g_wheel.load(); std::abs(w) >= kNotch) {
        if (const SlotChoice slot = pub ? ShownSlotChoice() : SlotChoice{}; slot.left >= 0) {
            g_wheel.fetch_sub(w > 0 ? kNotch : -kNotch);
            p.target = -1, p.pick = false;
            Select(SlotText(w > 0 ? slot.left : slot.right));
            return;
        }
        const int chapter_step = pub ? ChapterStep(w > 0, g_swipe.load()) : -1;
        // the pub's pictures (Game 1 to 3, Multi, Options, Chapters) lie in a row: a drag up or down leaves them be
        if (chapter_step == -1 && pub && g_swipe.load() == 1) {
            g_wheel.fetch_sub(w > 0 ? kNotch : -kNotch);
            return;
        }
        if (chapter_step == -2) {
            g_wheel.fetch_sub(w > 0 ? kNotch : -kNotch);
            return;
        }
        if (chapter_step == 0) {  // a page turning: at most a notch each way waits for it
            g_wheel.store(w > 0 ? kNotch : -kNotch);
            return;
        }
        // a fling's notches come faster than the list shows the step: each waits for the one before to be taken, or
        // the cursor it reads is stale and a short list's end is stepped past
        if (!pub && g_swipe.load() != 0 && now - p.swipe_us < 250000) return;
        g_wheel.fetch_sub(w > 0 ? kNotch : -kNotch);
        p.target = -1, p.pick = false;
        // a finger's swipe on the multiplayer screens is not natural scrolling: a swipe up steps up, down steps down,
        // and across the carousel the way it goes (the pub's pictures keep the swipe moving them)
        const bool swiped = !pub && g_swipe.load() != 0;
        const int turn = swiped ? -w : w;
        if (swiped) {
            // the list as last drawn (a swipe's step is held until it shows, below, so this is not stale)
            if (list && l.count > 0 && l.cursor >= 0 && (turn > 0 ? l.cursor <= 0 : l.cursor >= l.count - 1)) {
                g_wheel.store(0);  // the rest of the fling is dropped at the end
                return;  // no wrapping round the list's ends
            }
            p.swipe_us = now;
        }
        // the character choice's screens: across steps the characters (the game's left and right), up or down the
        // equipment (its up and down), whichever of its pages is shown; no fling after a step
        const bool across = swiped && wheel_only && g_swipe.load() == 2;
        const bool along = swiped && wheel_only && !across;
        if (swiped && wheel_only) g_wheel.store(0);
        p.press = chapter_step > 0 ? uint16_t(chapter_step)
                  : across ? (turn > 0 ? kPadLeft : kPadRight)
                  : along ? (turn > 0 ? kPadUp : kPadDown)
                  : pub || carousel ? (turn > 0 ? kPadLeft : kPadRight)
                                   : turn > 0 ? kPadUp : kPadDown;
        p.from = -1;  // a step past the end is no reason to stop anything
        p.press_us = now;
        pad.buttons |= p.press;
        return;
    }
    // and the mouse moved up or down steps it a press for each kDragStep of the frame's height it goes, at most
    // kDragKept steps waiting
    if (!wheel_only) p.drag_y = -1, p.drag = 0;
    if (wheel_only) {
        constexpr float kDragStep = 40.0f, kDragKept = 2.0f;
        const bool button = app::KeyDown(1), clicked = button && !p.button;
        p.button = button;
        float x, y, wx, wy, bw = 640, bh = 480;
        if (!CursorInFrame(x, y, wx, wy, bw, bh) || bh <= 0 || bw <= 0) {
            p.drag_y = -1, p.drag = 0;
            return;
        }
        if (clicked && TraceMouse()) LOGR("menu mouse: frontend click at %.1f,%.1f, stage %u", x, y, char_stage);
        if ((carousel || roster) && clicked) {
            if (TraceMouse()) LOGR("menu mouse: %s click, A", carousel ? "class carousel" : "roster");
            p.drag_y = -1, p.drag = 0;
            p.target = -1, p.pick = false;
            p.face = 0;
            p.press_us = now;
            pad.analog[0] = 0xFF;
            return;
        }
        if (carousel) {
            p.drag_y = -1, p.drag = 0;
            return;
        }
        const float at = y * 480.0f / bh;
        if (p.drag_y >= 0) p.drag = std::clamp(p.drag + at - p.drag_y, -kDragStep * kDragKept, kDragStep * kDragKept);
        p.drag_y = at;
        if (std::abs(p.drag) < kDragStep) return;
        p.press = p.drag > 0 ? kPadDown : kPadUp;
        p.drag -= p.drag > 0 ? kDragStep : -kDragStep;
        p.target = -1, p.pick = false, p.from = -1;
        p.press_us = now;
        pad.buttons |= p.press;
        return;
    }

    // the pub: a click anywhere picks the picture in front (gamepad::Pad takes A on Options for the settings menu)
    if (pub) {
        // a game's page asking Play or Erase, or Yes or No: the cursor moved over a word selects it, a click on one
        // selects it and then presses A, and a click elsewhere does nothing
        if (const SlotChoice slot = ShownSlotChoice(); slot.left >= 0 && SlotWordsSeen(slot, now)) {
            float x = -1, y = -1, wx = -1, wy = -1, bw = 640, bh = 480;
            const bool button = app::KeyDown(1), clicked = button && !p.button;
            p.button = button;
            const bool in = CursorInFrame(x, y, wx, wy, bw, bh);
            const bool moved = wx != p.x || wy != p.y;
            p.x = wx, p.y = wy;
            const int over = in ? SlotWordAt(slot, x, y, now) : -1;
            if (clicked && TraceMouse()) {
                std::lock_guard lock(g_prompt_lock);
                const Prompt &l = g_slot_boxes[slot.left], &r = g_slot_boxes[slot.right];
                LOGR("menu mouse: game page %02X click at %.1f,%.1f on word %d (left %.1f,%.1f to %.1f,%.1f, right "
                     "%.1f,%.1f to %.1f,%.1f)",
                     slot.state, x, y, over, l.x0, l.y0, l.x1, l.y1, r.x0, r.y0, r.x1, r.y1);
            }
            if (clicked && over >= 0) {
                Select(SlotText(over));
                p.choose_us = now;
            } else if (moved && over >= 0 && !p.choose_us) {
                Select(SlotText(over));
            }
            if (p.choose_us && (Selected() || now - p.choose_us > kChoiceUs)) {
                const bool there = Selected();
                p.choose_us = 0;
                if (!there) return;
                p.face = 0;
                p.press_us = now;
                pad.analog[0] = 0xFF;
            }
            return;
        }
        float wx, wy, ww, wh;
        const bool button = app::KeyDown(1), clicked = button && !p.button && app::Cursor(wx, wy, ww, wh);
        p.button = button;
        if (!clicked) return;
        p.face = 0;
        p.press_us = now;
        pad.analog[0] = 0xFF;
        return;
    }

    // single player's pause screen: a click on a prompt presses its button; on the quit prompt the cursor moved over
    // Yes or No selects it, and a click on one selects it and then presses A
    if (pause) {
        float x = -1, y = -1, wx = -1, wy = -1, bw = 640, bh = 480;
        const bool button = app::KeyDown(1), clicked = button && !p.button;
        p.button = button;
        const bool in = CursorInFrame(x, y, wx, wy, bw, bh);
        const bool moved = wx != p.x || wy != p.y;
        p.x = wx, p.y = wy;
        const int word = in ? WordAt(x, y, now) : 0;
        if (!clicked) {
            if (p.choose_us) {
                const bool there = Selected();
                if (!there && now - p.choose_us <= kChoiceUs) return;
                p.choose_us = 0;
                if (!there) return;
                p.face = 0;
                p.press_us = now;
                pad.analog[0] = 0xFF;
            } else if (word && moved) {
                Select(YesNo(word - 1));
            }
            return;
        }
        p.choose_us = 0;
        if (word) {
            if (TraceMouse()) LogPrompts(x, y, word == 1 ? -2 : -3, now);
            Select(YesNo(word - 1));
            p.choose_us = now;
            return;
        }
        const int face = in ? PromptAt(x, y, now) : -1;
        if (TraceMouse()) LogPrompts(x, y, face, now);
        if (face < 0) return;
        p.face = face;
        p.press_us = now;
        pad.analog[face] = 0xFF;
        return;
    }

    float x = -1, y = -1, wx = -1, wy = -1, bw = 640, bh = 480, tx = 0, ty = 0;
    int quad = -1;
    const bool over = CursorInFrame(x, y, wx, wy, bw, bh) && InTexture(l, x, y, bw, bh, tx, ty, quad);
    const int hit = over ? Hit(l, tx, ty) : -1;
    const bool moved = wx != p.x || wy != p.y;
    const float dy = wy - p.y;  // the window's y, down
    const bool button = app::KeyDown(1), clicked = button && !p.button;
    p.x = wx, p.y = wy, p.button = button;
    if (hit >= 0 && !l.items[hit].greyed) {
        if (clicked) p.target = hit, p.pick = true;
        else if (moved && !p.pick) p.target = hit;
    } else if (hit >= 0 && dy != 0 && !p.pick) {
        // a greyed item: the first one past it that is not, the way the mouse moves (down the list for down), where
        // the d-pad goes over it, so a scrolling list goes on scrolling under a greyed row at its edge
        const int dir = dy > 0 ? 1 : -1;
        for (int i = hit + dir; i >= 0 && i < l.count; i += dir)
            if (!l.items[i].greyed) {
                p.target = i;
                break;
            }
    }
    if (clicked && TraceMouse())
        LOGR("menu mouse: click at %.0f,%.0f in the window, %.1f,%.1f of %.0fx%.0f, quad %d, %.1f,%.1f in the texture, "
             "on item %d (cursor %d)",
             wx, wy, x, y, bw, bh, quad, tx, ty, hit, l.cursor);

    // a tap on the "X Configure" hint over the list is X
    if (clicked && hit < 0 && InConfigureHint(x, y, now)) {
        if (TraceMouse()) LOGR("menu mouse: click at %.1f,%.1f on the configure hint, X", x, y);
        p.face = 2;
        p.target = -1, p.pick = false;
        p.press_us = now;
        pad.analog[2] = 0xFF;
        return;
    }
    // a double tap of a finger off every item (or on a greyed one) is A, as a double tap off a button is on a phone
    if (clicked) {
        float tx0, ty0;
        bool tap_down;
        if (touch::Pointer(tx0, ty0, tap_down) && (hit < 0 || l.items[hit].greyed)) {
            constexpr int64_t kDoubleUs = 400000;
            if (p.miss_us && now - p.miss_us <= kDoubleUs) {
                p.miss_us = 0;
                p.face = 0;
                p.target = -1, p.pick = false;
                p.press_us = now;
                pad.analog[0] = 0xFF;
                return;
            }
            p.miss_us = now;
        } else {
            p.miss_us = 0;
        }
    }
    if (p.target < 0 || p.target >= l.count) {
        p.target = -1, p.pick = false;
        return;
    }
    // a frontend list: it goes to the item itself (JumpBegin), and the pick waits for it to show there
    if (now - g_frontend_us.load() <= kShownUs && p.target != l.cursor) {
        if (p.target == p.jump && now - p.jump_us < kJumpUs) return;  // on its way
        if (p.target == p.jump) {  // the list did not take it
            p.target = -1, p.pick = false, p.jump = -1;
            return;
        }
        p.jump = p.target, p.jump_us = now;
        g_jump_us.store(now);
        g_jump.store(p.target);
        return;
    }
    p.jump = -1;
    if (p.target != l.cursor) {
        p.press = p.target > l.cursor ? kPadDown : kPadUp;
        p.from = l.cursor;
        p.paced = true, p.released = false, p.step_us = now;
    } else if (p.pick) {
        p.face = 0;
        p.target = -1, p.pick = false;
    } else {
        p.target = -1;
        return;
    }
    p.press_us = now;
    if (p.face >= 0) pad.analog[p.face] = 0xFF;
    else pad.buttons |= p.press;
}

// The pub's pictures are labelled from the frontend's strings (UIFrontend), each with its _POSITION_X, _POSITION_Y
// and _SCALE beside it, all looked up by 0x3F9CB0(table, key, &text) as the frontend loads. A value table holds
// [table] its header (+4 the count), [table+4] its entries (6 bytes: the id, then the text's offset in characters)
// and [table+8] the text; [table+0xC] set keeps them elsewhere. The first picture's label is LIVE ("Xbox Live") over
// LIVE2 ("& Co", German "& Co."): the first time the frontend's table is seen, by a key ending _POSITION_X, their entries are pointed
// at "Multi" and a space (an empty string reads as missing).
namespace {
// a UTF-16 string in guest memory, up to 64 characters, non-ASCII as '?'
std::string Narrow(uint32_t va) {
    std::string out;
    for (uint32_t i = 0; i < 64; i++) {
        const uint16_t c = kernel::G<uint16_t>(va + i * 2);
        if (!c) break;
        out += c < 0x80 ? char(c) : '?';
    }
    return out;
}

// XBE_TRACE_STRINGS set: each key looked up is logged once
void Trace(const std::string& key) {
    static const bool on = diag::Env("XBE_TRACE_STRINGS") != nullptr;
    if (!on) return;
    static std::mutex lock;  // the loader thread looks strings up too
    static std::set<std::string> seen;
    std::lock_guard hold(lock);
    if (seen.insert(key).second) LOGR("strings: key %s", key.c_str());
}

void Relabel(uint32_t table) {
    static uint32_t done = 0;  // the table last relabelled; the frontend loads its own again each time
    if (table == done || R32(table + 0xC)) return;
    done = table;
    static const char* multiplayer_text =
        InLanguage("Multi", "Multi", "Multi", "Multi", "Multi");
    static const uint32_t multiplayer = multiplayer_text ? GuestText(multiplayer_text) : 0, blank = GuestText(" ");
    const uint32_t count = R32(R32(table) + 4), entries = R32(table + 4), text = R32(table + 8);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t entry = entries + i * 6;
        const std::string was = Narrow(text + R32(entry + 2) * 2);
        const uint32_t now = was == "Xbox Live" ? multiplayer : was == "& Co" || was == "& Co." ? blank : 0;  // German has the full stop; 0 for Japanese
        if (now) W32(entry + 2, (now - text) / 2);  // the offset wraps as the game adds it
    }
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_003F9CB0);
X86_FUNC(sub_003F9CB0) {
    // the table, the key and where the text found goes ([out], the table's empty string when the key is missing)
    const uint32_t table = R32(ctx.esp + 4), key = R32(ctx.esp + 8), out = R32(ctx.esp + 0xC);
    const std::string name = key ? Narrow(key) : std::string();
    if (key) {
        Trace(name);
        constexpr std::string_view kPosition = "_POSITION_X";
        if (table && name.size() > kPosition.size() && name.ends_with(kPosition)) Relabel(table);
    }
    __imp__sub_003F9CB0(ctx, base);
    const int word = name == "YES" ? 0 : name == "NO" ? 1 : -1;
    if (word >= 0 && out && int32_t(ctx.eax) >= 0)  // -1: not found, or found empty
        if (const uint32_t text = R32(out)) KeepYesNo(word, text);
    // a game's page's words (UIFrontend)
    const int slot = name == "PLAY"        ? kSlotPlay
                     : name == "ERASE"     ? kSlotErase
                     : name == "ERASE_YES" ? kSlotYes
                     : name == "ERASE_NO"  ? kSlotNo
                                           : -1;
    if (slot >= 0 && out && int32_t(ctx.eax) >= 0)
        if (const uint32_t text = R32(out)) {
            std::lock_guard hold(g_yes_no_lock);
            g_slot_text[slot] = WordKey(text);
        }
}

// The multiplayer menus' on-screen keyboard (a profile's name: Rename Profile, a new profile), run by 0x256C90 each
// frame it is up (from 0x21D810 and 0x226040), which inserts what its input 0x2563E0 returns at the text's cursor:
// a character (0 < code < 0xFFFC; dropped once the name is full), -1 Backspace, 0xFFFC and 0xFFFD the cursor left and
// right, 0xFFFE Create (0x256C90 returns 4, the name taken) and 0xFFFF Cancel (3, as B does). 0x2563E0 moves its
// highlight by the pad of [[0x8470FC]+8] and on A (0x100 in that pad's buttons at +8) returns its key's code; the
// highlight is a row [0x849D88] and a column [0x849D8C]: column 0 the buttons on the left, rows 0 to 5 (Create,
// Cancel, Shift, Caps Lock, Symbol, Accented), and columns 1 to 10 the keys, rows 0 to 4, of the page [0x849D98]
// (0 letters, 1 accented letters, 2 symbols): on row 3 columns 7 to 10 are Backspace, on row 4 1 to 6 Space, 7 and 8
// the left arrow, 9 and 10 the right one. Pages 1 and 2 take rows 0 to 3 from their tables (0x6BE87E accented,
// 0x6BE82E symbols, a UTF-16 character at (row * 10 + column) * 2, 0 no key); an accented letter is typed in lower
// case as it plus 0x20 (0x178 as 0xFF, 0xDF as it is). 0x254F80 draws it, its origin its third and fourth arguments
// (0, 0 from both): the keys 26 by 26 pixels of the 640 by 480 frame every 29, the first at 301, 176, the buttons on
// the left 151 to 273 wide.
//
// While it is up, the keyboard types into it (the window's text input on: menus::Message queues what is typed and
// 0x2563E0 returns one a frame, with the game's key sound 7 of 0x2431E0) and keyboard::Pad leaves the pad to the
// controllers; the mouse moved over a key moves the highlight there (the move's sound 6) and a click on one presses A
// on it for that frame.
namespace {

constexpr uint32_t kOskRow = 0x849D88, kOskColumn = 0x849D8C, kOskPage = 0x849D98;
constexpr uint32_t kOskPadPointer = 0x8470FC, kOskA = 0x100;
constexpr uint32_t kOskAccented = 0x6BE87E, kOskSymbols = 0x6BE82E;
constexpr uint32_t kOskBackspace = 0xFFFFFFFF, kOskLeft = 0xFFFC, kOskRight = 0xFFFD, kOskCreate = 0xFFFE,
                   kOskCancel = 0xFFFF;
constexpr uint32_t kOskSound = 0x2431E0, kOskKeySound = 7, kOskMoveSound = 6;
constexpr float kOskTop = 176 - 1.5f, kOskStep = 29, kOskKeys = 301 - 1.5f, kOskButtons0 = 149, kOskButtons1 = 276;
constexpr size_t kOskQueue = 64;

std::atomic<int64_t> g_typing_us{0};  // 0x2563E0 last ran
std::atomic<bool> g_text_on{false};   // the window's text input asked on
std::mutex g_typed_lock;
std::deque<uint32_t> g_typed;  // codes for 0x2563E0 to return, under g_typed_lock
float g_osk_x = 0, g_osk_y = 0;  // 0x254F80's origin, game thread
struct OskPointer {
    float x = -1, y = -1;  // the cursor in the window when last seen
    bool button = false;
};
OskPointer g_osk_pointer;  // game thread

// a character one of its pages has
bool Typeable(uint32_t c) {
    if (c == ' ' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return true;
    if (c < 0x21 || c > 0xFFFF) return false;
    for (int i = 0; i < 50; i++) {
        const uint32_t symbol = kernel::G<uint16_t>(kOskSymbols + uint32_t(i) * 2);
        const uint32_t accented = kernel::G<uint16_t>(kOskAccented + uint32_t(i) * 2);
        if (symbol && c == symbol) return true;
        if (!accented) continue;
        const uint32_t lower = accented == 0x178 ? 0xFF : accented == 0xDF ? accented : accented + 0x20;
        if (c == accented || c == lower) return true;
    }
    return false;
}

// the cell of the point (the frame's pixels), false off the keys; it may be one the page has no key on (OskKey)
bool OskCell(float x, float y, int& row, int& column) {
    x -= g_osk_x, y -= g_osk_y;
    if (y < kOskTop) return false;
    row = int((y - kOskTop) / kOskStep);
    if (x >= kOskButtons0 && x < kOskButtons1) {
        column = 0;
        return row <= 5;
    }
    if (x < kOskKeys || x >= kOskKeys + 10 * kOskStep) return false;
    column = 1 + int((x - kOskKeys) / kOskStep);
    return row <= 4;
}

// the page has a key there
bool OskKey(int row, int column) {
    if (column == 0) return row >= 0 && row <= 5;
    if (column < 1 || column > 10 || row < 0 || row > 4) return false;
    if (row == 4 || (row == 3 && column > 6)) return true;  // Space and the arrows, Backspace
    const uint32_t page = R32(kOskPage);
    if (page != 1 && page != 2) return true;
    const uint32_t table = page == 1 ? kOskAccented : kOskSymbols;
    return kernel::G<uint16_t>(table + uint32_t(row * 10 + column) * 2) != 0;
}

void OskSound(X86Context& ctx, uint32_t sound) {
    const uint32_t eax = ctx.eax;
    ctx.eax = sound;
    kernel::CallGuest(ctx, kOskSound, {});
    ctx.eax = eax;
}

// it went (Create or Cancel): the typing stops at once
void OskGone() {
    g_typing_us.store(0);
    {
        std::lock_guard lock(g_typed_lock);
        g_typed.clear();
    }
    if (g_text_on.exchange(false)) app::TextInput(false);
}

}  // namespace

bool menus::Typing() {
    const bool up = NowUs() - g_typing_us.load() <= kShownUs;
    if (!up && g_text_on.load() && g_text_on.exchange(false)) app::TextInput(false);
    return up;
}

void menus::Message(uint32_t msg, uintptr_t wp, intptr_t lp) {
    if (NowUs() - g_typing_us.load() > kShownUs) return;
    const bool repeat = (lp & (1 << 30)) != 0;
    uint32_t code = 0;
    if (msg == app::kMsgChar) {
        if (Typeable(uint32_t(wp))) code = uint32_t(wp);
    } else if (msg == app::kMsgKeyDown) {
        switch (wp) {
            case 0x0D: code = repeat ? 0 : kOskCreate; break;   // Enter
            case 0x1B: code = repeat ? 0 : kOskCancel; break;   // Escape
            case 0x08: code = kOskBackspace; break;
            case 0x25: code = kOskLeft; break;
            case 0x27: code = kOskRight; break;
            default: break;
        }
    }
    if (!code) return;
    std::lock_guard lock(g_typed_lock);
    if (g_typed.size() < kOskQueue) g_typed.push_back(code);
}

// 0x254F80: the keyboard drawn, its origin the third and fourth arguments. Its box (a popup, 0x231050) is drawn in the
// middle of the screen (display.cpp), so its keys and buttons (151 to 591 of 640 from origin 0, about 51 pixels right
// of the middle) are moved there too: the clicks follow through g_osk_x. On a wide display only, as the box
X86_EXTERN_FUNC(__imp__sub_00254F80);
X86_FUNC(sub_00254F80) {
    constexpr float kOskMiddle = (kOskButtons0 + kOskKeys + 10 * kOskStep) / 2, kScreenMiddle = 320;
    if (app::Widescreen())  // at 4:3 the box keeps the console's place (display.cpp), and so do the keys
        W32(ctx.esp + 0xC, std::bit_cast<uint32_t>(F32(ctx.esp + 0xC) + kScreenMiddle - kOskMiddle));
    g_osk_x = F32(ctx.esp + 0xC);
    g_osk_y = F32(ctx.esp + 0x10);
    __imp__sub_00254F80(ctx, base);
}

// 0x2563E0: the keyboard's input, each frame it is up
X86_EXTERN_FUNC(__imp__sub_002563E0);
X86_FUNC(sub_002563E0) {
    const int64_t now = NowUs();
    mouse::InMenu();
    if (now - g_typing_us.exchange(now) > kShownUs) {  // it came up
        {
            std::lock_guard lock(g_typed_lock);
            g_typed.clear();
        }
        // the click that opened it is not one on a key, nor does the cursor resting there move the highlight
        g_osk_pointer = {};
        float w, h;
        app::Cursor(g_osk_pointer.x, g_osk_pointer.y, w, h);
        g_osk_pointer.button = app::KeyDown(1);
        if (!g_text_on.exchange(true)) app::TextInput(true);
        if (TraceMouse()) LOGR("menu mouse: on-screen keyboard up");
    }

    // what was typed, one a frame
    uint32_t code = 0;
    {
        std::lock_guard lock(g_typed_lock);
        if (!g_typed.empty()) code = g_typed.front(), g_typed.pop_front();
    }
    if (code) {
        if (code != kOskCreate && code != kOskCancel) OskSound(ctx, kOskKeySound);
        else OskGone();
        kernel::Return(ctx, code, 0);
        return;
    }

    // the mouse: over a key the highlight goes there, a click presses A on it
    bool click = false;
    OskPointer& p = g_osk_pointer;
    if (!ui::Open() && !app::Background()) {
        float x = -1, y = -1, wx = -1, wy = -1, bw = 640, bh = 480;
        int row = -1, column = -1;
        const bool in = CursorInFrame(x, y, wx, wy, bw, bh) && OskCell(x, y, row, column) && OskKey(row, column);
        const bool button = app::KeyDown(1), clicked = button && !p.button;
        const bool moved = wx != p.x || wy != p.y;
        p.x = wx, p.y = wy, p.button = button;
        if (in && (moved || clicked) &&
            (int32_t(R32(kOskRow)) != row || int32_t(R32(kOskColumn)) != column)) {
            W32(kOskRow, uint32_t(row));
            W32(kOskColumn, uint32_t(column));
            if (!clicked) OskSound(ctx, kOskMoveSound);
        }
        click = in && clicked;
        if (clicked && TraceMouse())
            LOGR("menu mouse: keyboard click at %.1f,%.1f of %.0fx%.0f (origin %.1f,%.1f), row %d column %d%s", x, y,
                 bw, bh, g_osk_x, g_osk_y, row, column, in ? "" : ", no key");
    }
    uint32_t buttons = 0, was = 0;
    if (click) {
        const uint32_t input = R32(kOskPadPointer);
        const uint32_t pad = input ? R32(input + 8) : 0;
        if (pad) buttons = pad + 8, was = R32(buttons), W32(buttons, was | kOskA);
    }
    __imp__sub_002563E0(ctx, base);
    if (buttons) W32(buttons, was);
    if (ctx.eax == kOskCreate || ctx.eax == kOskCancel) OskGone();
}

uint32_t menus::GameText(const char* en, const char* de, const char* fr, const char* es, const char* it) {
    const char* s = InLanguage(en, de, fr, es, it);
    if (!s) return 0;
    static std::unordered_map<const char*, uint32_t> written;  // by the text picked, game thread
    uint32_t& va = written[s];
    if (!va) va = GuestText(s);
    return va;
}

#if __has_include(<imgui.h>) && !defined(XBE_HEADLESS)
#include <imgui.h>
// With XBE_SHOW_CLICKABLE set: the list's items, the hint, the pause prompts and the words outlined on the screen. An item's box is found by walking the panel's screen area on a
// grid and noting where each item is hit (the panel is bent, so its texture does not map to the screen by a rectangle)
void menus::DrawPopupHover() {
    float wx, wy, ww, wh, bw = 640, bh = 480;
    if (ui::Open() || app::Background() || !app::Cursor(wx, wy, ww, wh) || ww <= 0 || wh <= 0) return;
    if (!BackBuffer(bw, bh) || bw <= 0 || bh <= 0) return;
    const float aspect = app::FrameAspect();
    const float vw = std::min(ww, wh * aspect), vh = vw / aspect;
    const float ox = (ww - vw) / 2, oy = (wh - vh) / 2;
    PopupButton b;
    const int64_t now = NowUs();
    Area a;
    bool found = PopupButtonAt((wx - ox) / vw * bw, (wy - oy) / vh * bh, bw, now, b);
    if (found) a = PopupOnDisplay(b, bw);
    // the pause screen's prompts and a multiplayer menu's Configure hint, in the frame the title drew (a match's
    // pause menu squeezed 4:3 in the middle)
    if (!found) {
        float x, y, cx, cy, fw = bw, fh = bh;
        if (CursorInFrame(x, y, cx, cy, fw, fh)) {
            if (now - g_pause_us.load(std::memory_order_relaxed) <= kShownUs) found = PromptAt(x, y, now, &a) >= 0 && !WordAt(x, y, now);
            else found = InConfigureHint(x, y, now, &a);
            const float wider = aspect * 0.75f;
            if (found && wider >= 1.01f && display::MatchPauseCentred())
                a.x0 = (a.x0 - bw / 2) / wider + bw / 2, a.x1 = (a.x1 - bw / 2) / wider + bw / 2;
        }
    }
    if (!found) return;
    // the window's points to the overlay's
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float sx = display.x / ww, sy = display.y / wh;
    auto at = [&](float x, float y) { return ImVec2((ox + x / bw * vw) * sx, (oy + y / bh * vh) * sy); };
    const ImVec2 lo = at(a.x0, a.y0), hi = at(a.x1, a.y1);
    constexpr ImU32 kBorder = IM_COL32(255, 190, 50, 230);  // the labels' amber
    ImGui::GetForegroundDrawList()->AddRect(lo, hi, kBorder, (hi.y - lo.y) * 0.3f, 0,
                                            std::max(1.0f, vh * sy / 240.0f));
}

void menus::DrawClickable() {
    static const bool on = diag::Env("XBE_SHOW_CLICKABLE") != nullptr;
    if (!on) return;
    const int64_t now = NowUs();
    List l;
    {
        std::lock_guard lock(g_list_lock);
        l = g_shown;
    }
    float bw = 640, bh = 480;
    if (!BackBuffer(bw, bh) || bw <= 0 || bh <= 0) return;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float aspect = app::FrameAspect();
    const float vw = std::min(display.x, display.y * aspect), vh = vw / aspect;
    const float ox = (display.x - vw) / 2, oy = (display.y - vh) / 2;
    // a match's pause menu is drawn 4:3 in the middle: the hit areas are in the frame the title drew (CursorInFrame
    // widens the cursor into it), so they come back out the same way
    const float wider = aspect * 0.75f;
    const bool centred = wider >= 1.01f && display::MatchPauseCentred();
    auto window = [&](float x, float y) {
        if (centred) x = (x - bw / 2) / wider + bw / 2;
        return ImVec2(ox + x / bw * vw, oy + y / bh * vh);
    };
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    constexpr ImU32 kItem = IM_COL32(60, 255, 90, 230), kHint = IM_COL32(255, 200, 40, 230);
    if (now - l.shown_us <= kShownUs && l.count > 0 && l.quad_count > 0) {
        float x0[kMaxItems], y0[kMaxItems], x1[kMaxItems], y1[kMaxItems];
        for (int i = 0; i < l.count; i++) x0[i] = y0[i] = 1e9f, x1[i] = y1[i] = -1e9f;
        constexpr float kStep = 6.0f;
        for (float y = 0; y < bh; y += kStep)
            for (float x = 0; x < bw; x += kStep) {
                float tx, ty;
                int quad;
                if (!InTexture(l, x, y, bw, bh, tx, ty, quad)) continue;
                const int hit = Hit(l, tx, ty);
                if (hit < 0 || l.items[hit].greyed) continue;
                x0[hit] = std::min(x0[hit], x), y0[hit] = std::min(y0[hit], y);
                x1[hit] = std::max(x1[hit], x), y1[hit] = std::max(y1[hit], y);
            }
        for (int i = 0; i < l.count; i++)
            if (x0[i] <= x1[i]) dl->AddRect(window(x0[i] - kStep / 2, y0[i] - kStep / 2), window(x1[i] + kStep / 2, y1[i] + kStep / 2), kItem, 0, 0, 2.0f);
    }
    {
        std::lock_guard lock(g_hint_lock);
        const bool last = g_hint_shown > 0;
        const HintBox* from = last ? g_hints_shown : g_hints_building;
        const int count = last ? g_hint_shown : g_hint_building;
        const HintBox* best = nullptr;
        for (int i = 0; i < count; i++)
            if (from[i].upper && (!best || from[i].y0 < best->y0)) best = &from[i];
        if (now - g_hint_us <= kShownUs && best)
            dl->AddRect(window(best->x0 - kSlack, best->y0 - kSlack), window(best->x1 + kSlack, best->y1 + kSlack), kHint, 0, 0, 2.0f);
    }
    // the pause screens' buttons (A B X Y: from the icon to the next icon, as PromptAt reads them), the quit prompt's
    // Yes and No, and a game's page's two words
    constexpr ImU32 kPrompt = IM_COL32(80, 170, 255, 230);
    std::lock_guard lock(g_prompt_lock);
    for (int b = 0; b < 4; b++) {
        const Prompt& pr = g_prompts[b];
        if (now - pr.seen_us > kShownUs) continue;
        float right = pr.x1 + (pr.x1 - pr.x0) * 2.5f;
        for (int o = 0; o < 4; o++)
            if (o != b && now - g_prompts[o].seen_us <= kShownUs && g_prompts[o].x0 > pr.x0)
                right = std::min(right, g_prompts[o].x0 - kSlack);
        const float pad = (pr.y1 - pr.y0) * 0.25f;
        dl->AddRect(window(pr.x0 - kSlack, pr.y0 - pad), window(right, pr.y1 + pad), kPrompt, 0, 0, 2.0f);
    }
    {
        std::lock_guard popups(g_popup_lock);
        for (const PopupButton& b : g_popup) {
            if (now - b.seen_us > kShownUs) continue;
            const Area a = PopupOnDisplay(b, bw);
            dl->AddRect(ImVec2(ox + a.x0 / bw * vw, oy + a.y0 / bh * vh), ImVec2(ox + a.x1 / bw * vw, oy + a.y1 / bh * vh),
                        kPrompt, 0, 0, 2.0f);
        }
    }
    auto word = [&](const Prompt& pr) {
        if (now - pr.seen_us <= kShownUs)
            dl->AddRect(window(pr.x0 - kSlack, pr.y0 - kSlack), window(pr.x1 + kSlack, pr.y1 + kSlack), kPrompt, 0, 0, 2.0f);
    };
    for (const Prompt& pr : g_words) word(pr);
    for (const Prompt& pr : g_slot_boxes) word(pr);
}
#else
void menus::DrawClickable() {}
void menus::DrawPopupHover() {}
#endif
