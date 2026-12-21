#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "gpu/state.h"

// Frame interpolation by drawing a frame's draws again with their transforms taken part way from the frame before's
// needs each draw found again in the frame before. A draw is known by what it draws (program, combiner, the shape of
// its targets, the vertex streams and textures it reads, its shape), and among equal ones by its turn in the frame;
// one whose streams or textures moved is found by the rest alone.
//
// XBE_INTERP_TRACE=1 measures how well that holds: every 120 frames it logs the draws found in the frame before, the
// ones only their vertex or texture addresses kept apart (dynamic buffers), the new ones, and which vertex program
// constants and fixed function transforms moved between the draws found.
namespace gpu {
struct Before;
}

namespace gpu::interp {

bool Tracing();
// A draw's identity as the title knows it (RT64's interpolation ids): the object drawing it (object: the instance data
// a Conker model's renderers are handed), the piece of its model (piece: a scenegraph node), and key, those with the
// draw's place in the piece's push buffer and its turn among the frame's draws of that place. A draw is found by its
// key in the frame before, ahead of any guess by distance. key 0: the title said nothing (particles, text)
struct Tag {
    uint64_t key = 0;
    // the key but for its turn: the object, piece and place in a static push buffer, the same for each time the frame
    // draws them (a fur's shells, Conker and his reflection in the floor). 0 for a group's
    uint64_t place = 0;
    uint32_t object = 0, piece = 0;
    // a group's tag (an effect's particles, drawn in a new order each frame): key the same for all its draws, which
    // are found among the draws of the frame before with that key, nearest first
    bool group = false;
    // the level's own geometry, which stands still in the world (d3d::DrawTag::world): the motion pass leaves it to
    // the camera's motion
    bool world = false;
    // where any draw came from, for the watch lines (tagged or not): an HLE'd draw's return address, the static push
    // buffer the walk had jumped to, the return address of the call that had the push buffer read (d3d8.cpp)
    uint32_t caller = 0, source = 0, walked = 0;
    // while g_hud_split is on: the title's call chain as the draw was handed over (return addresses on its stack,
    // innermost first), for the frame capture's lines
    std::array<uint32_t, 10> stack{};
    // the HUD scopes it was pushed in (d3d::HudScope), innermost first, and how deep they went; the innermost's mode
    std::array<uint32_t, 4> hud{};
    uint32_t hud_depth = 0;
    uint8_t hud_mode = 0;
    // d3d::OutlinesAgain: the player outlines drawn over the frame again before this draw (g_outlines)
    bool outlines = false;
    // hardware constant registers under 64 the draw reads beyond its program's own list (ProgramReads): a draw watch
    // that weights vertices to registers below the program's palette, reached by a negative a0 (Conker's hoodie
    // cords and zipper pull), so the in-between pictures blend them with the rest
    uint64_t extra_reads = 0;
    // d3d::MoveWhole: a 2D shape moved whole with its point (move_x, move_y) on the frame, named move_id from frame to
    // frame (0 none)
    uint32_t move_id = 0;
    float move_x = 0, move_y = 0;
};
// d3d::SetDrawWatch's watch: extra_reads for the draw it is watching, taken into that draw's tag
inline uint64_t g_next_extra_reads = 0;
// the tag of the draw the title's thread hands the backend next (d3d::SetDrawTag), taken with it as it is recorded
inline Tag g_draw_tag;
// the tag of the draw the backend runs now (the render thread's copy of g_draw_tag), for the frame capture's lines
inline Tag g_run_tag;

// a value for each of a frame's tag keys (never 0), kept from frame to frame: a battle tags 16000 draws a frame, and a
// map that made and freed an entry for each cost both threads time each frame. Open addressing, cleared in place
class TagTable {
public:
    // the key's value, made 0 if new
    uint32_t& operator[](uint64_t key) {
        if ((used_ + 1) * 2 > slots_.size()) Grow();
        size_t i = Slot(key);
        if (!slots_[i].first) {
            slots_[i] = {key, 0};
            used_++;
        }
        return slots_[i].second;
    }
    const uint32_t* Find(uint64_t key) const {
        if (slots_.empty()) return nullptr;
        size_t i = Slot(key);
        return slots_[i].first ? &slots_[i].second : nullptr;
    }
    // the key's slot on its way into the cache: tags are hashes, so each lookup lands anywhere in the table and misses
    void Prefetch(uint64_t key) const {
        if (!slots_.empty()) __builtin_prefetch(&slots_[size_t(key ^ key >> 29) & (slots_.size() - 1)]);
    }
    void Clear() {
        if (used_) std::fill(slots_.begin(), slots_.end(), std::pair<uint64_t, uint32_t>{});
        used_ = 0;
    }

private:
    size_t Slot(uint64_t key) const {
        size_t mask = slots_.size() - 1, i = size_t(key ^ key >> 29) & mask;
        while (slots_[i].first && slots_[i].first != key) i = (i + 1) & mask;
        return i;
    }
    void Grow() {
        std::vector<std::pair<uint64_t, uint32_t>> old(std::max<size_t>(slots_.size() * 2, 1024));
        old.swap(slots_);
        used_ = 0;
        for (const auto& [k, v] : old)
            if (k) (*this)[k] = v;
    }
    std::vector<std::pair<uint64_t, uint32_t>> slots_;
    size_t used_ = 0;
};
// a draw of the frame as it is drawn the first time, in order; indices as Backend::Draw takes them. same: nothing
// changed since the draw before it but vertex sources and constants (Backend::Changed)
void Draw(const State& s, bool same, const Tag& tag, uint32_t prim, uint32_t start, uint32_t count,
          const uint8_t* indices);
// the frame's draws are all in: each looked for in the frame before, before the first Blend (EndFrame does it if not)
void Match();
// the frame's Present showed the surface whose memory is at data: a back buffer, whose memory rotates, so its draws
// are found by the target's shape alone, other targets' by their address too
void Presented(uint32_t data);
// the frame's draws are done: it becomes the frame before
// match false: the draws of the frame aren't matched to the frame before's (nothing draws it again: Previous finds
// them by their tags alone), which is most of what a frame's recording costs
void EndFrame(bool match = true);
// a surface the title has presented: the back buffers, whose memory rotates every Swap
bool IsPresented(uint32_t data);
// the frame's draw n drawn again at t between the frame before (0) and this one (1): its vertex constants and
// transforms in s taken that far from the draw it was found as (or that a neighbour found, of its program or
// another, moved from: kBorrowed).
// s untouched for a draw not found, or one with anything that jumped (a cut, a teleport). What it changed goes into
// undo, which puts it back
struct Undo {
    std::vector<std::pair<uint32_t, std::array<float, 4>>> vsc;
    std::vector<std::pair<uint32_t, std::array<float, 16>>> xf;
    // a stream MoveVertices pointed at vertices moved part way, and the base vertex it had (stream 16: none)
    uint32_t stream = 16, vb = 0, base_vertex = 0;
    void Restore(State& s) {
        for (const auto& [r, v] : vsc) s.vsc.v[r] = v;
        for (const auto& [i, m] : xf) s.transforms[i] = m;
        vsc.clear();
        xf.clear();
        if (stream < 16) {
            s.streams[stream].vb = vb;
            s.base_vertex = base_vertex;
            stream = 16;
        }
    }
};
enum class Blended { kNotFound, kJumped, kBorrowed, kYes };
Blended Blend(uint32_t n, float t, State& s, Undo& undo);
// Motion vectors (a temporal upscaler's): the frame's draw n at t as Blend takes it, counted in no picture's note.
// Each motion pass begins with BeginMotion; slot (0 or 1) keeps apart the two t a pass asks each draw for, the
// picture's own and the one before it (a pass of all the pictures, 2p and 2p + 1 for picture p, up to 10)
void BeginMotion();
Blended At(uint32_t n, float t, uint32_t slot, State& s, Undo& undo);
// Where a draw of the frame being drawn was in the frame before, by its tag alone, before the frame is matched: the
// registers and transforms of the draw that differ from the frame before's, the values they had (as Before has them).
// False: no draw of the frame before is known under its tag, or it went somewhere else (jumped). Read on the render
// thread, beside the recorder, from the frame before alone
bool Previous(const State& s, const Tag& tag, Before& out, uint32_t vertices = 0);
// XBE_VEL_TRACE: what the draw Previous just counted turned out to be (the backend's shading of it): fur shells (the
// shading draws shells between its own, or fades them), kind 1, or another shading, kind 2
void VelNote(int kind);
// the frame's draw n stands still in the world: its program's registers as the draw it was found as had them, but for
// [lo, hi) (the camera's), so its motion is the camera's alone (the motion pass leaves it to the camera's pass)
bool Unmoved(uint32_t n, uint32_t lo, uint32_t hi);
// A 2D draw the game places on the CPU (a speech bubble, a marker over a character) moves in its vertices, not its
// constants: the frame's draw n, after Blend came out how, drawn with its positions at t from the draw of the frame
// before it was found as, when both are small, untagged and laid out alike. s's stream then reads a copy in the ring
// MoveRing gave (start, or s's base vertex for an indexed draw, made to fit it); undo puts them back. False: untouched
void MoveRing(uint32_t data, uint32_t data_size, uint32_t headers, uint32_t headers_size);
bool MoveVertices(uint32_t n, float t, Blended how, State& s, uint32_t& start, Undo& undo);
// The level's static push buffers leave out of a draw the chunks the title judged out of view that frame (0x3F2C00),
// so the frame's draw n, blended or moved as a neighbour found (how), may have drawn other indices the frame before:
// then true with the frame before's triangles it lacks as (prim, indices, count), a triangle list to draw too with
// the same constants, so what went out of view at this frame's edge is in the pictures between (the holes on the side
// the camera turned from). XBE_INTERP_EXTRA=0 turns it off
bool Extra(uint32_t n, Blended how, uint32_t& prim, const uint8_t*& indices, uint32_t& count);
// XBE_INTERP_HIDE: whether a draw that came out so is left out of the picture drawn again; 16 leaves out the
// suspects too (likely found wrong or missed, interp.cpp's Suspicion), of the draw Blend did last
bool Hidden(Blended how);

// XBE_INTERP_RECORD=<pictures>: the pictures last shown are kept (at the console's size) with a note each, and F4
// (gpu::g_record_dump) saves them; 0 when off
uint32_t Recording();
// a picture's drawing again, when recording: Blend counts what it did between these, EndPass sums it up as the note
// for the picture's slot (Note). With XBE_INTERP_SUSPECT too: the picture's suspects, logged, noted, and saved with
// XBE_INTERP_AUTO
void BeginPass(float t);
void EndPass(uint32_t slot);
const std::string& Note(uint32_t slot);
// XBE_INTERP_CHECK_VERTICES=1 with recording: draws hash all their vertices (not the first 4 KB) and each picture
// drawn again checks them, noting draws whose vertices the CPU wrote since; slow in big levels, so off by default
bool CheckingVertices();
// whether the frame's draw n, about to be drawn again, still finds the vertices it was drawn with
void CheckVertices(uint32_t n, const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices);

}  // namespace gpu::interp
