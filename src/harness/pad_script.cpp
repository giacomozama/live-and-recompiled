// pad 0 from a script, then GameInfo::pad as on Windows
// SCRIPT file: lines of "frame buttons [frames held]", held 8 frames by default, # comments; buttons joined by +:
// UP DOWN LEFT RIGHT START BACK A B X Y LT RT LS LSD LSL LSR (left stick up, down, left, right)
// cmd in the run folder: "buttons [frames held]" pressed once from the frame it is read, then removed
#include <cstdio>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/haptics.h"
#include "core/input.h"
#include "core/log.h"
#include "harness.h"

namespace input {

namespace {

struct Press {
    double at;
    std::string buttons;
    double len;
};

std::vector<Press> LoadScript() {
    std::vector<Press> v;
    const char* p = std::getenv("SCRIPT");
    if (FILE* f = p ? std::fopen(p, "r") : nullptr) {
        char line[160];
        while (std::fgets(line, sizeof line, f)) {
            char b[64];
            double t, len = 8;
            if (line[0] != '#' && std::sscanf(line, "%lf %63s %lf", &t, b, &len) >= 2) v.push_back({t, b, len});
        }
        std::fclose(f);
        LOGI("harness: pad script %s, %zu presses", p, v.size());
    }
    return v;
}

void Apply(const std::string& s, Pad& p) {
    size_t at = 0;
    while (at <= s.size()) {
        size_t e = s.find('+', at);
        if (e == std::string::npos) e = s.size();
        std::string b = s.substr(at, e - at);
        at = e + 1;
        if (b == "UP") p.buttons |= 1;
        else if (b == "DOWN") p.buttons |= 2;
        else if (b == "LEFT") p.buttons |= 4;
        else if (b == "RIGHT") p.buttons |= 8;
        else if (b == "START") p.buttons |= 16;
        else if (b == "BACK") p.buttons |= 32;
        else if (b == "A") p.analog[0] = 255;
        else if (b == "B") p.analog[1] = 255;
        else if (b == "X") p.analog[2] = 255;
        else if (b == "Y") p.analog[3] = 255;
        else if (b == "LT") p.analog[6] = 255;
        else if (b == "RT") p.analog[7] = 255;
        else if (b == "LS") p.ly = 32767;
        else if (b == "LSD") p.ly = -32767;
        else if (b == "LSL") p.lx = -32767;
        else if (b == "LSR") p.lx = 32767;
    }
}

}  // namespace

thread_local bool t_presence = false;

// the script's pad before the title's own mapping (app::kGame.pad), as the real input's Raw
Pad Raw(int port) {
    static const std::vector<Press> script = LoadScript();
    static Press live{-1, "", 0};
    Pad p;
    p.connected = port == 0;
    if (port == 0) {
        double t = double(harness::g_frames.load());
        std::string cmd = (app::ExeDir() / "cmd").string();
        if (FILE* f = std::fopen(cmd.c_str(), "r")) {
            char b[64] = {};
            double len = 3;
            if (std::fscanf(f, "%63s %lf", b, &len) >= 1) live = {t, b, len};
            std::fclose(f);
            std::remove(cmd.c_str());
        }
        for (const Press& s : script)
            if (t >= s.at && t <= s.at + s.len) Apply(s.buttons, p);
        if (live.at >= 0 && t >= live.at && t <= live.at + live.len) Apply(live.buttons, p);
    }
    return p;
}

Pad Poll(int port) {
    Pad p = Raw(port);
    if (app::kGame.pad) app::kGame.pad(port, p);
    return p;
}

void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
}

void HoldRumble(bool) {}
void Stop() {}

// no keyboards or mice: the script is port 0's controller
bool Has(int, Kind) { return false; }
bool KeyDown(int, int) { return false; }
Source LastUsed(int) { return Source::Controller; }
void Used(int, Source) {}

}  // namespace input

// nor a controller that could be felt
namespace haptics {
uint32_t Caps(int) { return 0; }
void SetTrigger(int, int, const Trigger&) {}
void Play(int, const Pulse&) {}
void Purr(int, float) {}
void SetCoils(int, bool) {}
void Try(int, const Trigger&, const Trigger&, const Pulse&) {}
}  // namespace haptics
