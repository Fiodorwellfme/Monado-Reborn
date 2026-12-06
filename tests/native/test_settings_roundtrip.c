// [XCDE] T247/T248: exercise the runtime INI reader/writer together, not source text.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../runtime/settings.h"
#include "../../runtime/cheats_options.h"
#include "../../runtime/quality_policy.h"
#include "../../runtime/perf_overlay_opts.h"
#include "../../runtime/hle/foliage_distance.h"
// [XCDE] T275: runtime/log.c is not linked into this focused test.
void rt_logf(const char *fmt, ...) { (void)fmt; }
bool bind_settings_load(const char *key, const char *value) { (void)key; (void)value; return false; }
void bind_settings_save(FILE *f) { fputs("mouse_look = 1\n", f); }
static int g_cheats_reported = -1;  // [XCDE] what runtime/hle/achievements.c would be told (Casual for cheats)
void xcde_achievements_cheats(bool any_active) { g_cheats_reported = any_active; }
bool settings_mod_enabled(const char *name);
static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    assert(!_putenv_s(name, value ? value : ""));
#else
    assert(value ? !setenv(name, value, 1) : !unsetenv(name));
#endif
}
static void check_party_affinity(void) {
    xcde_cheats_publish(NULL);
    assert(xcde_cheats_party_affinity(20) == 20 && g_cheats_reported == 0);
    Settings opts = {.cheat_party_affinity_percent = 1500};
    xcde_cheats_publish(&opts);
    assert(xcde_cheats_party_affinity(20) == 20 && g_cheats_reported == 0);
    opts.cheat_party_affinity = true;
    xcde_cheats_publish(&opts);
    assert(xcde_cheats_party_affinity(20) == 300 && g_cheats_reported == 1);
    assert(xcde_cheats_party_affinity(0) == 0);
    assert(xcde_cheats_party_affinity((uint32_t)-20) == (uint32_t)-20);
    assert(xcde_cheats_party_affinity(INT32_MAX) == 5000);
    assert(xcde_cheats_party_affinity(499) == 5000);
    opts.cheat_party_affinity_percent = 99;
    xcde_cheats_publish(&opts);
    assert(xcde_cheats_party_affinity(20) == 20 && g_cheats_reported == 0);
    opts.cheat_party_affinity_percent = 100;
    xcde_cheats_publish(&opts);
    assert(xcde_cheats_party_affinity(20) == 20 && g_cheats_reported == 0);
}
int main(int argc, char **argv) {
    check_party_affinity();
    assert(argc == 2);
#ifdef _WIN32
    assert(!_putenv_s("XCDE_INI", argv[1]));
#else
    assert(!setenv("XCDE_INI", argv[1], 1));
#endif
    FILE *f = fopen(argv[1], "w"); assert(f);
    fputs("gpu_uuid = 0123456789abcdef0123456789abcdef\nresolution = 1.5\ngpu_index = 1\ngpu_profile = compatibility\n"
          "gpu_gpl = off\ngpu_memory_budget = 0\ngpu_preset = performance\n"
          "occlusion = on\n"
          "vulkan_api = 1.2\nfps_overlay = 0\nfps_overlay_style = simple\nupscaler = auto\n"
          "stick_deadzone = 20\neffects_off = 1\nrun_speed = 1.5\nrun_speed_combat_default = 1\nui_scale = 30\nfps_overlay_scale = 300\nfps_overlay_position = bottom-right\n"
          "window = 1920x1080\n"
          "cheat_damage_dealt = 1\ncheat_damage_dealt_percent = 250\ncheat_exp = 2\ncheat_exp_percent = 1o0\n"
          "cheat_enemy_health = true\ncheat_enemy_health_percent = 5\ncheat_high_jump = true\ncamera_follow_jump = true\n"
          "cheat_party_affinity = true\ncheat_party_affinity_percent = 1500\n"
          "grass_lod = extreme\n"
          "audio_channels = 5.1\n"
          "future_plugin = preserve this\n", f); fclose(f);
    g_settings.hud_screen_edges = true;
    settings_load();
    assert(!g_settings.hud_screen_edges);  // Missing key keeps the original placement.
    assert(g_cheats_reported == 1);  // [XCDE] damage dealt at 250 %: the achievements session goes Casual
    // [XCDE] RecompLauncher: button_icons is auto (not in the file), so RECOMPLAUNCHER_PAD picks the prompt pack; other
    // mods keep their default (on) and nothing is remembered once the variable is gone.
    assert(!settings_mod_enabled("icons_xbox") && settings_mod_enabled("some_mod"));
    set_env("RECOMPLAUNCHER_PAD", "xbox");
    assert(settings_mod_enabled("icons_xbox") && !settings_mod_enabled("icons_playstation"));
    assert(!settings_mod_enabled("icons_keyboard") && settings_mod_enabled("some_mod"));
    set_env("RECOMPLAUNCHER_PAD", "playstation");
    assert(!settings_mod_enabled("icons_xbox") && settings_mod_enabled("icons_playstation"));
    set_env("RECOMPLAUNCHER_PAD", NULL);
    assert(!settings_mod_enabled("icons_xbox") && !settings_mod_enabled("icons_playstation"));
    assert(g_settings.audio_channels == AUDIO_OUT_SURROUND_51);
    assert(g_settings.grass_lod == GRASS_ULTRA);
    // Legacy Extreme still loads as Ultra. Extended presets round-trip by name.
    assert(grass_lod_parse("ultra") == GRASS_ULTRA);
    assert(grass_lod_parse("extreme") == GRASS_ULTRA);
    assert(grass_lod_valid(4) == GRASS_ULTRA && grass_lod_valid(5) == GRASS_ULTRA);
    assert(grass_lod_valid(-1) == GRASS_DEFAULT && grass_lod_valid(GRASS_PRESET_COUNT) == GRASS_DEFAULT);
    assert(grass_lod_scale(GRASS_ULTRA) == 3.f);
    for (int preset = GRASS_4X; preset < GRASS_PRESET_COUNT; ++preset)
        if (!grass_lod_retired(preset)) assert(grass_lod_parse(grass_lod_ini[preset]) == preset);
    assert(grass_lod_scale(GRASS_RETIRED_20X) == 10.f);
    assert(grass_lod_parse("20x") == GRASS_10X);  // retired: an old ini's 20x loads as 10x
    assert(grass_lod_retired(GRASS_RETIRED_20X) && grass_lod_retired(GRASS_RETIRED_EXTREME) && !grass_lod_retired(GRASS_10X));
#ifdef _WIN32
    assert(!_putenv_s("XCDE_GRASS_DISTANCE", "5"));
#else
    assert(!setenv("XCDE_GRASS_DISTANCE", "5", 1));
#endif
    xcde_foliage_configure(GRASS_ULTRA);
    assert(xcde_foliage_requested_scale() == 5.f);
#ifdef _WIN32
    assert(!_putenv_s("XCDE_GRASS_DISTANCE", ""));
#else
    assert(!unsetenv("XCDE_GRASS_DISTANCE"));
#endif
    assert(g_settings.run_speed == 1.5f);  // [XCDE] GitHub #100
    assert(g_settings.run_speed_combat_default);  // [XCDE] GitHub #365
    assert(g_settings.ui_scale == 50);  // [XCDE] GitHub #121: below the minimum, clamped
    assert(g_settings.res_mode == RES_1_5);
    assert(g_window_w == 1920 && g_window_h == 1080);  // [XCDE] window size chosen in the launcher / F1 menu
    // [XCDE] the retired effects_off AO bit moves to the single Ambient occlusion option (Off)
    assert(g_settings.graphics.value[GFX_AO] == 1 && !(g_settings.effects_off & EFFECT_TSSAO));
    assert(!strcmp(g_settings.gpu_uuid, "0123456789abcdef0123456789abcdef"));
    assert(g_settings.gpu_index == 1 && g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY);
    assert(g_settings.gpu_gpl == GPU_GPL_OFF && !g_settings.gpu_memory_budget);
    assert(g_settings.occlusion == OCCL_ON);
    assert(g_settings.gpu_performance);
    assert(g_settings.vulkan_api == 12 && !g_settings.fps_overlay && g_settings.upscaler_auto);
    assert(g_settings.fps_overlay_style == FPS_OVERLAY_SIMPLE);
    assert(g_settings.fps_overlay_scale == PERF_OVERLAY_SCALE_MAX && g_settings.fps_overlay_pos == PERF_POS_BOTTOM_RIGHT);  // GitHub #147
    // [XCDE] Monado II cheats: 1 / true opt in, and malformed or under-the-floor multipliers (enemy health: 10 %) read as 1x
    assert(g_settings.cheat_damage_dealt && g_settings.cheat_damage_dealt_percent == 250);
    assert(!g_settings.cheat_exp && g_settings.cheat_exp_percent == 100);  // "2" is not 1 / true and "1o0" is not a number
    assert(g_settings.cheat_enemy_health && g_settings.cheat_enemy_health_percent == 100);
    assert(g_settings.cheat_high_jump);  // [XCDE] T276: x8 jump opt-in
    assert(g_settings.camera_follow_jump);  // [XCDE] T276: camera follows jumps
    assert(xcde_cheats_snapshot().high_jump);  // published to the guest jump hook by settings_load
    xcde_quality_apply(&g_settings,QUALITY_POTATO); g_settings.effects_off=EFFECT_SSR;
    g_settings.cheat_sp = true; g_settings.cheat_sp_percent = 2500;  // [XCDE] out of range: saved as 1x
    g_settings.cheat_no_fall_damage = true;
    g_settings.environment_draw_distance = 530;
    xcde_set_prop_lod_percent(530);
    g_settings.stick_deadzone = 0; settings_save();
    g_settings.gpu_uuid[0] = 0; g_settings.gpu_index = -1; g_settings.fps_overlay_style = FPS_OVERLAY_DETAILED;
    g_settings.cheat_damage_dealt = false; g_settings.cheat_damage_dealt_percent = 100; g_settings.cheat_enemy_health = false;
    g_settings.cheat_sp = false; g_settings.cheat_sp_percent = 0; g_settings.cheat_no_fall_damage = false;
    g_settings.cheat_high_jump = false; g_settings.camera_follow_jump = false; settings_load();
    assert(g_settings.fps_overlay_style == FPS_OVERLAY_SIMPLE);  // [XCDE] GitHub #39
    assert(g_settings.gpu_uuid[0] && g_settings.gpu_index == 1 && g_settings.stick_deadzone == 0);
    assert(xcde_prop_lod_percent() == 530);
    assert(g_settings.grass_lod == GRASS_LOW);  // [XCDE] Potato sets Low grass
    assert(g_settings.vulkan_api == 12 && !g_settings.fps_overlay && !g_settings.upscaler_auto);
    assert(g_settings.quality_preset==QUALITY_POTATO && g_settings.gpu_performance && g_settings.taa_off);
    assert(g_settings.dynamic_min_height==360 && g_settings.dynamic_max_height==540);
    // [XCDE] Monado II cheats round-trip through the file, with the out-of-range multiplier written as 1x
    assert(g_settings.cheat_damage_dealt && g_settings.cheat_damage_dealt_percent == 250);
    assert(g_settings.cheat_enemy_health && g_settings.cheat_enemy_health_percent == 100);
    assert(g_settings.cheat_sp && g_settings.cheat_sp_percent == 100 && g_settings.cheat_no_fall_damage);
    assert(g_settings.cheat_high_jump);  // [XCDE] T276 round-trips through cheat_high_jump
    assert(g_settings.camera_follow_jump);  // [XCDE] T276 round-trips through camera_follow_jump
    // [XCDE] the old effect checkbox mask folds into the graphics choices at load (graphics_options.h)
    assert(!g_settings.effects_off && g_settings.graphics.value[GFX_REFLECTIONS]==1 && g_settings.graphics.value[GFX_AO]==1);
    // [XCDE] Quality & Handheld presets round-trip cleanly
    xcde_quality_apply(&g_settings, QUALITY_QUALITY); settings_save();
    xcde_quality_apply(&g_settings, QUALITY_BALANCED); settings_load();
    assert(g_settings.quality_preset == QUALITY_QUALITY && !g_settings.gpu_performance);
    assert(g_settings.grass_lod == GRASS_ULTRA && g_settings.antialias == AA_OFF && g_settings.upscale_quality == UQ_NATIVE);
    assert(g_settings.graphics.value[GFX_SHADOW_MAPS] == 1 && g_settings.graphics.value[GFX_PROP_LOD] == 3 && g_settings.graphics.value[GFX_FILTERING] == 4);
    xcde_quality_apply(&g_settings, QUALITY_HANDHELD); settings_save();
    xcde_quality_apply(&g_settings, QUALITY_BALANCED); settings_load();
    assert(g_settings.quality_preset == QUALITY_HANDHELD && g_settings.gpu_performance);
    assert(g_settings.upscaler == UPSCALE_FSR3 && g_settings.grass_lod == GRASS_ORIGINAL && g_settings.graphics.value[GFX_FILTERING] == 3);
    char data[8192] = {0}; f = fopen(argv[1], "r"); assert(f);
    assert(fread(data, 1, sizeof data - 1, f)); fclose(f);
    assert(strstr(data, "future_plugin = preserve this"));
    // Recognized cheat settings serialize canonically, rather than passing through as unknown INI keys.
    assert(strstr(data, "cheat_party_affinity = 1\n"));
    assert(strstr(data, "cheat_party_affinity_percent = 1500\n"));
    g_settings.res_mode = RES_1_5; g_settings.run_speed = 2.0f; g_settings.run_speed_combat_default = false; g_settings.ui_scale = 75; g_settings.fps_overlay_scale = 80; g_settings.fps_overlay_pos = PERF_POS_TOP_RIGHT; settings_save();
    g_settings.res_mode = RES_MATCH; g_settings.run_speed = 1.0f; g_settings.run_speed_combat_default = true; g_settings.ui_scale = 100; g_settings.fps_overlay_scale = 0; g_settings.fps_overlay_pos = 0; settings_load();
    assert(g_settings.res_mode == RES_1_5 && g_settings.run_speed == 2.0f && !g_settings.run_speed_combat_default);  // [XCDE] GitHub #100, #365
    assert(g_settings.ui_scale == 75);  // [XCDE] GitHub #121
    g_settings.hud_screen_edges = true;
    settings_save();
    g_settings.hud_screen_edges = false;
    settings_load();
    assert(g_settings.hud_screen_edges);
    g_settings.hud_screen_edges = false;
    settings_save();
    g_settings.hud_screen_edges = true;
    settings_load();
    assert(!g_settings.hud_screen_edges);
    assert(g_settings.fps_overlay_scale == 80 && g_settings.fps_overlay_pos == PERF_POS_TOP_RIGHT);  // GitHub #147
    // [XCDE] RCAS strength: unset stays "default" (FSR 1 0.9 / FSR 3 0.3); an explicit value round-trips, 0 = off
    assert(strstr(data, "upscale_sharpness = default") && g_settings.upscale_sharpness < 0.0f);
    g_settings.upscaler = UPSCALE_FSR1; assert(xcde_sharpness(&g_settings) == 0.9f);
    g_settings.upscaler = UPSCALE_FSR3; assert(xcde_sharpness(&g_settings) == 0.3f);
    g_settings.upscale_sharpness = 0.0f; settings_save(); g_settings.upscale_sharpness = -1.0f; settings_load();
    assert(g_settings.upscale_sharpness == 0.0f && xcde_sharpness(&g_settings) == 0.0f);
    // [XCDE] the F1 menu's window size: the chosen preset is written and read back
    g_window_w = 2560; g_window_h = 1440; settings_save();
    g_window_w = 1280; g_window_h = 720; settings_load();
    assert(g_window_w == 2560 && g_window_h == 1440);
    // [XCDE] audio output mode round-trips (5.1 / stereo / auto)
    g_settings.audio_channels = AUDIO_OUT_STEREO; settings_save();
    g_settings.audio_channels = AUDIO_OUT_AUTO; settings_load();
    assert(g_settings.audio_channels == AUDIO_OUT_STEREO);
    g_settings.audio_channels = AUDIO_OUT_SURROUND_51; settings_save();
    g_settings.audio_channels = AUDIO_OUT_AUTO; settings_load();
    assert(g_settings.audio_channels == AUDIO_OUT_SURROUND_51);
    // [XCDE] custom FPS and early limiter mode round-trip
    g_settings.fps = 72; g_settings.fps_limiter = FPS_LIMITER_EARLY; settings_save();
    g_settings.fps = 30; g_settings.fps_limiter = FPS_LIMITER_DEFAULT; settings_load();
    assert(g_settings.fps == 72 && g_settings.fps_limiter == FPS_LIMITER_EARLY);
    g_settings.fps = 40; g_settings.fps_limiter = FPS_LIMITER_DEFAULT; settings_save();
    g_settings.fps = 60; g_settings.fps_limiter = FPS_LIMITER_EARLY; settings_load();
    assert(g_settings.fps == 40 && g_settings.fps_limiter == FPS_LIMITER_DEFAULT);
    g_settings.fps = 0; settings_save(); g_settings.fps = 30; settings_load();
    assert(g_settings.fps == 0);
    // [XCDE] QoL settings round-trip: focus mute, bg FPS, display/fullscreen mode, audio device, hotkeys, mod_order
    g_settings.fullscreen_mode = FULLSCREEN_EXCLUSIVE;
    g_settings.display_index = 2;
    snprintf(g_settings.audio_device, sizeof g_settings.audio_device, "%s", "HDMI 5.1 AVR");
    g_settings.mute_unfocused = true;
    g_settings.bg_fps = 30;
    g_settings.hotkey_menu = XCDE_KEY_INSERT;
    g_settings.menu_pad_combo = false;
    g_settings.hotkey_party = XCDE_KEY_F3;
    g_settings.hotkey_screenshot = XCDE_KEY_PRINTSCREEN;
    assert(g_settings.hotkey_hud_config == XCDE_KEY_F3);
    g_settings.hotkey_hud_config = XCDE_KEY_F8;
    g_settings.hotkey_hud = XCDE_KEY_NONE;
    settings_save();
    g_settings.fullscreen_mode = FULLSCREEN_BORDERLESS;
    g_settings.display_index = -1;
    g_settings.audio_device[0] = 0;
    g_settings.mute_unfocused = false;
    g_settings.bg_fps = 0;
    g_settings.hotkey_menu = XCDE_KEY_F1;
    g_settings.menu_pad_combo = true;
    g_settings.hotkey_party = XCDE_KEY_F2;
    g_settings.hotkey_screenshot = XCDE_KEY_F12;
    g_settings.hotkey_hud_config = XCDE_KEY_F3;
    g_settings.hotkey_hud = XCDE_KEY_F4;
    settings_load();
    assert(g_settings.fullscreen_mode == FULLSCREEN_EXCLUSIVE && g_settings.display_index == 2);
    assert(!strcmp(g_settings.audio_device, "HDMI 5.1 AVR"));
    assert(g_settings.mute_unfocused && g_settings.bg_fps == 30);
    assert(g_settings.hotkey_menu == XCDE_KEY_INSERT && !g_settings.menu_pad_combo);
    assert(g_settings.hotkey_party == XCDE_KEY_F3 && g_settings.hotkey_screenshot == XCDE_KEY_PRINTSCREEN);
    assert(g_settings.hotkey_hud_config == XCDE_KEY_F8);
    // An older xcde.ini with F3 on another hotkey: the HUD Scaling key yields instead of stealing it.
    assert(xcde_hotkey_hud_config_resolve(XCDE_KEY_F3, XCDE_KEY_F1, XCDE_KEY_F3, XCDE_KEY_F12, XCDE_KEY_F4) == XCDE_KEY_NONE);
    assert(xcde_hotkey_hud_config_resolve(XCDE_KEY_F3, XCDE_KEY_F1, XCDE_KEY_F2, XCDE_KEY_F12, XCDE_KEY_F4) == XCDE_KEY_F3);
    {
        const int menu = XCDE_KEY_F1, party = XCDE_KEY_F2, hud_config = XCDE_KEY_F3;
        const int *const all[] = {&menu, &party, &hud_config};
        assert(xcde_hotkey_taken(XCDE_KEY_F2, &hud_config, all, 3));
        assert(!xcde_hotkey_taken(XCDE_KEY_F3, &hud_config, all, 3));
        assert(!xcde_hotkey_taken(XCDE_KEY_NONE, &hud_config, all, 3));
    }
    assert(g_settings.hotkey_hud == XCDE_KEY_NONE);
    {
        FILE *mf = fopen(argv[1], "a"); assert(mf);
        fputs("mod_order = mod_z, mod_a\n", mf); fclose(mf);
        settings_load();
        assert(settings_mod_priority("mod_z") == 0 && settings_mod_priority("mod_a") == 1);
        assert(settings_mod_priority("unlisted") > settings_mod_priority("mod_a"));
        // [XCDE] F1 Mods tab: a new order keeps the entries it doesn't name (a mod folder moved away) after it, and
        // both the order and a switched-off mod survive a save + load.
        const char *order[] = {"mod_a", "mod_new"};
        settings_mod_order_set(order, 2);
        assert(settings_mod_priority("mod_a") == 0 && settings_mod_priority("mod_new") == 1 && settings_mod_priority("mod_z") == 2);
        settings_mod_set("mod_new", false);
        assert(!settings_mod_enabled("mod_new") && settings_mod_enabled("mod_a"));
        settings_save();
        settings_load();
        assert(settings_mod_priority("mod_a") == 0 && settings_mod_priority("mod_new") == 1 && settings_mod_priority("mod_z") == 2);
        assert(!settings_mod_enabled("mod_new"));
        settings_mod_set("mod_new", true);
        assert(settings_mod_enabled("mod_new"));
    }
    // Quest drops alone must round-trip and mark unlocks Casual only at >1x.
    g_settings = (Settings){0};
    f = fopen(argv[1], "w"); assert(f);
    fputs("cheat_quest_material_drops = 1\ncheat_quest_material_drops_percent = 500\n", f); fclose(f);
    settings_load();
    assert(g_cheats_reported == 1);
    settings_save();
    f = fopen(argv[1], "r"); assert(f);
    memset(data, 0, sizeof data);
    assert(fread(data, 1, sizeof data - 1, f)); fclose(f);
    assert(strstr(data, "cheat_quest_material_drops = 1\n"));
    assert(strstr(data, "cheat_quest_material_drops_percent = 500\n"));
    f = fopen(argv[1], "w"); assert(f);
    fputs("cheat_quest_material_drops = 1\ncheat_quest_material_drops_percent = 99\n", f); fclose(f);
    settings_load();
    assert(g_cheats_reported == 0);
    f = fopen(argv[1], "w"); assert(f);
    fputs("cheat_quest_material_drops = 0\ncheat_quest_material_drops_percent = 500\n", f); fclose(f);
    settings_load();
    assert(g_cheats_reported == 0);
    // SSAA 1.5x and 2x round-trip through xcde.ini and parse legacy/alias tokens.
    assert(xcde_aa_parse("ssaa1.5") == AA_SSAA_1_5X && xcde_aa_parse("ssaa1.5x") == AA_SSAA_1_5X);
    assert(xcde_aa_parse("ssaa2") == AA_SSAA_2X && xcde_aa_parse("ssaa2x") == AA_SSAA_2X && xcde_aa_parse("ssaa") == AA_SSAA_2X);
    assert(xcde_aa_parse("smaa") == AA_SMAA && xcde_aa_parse("off") == AA_OFF && xcde_aa_parse("bogus") == AA_OFF);
    g_settings.antialias = AA_SSAA_1_5X; settings_save();
    g_settings.antialias = AA_OFF; settings_load();
    assert(g_settings.antialias == AA_SSAA_1_5X);
    g_settings.antialias = AA_SSAA_2X; settings_save();
    g_settings.antialias = AA_OFF; settings_load();
    assert(g_settings.antialias == AA_SSAA_2X);
    // [XCDE] GitHub #366: button_icons round-trips into g_settings.prompts (auto / switch / xbox / playstation / keyboard).
    assert(g_settings.prompts == PROMPTS_AUTO);
    g_settings.prompts = PROMPTS_KEYBOARD;
    settings_save();
    g_settings.prompts = PROMPTS_AUTO;
    settings_load();
    assert(g_settings.prompts == PROMPTS_KEYBOARD);
    g_settings.prompts = PROMPTS_XBOX;
    settings_save();
    settings_load();
    assert(g_settings.prompts == PROMPTS_XBOX);
    g_settings.prompts = PROMPTS_AUTO;
    settings_save();
    settings_load();
    assert(g_settings.prompts == PROMPTS_AUTO);
    // GH-368: auto-loot and loot notification suppression round-trip independently and are QoL (not Casual cheats).
    g_settings = (Settings){0};
    f = fopen(argv[1], "w"); assert(f);
    fputs("auto_loot_enemy_drops = 1\nsuppress_loot_notifications = 0\n", f); fclose(f);
    settings_load();
    assert(g_settings.auto_loot_enemy_drops && !g_settings.suppress_loot_notifications);
    assert(xcde_auto_loot_enabled() && !xcde_suppress_loot_popup_enabled());
    assert(g_cheats_reported == 0);
    settings_save();
    f = fopen(argv[1], "r"); assert(f);
    memset(data, 0, sizeof data);
    assert(fread(data, 1, sizeof data - 1, f)); fclose(f);
    assert(strstr(data, "auto_loot_enemy_drops = 1\n"));
    assert(strstr(data, "suppress_loot_notifications = 0\n"));
    f = fopen(argv[1], "w"); assert(f);
    fputs("auto_loot_enemy_drops = 0\nsuppress_loot_notifications = 1\n", f); fclose(f);
    settings_load();
    assert(!g_settings.auto_loot_enemy_drops && g_settings.suppress_loot_notifications);
    assert(!xcde_auto_loot_enabled() && xcde_suppress_loot_popup_enabled());
    assert(g_cheats_reported == 0);
    // [XCDE] GitHub #375: customizable exploration D-pad Left/Right bindings round-trip and reject invalid values.
    assert(xcde_dpad_action_parse("change_time") == XCDE_DPAD_ACTION_CHANGE_TIME);
    assert(xcde_dpad_action_parse("area_maps") == XCDE_DPAD_ACTION_AREA_MAPS);
    assert(xcde_dpad_action_parse("quest_log") == XCDE_DPAD_ACTION_QUEST_LOG);
    assert(xcde_dpad_action_parse("items") == XCDE_DPAD_ACTION_ITEMS);
    assert(xcde_dpad_action_parse("equipment") == XCDE_DPAD_ACTION_EQUIPMENT);
    assert(xcde_dpad_action_parse("arts") == XCDE_DPAD_ACTION_ARTS);
    assert(xcde_dpad_action_parse("skill_trees") == XCDE_DPAD_ACTION_SKILL_TREES);
    assert(xcde_dpad_action_parse("affinity_chart") == XCDE_DPAD_ACTION_AFFINITY_CHART);
    assert(xcde_dpad_action_parse("collectopaedia") == XCDE_DPAD_ACTION_COLLECTOPAEDIA);
    assert(xcde_dpad_action_parse("heart_to_hearts") == XCDE_DPAD_ACTION_HEART_TO_HEARTS);
    assert(xcde_dpad_action_parse("achievements") == XCDE_DPAD_ACTION_ACHIEVEMENTS);
    assert(xcde_dpad_action_parse("main_menu") == XCDE_DPAD_ACTION_MAIN_MENU);
    assert(xcde_dpad_action_parse("system_menu") == XCDE_DPAD_ACTION_SYSTEM_MENU);
    assert(xcde_dpad_action_parse("party_prev") == XCDE_DPAD_ACTION_PARTY_PREV);
    assert(xcde_dpad_action_parse("party_next") == XCDE_DPAD_ACTION_PARTY_NEXT);
    assert(xcde_dpad_action_parse("bogus") == XCDE_DPAD_ACTION_NONE);
    assert(xcde_dpad_action_valid(-1) == XCDE_DPAD_ACTION_NONE && xcde_dpad_action_valid(99) == XCDE_DPAD_ACTION_NONE);
    for (int a = XCDE_DPAD_ACTION_NONE; a < XCDE_DPAD_ACTION_COUNT; a++) {
        assert(xcde_dpad_action_parse(xcde_dpad_action_ini_name(a)) == a);
        assert(xcde_dpad_action_label(a, true)[0] && xcde_dpad_action_label(a, false)[0]);
    }
    g_settings = (Settings){0};
    f = fopen(argv[1], "w"); assert(f);
    fputs("dpad_left_action = change_time\ndpad_right_action = collectopaedia\n", f); fclose(f);
    settings_load();
    assert(g_settings.dpad_left_action == XCDE_DPAD_ACTION_CHANGE_TIME);
    assert(g_settings.dpad_right_action == XCDE_DPAD_ACTION_COLLECTOPAEDIA);
    settings_save();
    f = fopen(argv[1], "r"); assert(f);
    memset(data, 0, sizeof data);
    assert(fread(data, 1, sizeof data - 1, f)); fclose(f);
    assert(strstr(data, "dpad_left_action = change_time\n"));
    assert(strstr(data, "dpad_right_action = collectopaedia\n"));
    g_settings.dpad_left_action = XCDE_DPAD_ACTION_HEART_TO_HEARTS;
    g_settings.dpad_right_action = XCDE_DPAD_ACTION_SKILL_TREES;
    settings_save();
    g_settings.dpad_left_action = XCDE_DPAD_ACTION_NONE;
    g_settings.dpad_right_action = XCDE_DPAD_ACTION_NONE;
    settings_load();
    assert(g_settings.dpad_left_action == XCDE_DPAD_ACTION_HEART_TO_HEARTS);
    assert(g_settings.dpad_right_action == XCDE_DPAD_ACTION_SKILL_TREES);
    // GH-379: overflow inventory stash round-trips and is QoL (not a Casual cheat).
    g_settings = (Settings){0};
    f = fopen(argv[1], "w"); assert(f);
    fputs("overflow_inventory_stash = 1\n", f); fclose(f);
    settings_load();
    assert(g_settings.overflow_inventory_stash && xcde_overflow_stash_enabled());
    assert(g_cheats_reported == 0);
    settings_save();
    f = fopen(argv[1], "r"); assert(f);
    memset(data, 0, sizeof data);
    assert(fread(data, 1, sizeof data - 1, f)); fclose(f);
    assert(strstr(data, "overflow_inventory_stash = 1\n"));
    assert(!remove(argv[1])); puts("settings round-trip: stable GPU ID, policies, 1.5x, window size, unknown keys and default reset OK"); return 0;
}
