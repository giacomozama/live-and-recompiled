#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>

#include "gpu/interp.h"
#include "gpu/state.h"

// Stereoscopic 3D: each of a frame's pictures is drawn twice, from a camera for each eye, its draws run again with the
// second eye's projection (render_thread.cpp, as frame interpolation draws a frame again), and the two are put on
// screen for a 3D display (vulkan.cpp ShowPicture): side by side, one over the other, or woven for a LeiaSR display
// (sr_present.h). Nothing is made from one picture and its depth: what one eye sees past an edge the other eye doesn't
// is drawn for it.
//
// The cameras are the game's moved apart sideways, with parallel axes and frusta leaning in to meet at the convergence
// distance: what is that far from the camera is at the screen's depth, nearer comes out of it, farther goes in.
namespace gpu::stereo {

// VR theater mode's screen (vulkan.cpp's XrDrawScreen), as the vr_* settings say (defaults 3.2 m across, 3 m ahead).
// Stereoscopic 3D on it has to keep the eyes from turning outwards: what is infinitely far apart on it may be no more
// than the 6.3 cm between them
float TheaterWidth();     // metres
float TheaterDistance();  // metres
inline constexpr float kEyeSeparation = 0.063f;

enum class Output : uint8_t {
    kOff,
    kSideBySide,      // half width each, the display stretches them (3D TVs, and most players' "half SBS")
    kSideBySideFull,  // each at its own full shape, for an output twice as wide
    kOverUnder,       // half height each
    kOverUnderFull,   // an output twice as high
    kLeiaSr,          // woven by the LeiaSR runtime (Acer SpatialLabs, Samsung Odyssey 3D)
    kAnaglyph,        // red and cyan, for glasses on any display
    kWiggle,          // not a setting: XBE_STEREO_WIGGLE=1 turns any output but off into this, one eye with each picture
};
inline constexpr struct {
    const char* key;
    Output output;
} kOutputs[] = {
    {"off", Output::kOff},
    {"sbs", Output::kSideBySide},
    {"sbs_full", Output::kSideBySideFull},
    {"over_under", Output::kOverUnder},
    {"over_under_full", Output::kOverUnderFull},
    {"leiasr", Output::kLeiaSr},
    {"anaglyph", Output::kAnaglyph},
};
// how the red-cyan output makes its colours (stereo_anaglyph_mode): Dubois' least squares mix of all three channels
// (the most colour for the least ghosting), half colour (the left eye's grey in red, the right eye's colour in
// cyan), grayscale (both eyes' greys: no colour rivalry, the least ghosting)
enum class AnaglyphMode : int { kDubois, kHalfColor, kGrayscale };
inline constexpr struct {
    const char* key;
    const char* label;  // the menu's text key
    AnaglyphMode mode;
} kAnaglyphModes[] = {
    {"dubois", "stereo_anaglyph_dubois", AnaglyphMode::kDubois},
    {"half_color", "stereo_anaglyph_half_color", AnaglyphMode::kHalfColor},
    {"grayscale", "stereo_anaglyph_grayscale", AnaglyphMode::kGrayscale},
};
AnaglyphMode ParseAnaglyphMode(const std::string& key);  // kDubois for a name it doesn't know
// the red-cyan output's tuning (stereo_anaglyph_*; XBE_ANAGLYPH_MODE as a key, and XBE_ANAGLYPH_RED, _GREEN, _BLUE and
// _CROSSTALK in percent, when set, instead): red, green and blue a gain on that channel of the picture the glasses
// get (0.2 to 2), crosstalk (0 to 0.5) the share of one eye's light the other eye's lens lets through, which is taken
// out of the picture that eye is shown (in linear light); brightness is not a setting: 1 over the strongest gain, the
// whole picture's light after the rest
struct AnaglyphTuning {
    AnaglyphMode mode = AnaglyphMode::kDubois;
    float red = 1, green = 1, blue = 1, crosstalk = 0.1f, brightness = 1;
};
AnaglyphTuning Anaglyph();
// the menu's test pattern for the crosstalk: a corner of the red-cyan picture is a grey field in the red eye and bright squares
// in the cyan eye, which the red lens shows only as far as it leaks (not saved)
inline std::atomic<bool> g_anaglyph_test{false};
Output Parse(const std::string& key);  // kOff for a name it doesn't know
// the setting's output, kOff with a renderer that can't (Supported)
Output Wanted();
// how many of the output's pixels an eye's picture (the render target) is across and down: 0.5 where two pictures sit
// side by side or one over the other (at the shape the display shows for the *_full outputs, squeezed into the half
// for the others)
float EyeShareX(Output o);
float EyeShareY(Output o);
// what the overlay is laid out on, as a share of the output's width and height: the eye's shape as the display shows
// it (the half a display stretches back is the whole of it; a *_full output is twice as wide or high)
float OverlayShareX(Output o);
float OverlayShareY(Output o);
// the renderer running draws 3D (the Vulkan one); set as it starts
inline std::atomic<bool> g_supported{false};

// LeiaSR as the renderer found it, for the menu: 0 not asked, 1 weaving, 2 the runtime runs but no 3D display answers
// it (shown flat), 3 the runtime isn't installed or failed to start
inline std::atomic<int> g_sr_state{0};

// What a picture's two eyes are drawn with. shift: how far each eye's picture of what is infinitely far is moved from
// the middle, in half widths of the picture (so the eyes' pictures of it are that share of its width apart); converge:
// the distance, in the game's units, at the screen's depth
struct Cameras {
    bool on = false;
    float shift = 0, converge = 1;
};
// the settings' cameras, converge brought in to nearest (the distance of what is nearest in the picture, 0 not known)
// with stereo_auto_convergence on; automatic (AutoConvergence's, 0 not known) is converge as it is with
// stereo_dynamic_convergence on
Cameras FromSettings(float nearest, float automatic);

// A frame's camera: its view, rows of view space's axes with the offset in w
using View = std::array<std::array<float, 4>, 3>;
// now shows another shot than before: turned or moved farther than a camera that moves does in a frame, reach being how
// far what it looks at is
bool Cut(const View& before, const View& now, float reach);

// The convergence worked out from the picture alone (app::Settings::stereo_dynamic_convergence): what the picture is of
// goes to the screen's depth, so the world lies behind it and little comes out. It glides while a shot goes on, and
// jumps with a cut, which hides it
class AutoConvergence {
public:
    // a frame's distances from the camera along the view, row by row, w x h cells of the picture, the nearest in each
    // (the sky far off); seconds since the last; cut: another shot than the last's
    void Read(const float* cells, uint32_t w, uint32_t h, float seconds, bool cut);
    void Reset() { *this = {}; }
    float At() const { return at_; }  // 0 until something was read

private:
    float at_ = 0;
    float near_ = 0;  // the nearest's distance, followed slowly inwards: what flies past the camera comes out of the screen
    float settle_ = 0;  // seconds left after a cut in which it moves fast: a shot's first frames may not be all there
    bool moving_ = false;
};

// the draw's projection in s moved to the eye (0 left, 1 right): its vertex program's x row (pos_w: the program's
// PositionWSource), or the fixed function's projection. What it was goes into undo. False, s untouched, for a draw that
// has no perspective (the 2D) or draws somewhere other than onto a picture of the frame's shape (shadow silhouettes,
// light maps, environment maps: the same for both eyes)
bool ToEye(State& s, const Cameras& cameras, int eye, uint32_t guest_w, uint32_t guest_h, interp::Undo& undo);
// a frame's start: the shifted rows ToEye caches (the scene's draws share a projection) begin again
void ResetEyeCache();

}  // namespace gpu::stereo
