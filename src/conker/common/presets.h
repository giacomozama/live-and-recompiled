#pragma once

// graphics presets: a few settings set together, picked on the first launch's welcome screen (ui.cpp Welcome);
// implemented in src/conker/game/presets.cpp
namespace presets {

// kAndroid is not on the welcome screen: the phone's build applies it at the first launch (as Low unless a registry row
// gives it its own, .android); kQuest the headset's build's, the phone's unless a row gives it its own, .quest
enum Preset { kLow, kMedium, kHigh, kUltra, kAndroid, kQuest, kCount };
inline constexpr int kChoices = kAndroid;  // the ones the welcome screen offers

const char* Name(int preset);
void Apply(int preset);               // the preset's settings, live (as the settings menu sets them)

}  // namespace presets
