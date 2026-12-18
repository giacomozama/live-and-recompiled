#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// The screenshot (the Screenshot key, keyboard::kScreenshot, and photo mode's shutter on a phone): the game's picture as
// the window shows it, without the menu or the touch controls, saved as LiveAndRecompiled-<date>_<time>.png in the
// user's Pictures folder (Android: the gallery's Pictures). The renderer takes the request at its next picture, reads the
// pixels back and hands them to Save.
namespace screenshot {

// asks for one; any thread
void Request();
// the renderer: a screenshot was asked for and not yet taken
bool Take();
// the picture's pixels, four bytes each, rows pitch bytes apart from the top; bgra: blue first, else red. Written on a
// thread of its own; alpha is ignored
void Save(std::vector<uint8_t> pixels, uint32_t width, uint32_t height, size_t pitch, bool bgra);
// the renderer could not read the picture back
void Fail();
// how many were written and how many failed, for a notice; any thread
uint32_t Saved();
uint32_t Failed();

}  // namespace screenshot
