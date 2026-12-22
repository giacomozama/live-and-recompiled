#pragma once
// A frame's picture times in step with the display's refresh (VulkanBackend::InStep, OpenGLBackend::PictureTimes)
#include <cstdint>

#include "app/app.h"

namespace gpu {

// in step with the refresh: a frame's picture times from next (the first's), s apart, to its own at most and no more
// than most of them; returns how many, and in next the first's of the frame after. The time nearest the frame's own,
// within half a step before or after it, is its own: shown at that refresh, it stands in for a picture drawn again, so
// every frame shows its own and none is drawn light (LightAhead) once in a steady run, a picture up to half a refresh
// (3 ms at 165 Hz) off its time. Exact (app::Settings::picture_timing_exact) only a time within 1e-3 of it is, which
// at 164.958 Hz none ever was: every picture drawn again with its motion pass (with DLSS the render thread busy the
// whole frame), and every frame drawn light as well
inline uint32_t StepTimes(double& next, double s, uint32_t most, float* t) {
    constexpr double kNear = 1e-3;
    const double snap = app::Get().picture_timing_exact ? kNear : s * 0.5;
    if (!(next > 0) || next >= 1.0 + snap) next = 1.0;
    uint32_t n = 0;
    double x = next;
    for (; x < 1.0 + snap && n < most; x += s) t[n++] = x >= 1.0 - snap ? 1.0f : float(x);
    // cut short by the most (not in a steady run): the time left over would fall at the frame's start, the frame
    // before's own again
    next = x - 1.0;
    if (next < kNear) next += s;
    return n;
}

}  // namespace gpu
