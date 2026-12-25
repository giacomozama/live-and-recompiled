// adaptive triggers and grip haptics: the DualSense's (SDL's effect packets, its sound device) and the Flydigi Apex 5's
// (its own HID interface)
//
// The DualSense. An effect is 11 bytes in the output report, a mode and its parameters: 0x05 lets the trigger go, 0x21
// resists by zone (a bit for each of ten zones of the travel, three bits each for the force, 0 the weakest), 0x25 gives
// way between two zones, 0x26 shakes by zone at a frequency. SDL frames the report for USB or Bluetooth. The grips'
// coils take either the motors' two speeds, which the controller turns into a waveform, or channels 3 and 4 of its
// four-channel sound device, which only a USB cable brings; the report's flags for the first shut out the second.
//
// The Apex 5 (37D7:2501, wired or by its dongle) takes commands on the vendor interface of usage page 0xFFA0: 32 bytes,
// 03 5A A5, the command, its length, its parameters. Command 0x51 sets one trigger: 1 (apply), the side (1 left, 2
// right; 3, both, does nothing), the mode and up to five parameters of 0 to 255: 0 none, 1 resist (from where, how
// hard), 2 shake (from where, the push, how hard, Hz), 3 give way (from where, to where, how hard). The layout is as
// OpenFlydigi's notes have it (PROTOCOL.md, CC0), checked on the controller. Its grips are two motors, which SDL drives
// as any controller's.
//
// How softly a motor can turn, by the Apex 5's own accelerometer: from 3 of 255 up to about 50 its light motor shakes the
// pad just the same, so asking less of it changes nothing, and with it on nothing is gentle. Its heavy motor alone does
// about half of that from 3 to 16, where it starts from rest each time; tapping it is rougher than letting it turn.
//
// On both an effect stays until another is set, the game gone or not, so Bind and Stop let the triggers go.
#include "core/haptics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include "core/log.h"

namespace haptics {

namespace {

constexpr int kPorts = 4;
using clock = std::chrono::steady_clock;

float Seconds(clock::duration d) { return std::chrono::duration<float>(d).count(); }

// what the game wants of each port, under g_lock, which nothing slow is done with
struct Voice {
    Pulse pulse;
    clock::time_point start;
    float played = 0;  // seconds the coils have played of it
    bool tried = false;  // Try's, which plays while held
    float Length() const { return pulse.attack + pulse.hold + pulse.decay; }
    float Level(float t) const {
        if (t < 0) return 0;
        if (t < pulse.attack) return t / pulse.attack;
        t -= pulse.attack + pulse.hold;
        if (t <= 0) return 1;
        if (t >= pulse.decay) return 0;
        const float left = 1 - t / pulse.decay;
        return left * left;
    }
};
struct Want {
    Trigger triggers[2];
    uint16_t motors[2] = {};
    std::vector<Voice> voices;
    float purr = 0;
    clock::time_point purr_until{};
    bool coils = true;
    Trigger tried[2];
    clock::time_point try_until{};
};
std::mutex g_lock;
std::condition_variable g_wake;
Want g_want[kPorts];
bool g_held = false;
bool g_dirty = false;
bool g_stopped = false;
std::atomic<uint32_t> g_caps[kPorts];

enum class Model : uint8_t { Motors, DualSense, Apex5, Impulse };

// the coils' sound: what plays, and where the two carriers' phases are
struct Coils {
    SDL_AudioStream* stream = nullptr;
    int port = 0;
    float low_phase = 0, high_phase = 0;
    float low = 0, high = 0;  // the motors' speeds, eased
    float purr = 0, purr_phase = 0;
};

// the controllers and what they were last told, under g_io: a write to one can take a few milliseconds
struct Pad {
    SDL_Gamepad* pad = nullptr;
    Model model = Model::Motors;
    SDL_hid_device* hid = nullptr;
    Trigger sent[2];
    bool known[2] = {};  // sent is what the trigger does
    uint16_t motors[2] = {};
    uint16_t impulse[2] = {};  // the impulse triggers' speeds
    clock::time_point moved{};  // when it was last given speeds
    bool enhanced = false;  // the DualSense's firmware takes the motors' speeds at full scale
    Coils* coils = nullptr;
    int coil_tries = 0;
    clock::time_point coil_next{};
};
std::mutex g_io;
Pad g_pads[kPorts];

uint8_t Byte(float share) { return uint8_t(std::lround(std::clamp(share, 0.0f, 1.0f) * 255.0f)); }

// --- the DualSense ---

struct Ds5Effects {  // the output report past its id
    uint8_t enable1, enable2, right, left, volumes[4], mic, mute;
    uint8_t trigger_right[11], trigger_left[11];
    uint8_t unknown1[6], enable3, unknown2[2], led_anim, led_brightness, pad_lights, red, green, blue;
};
static_assert(sizeof(Ds5Effects) == 47);

void Ds5Trigger(uint8_t (&out)[11], const Trigger& t) {
    constexpr int kZones = 10;
    std::memset(out, 0, sizeof(out));
    const int force = std::clamp(int(std::ceil(t.strength * 8.0f)), 0, 8);
    if (t.kind == Trigger::Kind::Off || force == 0) {
        out[0] = 0x05;
        return;
    }
    const int first = std::clamp(int(std::lround(t.start * kZones)), 0, kZones - 1);
    if (t.kind == Trigger::Kind::Break) {
        const int from = std::clamp(first, 2, 7);
        const int to = std::clamp(int(std::lround(t.end * kZones)), from + 1, 8);
        const uint32_t zones = 1u << from | 1u << to;
        out[0] = 0x25;
        out[1] = uint8_t(zones);
        out[2] = uint8_t(zones >> 8);
        out[3] = uint8_t(force - 1);
        return;
    }
    const int full = t.kind == Trigger::Kind::Resist ? int(std::lround(t.end * kZones)) : 0;
    uint32_t zones = 0, forces = 0;
    for (int z = first; z < kZones; z++) {
        const int f = z < full ? std::max(1, force * (z - first + 1) / (full - first + 1)) : force;
        zones |= 1u << z;
        forces |= uint32_t(f - 1) << (3 * z);
    }
    out[0] = t.kind == Trigger::Kind::Rattle ? 0x26 : 0x21;
    out[1] = uint8_t(zones);
    out[2] = uint8_t(zones >> 8);
    for (int i = 0; i < 4; i++) out[3 + i] = uint8_t(forces >> (8 * i));
    if (t.kind == Trigger::Kind::Rattle) out[9] = uint8_t(std::clamp(t.hz, 1.0f, 255.0f));
}

// both triggers in one packet. The motors' speeds go along while they turn: a packet without their flags hands the
// grips back to the sound device and they stop
bool Ds5Send(Pad& p, const Trigger (&t)[2]) {
    Ds5Effects e{};
    e.enable1 = 0x04 | 0x08;  // the right trigger, the left
    Ds5Trigger(e.trigger_left, t[0]);
    Ds5Trigger(e.trigger_right, t[1]);
    if (p.motors[0] || p.motors[1]) {
        e.enable1 |= 0x02;
        if (p.enhanced) e.enable3 |= 0x04;
        else e.enable1 |= 0x01;
        const int shift = p.enhanced ? 8 : 9;
        e.left = uint8_t(p.motors[0] >> shift);
        e.right = uint8_t(p.motors[1] >> shift);
    }
    return SDL_SendGamepadEffect(p.pad, &e, sizeof(e));
}

// the coils' waveform for a port: the motors' speeds as two carriers, and each pulse as its own, which starts high and
// falls, as a blow does
void Render(Coils& c, float* out, int frames) {
    constexpr float kRate = 48000.0f, kTau = 6.2831853f;
    constexpr float kLowHz = 58.0f, kHighHz = 165.0f;
    std::memset(out, 0, size_t(frames) * 4 * sizeof(float));
    std::lock_guard lock(g_lock);
    Want& w = g_want[c.port];
    const bool still = g_held || g_stopped;
    const float low = still ? 0 : float(w.motors[0]) / 65535.0f, high = still ? 0 : float(w.motors[1]) / 65535.0f;
    const float ease = 1.0f - std::exp(-1.0f / (0.006f * kRate));
    constexpr float kPurr = 0.025f, kPurrHz = 6.0f;  // its strongest, and its swells a second
    const float purr = still || clock::now() >= w.purr_until ? 0 : kPurr * w.purr;
    const float purr_ease = 1.0f - std::exp(-1.0f / (0.04f * kRate));
    for (int i = 0; i < frames; i++) {
        c.low += (low - c.low) * ease;
        c.high += (high - c.high) * ease;
        c.low_phase = std::fmod(c.low_phase + kLowHz / kRate, 1.0f);
        c.high_phase = std::fmod(c.high_phase + kHighHz / kRate, 1.0f);
        c.purr += (purr - c.purr) * purr_ease;
        c.purr_phase = std::fmod(c.purr_phase + kPurrHz / kRate, 1.0f);
        const float hum = c.purr * (0.7f + 0.3f * std::sin(kTau * c.purr_phase)) * std::sin(kTau * c.low_phase);
        const float l = c.low * std::sin(kTau * c.low_phase), h = c.high * std::sin(kTau * c.high_phase);
        // a console controller's heavy motor is in its left grip, the light one in its right, and each shakes both
        out[i * 4 + 2] = 0.85f * l + 0.35f * h + hum;
        out[i * 4 + 3] = 0.6f * l + 0.7f * h + hum;
    }
    for (Voice& v : w.voices) {
        if (still && !v.tried) continue;
        const float left = std::min(1.0f, 1.0f - v.pulse.pan), right = std::min(1.0f, 1.0f + v.pulse.pan);
        for (int i = 0; i < frames; i++) {
            const float t = v.played + float(i) / kRate, level = v.Level(t);
            if (t >= v.Length()) break;
            // the carriers' phases, their pitch half as high again at the start and settled after 40 ms
            constexpr float kFall = 0.04f;
            const float bent = t + 0.5f * kFall * (1.0f - std::exp(-t / kFall));
            const float s = level * (v.pulse.low * std::sin(kTau * kLowHz * bent) +
                                     0.8f * v.pulse.high * std::sin(kTau * kHighHz * bent));
            out[i * 4 + 2] += left * s;
            out[i * 4 + 3] += right * s;
        }
        v.played += float(frames) / kRate;
    }
    std::erase_if(w.voices, [](const Voice& v) { return v.played >= v.Length(); });
    for (int i = 0; i < frames; i++)
        for (int ch : {2, 3}) out[i * 4 + ch] = std::tanh(1.2f * out[i * 4 + ch]);
}

void SDLCALL Pull(void* user, SDL_AudioStream* stream, int additional, int) {
    constexpr int kFrames = 240;
    float buf[kFrames * 4];
    for (int left = additional; left > 0; left -= int(sizeof(buf))) {
        Render(*static_cast<Coils*>(user), buf, kFrames);
        SDL_PutAudioStreamData(stream, buf, int(sizeof(buf)));
    }
}

void CloseCoils(Pad& p) {
    if (!p.coils) return;
    SDL_DestroyAudioStream(p.coils->stream);  // its callback has returned and runs no more
    delete p.coils;
    p.coils = nullptr;
}

// the sound device of the port's DualSense, the nth of them for the nth controller. It comes a moment after the
// controller does, so it is looked for a few times
void OpenCoils(int port, Pad& p, clock::time_point now) {
    if (p.coil_tries <= 0 || now < p.coil_next) return;
    p.coil_tries--;
    p.coil_next = now + std::chrono::seconds(1);
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) return;
    int nth = 0;
    for (int i = 0; i < port; i++) nth += g_pads[i].model == Model::DualSense;
    int n = 0;
    SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n);
    for (int i = 0; ids && i < n; i++) {
        const char* name = SDL_GetAudioDeviceName(ids[i]);
        SDL_AudioSpec spec{};
        if (!name || !std::strstr(name, "DualSense") || !SDL_GetAudioDeviceFormat(ids[i], &spec, nullptr) || spec.channels != 4)
            continue;
        if (nth-- > 0) continue;
        p.coils = new Coils;
        p.coils->port = port;
        spec = {SDL_AUDIO_F32, 4, 48000};
        p.coils->stream = SDL_OpenAudioDeviceStream(ids[i], &spec, Pull, p.coils);
        if (p.coils->stream && SDL_ResumeAudioStreamDevice(p.coils->stream)) {
            LOGI("haptics: player %d's grips play through %s", port + 1, name);
        } else {
            LOGI("haptics: %s did not open: %s", name, SDL_GetError());
            if (p.coils->stream) SDL_DestroyAudioStream(p.coils->stream);
            delete p.coils;
            p.coils = nullptr;
        }
        break;
    }
    SDL_free(ids);
}

// --- the Apex 5 ---

constexpr uint16_t kFlydigi = 0x37D7, kApex5 = 0x2501;

SDL_hid_device* OpenApex(int nth) {
    SDL_hid_device* found = nullptr;
    SDL_hid_device_info* list = SDL_hid_enumerate(kFlydigi, kApex5);
    for (SDL_hid_device_info* d = list; d; d = d->next)
        if (d->usage_page == 0xFFA0 && nth-- == 0) {
            found = SDL_hid_open_path(d->path);
            if (!found) LOGI("haptics: the Apex 5's own interface did not open: %s", SDL_GetError());
            break;
        }
    SDL_hid_free_enumeration(list);
    return found;
}

bool ApexSend(Pad& p, int side, const Trigger& t) {
    uint8_t b[32] = {0x03, 0x5A, 0xA5, 0x51, 10, 1, uint8_t(side + 1)};
    uint8_t* mode = b + 7;
    const uint8_t start = Byte(t.start), strength = std::max<uint8_t>(Byte(t.strength), 1);
    switch (t.strength > 0 ? t.kind : Trigger::Kind::Off) {
        case Trigger::Kind::Off: break;
        // one force all along: where the push should grow, a little less of it
        case Trigger::Kind::Resist: mode[0] = 1, mode[1] = start, mode[2] = t.end > t.start ? uint8_t(std::max(1, strength * 3 / 4)) : strength; break;
        case Trigger::Kind::Rattle:
            mode[0] = 2, mode[1] = start, mode[2] = 1, mode[3] = strength, mode[4] = uint8_t(std::clamp(t.hz, 1.0f, 255.0f));
            break;
        case Trigger::Kind::Break: mode[0] = 3, mode[1] = start, mode[2] = std::max(Byte(t.end), start), mode[3] = strength; break;
    }
    return SDL_hid_write(p.hid, b, sizeof(b)) == int(sizeof(b));
}

// --- every controller ---

bool HasTriggers(const Pad& p) { return p.model == Model::DualSense || (p.model == Model::Apex5 && p.hid); }

void SendTriggers(int port, Pad& p, const Trigger (&t)[2]) {
    if (!HasTriggers(p)) return;
    const bool change[2] = {!p.known[0] || p.sent[0] != t[0], !p.known[1] || p.sent[1] != t[1]};
    if (!change[0] && !change[1]) return;
    bool ok = true;
    if (p.model == Model::DualSense) ok = Ds5Send(p, t);
    else {
        // it loses speeds that a trigger's command follows at once, and shakes on: see SendMotors
        std::this_thread::sleep_until(p.moved + std::chrono::milliseconds(6));
        for (int side = 0; side < 2; side++)
            if (change[side]) ok &= ApexSend(p, side, t[side]);
    }
    if (!ok) LOG_FIRST(4, "haptics: player %d's triggers did not take an effect: %s", port + 1, SDL_GetError());
    // a refusal is not asked again until the effect changes
    for (int side = 0; side < 2; side++) p.sent[side] = t[side], p.known[side] = true;
}

// after SendTriggers, not before it: that way round the Apex 5 takes both
void SendMotors(Pad& p, uint16_t left, uint16_t right) {
    if (p.motors[0] == left && p.motors[1] == right) return;
    p.motors[0] = left, p.motors[1] = right;
    SDL_RumbleGamepad(p.pad, left, right, 0);
    p.moved = clock::now();
}

void SendImpulse(Pad& p, uint16_t left, uint16_t right) {
    if (p.model != Model::Impulse || (p.impulse[0] == left && p.impulse[1] == right)) return;
    p.impulse[0] = left, p.impulse[1] = right;
    SDL_RumbleGamepadTriggers(p.pad, left, right, 0);
}

void PublishCaps(int port) {
    const Pad& p = g_pads[port];
    g_caps[port] = !p.pad ? 0
                          : (HasTriggers(p) ? kTriggers : 0u) | (p.model == Model::DualSense || p.model == Model::Apex5 ? kGrips : 0u) | (p.model == Model::Impulse ? kImpulse : 0u) |
                                 (p.coils ? kCoils : 0u);
}

void Open(int port, SDL_Gamepad* pad) {
    Pad& p = g_pads[port];
    p = {};
    p.pad = pad;
    if (!pad) return PublishCaps(port);
    const SDL_GamepadType type = SDL_GetRealGamepadType(pad);
    if (type == SDL_GAMEPAD_TYPE_PS5) {
        p.model = Model::DualSense;
        p.enhanced = SDL_GetGamepadFirmwareVersion(pad) >= 0x0224;
        p.coil_tries = SDL_GetGamepadConnectionState(pad) == SDL_JOYSTICK_CONNECTION_WIRELESS ? 0 : 10;
    } else if (SDL_GetGamepadVendor(pad) == kFlydigi && SDL_GetGamepadProduct(pad) == kApex5) {
        p.model = Model::Apex5;
        int nth = 0;
        for (int i = 0; i < port; i++) nth += g_pads[i].model == Model::Apex5;
        p.hid = OpenApex(nth);
    } else if (SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad), SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false)) {
        p.model = Model::Impulse;
    }
    if (p.model != Model::Motors)
        LOGI("haptics: player %d has a %s%s", port + 1, p.model == Model::DualSense ? "DualSense" : p.model == Model::Apex5 ? "Flydigi Apex 5" : "controller with impulse triggers",
             HasTriggers(p) ? "" : ", its triggers out of reach");
    const Trigger off[2];
    SendTriggers(port, p, off);
    PublishCaps(port);
}

void Close(int port) {
    Pad& p = g_pads[port];
    if (p.pad) {
        const Trigger off[2];
        SendTriggers(port, p, off);
        SendMotors(p, 0, 0);
        SendImpulse(p, 0, 0);
    }
    CloseCoils(p);
    if (p.hid) SDL_hid_close(p.hid);
    p = {};
    PublishCaps(port);
}

// writes what a port's controller should be doing now; true while that changes by itself. g_io held
bool Tick(int port, clock::time_point now) {
    Pad& p = g_pads[port];
    Trigger triggers[2];
    float low = 0, high = 0, impulse[2] = {};
    bool live = false, coils;
    {
        std::lock_guard lock(g_lock);
        Want& w = g_want[port];
        const bool trying = now < w.try_until;
        for (int side = 0; side < 2; side++) triggers[side] = trying ? w.tried[side] : g_held ? Trigger{} : w.triggers[side];
        if (!g_held) low = float(w.motors[0]) / 65535.0f, high = float(w.motors[1]) / 65535.0f;
        // the coils' callback plays the pulses, and lets go of them, itself. A motor needs a moment to come up to speed, so
        // a short one lasts that much longer there
        constexpr float kSpinUp = 0.025f;
        if (!p.coils || !w.coils) {
            for (const Voice& v : w.voices) {
                if (g_held && !v.tried) continue;
                const float t = Seconds(now - v.start), rise = v.pulse.attack;
                const float level = v.Level(t < rise + kSpinUp ? std::min(t + 0.008f, rise) : t - kSpinUp);
                low = std::max(low, level * v.pulse.low);
                high = std::max(high, level * v.pulse.high);
                // the triggers' motors answer at once, so they follow the pulse as it is
                impulse[0] = std::max(impulse[0], v.Level(t) * v.pulse.trigger_left);
                impulse[1] = std::max(impulse[1], v.Level(t) * v.pulse.trigger_right);
            }
            std::erase_if(w.voices, [&](const Voice& v) { return Seconds(now - v.start) >= v.Length() + kSpinUp; });
        }
        const bool purring = w.purr > 0 && now < w.purr_until && !g_held;
        // the DualSense standing in for two motors turns from 3 on as well
        if (purring && !(p.coils && w.coils)) low = std::max(low, std::max(5.0f * w.purr, 3.0f) / 255.0f);
        live = trying || purring || !w.voices.empty();
        coils = w.coils;
    }
    if (!p.pad) return false;
    const bool had = p.coils != nullptr;
    if (!coils) CloseCoils(p);
    else if (!p.coils && p.model == Model::DualSense) OpenCoils(port, p, now);
    if (had != (p.coils != nullptr)) PublishCaps(port);
    if (p.coils) low = high = 0;
    SendTriggers(port, p, triggers);
    SendImpulse(p, uint16_t(std::lround(std::clamp(impulse[0], 0.0f, 1.0f) * 65535.0f)),
                uint16_t(std::lround(std::clamp(impulse[1], 0.0f, 1.0f) * 65535.0f)));
    SendMotors(p, uint16_t(std::lround(std::clamp(low, 0.0f, 1.0f) * 65535.0f)), uint16_t(std::lround(std::clamp(high, 0.0f, 1.0f) * 65535.0f)));
    return live;
}

void Run() {
    for (;;) {
        bool live = false, waiting = false;
        {
            std::lock_guard io(g_io);
            const auto now = clock::now();
            for (int port = 0; port < kPorts; port++) {
                live |= Tick(port, now);
                const Pad& p = g_pads[port];
                waiting |= p.model == Model::DualSense && !p.coils && p.coil_tries > 0;
            }
        }
        std::unique_lock lock(g_lock);
        // a motor takes longer than this to follow; the coils do not wait for it
        const auto wait = live ? std::chrono::milliseconds(8) : waiting ? std::chrono::milliseconds(250) : std::chrono::milliseconds(60000);
        g_wake.wait_for(lock, wait, [] { return g_dirty; });
        g_dirty = false;
        if (g_stopped) return;
    }
}

void Wake() {  // g_lock held
    g_dirty = true;
    g_wake.notify_one();
}

bool Valid(int port) { return port >= 0 && port < kPorts; }

}  // namespace

uint32_t Caps(int port) { return Valid(port) ? g_caps[port].load(std::memory_order_relaxed) : 0; }

void SetTrigger(int port, int side, const Trigger& effect) {
    if (!Valid(port) || side < 0 || side > 1) return;
    std::lock_guard lock(g_lock);
    if (g_want[port].triggers[side] == effect) return;
    g_want[port].triggers[side] = effect;
    Wake();
}

void Play(int port, const Pulse& pulse) {
    if (!Valid(port) || !(pulse.low > 0 || pulse.high > 0 || pulse.trigger_left > 0 || pulse.trigger_right > 0)) return;
    std::lock_guard lock(g_lock);
    if (g_held || g_stopped) return;
    std::vector<Voice>& voices = g_want[port].voices;
    if (voices.size() >= 16) voices.erase(voices.begin());
    voices.push_back({pulse, clock::now()});
    Wake();
}

void Purr(int port, float level) {
    if (!Valid(port)) return;
    std::lock_guard lock(g_lock);
    Want& w = g_want[port];
    const bool was = w.purr > 0;
    w.purr = g_held || g_stopped ? 0 : std::clamp(level, 0.0f, 1.0f);
    w.purr_until = clock::now() + std::chrono::milliseconds(250);
    if (was != (w.purr > 0)) Wake();
}

void Motors(int port, uint16_t left, uint16_t right) {
    if (!Valid(port)) return;
    std::lock_guard lock(g_lock);
    uint16_t(&m)[2] = g_want[port].motors;
    if (m[0] == left && m[1] == right) return;
    m[0] = left, m[1] = right;
    Wake();
}

void SetCoils(int port, bool on) {
    if (!Valid(port)) return;
    std::lock_guard lock(g_lock);
    if (g_want[port].coils == on) return;
    g_want[port].coils = on;
    Wake();
}

void Hold(bool hold) {
    std::lock_guard lock(g_lock);
    if (g_held == hold) return;
    g_held = hold;
    for (Want& w : g_want) {
        w.voices.clear();
        w.purr = 0;
        w.try_until = {};
        w.triggers[0] = w.triggers[1] = {};  // what the game was doing before the menu; it sets them again as it goes on
    }
    Wake();
}

void Try(int port, const Trigger& left, const Trigger& right, const Pulse& pulse) {
    if (!Valid(port)) return;
    std::lock_guard lock(g_lock);
    Want& w = g_want[port];
    w.tried[0] = left, w.tried[1] = right;
    w.try_until = clock::now() + std::chrono::seconds(4);
    w.voices.push_back({pulse, clock::now(), 0, true});
    Wake();
}

void Bind(SDL_Gamepad* const (&pads)[4]) {
    std::lock_guard io(g_io);
    static bool started = false;
    // the ones that go first, so that a controller that changes ports is let go of before it is taken up
    for (int port = 0; port < kPorts; port++)
        if (g_pads[port].pad && g_pads[port].pad != pads[port]) Close(port);
    for (int port = 0; port < kPorts; port++)
        if (pads[port] && !g_pads[port].pad) Open(port, pads[port]);
    if (!started) {
        started = true;
        std::thread(Run).detach();
    }
    std::lock_guard lock(g_lock);
    Wake();
}

void Stop() {
    {
        std::lock_guard lock(g_lock);
        g_stopped = true;
        Wake();
    }
    // not for long: a write that hangs, or a thread that ended the process while it held the lock, is left behind
    std::unique_lock io(g_io, std::defer_lock);
    for (int i = 0; i < 100 && !io.try_lock(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!io.owns_lock()) return;
    bool any = false;
    for (int port = 0; port < kPorts; port++) {
        any |= g_pads[port].model == Model::DualSense;
        Close(port);
    }
    if (any) std::this_thread::sleep_for(std::chrono::milliseconds(30));  // SDL sends the DualSense's from a thread
}

}  // namespace haptics
