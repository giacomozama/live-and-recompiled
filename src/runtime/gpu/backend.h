#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gpu/state.h"

namespace gpu {

// a draw's vertex constants and fixed function transforms in the picture before, where they differ from its own
struct Before {
    std::vector<std::pair<uint32_t, std::array<float, 4>>> vsc;
    std::vector<std::pair<uint32_t, std::array<float, 16>>> xf;
    // a row of the draw's own went further than the interpolation's limit (a bone turned past 120 degrees, a
    // translation that doubled): the draw is the same one, but it may be a cut, which moves them all
    bool jumped = false;
};

// D3DCLEAR flags as the XDK defines them
enum : uint32_t {
    kClearTarget = 0xF0,  // ARGB channels
    kClearZ = 0x01,
    kClearStencil = 0x02,
};

class Backend {
public:
    virtual ~Backend() = default;
    // the title's back buffer size, the output window may differ
    virtual bool Init(uint32_t width, uint32_t height) = 0;
    // a backend made before the title had a device (g_early): its back buffer size once it has, before anything is drawn
    virtual void SetGuestSize(uint32_t /*width*/, uint32_t /*height*/) {}
    // rects: count D3DRECTs (4 x int32), null for the whole viewport
    virtual void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                       uint32_t stencil) = 0;
    // indices: the title's 16 bit indices, null for non indexed draws, then start is the first vertex
    virtual void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) = 0;
    virtual void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects_va,
                      uint32_t dst_points_va) = 0;
    virtual void Present(const Surface& front) = 0;
    // the last picture Present showed, shown again with the overlay over it: the title is held (kernel::Hold) and
    // draws nothing, the menu still has to; blurred the longer it is held, unless blur is false (a load's fade). A
    // backend without a window does nothing
    virtual void Redisplay(bool /*blur*/ = true) {}
    // the freeze (g_freeze): the last frame drawn again from its kept commands, with the settings as they are now,
    // and presented; false when no frame was kept whole (nothing is shown then)
    virtual bool Refresh() { return false; }
    // frame generation: Present shows the first of a frame's pictures and holds the rest for later; Due says when the
    // next held one is to be shown (false when none is held), Show shows those due by now. Present itself shows any
    // still held from the frame before first
    virtual bool Due(std::chrono::steady_clock::time_point& /*at*/) { return false; }
    virtual void Show() {}
    // frame generation by drawing the frame again (render_thread.cpp): Pictures is the most the frame about to be
    // presented is shown as, 1 for itself alone. PictureTimes, asked once a frame, fills t with the times of the frame's
    // pictures (ascending, in (0, 1], 1 its own picture: in step with the display's refresh they need not end on it)
    // and step with the time between two of them, and returns how many (at most Pictures). Keep takes its own picture
    // from the front buffer before it is drawn again (own: shown; else it only starts the frame's pictures), Between
    // each one drawn again, i from 1 for the first; Present then shows them in turn, its own last. Replaying brackets
    // the draws done again, which count no visibility test and feed no shading watch
    static constexpr uint32_t kMostPictures = 4;
    virtual uint32_t Pictures() { return 1; }
    virtual uint32_t PictureTimes(float* t, float& step) {
        const uint32_t n = std::clamp(Pictures(), 1u, kMostPictures);
        for (uint32_t i = 0; i < n; i++) t[i] = float(i + 1) / float(n);
        step = 1.0f / float(n);
        return n;
    }
    virtual void Keep(const Surface& /*front*/, bool /*own*/) {}
    // the frame being drawn was drawn light: its own picture was known not to be shown (in step with the refresh, no
    // picture time falls on it), so what only colours it was left out; every one of its pictures is drawn again, a
    // time of 1 too
    virtual bool Light() const { return false; }
    virtual void Between(const Surface& /*front*/, uint32_t /*i*/) {}
    virtual void Replaying(bool /*on*/) {}
    // drawing again: Skips, the next Draw is one a run drawn again took with it, so blending it is wasted; Pass, a draw
    // left out of the picture, counted all the same so the draws after it keep the places the frame gave them
    virtual bool Skips() const { return false; }
    virtual void Pass() {}
    // drawing again, before a Draw: true, the draw is the frame's own but for the constants blended for the picture;
    // false, its vertices or other state were changed for it too
    virtual void AsDrawn(bool /*same*/) {}
    // drawing again, before a Draw: the draw is one the frame didn't have (interp::Extra: the frame before's indices
    // of the draw just drawn), counted in no pass or run of the frame's draws, drawn the whole way
    virtual void Uncounted() {}
    // the HUD drawn again at the output's size (SetHudDraw's), before each of its draws: its number in the frame
    virtual void HudDrawAt(uint32_t /*draw*/) {}
    // motion vectors, for a temporal upscaler: Motion says the backend wants them for each of the frame's pictures.
    // Between MotionPass(true, slot) and MotionPass(false, slot) the frame's draws come again through DrawMotion, at
    // the picture's own t, each with what its constants were in the picture shown before it (Before). slot numbers
    // the frame's pictures as Keep and Between do: Pictures() - 1 its own, i - 1 Between's i
    virtual bool Motion() { return false; }
    virtual void MotionPass(bool /*on*/, uint32_t /*slot*/) {}
    virtual void DrawMotion(const State& /*s*/, const Before& /*before*/, uint32_t /*prim*/, uint32_t /*start*/,
                            uint32_t /*count*/, const uint8_t* /*indices*/) {}
    // MotionInDraw: the backend writes the motion as the frame draws, each 3D draw a second output into the picture's
    // velocity (as an engine's own draw does), and Motion() is not asked: no pass draws the frame again. Before each
    // Draw the caller says where that draw was in the picture shown before it (DrawWas): paired, the title's tag
    // found it there (or Blend did), with the registers and transforms that differ from it, as Before has them;
    // not paired, the draw is new to the picture
    virtual bool MotionInDraw() { return false; }
    virtual void DrawWas(bool /*paired*/, const Before& /*was*/) {}
    // the velocity of a picture's draws is against the frame before's, at the picture's time t; the picture shown before
    // it was at time before, so its motion is scale = (t - before) / t of that (the own picture: t 1). Told before the
    // picture's draws are finished (slot as Keep and Between number them)
    virtual void MotionScale(uint32_t /*slot*/, float /*scale*/) {}
    // asked before each draw of a motion pass: true, the backend leaves it out (it counted it), so its constants for
    // the picture before and this one needn't be worked out
    virtual bool MotionSkips(const State& /*s*/) { return false; }
    // told before a motion pass's draw that isn't left out: whether state came between it and the last such draw
    // (more than constants and vertex sources), so the backend may take up the setup it worked out for that one
    virtual void MotionChanged(bool /*any*/) {}
    // MotionAll: the backend takes all the frame's pictures in one pass after the last is drawn. Each picture's depth is
    // kept right after it is drawn (MotionDepth), then between MotionPasses(true, slots, n) and MotionPasses(false, ..)
    // each draw comes through DrawMotionAt once for each picture p (0..n-1, slots[p] its slot), in turn, the first's
    // MotionSkips asked once for all
    virtual bool MotionAll() { return false; }
    virtual void MotionDepth() {}
    virtual void MotionPasses(bool /*on*/, const uint32_t* /*slots*/, uint32_t /*n*/) {}
    virtual void DrawMotionAt(uint32_t /*p*/, const State& /*s*/, const Before& /*before*/, uint32_t /*prim*/,
                              uint32_t /*start*/, uint32_t /*count*/, const uint8_t* /*indices*/) {}
    // the HUD drawn at the output's size: set around Present while the frame's commands can be drawn again (null
    // otherwise). Present, a picture upscaled, calls it for a slot (numbered as Keep and Between do) whose 2D it can
    // take there: the frame's draws from draw from (0 its first) drawn again at that picture's time, the draws before
    // only stepped over; total, the picture's draws as the backend counted them (a frame counted otherwise draws none:
    // false)
    using HudDraw = bool (*)(void* self, uint32_t slot, uint32_t from, uint32_t total, bool whole);
    virtual void SetHudDraw(HudDraw /*draw*/, void* /*self*/) {}
    // the CPU is about to touch this resource's memory: write GPU results back first
    virtual void Sync(uint32_t data_va, uint32_t size) = 0;
    // a lock that does not wait for the GPU (NOOVERWRITE): a result a frame or two old is what the console gives too
    virtual void SyncLate(uint32_t data_va) = 0;
    // a save state is about to copy guest memory: every color surface only the GPU holds, written back in the
    // surface's own layout
    virtual void SyncAll() {}
    // SyncLate in two for the render thread: DeliverLate (any thread) writes the newest finished copy to guest memory,
    // false when there is none recent; RecordLate (in order with the draws) starts a copy for a later lock
    virtual bool DeliverLate(uint32_t) { return false; }
    virtual void RecordLate(uint32_t) {}
    virtual void Flush() = 0;
    virtual void SetGamma(const uint8_t* ramp /*3 x 256*/) = 0;
    // visibility tests: draws count passing pixels while simple[kMCountEnable / 4] is set, ClearReport zeroes the
    // count, GetReport writes it to a 16 byte report once the GPU is past those draws; without them it stays pending
    virtual void ClearReport() {}
    virtual void GetReport(uint32_t /*report*/) {}
    // a line for the frame capture, in order with the draws (state the draws alone don't show, e.g. who set it)
    virtual void Note(const char* /*text*/) {}
    // A title's pause screen drawn from one picture of the game instead of the game drawn again under it each frame
    // (d3d::PausePicture): keep, the frame target's picture as the 2D comes to draw over it in this frame (the 3D and
    // the title's own passes, no HUD); !keep, that picture written back into the target it came from, in order with
    // the draws, into target (the title's back buffer now: it changes with each Swap). PausePictures: whether the
    // backend does it (the title draws its game under the pause when not) shown: the picture written back is
    // what the screen shows, the effects in it: none run over it again this frame
    virtual void PausePicture(bool /*keep*/, const Surface& /*target*/, bool /*shown*/) {}
    virtual bool PausePictures() const { return false; }
    // XBE_TRACE_MEM: log what the backend holds; the renderer's own lines come at its next present (g_mem_report)
    virtual void MemoryReport();
    // before a Draw: whether anything changed since the Draw before it besides vertex sources (streams, indices, the
    // raw vertex array and constant upload methods) and vertex program constants. Never called: every draw is new
    virtual void Changed(bool /*any*/) {}

    // the XDK's fences and busy checks against the render thread; a backend that draws at once is never behind
    virtual uint32_t Fence() { return ++fence_; }
    virtual bool FencePending(uint32_t) { return false; }
    virtual void WaitFence(uint32_t) {}
    virtual bool Busy(uint32_t /*resource*/) { return false; }
    virtual void WaitResource(uint32_t /*resource*/) {}

private:
    uint32_t fence_ = 0;
};

// the renderer the settings name, initialised; one that failed Init draws nothing. A backend is a Backend subclass in
// its own file with a Create<Name>Backend here, and a line in CreateBackend (backend.cpp)
// the GPUs the backend can draw with, named, as it found them at start (empty before); the settings' gpu names one
std::vector<std::string>& Adapters();
// the swap chain's surface offers an HDR10 format (set as the swap chain is made, false before)
bool HdrAvailable();
void SetHdrAvailable(bool);
std::unique_ptr<Backend> CreateBackend(uint32_t width, uint32_t height);
std::unique_ptr<Backend> CreateBackend(uint32_t width, uint32_t height, bool& ok);  // ok: Init succeeded
// a backend made before boot (app::RunWelcome draws the welcome screen with it), which the title's device takes over
// instead of making its own (d3d8.cpp)
inline std::unique_ptr<Backend> g_early;
std::unique_ptr<Backend> CreateVulkanBackend();
std::unique_ptr<Backend> CreateOpenGLBackend();
// a GPU here has what the Vulkan renderer needs; needs no window
bool VulkanUsable();
#ifdef __APPLE__
std::unique_ptr<Backend> CreateMetalBackend();
#endif
// the renderer to draw with: XBE_RENDERER, else the settings' (app::Settings::renderer); the window is made for it
std::string RendererName();
// the window could not be made for the renderer named: name the one it was made for instead (macOS: no MoltenVK; Android: no
// GPU for Vulkan)
void ForceRenderer(const std::string& name);
// the same backend driven from a thread of its own: calls return once recorded
std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner);

// perf diagnostic: the title's thread recording for the render thread, and waiting on it
// how much of the picture reaches the window, 0 black to 1 whole: a load fades through black (d3d8.cpp
// LoadingScreenWanted); read by the backend as it shows each picture, the overlay drawn over it unfaded
inline std::atomic<float> g_fade{1.0f};
// the welcome screen's backdrop (app::RunWelcome), 0 black to 1 whole: the game fades it in and out with the screen
inline std::atomic<float> g_welcome_fade{0.0f};
inline std::atomic<uint64_t> g_perf_capture_ns{0}, g_perf_wait_ns{0}, g_perf_waits{0};
inline std::atomic<uint64_t> g_perf_wait_kind_ns[6];  // read-back, resource, fence, flush, copy, next frame
inline std::atomic<uint64_t> g_perf_sync_late{0}, g_perf_sync_block{0};  // read-backs the title waited for, by cause
// XBE_PERF: the title thread's draw recording in TSC cycles: state compared, headers copied, command, uses, handover
inline std::atomic<uint64_t> g_perf_rec_cycles[5];

// DLSS as the renderer found it, for the menu: 0 not there (no NVIDIA RTX GPU or driver for it), 1 there, 2 there
// but failed to start, 3 an NVIDIA GPU but no DLSS module beside the game (the log says why), 4 a renderer without
// DLSS (OpenGL)
inline std::atomic<int> g_dlss_state{0};
// the GPU runs DLSS's transformer well: an NVIDIA card from the RTX 40 series on (Ada's device IDs start at 0x2680),
// whose FP8 the transformer is made for; on the RTX 20 and 30 series it costs several times the CNN
inline std::atomic<bool> g_dlss_transformer_fits{false};
// whether DLSS runs its CNN, by app::Settings::dlss_network (0: the one the GPU fits)
inline bool DlssCnn(uint32_t network) {
    return network == 2 || (network == 0 && !g_dlss_transformer_fits.load());
}
// FSR 3.1 as the Vulkan renderer found it, for the menu: 0 not there (another renderer, or a GPU without what it
// needs), 1 there, 2 there but its shaders failed to compile (the log says why)
inline std::atomic<int> g_fsr3_state{0};
// FSR 3's frame generation likewise (the Vulkan renderer's gpu/fsr3_fg.cpp), for the menu
inline std::atomic<int> g_fsr3_fg_state{0};
// MetalFX frame generation (the Metal renderer's): 0 not asked yet, 1 can run, 2 failed to start, 3 not on this system or GPU
inline std::atomic<int> g_mfx_fg_state{0};
// DLSS frame generation (NGX in the DLSS module): 0 none, 1 can run, 2 failed to start or isn't on this GPU, 3 no module
inline std::atomic<int> g_dlssg_state{0};
// the most pictures NGX makes between two (3 on an RTX 50 series card, 1 before): 0 until NGX has been asked
inline std::atomic<int> g_dlssg_between{0};
// the OpenGL renderer draws: the menu greys out what only Vulkan's draws (adaptive fur shading, picture timing, the
// colour vision simulation, the calibration's patterns)
inline std::atomic<bool> g_opengl{false};
// the Metal renderer draws (g_opengl is set with it, for the menu's greying)
inline std::atomic<bool> g_metal{false};
// MetalFX's temporal scaler could not be made: the spatial one stands in. The menu reads the upscaler setting
// (metalfx_temporal) as anti-aliasing the picture (MetalBackend::UpscalerOwnsAa: MSAA and SMAA greyed out) and as
// setting the render size (UpscalePercent: the quality row) only while this is false; from the setting, not a flag set
// each frame shown, so the rows follow a change at once
inline std::atomic<bool> g_metalfx_temporal_failed{false};

// the Vulkan renderer smooths baked lightmaps on the GPU (its lightmap smoother made, on a queue of its own): the
// menu greys the setting out where it doesn't (OpenGL, or a device with no queue to spare)
inline std::atomic<bool> g_lightmap_smoothing{false};

// XBE_TRACE_MEM (core/loadtrace.h): the renderer logs its caches and device memory at its next present
inline std::atomic<bool> g_mem_report{false};

// F3: save the next frame, every draw and target, under diag::CaptureDir
inline std::atomic<bool> g_capture{false};
// F4: save the pictures XBE_INTERP_RECORD keeps (gpu/interp.h) under diag::CaptureDir
inline std::atomic<bool> g_record_dump{false};
// F7: the game frozen on its last frame, drawn again each refresh with the settings as they are now (d3d8.cpp's Swap
// waits, Backend::Refresh draws); F8 lets one more frame through, steps, freezing first if it isn't
inline std::atomic<bool> g_freeze{false};
// the render thread's time waiting for work, in ns, added up (the backend's pacing takes how busy it is from it)
inline std::atomic<uint64_t> g_render_wait_ns{0};
// the render thread's time working, in ns, added up, and its thread id (Android, 0 elsewhere): Android's
// performance hints (app::Pace, XBE_ECO) take its work a frame from the one and add it to their session by the other
inline std::atomic<uint64_t> g_render_busy_ns{0};
inline std::atomic<int> g_render_tid{0};
// Debug: a colour vision deficiency simulated over the picture put on screen (the settings menu left out): 0 none,
// 1 protanopia, 2 deuteranopia, 3 tritanopia, 4 achromatopsia (cvd_glsl.h). Not saved
inline std::atomic<uint32_t> g_cvd_sim{0};
// the settings menu's display calibration: a test pattern in place of the picture, the overlay over it (vulkan.cpp
// kCalibGlsl): 0 none, 1 black level, 2 gamma, 3 paper white, 4 HDR peak. Not saved
inline std::atomic<uint32_t> g_calibrate{0};
inline std::atomic<uint32_t> g_freeze_steps{0};
inline void ToggleFreeze() {
    g_freeze_steps = 0;
    g_freeze = !g_freeze.load();
}
inline void StepFrozen() {
    if (g_freeze.exchange(true)) g_freeze_steps++;
}

}  // namespace gpu
