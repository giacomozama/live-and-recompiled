// the settings registry (app::Setting): every setting of the settings file that is one value, in the settings menu's
// order. A new setting is a row here, its storage declared without a value: the default is the row's. Each row says
// what the welcome screen's presets (common/presets.h) make it, in order Low, Medium, High, Ultra: {} leaves it as it is
// in that one, kNo in all four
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
    static const app::Presets kNo = app::Presets::None();
    app::Settings& s = app::Get();
    static const Setting kSettings[] = {
        // display
        {"display_mode", &s.display_mode, DisplayMode::Borderless, kNo},
        {"monitor", &s.monitor, "", kNo},
        {"width", &s.width, 0, kNo},
        {"height", &s.height, 0, kNo},
        {"aspect", &s.aspect, "auto", kNo},
        {"gpu", &s.gpu, "", kNo},
#ifdef __APPLE__
        {"renderer", &s.renderer, "metal", kNo},  // gpu::RendererName: "opengl", "moltenvk" or Metal
#else
        {"renderer", &s.renderer, "vulkan", kNo},
#endif

        // stereoscopic 3D (gpu/stereo.h): "off", "sbs", "sbs_full", "over_under", "over_under_full" or "leiasr"
        {"stereo_output", &s.stereo_output, "off", kNo},
        Setting{"stereo_depth", &s.stereo_depth, 35, kNo}.Range(0, 100),
        Setting{"stereo_convergence", &s.stereo_convergence, 300, kNo}.Range(20, 2000),
        {"stereo_auto_convergence", &s.stereo_auto_convergence, true, kNo},
        {"stereo_swap_eyes", &s.stereo_swap_eyes, false, kNo},

        // tone and calibration
        {"hdr", &s.hdr, false, kNo},
        Setting{"hdr_paper_white", &s.hdr_paper_white, 0, kNo}.Range(kPaperWhiteMin, kPaperWhiteMax).OrZero(),
        Setting{"hdr_highlights", &s.hdr_highlights, 50, kNo}.Range(0, 100),
        Setting{"hdr_peak", &s.hdr_peak, 0, kNo}.Range(kPeakMin, kPeakMax).OrZero(),
        Setting{"gamma", &s.gamma, 220, kNo}.Range(180, 260),
        Setting{"brightness", &s.brightness, 0, kNo}.Range(-20, 20),

        // frame rate. frame_rate: 30, 60, 120, 180 or 240; 0, the old Highest, moves to a rate (display.cpp). It sets
        // fps_cap and the runtime's frame_generation
        {"frame_rate", &display::g_frame_rate, kDefaultRate, kNo},
        {"fps_cap", &s.fps_cap, 60, kNo},
        {"vsync", &s.vsync, true, kNo},
        {"picture_timing_exact", &s.picture_timing_exact, false, kNo},
        {"frame_generator", &s.frame_generator, "game", {"game", "game", "game", "game"}},
        {"adaptive_interp", &s.adaptive_interp, true, kNo},
        {"fps_overlay", &ui::g_fps_overlay, false, kNo},

        // upscaling and sharpening
        Setting{"render_percent", &s.render_percent, 100, {100, 100, 100, 100}}.Range(25, 200),
        {"upscaler", &s.upscaler, "off", {"off", "off", "off", "off"}},
        Setting{"upscaler_quality", &s.upscaler_quality, 1, kNo}.Range(0, 5),
        Setting{"upscaler_percent", &s.upscaler_percent, 33, kNo}.Range(10, 100),
        {"retina_default_done", &s.retina_default_done, false, kNo},
        Setting{"dlss_network", &s.dlss_network, 0, kNo}.Range(0, 2),
        Setting{"dlss_sharpness", &s.dlss_sharpness, 0, kNo}.Range(0, 100),
        {"fsr", &s.fsr, false, {false, false, true, true}},
        Setting{"fsr_sharpness", &s.fsr_sharpness, 80, {80, 80, 80, 80}}.Range(0, 100),
        Setting{"fur_sharpness", &s.fur_sharpness, 0, {0, 0, 0, 0}}.Range(0, 100),

        // quality and post processing
        {"anisotropic_filtering", &s.aniso, 0, {0, 8, 16, 16}},
        {"msaa", &s.msaa, 1, {1, 2, 4, 4}},
        {"smaa", &s.smaa, false, {false, false, false, false}},
        {"vignette", &vignette::g_on, true, {true, true, true, true}},  // the game's darkened screen edges (vignette.cpp)
        Setting{"film_grain", &s.film_grain, 0, {0, 0, 0, 0}}.Range(0, 100),
        Setting{"chromatic_aberration", &s.chromatic_aberration, 0, {0, 0, 0, 0}}.Range(0, 100),
        Setting{"ambient_occlusion", &s.ambient_occlusion, 0, {0, 0, 50, 100}}.Range(0, 100),
        Setting{"ambient_occlusion_radius", &s.ambient_occlusion_radius, 30, {50, 50, 50, 50}}.Range(5, 200),
        Setting{"glow", &glow::g_percent, 100, {100, 100, 100, 100}}.Range(0, 200),  // the game's glow, % of its strength (glow.cpp)
        Setting{"motion_blur", &s.motion_blur, 0, {0, 0, 0, 0}}.Range(0, 100),
        {"smooth_depth_of_field", &s.smooth_depth_of_field, true, {false, true, true, true}},

        // lighting
        {"per_pixel_lighting", &lighting::g_per_pixel, true, {false, false, true, true}},  // lit per pixel (lighting.cpp)
        Setting{"rim_light", &lighting::g_rim, 0, {0, 0, 50, 50}}.Range(0, 100),  // edges lit against the background, per pixel lighting
        {"eye_shading", &lighting::g_eyes, true, {false, false, true, true}},  // procedural eyes, per pixel lighting (lighting.cpp)
        Setting{"eye_pupil_width", &lighting::g_eye.pupil_width, 130, {130, 130, 130, 130}}.Range(0, 200),
        Setting{"eye_pupil_height", &lighting::g_eye.pupil_height, 92, {92, 92, 92, 92}}.Range(0, 200),
        Setting{"eye_iris_width", &lighting::g_eye.iris_width, 110, {110, 110, 110, 110}}.Range(20, 200),
        Setting{"eye_iris_height", &lighting::g_eye.iris_height, 104, {104, 104, 104, 104}}.Range(20, 200),
        Setting{"eye_pupil_reaction", &lighting::g_eye.pupil_reaction, 100, {100, 100, 100, 100}}.Range(0, 200),
        Setting{"eye_iris_detail", &lighting::g_eye.iris_detail, 35, {35, 35, 35, 35}}.Range(0, 200),
        Setting{"eye_inner_ring", &lighting::g_eye.inner_ring, 37, {37, 37, 37, 37}}.Range(20, 150),
        Setting{"eye_ring_tuck", &lighting::g_eye.ring_tuck, 57, {57, 57, 57, 57}}.Range(0, 90),
        Setting{"eye_iris_brightness", &lighting::g_eye.iris_brightness, 95, {95, 95, 95, 95}}.Range(30, 150),
        Setting{"eye_depth", &lighting::g_eye.depth, 100, {100, 100, 100, 100}}.Range(0, 200),
        Setting{"eye_crescent", &lighting::g_eye.caustic, 200, {200, 200, 200, 200}}.Range(0, 200),
        Setting{"eye_sparkle", &lighting::g_eye.sparkle, 100, {100, 100, 100, 100}}.Range(0, 200),
        Setting{"eye_reflection", &lighting::g_eye.reflection, 100, {100, 100, 100, 100}}.Range(0, 200),
        Setting{"eye_roundness", &lighting::g_eye.roundness, 100, {100, 100, 100, 100}}.Range(0, 200),
        Setting{"eye_catchlights", &lighting::g_eye.catchlights, 0, {0, 0, 0, 0}}.Range(0, 200),
        {"smooth_lightmaps", &s.smooth_lightmaps, true, {false, true, true, true}},
        Setting{"lightmap_smoothing", &s.lightmap_smoothing, 5, {5, 5, 5, 5}}.Range(1, 10),
        {"lightmap_size", &s.lightmap_size, 512, {512, 512, 512, 1024}},
        {"smooth_character_shadows", &s.smooth_character_shadows, true, {false, true, true, true}},
        {"fog", &s.fog, Fog::Enabled, {Fog::Enabled, Fog::Enabled, Fog::Enabled, Fog::Enabled}},

        // fur and detail
        {"fur_strands", &fur::g_strands, false, kNo},  // super fur: procedural strands; each model's look in [fur_models] (fur.cpp)
        {"fur_distant", &fur::g_distant, true, {false, true, true, true}},  // distant fur keeps all its shells (hooks.cpp)
        {"dlss_fur_auto", &s.dlss_fur_auto, true, {true, true, true, true}},
        {"character_max_lod", &characters::g_max_lod, true, {false, false, false, true}},  // characters keep their full model (hooks.cpp)
        {"character_smooth_animation", &characters::g_smooth_animation, true, {false, true, true, true}},  // far players animate every frame (hooks.cpp)
        {"character_menu_models", &characters::g_menu_models, false, {false, false, false, true}},  // the classes' character select models (hooks.cpp)
        {"grass_wind", &grass::g_wind, true, {false, true, true, true}},  // distant grass sways too (hooks.cpp)
        {"grass_max_lod", &grass::g_max_lod, true, {false, true, true, true}},  // distant grass keeps all its blades (hooks.cpp)
        {"grass_fade", &grass::g_fade, false, {true, false, false, false}},  // distant grass fades out, else solid however far (hooks.cpp)
        {"dynamic_water", &water::g_dynamic, false, {false, true, true, true}},  // flowing, rippling water (water.cpp)
        {"modern_explosions", &explosions::g_on, false, kNo},  // blasts drawn by the runtime (explosions.cpp)
        {"solid_lasers", &lasers::g_on, true, kNo},  // laser sights drawn as solid beams (lasers.cpp)
        {"floor_depth", &reflection::g_floor_depth, true, {false, true, true, true}},  // floors over reflections blur by their own depth (reflection.cpp)
        {"redrawn_hud", &hud_art::g_on, true, kNo},  // HUD art drawn from vector pictures (hud_art.cpp)
        {"texture_pack", &s.texture_pack, true, kNo},  // a texture pack's pictures drawn, where one is installed (gpu/texture_pack.h)
        {"shader_warmup", &s.shader_warmup, true, kNo},

        // tweaks
        Setting{"fov", &display::g_fov, display::kFov, kNo}.Range(display::kFovMin, display::kFovMax),  // the view's height in degrees in play, 50 the console's
        Setting{"look_up", &display::g_look_up, 0, kNo}.Range(0, display::kLookUpMax),  // degrees the third person camera tilts up past the console's
        {"skip_intro_fmvs", &menus::g_skip_intro, false, kNo},  // the launch movies skipped (menus.cpp, hooks.cpp)
        {"attract_video", &menus::g_attract, true, kNo},  // the idle menu's attract video (menus.cpp)
        {"keyboard_prompts", &prompts::g_on, true, kNo},  // button icons drawn as keys on kb+mouse (prompts.cpp)
        {"hq_title_font", &game_fonts::g_title, true, kNo},  // the title font drawn from Reloaded Serif (game_fonts.cpp)
        {"hq_text_font", &game_fonts::g_text, true, kNo},  // the text font drawn from Trebuchet MS Bold
        {"skippable_cutscenes", &cutscenes::g_skippable, true, kNo},  // LT skips any cutscene (hooks.cpp)
        {"english_bubbles", &cutscenes::g_english_bubbles, true, kNo},  // the throne monologues' bubbles in English (hooks.cpp)
        {"speech_subtitles", &subtitles::g_on, false, kNo},  // speech bubbles shown as subtitles instead (subtitles.cpp)
        {"redrawn_bubbles", &subtitles::g_redraw, true, kNo},  // speech bubbles drawn again by the runtime, never with subtitles (bubbles.cpp)
        {"fade_loads", &loading::g_fade, true, kNo},  // a fade to black instead of loading screens (hooks.cpp)
        {"rope_physics", &rope::g_physics, true, {false, true, true, true}},  // ropes swing as a weighted chain (rope.cpp)
        {"hoodie_physics", &cords::g_on, true, {false, true, true, true}},  // Conker's hoodie cords and zipper pull swing (hoodie_cords.cpp)
        // Conker's colours, "#rrggbb" or "" for the game's (conker_colors.cpp)
        {"conker_colors", &conker_colors::g_on, false, kNo},
        {"conker_hoodie", &conker_colors::g_color[conker_colors::kHoodie], "", kNo},
        {"conker_hood", &conker_colors::g_color[conker_colors::kHood], "", kNo},
        {"conker_hoodie_trim", &conker_colors::g_color[conker_colors::kTrim], "", kNo},
        {"conker_cords", &conker_colors::g_color[conker_colors::kCords], "", kNo},
        {"conker_shorts", &conker_colors::g_color[conker_colors::kShorts], "", kNo},
        {"conker_shoes", &conker_colors::g_color[conker_colors::kShoes], "", kNo},
        {"conker_shoe_tips", &conker_colors::g_color[conker_colors::kShoeTip], "", kNo},
        {"conker_soles", &conker_colors::g_color[conker_colors::kSole], "", kNo},
        {"conker_fur", &conker_colors::g_color[conker_colors::kFur], "", kNo},
        {"conker_fur_light", &conker_colors::g_color[conker_colors::kFurLight], "", kNo},
        {"conker_fur_white", &conker_colors::g_color[conker_colors::kFurWhite], "", kNo},
        {"conker_irises", &conker_colors::g_color[conker_colors::kIris], "", kNo},
        Setting{"bat_combo", &bat_combo::g_mode, bat_combo::kOriginal, kNo}.Range(0, bat_combo::kModes - 1),  // the bat's three-hit combo: 0 the game's timing, 1 hold, 2 mash, 3 indicator (bat_combo.cpp)
        {"achievements", &achievements::g_enabled, true, kNo},  // achievements are earned, locally (achievements.cpp)

        // multiplayer
        {"join_ip", &s.join_ip, "", kNo},
        {"system_link_port", &s.system_link_port, 3074, kNo},
        {"hud_split", &display::g_hud_split, true, kNo},  // a match's HUD unstretched, at the display's edges (display.cpp)
        Setting{"player_tags", &display::g_player_tags, display::kTagNames, kNo}.Range(0, display::kTagOff),  // over other players: 0 names, 1 markers, 2 off (player_tags.cpp)
        {"player_ranks", &display::g_player_ranks, true, kNo},  // the rank emblem in the tag over other players
        Setting{"health_bars", &display::g_health_bars, display::kBarsBeside, kNo}.Range(0, display::kBarsOff),  // other players' health bars: 0 beside them, 1 instead of the name or marker, 2 none
        {"player_outlines", &display::g_player_outlines, false, kNo},  // other players outlined in a match
        Setting{"team_colors", &display::g_team_colors, display::kTeamGreenRed, kNo}.Range(0, display::kTeamBlueOrange),  // a match's team colours: 0 green/red, 1 blue/orange
        {"medgun_beam", &medbeam::g_enabled, true, kNo},  // the medgun's heal beam in a match (medbeam.cpp)
        {"sharp_drone_view", &display::g_sharp_drone, true, kNo},  // the Sneeker drone's view sharp, no haze (display.cpp)
        {"no_friendly_fire", &syslink::g_no_friendly_fire, false, kNo},  // a match's teammates don't hurt each other; online the host's (friendly_fire.cpp)
        {"sneeker_indicator", &bat_combo::g_sneeker, false, kNo},  // a ring times the Sneeker's katana and saber combo in a match (bat_combo.cpp)
        {"grenade_alert", &grenade_alert::g_enabled, true, kNo},  // a match's "grenade nearby" icons round the view's centre (grenade_alert.cpp)
        {"bright_menu_hints", &menus::g_bright_hints, true, kNo},  // solid page hints (menus.cpp)

        // audio
        Setting{"volume", &s.volume, 100, kNo}.Range(0, 100),
        {"audio_device", &s.audio_device, "", kNo},
        {"surround", &s.surround, false, kNo},
        {"mute_in_background", &s.mute_in_background, false, kNo},
        {"menu_sounds", &s.menu_sounds, true, kNo},
        {"achievement_sound", &s.achievement_sound, true, kNo},

        // audio: the Mix section
        Setting{"stereo_full_backs", &s.stereo_full_backs, false, kNo}.Mix(),
        Setting{"stereo_sub", &s.stereo_sub, false, kNo}.Mix(),
        Setting{"reverb", &s.reverb, 100, kNo}.Range(0, 200).Mix(),
        Setting{"crosstalk", &s.crosstalk, true, kNo}.Mix(),
        Setting{"doppler", &s.doppler, true, kNo}.Mix(),
        Setting{"distance_filters", &s.distance_filters, true, kNo}.Mix(),
        Setting{"resampler", &s.resampler, 0, kNo}.Range(0, 2).Mix(),
        Setting{"voice_headroom", &s.voice_headroom, true, kNo}.Mix(),
        Setting{"soft_clip", &s.soft_clip, false, kNo}.Mix(),
        Setting{"envelopes", &s.envelopes, true, kNo}.Mix(),
        Setting{"lfo", &s.lfo, true, kNo}.Mix(),
        Setting{"voice_filters", &s.voice_filters, true, kNo}.Mix(),

        // language, and the settings menu
        {"language", &s.language, "english", kNo},
        {"ui_language", &s.ui_language, "english", kNo},
        Setting{"ui_accent", &ui::g_accent, 4, kNo}.Range(0, 6),  // the settings menu's accent color, 0 blue to 6 purple, 4 orange (ui_font.cpp)
        {"menu_decorations", &ui::g_decorations, true, kNo},  // outlines round the settings menu's sections and widgets (ui.cpp)
        {"menu_resizable", &ui::g_menu_resizable, false, kNo},  // Debug: the settings menu moved and sized by the mouse (ui.cpp)
        {"fast_forward", &display::g_fast_forward_enabled, false, kNo},  // Debug: F10 and the Debug tab fast forward the game (display.cpp)
    };
    return kSettings;
}

}  // namespace settings
