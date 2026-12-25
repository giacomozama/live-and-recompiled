#pragma once
#include <cstdint>

struct SDL_Gamepad;

// What a controller can do past two motors that spin. Any controller whose triggers have motors (impulse triggers) shakes
// them with the pulses. The DualSense and the Flydigi Apex 5 have triggers that push back
// (adaptive triggers), each with its own effects; the DualSense has a voice coil in each grip in place of the motors,
// which plays a waveform, reached as channels 3 and 4 of its USB sound device. Any other controller keeps its motors.
//
// The game says what it wants for a port here, from any thread and without waiting; a thread of this file's own writes
// it to the port's controller. input.cpp tells which controller that is (Bind).
namespace haptics {

// What a trigger does until it is set again. Travel and strength are shares: 0 let go to 1 pulled in, 0 to 1 the
// controller's strongest
struct Trigger {
    enum class Kind : uint8_t {
        Off,     // loose, as any trigger
        Resist,  // pushes back from start on; with end past start the push grows from nothing to its full there
        Break,   // pushes back from start, then gives way at end, a gun's trigger
        Rattle,  // shakes at hz while it is pulled past start
    };
    Kind kind = Kind::Off;
    float start = 0, end = 0, strength = 0, hz = 0;
    bool operator==(const Trigger&) const = default;
};

// One shake of the grips: low is the heavy, slow part (the left motor's), high the light, fast one (the right's), 0 to
// 1. It rises over attack seconds, stays for hold and dies away over decay. pan leans it, -1 left to 1 right, where
// each grip has its own coil
struct Pulse {
    float low = 0, high = 0, pan = 0;
    float attack = 0, hold = 0, decay = 0.1f;
    // the triggers' own motors (Xbox impulse triggers) play it at these strengths, 0 to 1, with its envelope; 0 none
    float trigger_left = 0, trigger_right = 0;
};

enum Cap : uint32_t {
    kTriggers = 1,  // SetTrigger does something
    kGrips = 2,     // Play is worth more than the motors' two speeds: a controller this file knows (the game's own grip rumble is better than two speeds on any other)
    kCoils = 4,     // the grips are playing waveforms now, not two speeds
    kImpulse = 8,   // the triggers have motors of their own (Xbox One and Series): Play's trigger strengths shake them, they cannot push back
};
uint32_t Caps(int port);

void SetTrigger(int port, int side, const Trigger& effect);  // side 0 left, 1 right
void Play(int port, const Pulse& pulse);
// a steady hum, as soft as the controller can: the Apex 5's heavy motor barely turning, a slow swell in the DualSense's
// coils. It lasts while it is asked for again, at least every quarter second; 0 ends it at once, 1 is its full strength
void Purr(int port, float level);
void Motors(int port, uint16_t left, uint16_t right);  // the two speeds, until set again
// the coils play the motors' speeds and the pulses as waveforms (true), or the controller stands in for two motors
void SetCoils(int port, bool on);
// every motor still and every trigger loose while held; what was set comes back after, pulses do not. A menu's Try still
// plays
void Hold(bool hold);
// four seconds of what the port's controller does, held or not, at these strengths: the settings menu's Try
void Try(int port, const Trigger& left, const Trigger& right, const Pulse& pulse);

// input.cpp: the controller of each port, null for none. One left out is let go of, still and loose, and it must not be
// closed before this returns
void Bind(SDL_Gamepad* const (&pads)[4]);
void Stop();  // the process ends: every controller still and loose, as an effect outlives the game that set it

}  // namespace haptics
