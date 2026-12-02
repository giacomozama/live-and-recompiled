#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace serial {
class Writer;
class Reader;
}  // namespace serial

// Save states, in slots kept as files (DataDir()/savestates/slot<n>.state). A recompiled guest call is a host call,
// so a state can only be put back into a title thread blocked where it was saved: at its Swap (d3d8.cpp), from the
// one call there, with the same host call chain, which a state records and a load checks (so a state is good for
// the build that made it). A save writes guest memory and its allocators, the kernel's objects (files by path),
// timers and clocks, the D3D and DirectSound state the HLE keeps on the host, the title thread's registers and what
// the game's own code registered; a load builds them all again. Requests come from any thread (Request); the title
// thread carries them out at its next Swap (Poll).
namespace savestate {

constexpr int kSlots = 5;

// State the game's own code keeps on the host about the guest (what a texture address holds, a cache keyed by guest
// pointers) joins in under a four-letter tag: save writes it, load reads it back (false: the state is refused). Run
// on the title thread after the runtime's own state, in registration order (static initialisation, before any save)
void Register(const char (&tag)[5], std::function<void(serial::Writer&)> save,
              std::function<bool(serial::Reader&)> load);
// what a state is, for its slot's label (the level, say), asked at each save on the title thread
void SetDescribe(std::function<std::string()> describe);

enum class Op { None, Save, Load };
void Request(Op op, int slot);  // any thread

// a slot's state as the menu shows it: none, or when it was saved and what it is
struct SlotInfo {
    bool used = false;
    int64_t saved = 0;  // seconds since 1970
    std::string what;
};
SlotInfo Slot(int slot);  // any thread

// why a request was refused, for a notice that says it
enum class Why : uint8_t {
    None,
    Place,    // a load where the state was not saved (the call chain or stack differ): a loading screen, another build
    File,     // the slot's file unreadable, short, not a state or damaged
    Version,  // a state from another version of the format
    Busy,     // the game could not stop for it just then (reads in flight, a host thread in guest code)
    Missing,  // a file the state had open is gone
};

// the last request's outcome, for a notice: serial counts requests done (0 none yet)
struct Outcome {
    uint32_t serial = 0;
    Op op = Op::None;
    int slot = 0;
    bool ok = false;
    bool empty = false;  // a load from a slot with no state
    Why why = Why::None;
};
Outcome Last();
std::string Status();  // what the last request did, in words, for the menu
void Poll();           // the title thread, at its Swap

}  // namespace savestate
