// Debug warps: any checkpoint, level or cutscene, from the F1 menu's Debug tab or the environment.
//
// Levels. [0x7FA1F8] is the running level and [0x7FA1F4] the next, indices into the name table 0x69CF90 (75 entries;
// the package is aid\zpackage\Level\<name>). 0x2A94A0 takes a level change: arg0 the kind, esi the level. Kinds 4 and 6
// store arg1 as the spawn point (byte [0x771B9C]) and set the load state [0x7819D6] to 2, a new game there
// (0x2A95B0 resets the game, 0x2A96E0 loads); kinds 1 and 2 (state 3) keep the game and only load. It drops the
// request while [0x76EC82] or [0x771130] is set, and the level loop leaves at the end of the frame for the load.
//
// Checkpoints. 0x59E9A0 holds the game's 238 checkpoints ("contexts"), 20 bytes each: +0 name (UTF-16, may be null),
// +4 flags, +8 level (word), +0xA spawn (low byte), +0xC the checkpoints it follows (word list, 0xFFFF ends it). The
// frontend's chapter start 0x1FB760 clears the progress bits ([0x84B290], 0x35DF40), sets those of every checkpoint
// before the chosen one (0x35DE10), and asks for a new game at its level and spawn. It takes the checkpoint from the
// chapter menu, unless the byte [0x849813] is set: then from the word [0x849810]. Nothing in the image writes those
// two, a start override the developers left in, so a warp to a checkpoint is that override and a call.
//
// Cutscenes. 0x4EC10 (cdecl: level, cutscene, slot, two more the callers pass as 0) plays cutscene_<prefix>_<n>, the
// prefix from 0x68C358 by level. In another level it asks for a kind 1 change with the cutscene in [0x76F0B6], and
// the load plays it (0x2A9E18). A cutscene the level's packages lack sends the game to its missing-data screen
// (0x1F04F0), which never returns, so the hook below first asks 0x55790 (ecx level, eax cutscene, esi a name buffer:
// 5 or 4 the resource type that has it, 0 none). It looks only at loaded resources, so it answers for the running
// level alone: the hook asks once the cutscene's level is the running one. From the frontend that kind 1 load stops
// on the missing-data screen as a level load does (docs/conker.md), so there the level is started from its first
// checkpoint instead and the cutscene waits until it runs.
#include "app/app.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>

#include "xdk/hle.h"
#include "core/diag.h"
#include "cpu/x86_ops.h"
#include "core/log.h"

#include "common/warp.h"

namespace warp {

namespace {

constexpr uint32_t kLevelNames = 0x69CF90;
constexpr uint32_t kCutscenePrefixes = 0x68C358;
constexpr uint32_t kCheckpointTable = 0x59E9A0;
constexpr int kCheckpointCount = 238;  // the progress walk 0x35DDD0 covers 0xEE
constexpr int kAnimTest = 8;           // named, but not on the disc
constexpr int kNightLevels = 73;       // 73, 74: Windmill and BankEntrance at night, which the game picks itself
// the frontend's levels: Frontend, FrontendTable, Hell, Mp_Frontend, BootCutscene
constexpr int kFrontendLevels[] = {29, 33, 34, 70, 71};

constexpr uint32_t kLevel = 0x7FA1F8;
constexpr uint32_t kLoadState = 0x7819D6;
constexpr uint32_t kBusy1 = 0x76EC82, kBusy2 = 0x771130;
constexpr uint32_t kPlayer = 0x84A5F8;  // 0x4EC10 reads it first thing
constexpr uint32_t kStartOverride = 0x849813, kStartCheckpoint = 0x849810;

constexpr uint32_t kStartAtCheckpoint = 0x1FB760;
constexpr uint32_t kFrontendState = 0x776574;  // the frontend's state, an index into its table 0x59B448
constexpr uint8_t kFrontendBooting = 11;
constexpr uint32_t kRequestLevel = 0x2A94A0;
constexpr uint32_t kPlayCutscene = 0x4EC10;
constexpr uint32_t kFindCutscene = 0x55790;

constexpr int kMaxCutscene = 100;  // the highest number looked for when a level loads

enum class Kind { Checkpoint, Level, Cutscene };
struct Request {
    Kind kind;
    int a, b;
    int at_level = -1, at_spawn = 0;  // a checkpoint started in another level and spawn than its own
    bool loaded = false;  // a cutscene behind a checkpoint start: waits for its level to be the running one
};

std::mutex g_lock;
std::deque<Request> g_requests;
std::string g_status;
std::vector<int> g_cutscenes;
int g_cutscenes_level = -1;
std::atomic<int> g_level{-1};  // read without g_lock: the controls look at it on every pad poll

// the cutscene asked for, checked by the hook on 0x4EC10 when it starts in its own level; main thread
int g_want_level = -1, g_want_index = -1;

void SetStatus(std::string s) {
    LOGR("warp: %s", s.c_str());
    std::lock_guard<std::mutex> l(g_lock);
    g_status = std::move(s);
}

std::string LevelLabel(int level) {
    const char* n = LevelName(level);
    return std::to_string(level) + " " + (n ? n : "?");
}

bool InFrontend(int level) { return std::find(std::begin(kFrontendLevels), std::end(kFrontendLevels), level) != std::end(kFrontendLevels); }

// the first checkpoint in the level, -1 none
int FirstCheckpoint(int level) {
    const std::vector<Checkpoint>& list = Checkpoints();
    for (size_t i = 0; i < list.size(); i++)
        if (list[i].level == level) return int(i);
    return -1;
}

bool Idle() {
    return !kernel::G<uint8_t>(kLoadState) && !kernel::G<uint8_t>(kBusy1) && !kernel::G<uint8_t>(kBusy2);
}

// 0x55790: does the running level have this cutscene
bool HasCutscene(X86Context& ctx, int level, int index) {
    if (level < 0 || level >= kLevels || !kernel::R32(kCutscenePrefixes + 4 * uint32_t(level))) return false;
    const uint32_t esp = ctx.esp, esi = ctx.esi, ecx = ctx.ecx, eax = ctx.eax;
    ctx.esp = (esp - 0x200) & ~15u;  // the name is built in room under the frame
    ctx.esi = ctx.esp;
    ctx.ecx = uint32_t(level);
    ctx.eax = uint32_t(index);
    uint32_t type = kernel::CallGuest(ctx, kFindCutscene, {});
    ctx.esp = esp, ctx.esi = esi, ctx.ecx = ecx, ctx.eax = eax;
    return type != 0;
}

int ParseLevel(const std::string& s) {
    if (!s.empty() && std::all_of(s.begin(), s.end(), ::isdigit)) return std::atoi(s.c_str());
    for (int i = 0; i < kLevels; i++) {
        const char* n = LevelName(i);
        if (n && strcasecmp(n, s.c_str()) == 0) return i;
    }
    return -1;
}

void ReadCutsceneEnv();

// XBE_WARP=<checkpoint>[@<level>[:<spawn>]] | <level>[:<spawn>], XBE_CUTSCENE=<level>:<cutscene>; levels by name or
// number. <checkpoint>@<level>:<spawn> starts at the checkpoint, with its progress, but in that level and spawn: for a
// checkpoint whose own start is elsewhere (140, It's War's escape: WarBoss in the table, played in BeachRunup)
void ReadEnv() {
    if (const char* e = diag::Env("XBE_WARP")) {
        std::string s = e;
        if (size_t at = s.find('@'); at != std::string::npos) {
            const std::string where = s.substr(at + 1);
            const size_t colon = where.find(':');
            const int level = ParseLevel(where.substr(0, colon));
            if (level < 0 || !std::all_of(s.begin(), s.begin() + long(at), ::isdigit))
                LOGR("warp: XBE_WARP=%s is not <checkpoint>@<level>[:<spawn>]", e);
            else
                GoCheckpointAt(std::atoi(s.c_str()), level,
                               colon == std::string::npos ? 0 : std::atoi(where.c_str() + colon + 1));
            return ReadCutsceneEnv();
        }
        size_t colon = s.find(':');
        bool number = !s.empty() && std::all_of(s.begin(), s.end(), ::isdigit);
        int level = number ? -1 : ParseLevel(s.substr(0, colon));
        if (number)
            GoCheckpoint(std::atoi(e));
        else if (level >= 0)
            GoLevel(level, colon == std::string::npos ? 0 : std::atoi(s.c_str() + colon + 1));
        else
            LOGR("warp: XBE_WARP=%s names no checkpoint or level", e);
    }
    ReadCutsceneEnv();
}

void ReadCutsceneEnv() {
    if (const char* e = diag::Env("XBE_CUTSCENE")) {
        std::string s = e;
        size_t colon = s.find(':');
        int level = ParseLevel(s.substr(0, colon));
        if (level >= 0 && colon != std::string::npos)
            PlayCutscene(level, std::atoi(s.c_str() + colon + 1));
        else
            LOGR("warp: XBE_CUTSCENE=%s is not <level>:<cutscene>", e);
    }
}

// The reveal after a load (0x2A9EC4 starts it, 0xFE580 a player): a hole that opens around the player's neck
// (0x2CE520) projected on screen, black bars around it (0xFD9E0 on), its state byte [0x771BEC + player] 0 when none
// runs. A warp to a checkpoint that opens with a cutscene starts it under the cutscene's camera, which may not show
// the player: the hole then sits off screen, ~1000 pixels above it at Windmill's "Shoot The Beetles?", and the
// cutscene plays black to its first camera cut. Walked into, the cutscene never follows a load. So a cutscene that
// starts soon after a warp ends the reveal (the hook on 0x4EC10 below).
constexpr uint32_t kRevealState = 0x771BEC;  // a byte per player
constexpr int kRevealPlayers = 4;
std::chrono::steady_clock::time_point g_warped{};  // the last checkpoint or level warp, cleared by its cutscene
bool g_warped_from_frontend = false;  // a checkpoint or level warp left the frontend: its fade is cleared (Poll)
// a reveal asked for until then is not started: the load may play its cutscene before it starts the reveal
std::chrono::steady_clock::time_point g_no_reveal_until{};

void EndRevealAfterWarp() {
    using clock = std::chrono::steady_clock;
    if (g_warped == clock::time_point{} || clock::now() - g_warped > std::chrono::seconds(10)) return;
    g_warped = {};
    g_no_reveal_until = clock::now() + std::chrono::seconds(1);
    bool any = false;
    for (int i = 0; i < kRevealPlayers; i++) {
        any |= kernel::G<uint8_t>(kRevealState + uint32_t(i)) != 0;
        kernel::G<uint8_t>(kRevealState + uint32_t(i)) = 0;
    }
    if (any) LOGR("warp: a cutscene right after the warp ends the reveal, which would have played it black");
}

// The level's music, stopped at once. A new game asked for from inside a level, which the game only asks for from the
// frontend, leaves the level's tunes playing, and the load waits for them: its last state (0x2AB870) waits in 0x18C00
// until no wave bank is in use, and a streamed tune's bank is in use until the tune ends (Poovarotti's aria: 46 s).
// The music manager ([0x847024] + 0x3C) keeps its tunes in a ring at [manager + 4] (nodes linked at +0xC, the cue at
// +0); CAudioCue::SmartStop (0x212C0, edi the cue, bl immediate) stops one, through 0x19AA0 to the XACT stop
// 0x400B80, which passes XACT flags 2 for bl 1 and 0 for bl 0 (the manager's own stop all, 0x1E570, uses 0: the tune
// plays on). A cue with the fade flag (+0x1E) fades out over a while instead; cleared, it stops now.
constexpr uint32_t kAudio = 0x847024;
constexpr uint32_t kSmartStop = 0x212C0;
constexpr uint32_t kSequenceNames = 0x658FD8;  // 0x2C a sequence, +0 its name; [cue] the sequence, below 0x119

void StopLevelMusic(X86Context& ctx) {
    if (g_level < 0 || InFrontend(g_level)) return;
    const uint32_t audio = kernel::R32(kAudio);
    const uint32_t music = audio ? kernel::R32(audio + 0x3C) : 0;
    const uint32_t head = music ? kernel::R32(music + 4) : 0;
    if (!head) return;
    std::vector<uint32_t> cues;
    for (uint32_t node = kernel::R32(head + 0xC); node && node != head && cues.size() < 64; node = kernel::R32(node + 0xC))
        if (const uint32_t cue = kernel::R32(node)) cues.push_back(cue);
    const uint32_t edi = ctx.edi, ebx = ctx.ebx;
    for (uint32_t cue : cues) {
        const uint32_t seq = kernel::R32(cue);
        const uint32_t name = seq < 0x119 ? kernel::R32(kSequenceNames + seq * 0x2C) : 0;
        LOGR("warp: stopping tune %08X (sequence %u %s), state %u, fade %u", cue, seq,
             name ? reinterpret_cast<const char*>(kernel::g_base + name) : "?", kernel::R32(cue + 0x14),
             kernel::G<uint8_t>(cue + 0x1E));
        kernel::G<uint8_t>(cue + 0x1E) = 0;
        ctx.edi = cue;
        ctx.ebx = (ctx.ebx & ~0xFFu) | 1;
        kernel::CallGuest(ctx, kSmartStop, {});
    }
    ctx.edi = edi;
    ctx.ebx = ebx;
    if (cues.empty()) LOGR("warp: the music manager has no tunes playing");
}

void Run(X86Context& ctx, const Request& r) {
    if (r.kind != Kind::Cutscene) g_warped = std::chrono::steady_clock::now();
    if (r.kind != Kind::Cutscene && InFrontend(g_level)) g_warped_from_frontend = true;
    if (r.kind != Kind::Cutscene) StopLevelMusic(ctx);
    switch (r.kind) {
        case Kind::Checkpoint: {
            const Checkpoint& c = Checkpoints()[size_t(r.a)];
            // the chapter start reads the level (+8) and spawn (+0xA) from the checkpoint's entry: another pair is
            // put there for the call
            const uint32_t entry = kCheckpointTable + 20 * uint32_t(r.a);
            const bool at = r.at_level >= 0;
            if (at) kernel::W16(entry + 8, uint16_t(r.at_level)), kernel::G<uint8_t>(entry + 0xA) = uint8_t(r.at_spawn);
            kernel::G<uint8_t>(kStartOverride) = 1;
            kernel::W16(kStartCheckpoint, uint16_t(r.a));
            kernel::CallGuest(ctx, kStartAtCheckpoint, {});
            kernel::G<uint8_t>(kStartOverride) = 0;  // the chapter menu reads its own choice again
            if (at) kernel::W16(entry + 8, uint16_t(c.level)), kernel::G<uint8_t>(entry + 0xA) = uint8_t(c.spawn);
            const int level = at ? r.at_level : c.level, spawn = at ? r.at_spawn : c.spawn;
            SetStatus("checkpoint " + std::to_string(r.a) + (c.name.empty() ? "" : " \"" + c.name + "\"") + ": " +
                      LevelLabel(level) + ", spawn " + std::to_string(spawn) + (at ? " (its own: " + LevelLabel(c.level) +
                      ", spawn " + std::to_string(c.spawn) + ")" : ""));
            break;
        }
        case Kind::Level: {
            const uint32_t esi = ctx.esi;
            ctx.esi = uint32_t(r.a);
            kernel::CallGuest(ctx, kRequestLevel, {4, uint32_t(r.b), 0, 1});  // 0 and 1 as the load loop seeds them
            ctx.esi = esi;
            SetStatus("level " + LevelLabel(r.a) + ", spawn " + std::to_string(r.b));
            break;
        }
        case Kind::Cutscene:
            if (!kernel::R32(kPlayer)) {
                SetStatus("cutscene: no player yet, start a game first");
                break;
            }
            if (r.a != g_level && InFrontend(g_level)) {
                const int c = FirstCheckpoint(r.a);
                if (c < 0) {
                    SetStatus("cutscene: " + LevelLabel(r.a) + " has no checkpoint to start it from the frontend, start "
                              "a game first");
                    break;
                }
                Run(ctx, {Kind::Checkpoint, c, 0});
                {
                    // ahead of anything asked since, so the level started for it is the one it plays in
                    std::lock_guard<std::mutex> l(g_lock);
                    g_requests.push_front({Kind::Cutscene, r.a, r.b, true});
                }
                SetStatus("cutscene " + std::to_string(r.b) + " of " + LevelLabel(r.a) + ": starting the level from "
                          "checkpoint " + std::to_string(c));
                break;
            }
            g_want_level = r.a;
            g_want_index = r.b;
            SetStatus("cutscene " + std::to_string(r.b) + " of " + LevelLabel(r.a) +
                      (r.a == g_level ? "" : " (loading the level)"));
            kernel::CallGuest(ctx, kPlayCutscene, {uint32_t(r.a), uint32_t(r.b), 0, 0, 0});
            break;
    }
}

void Post(Request r) {
    std::lock_guard<std::mutex> l(g_lock);
    g_requests.push_back(r);
}

}  // namespace

const std::vector<Checkpoint>& Checkpoints() {
    static const std::vector<Checkpoint> list = [] {
        std::vector<Checkpoint> v;
        for (int i = 0; i < kCheckpointCount; i++) {
            uint32_t e = kCheckpointTable + 20 * uint32_t(i);
            Checkpoint c{kernel::R16(e + 8), kernel::G<uint8_t>(e + 0xA), {}};
            if (uint32_t p = kernel::R32(e))
                for (uint16_t ch; (ch = kernel::R16(p)) != 0; p += 2) c.name += ch < 0x80 ? char(ch) : '?';
            v.push_back(std::move(c));
        }
        return v;
    }();
    return list;
}

const char* LevelName(int level) {
    if (level < 0 || level >= kNightLevels || level == kAnimTest) return nullptr;
    uint32_t p = kernel::R32(kLevelNames + 4 * uint32_t(level));
    return p ? reinterpret_cast<const char*>(kernel::HostPtr(p)) : nullptr;
}

int CurrentLevel() { return g_level.load(std::memory_order_relaxed); }

bool Multiplayer() { return CurrentLevel() >= kLevels; }

bool Frontend() {
    const int level = CurrentLevel();
    return level < 0 || InFrontend(level);
}

bool GoCheckpoint(int index) {
    if (index < 0 || index >= kCheckpointCount) return SetStatus("no checkpoint " + std::to_string(index)), false;
    Post({Kind::Checkpoint, index, 0});
    return true;
}

bool GoCheckpointAt(int index, int level, int spawn) {
    if (index < 0 || index >= kCheckpointCount) return SetStatus("no checkpoint " + std::to_string(index)), false;
    if (!LevelName(level)) return SetStatus("no level " + std::to_string(level)), false;
    Request r{Kind::Checkpoint, index, 0};
    r.at_level = level, r.at_spawn = std::clamp(spawn, 0, 255);
    Post(r);
    return true;
}

bool GoLevel(int level, int spawn) {
    if (!LevelName(level)) return SetStatus("no level " + std::to_string(level)), false;
    Post({Kind::Level, level, std::clamp(spawn, 0, 255)});
    return true;
}

bool PlayCutscene(int level, int index) {
    if (!LevelName(level)) return SetStatus("no level " + std::to_string(level)), false;
    Post({Kind::Cutscene, level, std::clamp(index, 0, 255)});
    return true;
}

std::vector<int> Cutscenes(int* level) {
    std::lock_guard<std::mutex> l(g_lock);
    if (level) *level = g_cutscenes_level;
    return g_cutscenes;
}

std::string Status() {
    std::lock_guard<std::mutex> l(g_lock);
    return g_status;
}

// main thread, from the frame timer (display.cpp): the level loop is running, so a level is loaded
void Poll(X86Context& ctx) {
    // The environment's warps wait for the frontend's boot: it runs a while in state 11 ([0x776574]) with its fade
    // at 255 before its menu (state 3, ~0.2 s), and a level started from that state came up frozen (2026-11-19)
    static bool env = false;
    if (!env && !(InFrontend(int(kernel::R32(kLevel))) && kernel::G<uint8_t>(kFrontendState) == kFrontendBooting))
        env = (ReadEnv(), true);
    const int level = int(kernel::R32(kLevel));
    if (level != g_cutscenes_level) {
        // the running level's cutscenes, while its packages are loaded
        std::vector<int> found;
        for (int i = 0; i < kMaxCutscene; i++)
            if (HasCutscene(ctx, level, i)) found.push_back(i);
        LOGR("warp: in level %s, %zu cutscenes", LevelLabel(level).c_str(), found.size());
        app::NoteSceneChange();  // the renderer's temporal state (frame generation) is the level before's
        // A on a picture in the frontend starts its zoom into it: [0x776220] how far, [0x776224] its speed. The level
        // it opens leaves both as they were, and the frontend it quits back to zooms on into the picture in front on
        // its own (and opens it); stopped here, in a single player level. Not in the frontend's levels: the
        // multiplayer menu (Mp_Frontend, which the Multiplayer picture's zoom opens) takes no input once they are
        // stopped; and not in a multiplayer match, which goes back to that menu
        constexpr uint32_t kZoom = 0x776220, kZoomSpeed = 0x776224;
        if (!InFrontend(level) && level < kLevels) kernel::W32(kZoom, 0), kernel::W32(kZoomSpeed, 0);
        // The frontend's black fade, [0x6BCFE8] (its alpha; 0x2A3FD0 draws it over the whole screen in every level,
        // and only frontend code writes it): the frontend lowers it before a level it starts (0x207B70, 0x1F6BF0,
        // 0x1F9D00, its per-frame decrements). A warp found it at 255 and left the frontend before that, so the level
        // stayed black under it (2026-11-19, checkpoints 139, 140, 163); cleared once the level is up
        constexpr uint32_t kFrontendFade = 0x6BCFE8;
        if (!InFrontend(level) && g_warped_from_frontend) {
            g_warped_from_frontend = false;
            if (kernel::G<uint8_t>(kFrontendFade)) {
                LOGI("warp: the frontend's fade (%u) cleared for %s", kernel::G<uint8_t>(kFrontendFade),
                     LevelLabel(level).c_str());
                kernel::G<uint8_t>(kFrontendFade) = 0;
            }
        }
        std::lock_guard<std::mutex> l(g_lock);
        g_level = level;
        g_cutscenes_level = level;
        g_cutscenes = std::move(found);
    }
    if (!Idle()) return;
    Request r;
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (g_requests.empty()) return;
        // a checkpoint start load runs the frontend's level loop a while first: its cutscene waits for its level, and
        // is dropped when another level came up instead
        const Request& f = g_requests.front();
        if (f.loaded && f.a != level) {
            if (InFrontend(level)) return;
            g_status = "cutscene " + std::to_string(f.b) + ": " + LevelLabel(level) + " came up, not " + LevelLabel(f.a);
            g_requests.pop_front();
            return;
        }
        r = g_requests.front();
        g_requests.pop_front();
    }
    Run(ctx, r);
}

}  // namespace warp

// 0x4EC10: starts a cutscene (see the top). The one the Debug tab asked for is looked up first, once it starts in its
// own level; one the level lacks is not started.
X86_EXTERN_FUNC(__imp__sub_0004EC10);
X86_FUNC(sub_0004EC10) {
    const int level = int(kernel::R32(ctx.esp + 4)), index = int(kernel::R32(ctx.esp + 8));
    warp::EndRevealAfterWarp();
    if (level == warp::g_want_level && index == warp::g_want_index && level == int(kernel::R32(warp::kLevel))) {
        warp::g_want_level = warp::g_want_index = -1;
        if (!warp::HasCutscene(ctx, level, index)) {
            warp::SetStatus("level " + warp::LevelLabel(level) + " has no cutscene " + std::to_string(index));
            kernel::Return(ctx, 0, 0);  // cdecl: the caller pops the arguments
            return;
        }
    }
    __imp__sub_0004EC10(ctx, base);
}

// 0xFE580 (eax the player): starts a player's reveal; not right after a cutscene that followed a warp
X86_EXTERN_FUNC(__imp__sub_000FE580);
X86_FUNC(sub_000FE580) {
    if (std::chrono::steady_clock::now() < warp::g_no_reveal_until) {
        LOGR("warp: no reveal for player %u, a cutscene follows the warp", ctx.eax);
        kernel::Return(ctx, ctx.eax, 0);
        return;
    }
    __imp__sub_000FE580(ctx, base);
}
