// the settings registry (app::Setting): every setting of the settings file that is one value, in the settings menu's
// order. A new setting is a row here, its storage declared without a value: the default is the row's. A row's
// .presets say what the welcome screen's presets (common/presets.h) make it, by name (.low, .medium, .high, .ultra,
// .android): one left out leaves it as it is in that preset (Android's, as Low's), no .presets in all of them
#include "common/settings_registry.h"

#include "common/achievements.h"
#include "common/bat_combo.h"
#include "common/grenade_alert.h"
#include "common/characters.h"
#include "common/conker_colors.h"
#include "common/cutscenes.h"
#include "common/display.h"
#include "common/fur.h"
#include "common/glow.h"
#include "common/game_fonts.h"
#include "common/grass.h"
#include "common/hoodie_cords.h"
#include "common/hud_art.h"
#include "common/lighting.h"
#include "common/link.h"
#include "common/loading.h"
#include "common/medbeam.h"
#include "common/menus.h"
#include "common/presets.h"
#include "common/prompts.h"
#include "common/explosions.h"
#include "common/lasers.h"
#include "common/reflection.h"
#include "common/rope.h"
#include "common/subtitles.h"
#include "common/ui.h"
#include "common/vignette.h"
#include "common/water.h"
#include "app/touch.h"

namespace settings {

std::span<const app::Setting> Registry() {
    using app::DisplayMode, app::Fog, app::Setting;
    using app::kPaperWhiteMin, app::kPaperWhiteMax, app::kPeakMin, app::kPeakMax;
    static_assert(app::kPresets == presets::kCount);
#if !defined(XBE_HEADLESS)
    constexpr int kDefaultRate = 60;
#else
    constexpr int kDefaultRate = 30;
#endif
    app::Settings& s = app::Get();
    // A row: .key, .storage, .def, then if it has them .presets (Presets::Same(v) is v in all four the welcome screen
    // offers) and .min and .max, .zero_ok (0 stands outside the range), .mix (the audio Mix section's). A comment sits
    // on the line above the row, or after it when it is short
    static const Setting kSettings[] = {
        // display
        {
            .key = "display_mode",
            .storage = &s.display_mode,
            .def = DisplayMode::Borderless,
        },
        {
            .key = "monitor",
            .storage = &s.monitor,
            .def = "",
        },
        {
            .key = "width",
            .storage = &s.width,
            .def = 0,
        },
        {
            .key = "height",
            .storage = &s.height,
            .def = 0,
        },
        {
            .key = "aspect",
            .storage = &s.aspect,
            .def = "auto",
        },
        {
            .key = "gpu",
            .storage = &s.gpu,
            .def = "",
        },
#ifdef __APPLE__
        // gpu::RendererName: "opengl", "moltenvk" or Metal
        {
            .key = "renderer",
            .storage = &s.renderer,
            .def = "metal",
        },
#else
        {
            .key = "renderer",
            .storage = &s.renderer,
            .def = "vulkan",
        },
#endif

        // stereoscopic 3D (gpu/stereo.h): "off", "sbs", "sbs_full", "over_under", "over_under_full", "leiasr" or "anaglyph"
        {
            .key = "stereo_output",
            .storage = &s.stereo_output,
            .def = "off",
        },
        {
            .key = "stereo_depth",
            .storage = &s.stereo_depth,
            .def = 35,
            .min = 0,
            .max = 100,
        },
        {
            .key = "stereo_convergence",
            .storage = &s.stereo_convergence,
            .def = 300,
            .min = 20,
            .max = 2000,
        },
        {
            .key = "stereo_auto_convergence",
            .storage = &s.stereo_auto_convergence,
            .def = true,
        },
        {
            .key = "stereo_dynamic_convergence",
            .storage = &s.stereo_dynamic_convergence,
            .def = true,
        },
        // the red-cyan output's colours (gpu/stereo.h): "dubois", "half_color" or "grayscale"
        {
            .key = "stereo_anaglyph_mode",
            .storage = &s.stereo_anaglyph_mode,
            .def = "dubois",
        },
        {
            .key = "stereo_anaglyph_red",
            .storage = &s.stereo_anaglyph_red,
            .def = 100,
            .min = 20,
            .max = 200,
        },
        {
            .key = "stereo_anaglyph_green",
            .storage = &s.stereo_anaglyph_green,
            .def = 100,
            .min = 20,
            .max = 200,
        },
        {
            .key = "stereo_anaglyph_blue",
            .storage = &s.stereo_anaglyph_blue,
            .def = 100,
            .min = 20,
            .max = 200,
        },
        {
            .key = "stereo_anaglyph_crosstalk",
            .storage = &s.stereo_anaglyph_crosstalk,
            .def = 10,
            .min = 0,
            .max = 50,
        },
        {
            .key = "stereo_swap_eyes",
            .storage = &s.stereo_swap_eyes,
            .def = false,
        },

        // VR theater mode's screen (gpu/openxr.h)
        {
            .key = "vr_height",
            .storage = &s.vr_height,
            .def = 1080,
            .min = 360,
            .max = 2160,
        },
        {
            .key = "vr_distance",
            .storage = &s.vr_distance,
            .def = 300,
            .min = 100,
            .max = 1000,
        },
        {
            .key = "vr_screen_width",
            .storage = &s.vr_screen_width,
            .def = 320,
            .min = 100,
            .max = 1000,
        },
        {
            .key = "vr_curvature",
            .storage = &s.vr_curvature,
            .def = 0,
            .min = 0,
            .max = 100,
        },
        {
            .key = "vr_corner_radius",
            .storage = &s.vr_corner_radius,
            .def = 0,
            .min = 0,
            .max = 50,
        },
        {
            .key = "vr_seat_x",
            .storage = &s.vr_seat_x,
            .def = 0,
            .min = -60,
            .max = 60,
        },
        {
            .key = "vr_seat_y",
            .storage = &s.vr_seat_y,
            .def = 0,
            .min = -40,
            .max = 40,
        },
        {
            .key = "vr_seat_base_y",  // not in the menu: the hands' lift sets it, the slider above biases it
            .storage = &s.vr_seat_base_y,
            .def = 0,
            .min = -300,
            .max = 300,
        },
        {
            .key = "vr_seat_z",
            .storage = &s.vr_seat_z,
            .def = 0,
            .min = -60,
            .max = 60,
        },
        {
            .key = "vr_controller_aim",
            .storage = &s.vr_controller_aim,
            .def = false,
        },
        {
            .key = "vr_left_handed",
            .storage = &s.vr_left_handed,
            .def = false,
        },
        {
            .key = "vr_room",
            .storage = &s.vr_room,
            .def = false,
        },
        {
            .key = "vr_room_door",
            .storage = &s.vr_room_door,
            .def = true,
        },

        // tone and calibration
        {
            .key = "hdr",
            .storage = &s.hdr,
            .def = false,
        },
        {
            .key = "hdr_paper_white",
            .storage = &s.hdr_paper_white,
            .def = 0,
            .min = kPaperWhiteMin,
            .max = kPaperWhiteMax,
            .zero_ok = true,
        },
        {
            .key = "hdr_highlights",
            .storage = &s.hdr_highlights,
            .def = 50,
            .min = 0,
            .max = 100,
        },
        {
            .key = "hdr_peak",
            .storage = &s.hdr_peak,
            .def = 0,
            .min = kPeakMin,
            .max = kPeakMax,
            .zero_ok = true,
        },
        {
            .key = "gamma",
            .storage = &s.gamma,
            .def = 220,
            .min = 180,
            .max = 260,
        },
        {
            .key = "brightness",
            .storage = &s.brightness,
            .def = 0,
            .min = -20,
            .max = 20,
        },
        {
            .key = "crt",
            .storage = &s.crt,
            .def = false,
        },
        {
            .key = "crt_scanlines",
            .storage = &s.crt_scanlines,
            .def = 70,
            .min = 0,
            .max = 100,
        },
        {
            .key = "crt_mask",
            .storage = &s.crt_mask,
            .def = 40,
            .min = 0,
            .max = 100,
        },
        {
            .key = "crt_glow",
            .storage = &s.crt_glow,
            .def = 30,
            .min = 0,
            .max = 100,
        },
        {
            .key = "crt_curvature",
            .storage = &s.crt_curvature,
            .def = 30,
            .min = 0,
            .max = 100,
        },

        // frame rate. frame_rate: 30, 60, 120, 180 or 240; 0, the old Highest, moves to a rate (display.cpp). It sets
        // fps_cap and the runtime's frame_generation
        {
            .key = "frame_rate",
            .storage = &display::g_frame_rate,
            .def = kDefaultRate,
        },
        {
            .key = "fps_cap",
            .storage = &s.fps_cap,
            .def = 60,
        },
        {
            .key = "vsync",
            .storage = &s.vsync,
            .def = true,
        },
        {
            .key = "vsync_mailbox",
            .storage = &s.vsync_mailbox,
            .def = true,
        },
        {
            .key = "picture_timing_exact",
            .storage = &s.picture_timing_exact,
            .def = false,
        },
        {
            .key = "frame_generator",
            .storage = &s.frame_generator,
            .def = "game",
            .presets = app::Presets::Same("game"),
        },
        {
            .key = "adaptive_interp",
            .storage = &s.adaptive_interp,
            .def = true,
        },
        {
            .key = "fps_overlay",
            .storage = &ui::g_fps_overlay,
            .def = false,
        },

        // upscaling and sharpening
        {
            .key = "render_percent",
            .storage = &s.render_percent,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 25,
            .max = 200,
        },
        {
            .key = "upscaler",
            .storage = &s.upscaler,
            .def = "off",
            .presets = {.low = "off", .medium = "off", .high = "off", .ultra = "off", .android = "sgsr1"},
        },
        {
            .key = "upscaler_quality",
            .storage = &s.upscaler_quality,
            .def = 1,
            .min = 0,
            .max = 5,
        },
        {
            .key = "upscaler_percent",
            .storage = &s.upscaler_percent,
            .def = 34,
            .min = 10,
            .max = 100,
        },
        {
            .key = "retina_default_done",
            .storage = &s.retina_default_done,
            .def = false,
        },
        {
            .key = "dlss_network",
            .storage = &s.dlss_network,
            .def = 0,
            .min = 0,
            .max = 2,
        },
        {
            .key = "dlss_sharpness",
            .storage = &s.dlss_sharpness,
            .def = 0,
            .min = 0,
            .max = 100,
        },
        {
            .key = "fsr",
            .storage = &s.fsr,
            .def = false,
            .presets = {
                .low = false,
                .medium = false,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        {
            .key = "fsr_sharpness",
            .storage = &s.fsr_sharpness,
            .def = 80,
            .presets = {.low = 80, .medium = 80, .high = 80, .ultra = 80, .android = 100},
            .min = 0,
            .max = 100,
        },
        {
            .key = "fur_sharpness",
            .storage = &s.fur_sharpness,
            .def = 0,
            .presets = app::Presets::Same(0),
            .min = 0,
            .max = 100,
        },

        // quality and post processing
        {
            .key = "anisotropic_filtering",
            .storage = &s.aniso,
            .def = 0,
            .presets = {
                .low = 0,
                .medium = 8,
                .high = 16,
                .ultra = 16,
                .android = 4,
            },
        },
        {
            .key = "msaa",
            .storage = &s.msaa,
            .def = 1,
            .presets = {
                .low = 1,
                .medium = 1,
                .high = 1,
                .ultra = 4,
            },
        },
        {
            .key = "smaa",
            .storage = &s.smaa,
            .def = false,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = false,
                .android = true
            },
        },
        // the game's darkened screen edges (vignette.cpp)
        {
            .key = "vignette",
            .storage = &vignette::g_on,
            .def = true,
            .presets = app::Presets::Same(true),
        },
        {
            .key = "film_grain",
            .storage = &s.film_grain,
            .def = 0,
            .presets = app::Presets::Same(0),
            .min = 0,
            .max = 100,
        },
        {
            .key = "chromatic_aberration",
            .storage = &s.chromatic_aberration,
            .def = 0,
            .presets = app::Presets::Same(0),
            .min = 0,
            .max = 100,
        },
        {
            .key = "ambient_occlusion",
            .storage = &s.ambient_occlusion,
            .def = 0,
            .presets = {
                .low = 0,
                .medium = 0,
                .high = 50,
                .ultra = 100,
            },
            .min = 0,
            .max = 100,
        },
        {
            .key = "ambient_occlusion_radius",
            .storage = &s.ambient_occlusion_radius,
            .def = 30,
            .presets = app::Presets::Same(50),
            .min = 5,
            .max = 200,
        },
        // the game's glow, % of its strength (glow.cpp)
        {
            .key = "glow",
            .storage = &glow::g_percent,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 0,
            .max = 200,
        },
        {
            .key = "motion_blur",
            .storage = &s.motion_blur,
            .def = 0,
            .presets = app::Presets::Same(0),
            .min = 0,
            .max = 100,
        },
        {
            .key = "depth_of_field",  // the game's out-of-focus blur
            .storage = &s.depth_of_field,
            .def = true,
            .presets = app::Presets::Same(true),
        },
        {
            .key = "smooth_depth_of_field",
            .storage = &s.smooth_depth_of_field,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
            },
        },

        // lighting
        // lit per pixel (lighting.cpp)
        {
            .key = "per_pixel_lighting",
            .storage = &lighting::g_per_pixel,
            .def = true,
            .presets = {
                .low = false,
                .medium = false,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // edges lit against the background, per pixel lighting
        {
            .key = "rim_light",
            .storage = &lighting::g_rim,
            .def = 0,
            .presets = {
                .low = 0,
                .medium = 0,
                .high = 50,
                .ultra = 50,
                .android = 50,
            },
            .min = 0,
            .max = 100,
        },
        // procedural eyes, per pixel lighting (lighting.cpp)
        {
            .key = "eye_shading",
            .storage = &lighting::g_eyes,
            .def = true,
            .presets = {
                .low = false,
                .medium = false,
                .high = true,
                .ultra = true,
                .android = false,
            },
        },
        {
            .key = "eye_pupil_width",
            .storage = &lighting::g_eye.pupil_width,
            .def = 130,
            .presets = app::Presets::Same(130),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_pupil_height",
            .storage = &lighting::g_eye.pupil_height,
            .def = 92,
            .presets = app::Presets::Same(92),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_iris_width",
            .storage = &lighting::g_eye.iris_width,
            .def = 110,
            .presets = app::Presets::Same(110),
            .min = 20,
            .max = 200,
        },
        {
            .key = "eye_iris_height",
            .storage = &lighting::g_eye.iris_height,
            .def = 104,
            .presets = app::Presets::Same(104),
            .min = 20,
            .max = 200,
        },
        {
            .key = "eye_pupil_reaction",
            .storage = &lighting::g_eye.pupil_reaction,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_iris_detail",
            .storage = &lighting::g_eye.iris_detail,
            .def = 35,
            .presets = app::Presets::Same(35),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_inner_ring",
            .storage = &lighting::g_eye.inner_ring,
            .def = 37,
            .presets = app::Presets::Same(37),
            .min = 20,
            .max = 150,
        },
        {
            .key = "eye_ring_tuck",
            .storage = &lighting::g_eye.ring_tuck,
            .def = 57,
            .presets = app::Presets::Same(57),
            .min = 0,
            .max = 90,
        },
        {
            .key = "eye_iris_brightness",
            .storage = &lighting::g_eye.iris_brightness,
            .def = 95,
            .presets = app::Presets::Same(95),
            .min = 30,
            .max = 150,
        },
        {
            .key = "eye_depth",
            .storage = &lighting::g_eye.depth,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_crescent",
            .storage = &lighting::g_eye.caustic,
            .def = 200,
            .presets = app::Presets::Same(200),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_sparkle",
            .storage = &lighting::g_eye.sparkle,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_reflection",
            .storage = &lighting::g_eye.reflection,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_roundness",
            .storage = &lighting::g_eye.roundness,
            .def = 100,
            .presets = app::Presets::Same(100),
            .min = 0,
            .max = 200,
        },
        {
            .key = "eye_catchlights",
            .storage = &lighting::g_eye.catchlights,
            .def = 0,
            .presets = app::Presets::Same(0),
            .min = 0,
            .max = 200,
        },
        {
            .key = "smooth_lightmaps",
            .storage = &s.smooth_lightmaps,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = false,
            },
        },
        {
            .key = "lightmap_smoothing",
            .storage = &s.lightmap_smoothing,
            .def = 5,
            .presets = app::Presets::Same(5),
            .min = 1,
            .max = 10,
        },
        {
            .key = "lightmap_size",
            .storage = &s.lightmap_size,
            .def = 512,
            .presets = {
                .low = 512,
                .medium = 512,
                .high = 512,
                .ultra = 1024,
            },
        },
        {
            .key = "smooth_character_shadows",
            .storage = &s.smooth_character_shadows,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = false,
            },
        },
        {
            .key = "fog",
            .storage = &s.fog,
            .def = Fog::Enabled,
            .presets = app::Presets::Same(Fog::Enabled),
        },

        // fur and detail
        // super fur: procedural strands; each model's look in [fur_models] (fur.cpp)
        {
            .key = "fur_strands",
            .storage = &fur::g_strands,
            .def = false,
        },
        // distant fur keeps all its shells (hooks.cpp)
        {
            .key = "fur_distant",
            .storage = &fur::g_distant,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
            },
        },
        {
            .key = "dlss_fur_auto",
            .storage = &s.dlss_fur_auto,
            .def = true,
            .presets = app::Presets::Same(true),
        },
        // characters keep their full model (hooks.cpp)
        {
            .key = "character_max_lod",
            .storage = &characters::g_max_lod,
            .def = true,
            .presets = {
                .low = false,
                .medium = false,
                .high = false,
                .ultra = true,
            },
        },
        // how many times farther characters show, 0 however far (hooks.cpp)
        {
            .key = "character_draw_distance",
            .storage = &characters::g_draw_distance,
            .def = 1,
            .presets = {
                .low = 1,
                .medium = 1,
                .high = 2,
                .ultra = 0,
            },
            .min = 0,
            .max = 4,
        },
        // far players animate every frame (hooks.cpp)
        {
            .key = "character_smooth_animation",
            .storage = &characters::g_smooth_animation,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // the classes' character select models (hooks.cpp)
        {
            .key = "character_menu_models",
            .storage = &characters::g_menu_models,
            .def = false,
            .presets = {
                .low = false,
                .medium = false,
                .high = false,
                .ultra = true,
            },
        },
        // distant grass sways too (hooks.cpp)
        {
            .key = "grass_wind",
            .storage = &grass::g_wind,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // distant grass keeps all its blades (hooks.cpp)
        {
            .key = "grass_max_lod",
            .storage = &grass::g_max_lod,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // distant grass fades out, else solid however far (hooks.cpp)
        {
            .key = "grass_fade",
            .storage = &grass::g_fade,
            .def = false,
            .presets = {
                .low = true,
                .medium = false,
                .high = false,
                .ultra = false,
                .android = false,
            },
        },
        // flowing, rippling water (water.cpp)
        {
            .key = "dynamic_water",
            .storage = &water::g_dynamic,
            .def = false,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // blasts drawn by the runtime (explosions.cpp)
        {
            .key = "modern_explosions",
            .storage = &explosions::g_on,
            .def = false,
        },
        // laser sights drawn as solid beams (lasers.cpp)
        {
            .key = "solid_lasers",
            .storage = &lasers::g_on,
            .def = true,
        },
        // floors over reflections blur by their own depth (reflection.cpp)
        {
            .key = "floor_depth",
            .storage = &reflection::g_floor_depth,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true
            },
        },
        // HUD art drawn from vector pictures (hud_art.cpp)
        {
            .key = "redrawn_hud",
            .storage = &hud_art::g_on,
            .def = true,
        },
        // a texture pack's pictures drawn, where one is installed (gpu/texture_pack.h)
        {
            .key = "texture_pack",
            .storage = &s.texture_pack,
            .def = true,
        },
        {
            .key = "shader_warmup",
            .storage = &s.shader_warmup,
            .def = true,
        },

        // tweaks
        // the view's height in degrees in play, 50 the console's
        {
            .key = "fov",
            .storage = &display::g_fov,
            .def = display::kFov,
            .min = display::kFovMin,
            .max = display::kFovMax,
        },
        // degrees the third person camera tilts up past the console's
        {
            .key = "look_up",
            .storage = &display::g_look_up,
            .def = 0,
            .min = 0,
            .max = display::kLookUpMax,
        },
        // the launch movies skipped (menus.cpp, hooks.cpp)
        {
            .key = "skip_intro_fmvs",
            .storage = &menus::g_skip_intro,
            .def = false,
        },
        // the idle menu's attract video (menus.cpp)
        {
            .key = "attract_video",
            .storage = &menus::g_attract,
            .def = true,
        },
        // button icons drawn as keys on kb+mouse (prompts.cpp)
        {
            .key = "keyboard_prompts",
            .storage = &prompts::g_on,
            .def = true,
        },
        // the title font drawn from Reloaded Serif (game_fonts.cpp)
        {
            .key = "hq_title_font",
            .storage = &game_fonts::g_title,
            .def = true,
        },
        // the text font drawn from Trebuchet MS Bold
        {
            .key = "hq_text_font",
            .storage = &game_fonts::g_text,
            .def = true,
        },
        // the touch controller mirrored for left-handed play (touch.cpp)
        {
            .key = "touch_southpaw",
            .storage = &touch::g_southpaw,
            .def = false,
        },
        // turning the phone: 0 off, 1 aims while a weapon is aimed, 2 turns the camera too (touch.cpp)
        {
            .key = "touch_gyro",
            .storage = &touch::g_gyro_mode,
            .def = 0,
            .min = 0,
            .max = 2,
        },
        // how far the camera turns for the phone's turn, percent (touch.cpp)
        {
            .key = "touch_gyro_sensitivity",
            .storage = &touch::g_gyro_sens,
            .def = 100,
            .min = 10,
            .max = 400,
        },
        // the game's rumble shakes the phone, whatever the gamepad rumble setting (touch.cpp)
        {
            .key = "touch_phone_vibration",
            .storage = &touch::g_phone_vibration,
            .def = true,
        },
        // LT skips any cutscene (hooks.cpp)
        {
            .key = "skippable_cutscenes",
            .storage = &cutscenes::g_skippable,
            .def = true,
        },
        // the throne monologues' bubbles in English (hooks.cpp)
        {
            .key = "english_bubbles",
            .storage = &cutscenes::g_english_bubbles,
            .def = true,
        },
        // speech bubbles shown as subtitles instead (subtitles.cpp)
        {
            .key = "speech_subtitles",
            .storage = &subtitles::g_on,
            .def = false,
        },
        // speech bubbles drawn again by the runtime, never with subtitles (bubbles.cpp)
        {
            .key = "redrawn_bubbles",
            .storage = &subtitles::g_redraw,
            .def = true,
        },
        // a fade to black instead of loading screens (hooks.cpp)
        {
            .key = "fade_loads",
            .storage = &loading::g_fade,
            .def = true,
        },
        // ropes swing as a weighted chain (rope.cpp)
        {
            .key = "rope_physics",
            .storage = &rope::g_physics,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // Conker's hoodie cords and zipper pull swing (hoodie_cords.cpp)
        {
            .key = "hoodie_physics",
            .storage = &cords::g_on,
            .def = true,
            .presets = {
                .low = false,
                .medium = true,
                .high = true,
                .ultra = true,
                .android = true,
            },
        },
        // Conker's colours, "#rrggbb" or "" for the game's (conker_colors.cpp)
        {
            .key = "conker_colors",
            .storage = &conker_colors::g_on,
            .def = false,
        },
        {
            .key = "conker_hoodie",
            .storage = &conker_colors::g_color[conker_colors::kHoodie],
            .def = "",
        },
        {
            .key = "conker_hood",
            .storage = &conker_colors::g_color[conker_colors::kHood],
            .def = "",
        },
        {
            .key = "conker_hoodie_trim",
            .storage = &conker_colors::g_color[conker_colors::kTrim],
            .def = "",
        },
        {
            .key = "conker_cords",
            .storage = &conker_colors::g_color[conker_colors::kCords],
            .def = "",
        },
        {
            .key = "conker_shorts",
            .storage = &conker_colors::g_color[conker_colors::kShorts],
            .def = "",
        },
        {
            .key = "conker_shoes",
            .storage = &conker_colors::g_color[conker_colors::kShoes],
            .def = "",
        },
        {
            .key = "conker_shoe_tips",
            .storage = &conker_colors::g_color[conker_colors::kShoeTip],
            .def = "",
        },
        {
            .key = "conker_soles",
            .storage = &conker_colors::g_color[conker_colors::kSole],
            .def = "",
        },
        {
            .key = "conker_fur",
            .storage = &conker_colors::g_color[conker_colors::kFur],
            .def = "",
        },
        {
            .key = "conker_fur_light",
            .storage = &conker_colors::g_color[conker_colors::kFurLight],
            .def = "",
        },
        {
            .key = "conker_fur_white",
            .storage = &conker_colors::g_color[conker_colors::kFurWhite],
            .def = "",
        },
        {
            .key = "conker_irises",
            .storage = &conker_colors::g_color[conker_colors::kIris],
            .def = "",
        },
        // the bat's three-hit combo: 0 the game's timing, 1 hold, 2 mash, 3 indicator (bat_combo.cpp)
        {
            .key = "bat_combo",
            .storage = &bat_combo::g_mode,
            .def = bat_combo::kOriginal,
            // a phone's tap is one press: early ones don't end the combo; the headset's controllers are buttons
            .presets = {.android = int(bat_combo::kMash), .quest = int(bat_combo::kOriginal)},
            .min = 0,
            .max = bat_combo::kModes - 1,
        },
        // achievements are earned, locally (achievements.cpp)
        {
            .key = "achievements",
            .storage = &achievements::g_enabled,
            .def = true,
        },

        // multiplayer
        {
            .key = "join_ip",
            .storage = &s.join_ip,
            .def = "",
        },
        {
            .key = "system_link_port",
            .storage = &s.system_link_port,
            .def = 3074,
        },
        // a match's HUD unstretched, at the display's edges (display.cpp)
        {
            .key = "hud_split",
            .storage = &display::g_hud_split,
            .def = true,
        },
        // over other players: 0 names, 1 markers, 2 off (player_tags.cpp)
        {
            .key = "player_tags",
            .storage = &display::g_player_tags,
            .def = display::kTagNames,
            .min = 0,
            .max = display::kTagOff,
        },
        // the rank emblem in the tag over other players
        {
            .key = "player_ranks",
            .storage = &display::g_player_ranks,
            .def = true,
        },
        // other players' health bars: 0 beside them, 1 instead of the name or marker, 2 none
        {
            .key = "health_bars",
            .storage = &display::g_health_bars,
            .def = display::kBarsBeside,
            .min = 0,
            .max = display::kBarsOff,
        },
        // other players outlined in a match
        {
            .key = "player_outlines",
            .storage = &display::g_player_outlines,
            .def = false,
        },
        // a match's team colours: 0 green/red, 1 blue/orange
        {
            .key = "team_colors",
            .storage = &display::g_team_colors,
            .def = display::kTeamGreenRed,
            .min = 0,
            .max = display::kTeamBlueOrange,
        },
        // the medgun's heal beam in a match (medbeam.cpp)
        {
            .key = "medgun_beam",
            .storage = &medbeam::g_enabled,
            .def = true,
        },
        // the Sneeker drone's view sharp, no haze (display.cpp)
        {
            .key = "sharp_drone_view",
            .storage = &display::g_sharp_drone,
            .def = true,
        },
        // a match's teammates don't hurt each other; online the host's (friendly_fire.cpp)
        {
            .key = "no_friendly_fire",
            .storage = &syslink::g_no_friendly_fire,
            .def = false,
        },
        // a ring times the Sneeker's katana and saber combo in a match (bat_combo.cpp)
        {
            .key = "sneeker_indicator",
            .storage = &bat_combo::g_sneeker,
            .def = false,
        },
        // a match's "grenade nearby" icons round the view's centre (grenade_alert.cpp)
        {
            .key = "grenade_alert",
            .storage = &grenade_alert::g_enabled,
            .def = true,
        },
        // solid page hints (menus.cpp)
        {
            .key = "bright_menu_hints",
            .storage = &menus::g_bright_hints,
            .def = true,
        },

        // audio
        {
            .key = "volume",
            .storage = &s.volume,
            .def = 100,
            .min = 0,
            .max = 100,
        },
        {
            .key = "audio_device",
            .storage = &s.audio_device,
            .def = "",
        },
        {
            .key = "surround",
            .storage = &s.surround,
            .def = false,
        },
        {
            .key = "mute_in_background",
            .storage = &s.mute_in_background,
            .def = false,
        },
        {
            .key = "menu_sounds",
            .storage = &s.menu_sounds,
            .def = true,
        },
        {
            .key = "achievement_sound",
            .storage = &s.achievement_sound,
            .def = true,
        },

        // audio: the Mix section
        {
            .key = "stereo_full_backs",
            .storage = &s.stereo_full_backs,
            .def = false,
            .mix = true,
        },
        {
            .key = "stereo_sub",
            .storage = &s.stereo_sub,
            .def = false,
            .mix = true,
        },
        {
            .key = "reverb",
            .storage = &s.reverb,
            .def = 100,
            .min = 0,
            .max = 200,
            .mix = true,
        },
        {
            .key = "crosstalk",
            .storage = &s.crosstalk,
            .def = true,
            .mix = true,
        },
        {
            .key = "doppler",
            .storage = &s.doppler,
            .def = true,
            .mix = true,
        },
        {
            .key = "distance_filters",
            .storage = &s.distance_filters,
            .def = true,
            .mix = true,
        },
        {
            .key = "resampler",
            .storage = &s.resampler,
            .def = 0,
            .min = 0,
            .max = 2,
            .mix = true,
        },
        {
            .key = "voice_headroom",
            .storage = &s.voice_headroom,
            .def = true,
            .mix = true,
        },
        {
            .key = "soft_clip",
            .storage = &s.soft_clip,
            .def = false,
            .mix = true,
        },
        {
            .key = "envelopes",
            .storage = &s.envelopes,
            .def = true,
            .mix = true,
        },
        {
            .key = "lfo",
            .storage = &s.lfo,
            .def = true,
            .mix = true,
        },
        {
            .key = "voice_filters",
            .storage = &s.voice_filters,
            .def = true,
            .mix = true,
        },

        // language, and the settings menu
        {
            .key = "language",
            .storage = &s.language,
            .def = "english",
        },
        {
            .key = "ui_language",
            .storage = &s.ui_language,
            .def = "english",
        },
        // the settings menu's accent color, 0 blue to 6 purple, 4 orange (ui_font.cpp)
        {
            .key = "ui_accent",
            .storage = &ui::g_accent,
            .def = 4,
            .min = 0,
            .max = 6,
        },
        // outlines round the settings menu's sections and widgets (ui.cpp)
        {
            .key = "menu_decorations",
            .storage = &ui::g_decorations,
            .def = true,
        },
        // Debug: the settings menu moved and sized by the mouse (ui.cpp)
        {
            .key = "menu_resizable",
            .storage = &ui::g_menu_resizable,
            .def = false,
        },
        // Debug: F10 and the Debug tab fast forward the game (display.cpp)
        {
            .key = "fast_forward",
            .storage = &display::g_fast_forward_enabled,
            .def = false,
        },
    };
    return kSettings;
}

}  // namespace settings
