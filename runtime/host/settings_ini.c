// [XCDE] User settings: xcde.ini in the working directory, written by the launcher (tools/launcher) and read when the
// window opens. "key = value" lines; unknown keys are ignored, missing ones keep their defaults. Key bindings use the
// LAS format (bind_key_<action> / bind_pad_<action>, runtime/hle/bindings.c).
#if defined(_WIN32)
#define XCDE_UI_LOCALE_HAVE_WINDOWS 1  // (opt into the OS-locale fallback in runtime/ui_locale.h)
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../platform.h"  // [XCDE] T275: rt_logf, the timestamped diagnostics log
#include "../input_bind.h"
#include "../settings.h"
#include "../services/voice_subtitles.h"
#include "../quality_policy.h"
#include "ini_writer.h"
#include "utf8_path.h"  // [XCDE] T278: UTF-8 paths through the wide APIs
#include "../hle/foliage_distance.h"
#include "../graphics_options.h"
#include "../ui_scale.h"  // [XCDE] GitHub #121
#include "../perf_overlay_opts.h"  // [XCDE] GitHub #147
#include "../cheats_options.h"  // [XCDE] optional cheats (Monado II port)

const char *const g_language_codes[N_LANGUAGES] = {"", "ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-Hans", "zh-Hant"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "French", "German", "Italian", "Spanish",
                                                   "Chinese", "Korean", "Dutch", "Portuguese", "Russian",
                                                   "Chinese (Simplified)", "Chinese (Traditional)"};
int g_upscaler_auto_choice = UPSCALE_FSR1;
Settings g_settings = {.fps = 30, .fps_overlay = true, .upscaler_auto = true, .volume = 1.0f, .bg_fps = 15, .display_index = -1, .hotkey_menu = XCDE_KEY_F1, .menu_pad_combo = true, .hotkey_party = XCDE_KEY_F2, .hotkey_screenshot = XCDE_KEY_F12, .hotkey_hud_config = XCDE_KEY_F3, .hotkey_hud = XCDE_KEY_F4, .hotkey_textswap = XCDE_KEY_F6, .textswap = false, .textswap_notify = true, .movie_audio = true, .battle_overworld_subtitles = true, .res_mode = RES_MATCH, .upscaler = UPSCALE_FSR1, .upscale_quality = UQ_QUALITY, .upscale_sharpness = -1.0f, .game_blur = false, .taa_off = true, .vsync = true, .ui_lang = XCDE_UI_EN, .gpu_index = -1, .gpu_profile = GPU_PROFILE_AUTO, .gpu_gpl = GPU_GPL_AUTO, .occlusion = OCCL_AUTO, .gpu_memory_budget = true, .input_rumble = true, .grass_lod = GRASS_DEFAULT, .environment_draw_distance = 100, .run_speed = 1.0f, .climb_speed = 1.0f, .ui_scale = 100,
    .hdr_tonemapper = 1, .hdr_saturation_percent = 100, .hdr_gamma_percent = 120,
    .hdr_peak_nits = 1000, .hdr_ui_nits = 250, .hdr_paper_white_nits = 350,
    .cheat_damage_dealt_percent = 100, .cheat_damage_received_percent = 100, .cheat_exp_percent = 100, .cheat_ap_percent = 100,
    .cheat_sp_percent = 100, .cheat_gold_percent = 100, .cheat_enemy_health_percent = 100,
    .cheat_quest_material_drops_percent = 100, .cheat_party_affinity_percent = 100,
    .cheat_collectibles_percent = 100, .cheat_materials_percent = 100, .cheat_collect_range_percent = 100,
    .cheat_affinity_coins_percent = 100, .cheat_arts_coins_percent = 100,
    .cheat_valuables_percent = 100, .cheat_noponstones_percent = 100, .manual_save_delete = true, .monado_autosave_minutes = 5, .monado_autosave_count = 1, .save_slots_99 = true,
    .graphics = {.value = {[GFX_SHADOW_MASK] = 1, [GFX_MOTION_BLUR] = 1}}};
int g_window_w = 1280, g_window_h = 720;  // windowed size (settings.h)

// [XCDE] Mods (runtime/services/romfs_virtual.c): xcde.ini `mod_<folder> = 0/1`; a folder not listed is on.
bool g_party_switch;  // [XCDE] party mod: xcde.ini party_switch = 0/1 (off by default; runtime/hle/party.c)
static struct { char name[96]; bool on; } g_mods[128];
static int g_nmods;
static char g_mod_order[128][96];
static int g_mod_order_n;
static void mod_order_parse(const char *v) {
    g_mod_order_n = 0;
    if (!v || !*v) return;
    const char *p = v;
    while (*p && g_mod_order_n < 128) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        size_t len = (size_t)(end - start);
        if (len > 0 && len < sizeof g_mod_order[0]) {
            memcpy(g_mod_order[g_mod_order_n], start, len);
            g_mod_order[g_mod_order_n][len] = 0;
            g_mod_order_n++;
        }
    }
}
int settings_mod_priority(const char *name) {
    if (!name) return 0x7fffffff;
    for (int i = 0; i < g_mod_order_n; i++) if (!strcmp(g_mod_order[i], name)) return i;
    return 0x7fffffff;
}
static void mod_set(const char *name, bool on) {
    for (int i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].name, name)) { g_mods[i].on = on; return; }
    if (g_nmods == 128) return;
    snprintf(g_mods[g_nmods].name, sizeof g_mods[g_nmods].name, "%s", name);
    g_mods[g_nmods++].on = on;
}
// [XCDE] F1 Mods tab (runtime/ui/menu_vk.cpp): the same keys as the launcher's Mods tab; they apply at the next start.
void settings_mod_set(const char *name, bool on) {
    if (name && *name && strlen(name) < sizeof g_mods[0].name) mod_set(name, on);
}
void settings_mod_order_set(const char *const *names, int n) {  // (entries not named keep their order, after these)
    char old[128][96];
    int old_n = g_mod_order_n;
    memcpy(old, g_mod_order, sizeof old);
    g_mod_order_n = 0;
    for (int i = 0; i < n && g_mod_order_n < 128; i++)
        if (names[i] && *names[i] && strlen(names[i]) < sizeof g_mod_order[0])
            snprintf(g_mod_order[g_mod_order_n++], sizeof g_mod_order[0], "%s", names[i]);
    for (int i = 0; i < old_n && g_mod_order_n < 128; i++) {
        bool named = false;
        for (int k = 0; k < n && !named; k++) named = names[k] && !strcmp(names[k], old[i]);
        if (!named) memcpy(g_mod_order[g_mod_order_n++], old[i], sizeof old[i]);
    }
}
static char g_button_icons[16] = "auto";  // [XCDE] the launcher's choice (button_icons), kept when the game saves
static int prompts_parse(const char *v) {
    if (!v) return PROMPTS_AUTO;
    if (!strcmp(v, "switch")) return PROMPTS_NINTENDO;
    if (!strcmp(v, "xbox")) return PROMPTS_XBOX;
    if (!strcmp(v, "playstation")) return PROMPTS_PLAYSTATION;
    if (!strcmp(v, "keyboard")) return PROMPTS_KEYBOARD;
    return PROMPTS_AUTO;
}
static const char *prompts_ini_name(int p) {
    switch (p) {
    case PROMPTS_NINTENDO:    return "switch";
    case PROMPTS_XBOX:        return "xbox";
    case PROMPTS_PLAYSTATION: return "playstation";
    case PROMPTS_KEYBOARD:    return "keyboard";
    default:                  return "auto";
    }
}
// [XCDE] RecompLauncher: with button_icons = auto, Monado's launcher (which resolves auto to the connected controller's
// prompt pack) never ran; RecompLauncher names that controller in RECOMPLAUNCHER_PAD (xbox | playstation) instead.
// Read at each query and never written back: the next start without RecompLauncher keeps the saved choice.
static int recomplauncher_icon_pack(const char *name) {
    if (strcmp(g_button_icons, "auto") != 0) return -1;
    const char *pad = getenv("RECOMPLAUNCHER_PAD");
    if (!pad || (strcmp(pad, "xbox") != 0 && strcmp(pad, "playstation") != 0)) return -1;
    if (!strcmp(name, "icons_xbox")) return !strcmp(pad, "xbox");
    if (!strcmp(name, "icons_playstation")) return !strcmp(pad, "playstation");
    if (!strcmp(name, "icons_keyboard")) return 0;
    return -1;
}
bool settings_mod_enabled(const char *name) {
    if (!name) return false;
    if (!strncmp(name, "icons_", 6)) {
        int pack = recomplauncher_icon_pack(name);
        if (pack >= 0) return pack != 0;
    }
    for (int i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].name, name)) return g_mods[i].on;
    return strncmp(name, "icons_", 6) != 0;  // [XCDE] button prompt packs (mods/icons_xbox...): only the one the launcher turns on
}
static char g_game_dump[1024];            // [XCDE] GitHub #259: remembered dump folder/package (xcde.ini game_dump)
static bool g_gamebuild_in_dump;          // [XCDE] GitHub #259: store generated gamebuild inside dump folder / next to package

static const char *ini_path(void) {
    static char path[1100];
    return xcde_utf8_getenv("XCDE_INI", path, sizeof path) ? path : "xcde.ini";
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

// Keep named presets separate from launcher settings and un-applied edits.
static bool hud_presets_path(char path[1200]) {
    int length = snprintf(path, 1200, "%s.hud-presets", ini_path());
    return length > 0 && length < 1200;
}

unsigned settings_load_hud_presets(HudPreset presets[HUD_PRESET_LIMIT]) {
    char path[1200], line[160];
    FILE *f = hud_presets_path(path) ? xcde_utf8_fopen(path, "r") : NULL;
    if (!f) return 0;
    unsigned count = 0;
    while (count < HUD_PRESET_LIMIT && fgets(line, sizeof line, f)) {
        if (!strchr(line, '\n') && !feof(f)) {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            continue;
        }
        HudPreset preset = {0};
        unsigned overrides;
        char *name = strchr(line, '\t');
        if (!name) continue;
        *name++ = 0;
        // Older presets stored scale, overrides, and name. Ignore the old
        // scale field so existing presets only change group choices.
        char *mask = line;
        char *separator = strchr(name, '\t');
        if (separator) {
            *separator++ = 0;
            mask = name;
            name = separator;
        }
        if (sscanf(mask, "%u", &overrides) != 1) continue;
        name = trim(name);
        if (!*name || strlen(name) >= sizeof preset.name || strchr(name, '\t') || !strcmp(name, "Default"))
            continue;
        snprintf(preset.name, sizeof preset.name, "%s", name);
        preset.overrides = overrides & HUD_SCALE_DISABLED_MASK;
        unsigned index = 0;
        while (index < count && strcmp(presets[index].name, preset.name)) ++index;
        presets[index] = preset;
        if (index == count) ++count;
    }
    fclose(f);
    return count;
}

bool settings_save_hud_presets(const HudPreset presets[HUD_PRESET_LIMIT], unsigned count) {
    char path[1200], tmp[1280];
    if (count > HUD_PRESET_LIMIT || !hud_presets_path(path)) return false;
    FILE *f = xcde_ini_begin(path, tmp, sizeof tmp);
    if (!f) return false;
    for (unsigned i = 0; i < count; ++i)
        fprintf(f, "%u\t%s\n", (unsigned)(presets[i].overrides & HUD_SCALE_DISABLED_MASK),
                presets[i].name);
    bool ok = !ferror(f);
    if (fclose(f) != 0) ok = false;
    if (ok) ok = xcde_atomic_replace(tmp, path);
    if (!ok) xcde_utf8_remove(tmp);
    return ok;
}

bool settings_read_game_dump(char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    FILE *f = xcde_utf8_fopen(ini_path(), "r");
    if (!f) return false;
    char line[1200];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if (strlen(s) >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) s += 3;
        s = trim(s);
        if (!*s || *s == '#' || *s == ';' || *s == '[') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!strcmp(k, "game_dump") && *v) {
            snprintf(out, cap, "%s", v);
            found = true;
        }
    }
    fclose(f);
    return found;
}

// [XCDE] cheats (Monado II port): the key/value rules live in runtime/cheats_options.h, shared with the launcher.
static int lang_index(const char *v) {
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(v, i ? g_language_codes[i] : "auto")) return i;
    return LANG_AUTO;
}

void settings_load(void) {
    g_settings.hud_screen_edges = false;
    g_settings.environment_draw_distance = 100;
    xcde_set_prop_lod_percent(g_settings.environment_draw_distance);
    xcde_foliage_configure(g_settings.grass_lod);  // [XCDE] default / XCDE_GRASS_DISTANCE even without an INI
    // test runs (hidden window, deterministic, scripted input) ignore the player's settings unless XCDE_INI names a file
    if (!getenv("XCDE_INI") && (getenv("LARECOMP_HIDDEN") || getenv("XCDE_DETERMINISTIC") || getenv("XCDE_INPUT_REPLAY"))) {
        xcde_cheats_publish(&g_settings);  // (all off)
        return;
    }
    FILE *f = xcde_utf8_fopen(ini_path(), "r");
    if (!f) { g_settings.ui_lang = xcde_ui_lang_detect(); xcde_cheats_publish(&g_settings); return; }  // (first run: OS language)
    bool saw_launcher_lang = false;
    bool saw_cheats_enabled = false;  // [XCDE] master switch key present? (absent + cheats configured = pre-switch ini: see below)
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if (strlen(s) >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) s += 3;  // [XCDE] a UTF-8 BOM (Notepad) before the first key
        s = trim(s);
        if (!*s || *s == '#' || *s == ';' || *s == '[') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!strcmp(k, "fullscreen")) g_settings.fullscreen = atoi(v) != 0;
        else if (!strcmp(k, "fullscreen_mode")) g_settings.fullscreen_mode = !strcmp(v, "exclusive") ? FULLSCREEN_EXCLUSIVE : FULLSCREEN_BORDERLESS;
        else if (!strcmp(k, "display_index")) { int d = atoi(v); g_settings.display_index = d < -1 ? -1 : d > 15 ? 15 : d; }
        else if (!strcmp(k, "aspect")) g_settings.aspect = !strcmp(v, "original") ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
        else if (!strcmp(k, "window")) sscanf(v, "%dx%d", &g_window_w, &g_window_h);
        else if (!strcmp(k, "resolution")) {  // match | 1x..8x | 1.5x | 75% | 50% | 25% | dynamic
            if (!strcmp(v, "match")) g_settings.res_mode = RES_MATCH;
            else if (!strcmp(v, "dynamic")) g_settings.res_mode = RES_DYNAMIC;
            else if (!strcmp(v, "75%")) g_settings.res_mode = RES_Q75;
            else if (!strcmp(v, "50%")) g_settings.res_mode = RES_Q50;
            else if (!strcmp(v, "25%")) g_settings.res_mode = RES_Q25;
            else if (!strcmp(v, "1.5")) g_settings.res_mode = RES_1_5;
            else if (atoi(v) >= 1 && atoi(v) <= 8) g_settings.res_mode = atoi(v);
        } else if (!strcmp(k, "upscaler")) {
            g_settings.upscaler_auto = !strcmp(v, "auto");
            g_settings.upscaler = !strcmp(v, "fsr") ? UPSCALE_FSR1 : !strcmp(v, "fsr3") ? UPSCALE_FSR3
                                : !strcmp(v, "fsr4lite") ? UPSCALE_FSR4_LITE : !strcmp(v, "dlss") ? UPSCALE_DLSS : g_settings.upscaler_auto ? g_upscaler_auto_choice : UPSCALE_BILINEAR;
        } else if (!strcmp(k, "upscale_quality")) {
            static const char *q[] = {"native", "quality", "balanced", "performance", "ultra"};
            for (int i = 0; i < 5; i++) if (!strcmp(v, q[i])) g_settings.upscale_quality = i;
        } else if (!strcmp(k, "upscale_sharpness")) {  // [XCDE] "default" or 0..1
            float x = strcmp(v, "default") ? (float)atof(v) : -1.0f;
            g_settings.upscale_sharpness = x < 0.0f ? -1.0f : x > 1.0f ? 1.0f : x;
        } else if (!strcmp(k, "frame_gen")) g_settings.frame_gen = atoi(v) != 0;
        else if (!strcmp(k, "cutscenes")) g_settings.cutscene_mode = !strcmp(v, "30") ? 1 : !strcmp(v, "30fg") ? 2 : 0;
        else if (!strcmp(k, "gpu_index")) { int n = atoi(v); g_settings.gpu_index = n < -1 ? -1 : n > 255 ? 255 : n; }
        else if (!strcmp(k, "gpu_uuid")) snprintf(g_settings.gpu_uuid, sizeof g_settings.gpu_uuid, "%s", v);
        else if (!strcmp(k, "vulkan_api")) g_settings.vulkan_api = !strcmp(v, "1.2") ? 12 : !strcmp(v, "1.3") ? 13 : !strcmp(v, "1.4") ? 14 : 0;
        else if (!strcmp(k, "fps_overlay")) g_settings.fps_overlay = atoi(v) != 0;
        else if (!strcmp(k, "fps_overlay_style")) g_settings.fps_overlay_style = !strcmp(v, "simple") ? FPS_OVERLAY_SIMPLE : FPS_OVERLAY_DETAILED;
        else if (!strcmp(k, "fps_overlay_scale")) g_settings.fps_overlay_scale = perf_overlay_scale_percent(atoi(v));  // GitHub #147
        else if (!strcmp(k, "fps_overlay_position")) g_settings.fps_overlay_pos = perf_overlay_pos_parse(v);
        else if (!strcmp(k, "gpu_preset")) { g_settings.quality_preset = xcde_quality_parse(v); g_settings.gpu_performance = xcde_quality_is_performance(g_settings.quality_preset); }
        else if (!strcmp(k, "low_memory")) g_settings.gpu_performance = atoi(v) != 0;
        else if (!strcmp(k, "dynamic_min_height")) g_settings.dynamic_min_height = atoi(v);
        else if (!strcmp(k, "dynamic_max_height")) g_settings.dynamic_max_height = atoi(v);
        else if (!strcmp(k, "effects_off")) g_settings.effects_off = (unsigned)strtoul(v, NULL, 10) & 31u;
        else if (!strcmp(k, "gpu_profile")) g_settings.gpu_profile = !strcmp(v, "compatibility") ? GPU_PROFILE_COMPATIBILITY : GPU_PROFILE_AUTO;
        else if (!strcmp(k, "gpu_gpl")) g_settings.gpu_gpl = !strcmp(v, "on") ? GPU_GPL_ON : !strcmp(v, "off") ? GPU_GPL_OFF : GPU_GPL_AUTO;
        else if (!strcmp(k, "occlusion")) g_settings.occlusion = !strcmp(v, "on") ? OCCL_ON : !strcmp(v, "off") ? OCCL_OFF : OCCL_AUTO;
        else if (!strcmp(k, "gpu_memory_budget")) g_settings.gpu_memory_budget = atoi(v) != 0;
        else if (!strcmp(k, "rumble")) g_settings.input_rumble = atoi(v) != 0;
        else if (!strcmp(k, "environment_draw_distance")) {
            g_settings.environment_draw_distance = xcde_environment_distance_parse(v);
            xcde_set_prop_lod_percent(g_settings.environment_draw_distance);
        }
        else if (!strcmp(k, "grass_lod")) g_settings.grass_lod = grass_lod_parse(v);  // [XCDE]
        else if (!strcmp(k, "antialias")) g_settings.antialias = xcde_aa_parse(v);
        else if (!strcmp(k, "depth_of_field")) g_settings.dof_off = atoi(v) == 0;
        else if (!strcmp(k, "game_blur")) g_settings.game_blur = atoi(v) != 0;
        else if (!strcmp(k, "taa")) g_settings.taa_off = atoi(v) == 0;  // [XCDE] taa = 0 removes the game's temporal AA only
        else if (!strcmp(k, "vsync")) g_settings.vsync = atoi(v) != 0;
        else if (!strcmp(k, "hdr_enabled")) g_settings.hdr_enabled = atoi(v) != 0;
        else if (!strcmp(k, "hdr_tonemapper")) g_settings.hdr_tonemapper = atoi(v) == 1;
        else if (!strcmp(k, "hdr_gamma_percent")) { int n = atoi(v); g_settings.hdr_gamma_percent = n < 50 ? 50 : n > 200 ? 200 : n; }
        else if (!strcmp(k, "hdr_saturation_percent")) { int n = atoi(v); g_settings.hdr_saturation_percent = n < 0 ? 0 : n > 200 ? 200 : n; }
        else if (!strcmp(k, "hdr_peak_nits")) { int n = atoi(v); g_settings.hdr_peak_nits = n < 400 ? 400 : n > 4000 ? 4000 : n; }
        else if (!strcmp(k, "hdr_ui_nits")) { int n = atoi(v); g_settings.hdr_ui_nits = n < 80 ? 80 : n > 500 ? 500 : n; }
        else if (!strcmp(k, "hdr_visions_paper_white")) g_settings.hdr_visions_paper_white = atoi(v) != 0;
        else if (!strcmp(k, "hdr_paper_white_nits")) { int n = atoi(v); g_settings.hdr_paper_white_nits = n < 80 ? 80 : n > 500 ? 500 : n; }
        else if (!strcmp(k, "launcher_lang")) { g_settings.ui_lang = xcde_ui_lang_parse(v); saw_launcher_lang = true; }
        else if (!strcmp(k, "skip_launcher")) g_settings.skip_launcher = atoi(v) != 0 || !strcmp(v, "true");
        else if (!strcmp(k, "stick_deadzone")) { int d = atoi(v); g_settings.stick_deadzone = d < 0 ? 0 : d > 30 ? 30 : d; }
        else if (!strcmp(k, "party_switch")) g_party_switch = atoi(v) != 0;  // [XCDE] party mod (runtime/hle/party.c)
        else if (!strcmp(k, "dpad_left_action")) g_settings.dpad_left_action = xcde_dpad_action_parse(v);    // [XCDE] GitHub #375
        else if (!strcmp(k, "dpad_right_action")) g_settings.dpad_right_action = xcde_dpad_action_parse(v);  // [XCDE] GitHub #375
        else if (!strcmp(k, "run_speed")) {  // [XCDE] GitHub #100: player movement multiplier
            float x = (float)atof(v);
            g_settings.run_speed = x < 1.0f ? 1.0f : x > 2.0f ? 2.0f : x;
        }
        else if (!strcmp(k, "run_speed_combat_default")) g_settings.run_speed_combat_default = xcde_cheat_enabled(v);  // [XCDE] GitHub #365
        else if (!strcmp(k, "climb_speed")) {  // [XCDE] GitHub #402: ladder-climbing speed multiplier
            float x = (float)atof(v);
            g_settings.climb_speed = x < 1.0f ? 1.0f : x > 2.0f ? 2.0f : x;
        }
        else if (!strcmp(k, "cheats_enabled")) { saw_cheats_enabled = true; g_settings.cheats_enabled = xcde_cheat_enabled(v); }  // [XCDE] master switch: off (the default) keeps every cheat inert
#define LOAD_CHEAT(name, minimum) \
        else if (!strcmp(k, "cheat_" #name)) g_settings.cheat_##name = xcde_cheat_enabled(v); \
        else if (!strcmp(k, "cheat_" #name "_percent")) g_settings.cheat_##name##_percent = xcde_cheat_percent(v, minimum);
        XCDE_CHEAT_MULTIPLIERS(LOAD_CHEAT)
#undef LOAD_CHEAT
        else if (!strcmp(k, "cheat_no_fall_damage")) g_settings.cheat_no_fall_damage = xcde_cheat_enabled(v);
        else if (!strcmp(k, "cheat_high_jump")) g_settings.cheat_high_jump = xcde_cheat_enabled(v);  // [XCDE] T276: jump height x8
        else if (!strcmp(k, "cheat_mine_no_delay")) g_settings.cheat_mine_no_delay = xcde_cheat_enabled(v);  // [XCDE] GH-401
        else if (!strcmp(k, "cheat_chest_tier")) g_settings.cheat_chest_tier = xcde_cheat_chest_tier(v);  // [XCDE] GH-392
        else if (!strcmp(k, "camera_follow_jump")) g_settings.camera_follow_jump = xcde_cheat_enabled(v);  // [XCDE] T276: camera follows jumps
        else if (!strcmp(k, "auto_loot_enemy_drops")) g_settings.auto_loot_enemy_drops = xcde_cheat_enabled(v);  // [XCDE] GH-368
        else if (!strcmp(k, "suppress_loot_notifications")) g_settings.suppress_loot_notifications = xcde_cheat_enabled(v);  // [XCDE] GH-368
        else if (!strcmp(k, "overflow_inventory_stash")) g_settings.overflow_inventory_stash = xcde_cheat_enabled(v);  // [XCDE] GH-379
        else if (!strcmp(k, "quickstep_slot")) g_settings.quickstep_slot = xcde_cheat_enabled(v);  // [XCDE] Quick Step slot mod
        else if (!strcmp(k, "save_slots_99")) g_settings.save_slots_99 = xcde_cheat_enabled(v);  // [XCDE] 99 manual save slots, applied at the next start
        else if (!strcmp(k, "monado_autosave")) g_settings.monado_autosave = xcde_cheat_enabled(v);
        else if (!strcmp(k, "manual_save_delete")) g_settings.manual_save_delete = xcde_cheat_enabled(v);
        else if (!strcmp(k, "monado_autosave_count")) g_settings.monado_autosave_count = monado_autosave_limit(strtol(v, NULL, 10));
        else if (!strcmp(k, "monado_autosave_minutes")) {
            long minutes = strtol(v, NULL, 10);
            g_settings.monado_autosave_minutes = minutes < 1 ? 1 : minutes > 60 ? 60 : (int)minutes;
        }
        else if (!strcmp(k, "hud_scale_disabled"))
            // The old marker and reticle bits opted into scaling. Both now scale by default.
            g_settings.hud_scale_disabled = (uint32_t)strtoul(v, NULL, 10) &
                (HUD_SCALE_DISABLED_MASK & ~((1u << HUD_SCALE_ENEMY_MARKER) | (1u << HUD_SCALE_TARGET)));
        else if (!strcmp(k, "hud_scale_overrides"))
            g_settings.hud_scale_disabled = (uint32_t)strtoul(v, NULL, 10) & HUD_SCALE_DISABLED_MASK;
        else if (!strcmp(k, "hud_screen_edges")) g_settings.hud_screen_edges = !strcmp(v, "1");
        else if (!strcmp(k, "ui_scale")) g_settings.ui_scale = ui_scale_percent(atoi(v));  // [XCDE] GitHub #121
        else if (!strcmp(k, "volume")) g_settings.volume = (float)atof(v) / 100.0f;
        else if (!strcmp(k, "audio_channels")) g_settings.audio_channels = audio_out_parse(v);  // [XCDE]
        else if (!strcmp(k, "audio_device")) snprintf(g_settings.audio_device, sizeof g_settings.audio_device, "%s", v);
        else if (!strcmp(k, "mute_unfocused")) g_settings.mute_unfocused = atoi(v) != 0;
        else if (!strcmp(k, "bg_fps")) g_settings.bg_fps = xcde_bg_fps_parse(v);  // [XCDE] GH-406: 0 / 15 / 30, or -1 / pause = BG_FPS_PAUSED
        else if (!strcmp(k, "hotkey_menu")) g_settings.hotkey_menu = xcde_hotkey_parse(v, XCDE_KEY_F1, false);
        else if (!strcmp(k, "menu_pad_combo")) g_settings.menu_pad_combo = atoi(v) != 0;
        else if (!strcmp(k, "hotkey_party")) g_settings.hotkey_party = xcde_hotkey_parse(v, XCDE_KEY_F2, true);
        else if (!strcmp(k, "hotkey_screenshot")) g_settings.hotkey_screenshot = xcde_hotkey_parse(v, XCDE_KEY_F12, true);
        else if (!strcmp(k, "hotkey_hud_config")) g_settings.hotkey_hud_config = xcde_hotkey_parse(v, XCDE_KEY_F3, true);
        else if (!strcmp(k, "hotkey_hud")) g_settings.hotkey_hud = xcde_hotkey_parse(v, XCDE_KEY_F4, true);
        else if (!strcmp(k, "hotkey_textswap")) g_settings.hotkey_textswap = xcde_hotkey_parse(v, XCDE_KEY_F6, true);
        else if (!strcmp(k, "movie_audio")) g_settings.movie_audio = atoi(v) != 0;
        else if (!strcmp(k, "battle_overworld_subtitles")) g_settings.battle_overworld_subtitles = atoi(v) != 0;
        else if (!strcmp(k, "show_fps")) g_settings.show_fps = atoi(v) != 0;
        else if (!strcmp(k, "fps")) g_settings.fps = xcde_fps_parse(v);
        else if (!strcmp(k, "fps_limiter")) g_settings.fps_limiter = xcde_fps_limiter_parse(v);
        else if (!strcmp(k, "language")) g_settings.language = lang_index(v);
        else if (!strcmp(k, "language2")) g_settings.language2 = lang_index(v);
        else if (!strcmp(k, "text_swap")) g_settings.text_swap = atoi(v) != 0;
        else if (!strcmp(k, "textswap")) g_settings.textswap = atoi(v) != 0;
        else if (!strcmp(k, "textswap_notify")) g_settings.textswap_notify = atoi(v) != 0;
        else if (!strcmp(k, "mod_order")) mod_order_parse(v);
        else if (!strncmp(k, "mod_", 4)) mod_set(k + 4, atoi(v) != 0);
        else if (!strcmp(k, "button_icons")) {
            snprintf(g_button_icons, sizeof g_button_icons, "%s", v);
            g_settings.prompts = prompts_parse(v);
        }
        else if (!strcmp(k, "game_dump")) snprintf(g_game_dump, sizeof g_game_dump, "%s", v);
        else if (!strcmp(k, "gamebuild_in_dump")) g_gamebuild_in_dump = atoi(v) != 0;
        else if (!gfx_load_key(&g_settings.graphics, k, v)) bind_settings_load(k, v);  // [XCDE] graphics options
    }
    fclose(f);
    { const char *env_lang = getenv("XCDE_UI_LANG"); int parsed = xcde_ui_lang_find(env_lang);
      if (parsed >= 0) g_settings.ui_lang = parsed;  // ($XCDE_UI_LANG overrides the file, for tests and support)
      else if (!saw_launcher_lang) g_settings.ui_lang = xcde_ui_lang_detect(); }  // (first run: follow the OS language)
    g_settings.hotkey_hud_config = xcde_hotkey_hud_config_resolve(g_settings.hotkey_hud_config, g_settings.hotkey_menu,
        g_settings.hotkey_party, g_settings.hotkey_screenshot, g_settings.hotkey_hud);
    g_settings.text_swap = false;  // [XCDE] a restart always shows the boot language
    gfx_fold_effects_off(&g_settings.graphics, &g_settings.effects_off);  // [XCDE] old checkboxes -> the Off choices
    xcde_foliage_configure(g_settings.grass_lod);  // [XCDE] the saved grass preset
    xcde_graphics_publish(&g_settings.graphics);
    if (!saw_cheats_enabled && !g_settings.cheats_enabled) {
        // [XCDE] Migration: an ini from before the master switch that already has cheats turned on behaves exactly as
        // it did (nothing to re-pick, in our launcher or RecompLauncher's). With none configured the switch stays off.
        // Quality-of-life toggles are not cheats and never imply the switch.
#define CHEAT_CONFIGURED(name, minimum) || g_settings.cheat_##name
        g_settings.cheats_enabled = false XCDE_CHEAT_MULTIPLIERS(CHEAT_CONFIGURED)
            || g_settings.cheat_no_fall_damage || g_settings.cheat_high_jump || g_settings.cheat_mine_no_delay
            || g_settings.cheat_chest_tier != XCDE_CHEST_TIER_NATIVE || g_settings.camera_follow_jump
            || g_settings.run_speed > 1.0f || g_settings.climb_speed > 1.0f;
#undef CHEAT_CONFIGURED
    }
    voice_subtitles_set_enabled(g_settings.battle_overworld_subtitles);
    xcde_cheats_publish(&g_settings);  // [XCDE] before any guest event reads them
    if (g_window_w < 320) g_window_w = 320;
    if (g_window_h < 180) g_window_h = 180;
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    if (g_settings.hdr_peak_nits < 400) g_settings.hdr_peak_nits = 400;
    if (g_settings.hdr_peak_nits > 4000) g_settings.hdr_peak_nits = 4000;
    if (g_settings.hdr_ui_nits < 80) g_settings.hdr_ui_nits = 80;
    if (g_settings.hdr_ui_nits > 500) g_settings.hdr_ui_nits = 500;
    if (g_settings.hdr_paper_white_nits < 80) g_settings.hdr_paper_white_nits = 80;
    if (g_settings.hdr_paper_white_nits > 500) g_settings.hdr_paper_white_nits = 500;
    if (g_settings.hdr_peak_nits < g_settings.hdr_paper_white_nits)
        g_settings.hdr_peak_nits = g_settings.hdr_paper_white_nits;
    if (g_settings.dynamic_min_height < 0) g_settings.dynamic_min_height = 0;
    if (g_settings.dynamic_max_height < 0) g_settings.dynamic_max_height = 0;
    if (g_settings.dynamic_min_height > 4320) g_settings.dynamic_min_height = 4320;
    if (g_settings.dynamic_max_height > 4320) g_settings.dynamic_max_height = 4320;
    if (g_settings.dynamic_max_height && g_settings.dynamic_min_height > g_settings.dynamic_max_height)
        g_settings.dynamic_min_height = g_settings.dynamic_max_height;
}

void settings_save(void) {
    char tmp[1200];
    FILE *f = xcde_ini_begin(ini_path(), tmp, sizeof tmp);
    if (!f) return;
    static const char *res[] = {"match", "1", "2", "3", "4", "5", "6", "7", "8", "dynamic", "75%", "25%", "50%", "1.5"};
    fprintf(f, "# Monado settings (the launcher writes this file)\n");
    fprintf(f, "fullscreen = %d\nfullscreen_mode = %s\ndisplay_index = %d\nwindow = %dx%d\n",
            g_settings.fullscreen, g_settings.fullscreen_mode == FULLSCREEN_EXCLUSIVE ? "exclusive" : "borderless",
            g_settings.display_index, g_window_w, g_window_h);
    fprintf(f, "aspect = %s\n", g_settings.aspect == ASPECT_ORIGINAL ? "original" : "auto");
    fprintf(f, "resolution = %s\n", g_settings.res_mode >= 0 && g_settings.res_mode <= RES_1_5 ? res[g_settings.res_mode] : "match");
    static const char *up[] = {"bilinear", "bilinear", "fsr", "fsr3", "dlss", "fsr4lite"};
    static const char *uq[] = {"native", "quality", "balanced", "performance", "ultra"};
    fprintf(f, "upscaler = %s\nantialias = %s\n", g_settings.upscaler_auto ? "auto" : up[g_settings.upscaler >= 0 && g_settings.upscaler <= 5 ? g_settings.upscaler : 0],
            xcde_aa_ini_name(g_settings.antialias));
    if (g_settings.upscale_sharpness < 0.0f) fprintf(f, "upscale_sharpness = default\n");  // [XCDE]
    else fprintf(f, "upscale_sharpness = %.3f\n", g_settings.upscale_sharpness);
    fprintf(f, "upscale_quality = %s\nframe_gen = %d\n",
            uq[g_settings.upscale_quality >= 0 && g_settings.upscale_quality <= 4 ? g_settings.upscale_quality : 1], g_settings.frame_gen);
    fprintf(f, "depth_of_field = %d\n", !g_settings.dof_off);
    fprintf(f, "game_blur = %d\n", g_settings.game_blur);
    fprintf(f, "taa = %d\n", !g_settings.taa_off);
    fprintf(f, "vsync = %d\n", g_settings.vsync);
    fprintf(f, "hdr_enabled = %d\nhdr_tonemapper = %d\n",
            g_settings.hdr_enabled, g_settings.hdr_tonemapper);
    fprintf(f, "hdr_saturation_percent = %d\nhdr_gamma_percent = %d\n",
            g_settings.hdr_saturation_percent, g_settings.hdr_gamma_percent);
    fprintf(f, "hdr_peak_nits = %d\nhdr_ui_nits = %d\nhdr_paper_white_nits = %d\n",
            g_settings.hdr_peak_nits, g_settings.hdr_ui_nits, g_settings.hdr_paper_white_nits);
    fprintf(f, "hdr_visions_paper_white = %d\n", g_settings.hdr_visions_paper_white);
    fprintf(f, "stick_deadzone = %d\n", g_settings.stick_deadzone);
    fprintf(f, "launcher_lang = %s\n", xcde_ui_lang_code(g_settings.ui_lang));  // (the launcher's key: kept when the game saves)
    fprintf(f, "skip_launcher = %d\n", g_settings.skip_launcher);
    fprintf(f, "cutscenes = %s\n", g_settings.cutscene_mode == 1 ? "30" : g_settings.cutscene_mode == 2 ? "30fg" : "same");
    fprintf(f, "gpu_index = %d\ngpu_profile = %s\ngpu_gpl = %s\nocclusion = %s\ngpu_memory_budget = %d\n",
            g_settings.gpu_index, g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY ? "compatibility" : "auto",
            g_settings.gpu_gpl == GPU_GPL_ON ? "on" : g_settings.gpu_gpl == GPU_GPL_OFF ? "off" : "auto",
            g_settings.occlusion == OCCL_ON ? "on" : g_settings.occlusion == OCCL_OFF ? "off" : "auto",
            g_settings.gpu_memory_budget);
    fprintf(f, "rumble = %d\n", g_settings.input_rumble);
    fprintf(f, "grass_lod = %s\n", grass_lod_ini[grass_lod_valid(g_settings.grass_lod)]);  // [XCDE]
    fprintf(f, "environment_draw_distance = %d\n", g_settings.environment_draw_distance);
    gfx_save(f, &g_settings.graphics);  // [XCDE]
    fprintf(f, "party_switch = %d\n", g_party_switch);
    fprintf(f, "dpad_left_action = %s\ndpad_right_action = %s\n",
            xcde_dpad_action_ini_name(g_settings.dpad_left_action),
            xcde_dpad_action_ini_name(g_settings.dpad_right_action));  // [XCDE] GitHub #375
    fprintf(f, "run_speed = %.2f\n", g_settings.run_speed);
    fprintf(f, "run_speed_combat_default = %d\n", g_settings.run_speed_combat_default);  // [XCDE] GitHub #365
    fprintf(f, "climb_speed = %.2f\n", g_settings.climb_speed);  // [XCDE] GitHub #402
    fprintf(f, "cheats_enabled = %d\n", g_settings.cheats_enabled);  // [XCDE] master switch (off = original game, no active cheats)
#define SAVE_CHEAT(name, minimum) fprintf(f, "cheat_" #name " = %d\ncheat_" #name "_percent = %d\n", \
        g_settings.cheat_##name, xcde_cheat_percent_bound(g_settings.cheat_##name##_percent, minimum));
    XCDE_CHEAT_MULTIPLIERS(SAVE_CHEAT)
#undef SAVE_CHEAT
    fprintf(f, "cheat_no_fall_damage = %d\n", g_settings.cheat_no_fall_damage);
    fprintf(f, "cheat_high_jump = %d\n", g_settings.cheat_high_jump);  // [XCDE] T276
    fprintf(f, "cheat_mine_no_delay = %d\n", g_settings.cheat_mine_no_delay);  // [XCDE] GH-401
    fprintf(f, "cheat_chest_tier = %d\n", g_settings.cheat_chest_tier);  // [XCDE] GH-392
    fprintf(f, "camera_follow_jump = %d\n", g_settings.camera_follow_jump);  // [XCDE] T276: camera follows jumps
    fprintf(f, "auto_loot_enemy_drops = %d\n", g_settings.auto_loot_enemy_drops);  // [XCDE] GH-368
    fprintf(f, "suppress_loot_notifications = %d\n", g_settings.suppress_loot_notifications);  // [XCDE] GH-368
    fprintf(f, "overflow_inventory_stash = %d\n", g_settings.overflow_inventory_stash);  // [XCDE] GH-379
    fprintf(f, "quickstep_slot = %d\n", g_settings.quickstep_slot);
    fprintf(f, "save_slots_99 = %d\n", g_settings.save_slots_99);
    fprintf(f, "monado_autosave = %d\nmonado_autosave_minutes = %d\nmonado_autosave_count = %d\nmanual_save_delete = %d\n",
            g_settings.monado_autosave, g_settings.monado_autosave_minutes, g_settings.monado_autosave_count, g_settings.manual_save_delete);
    fprintf(f, "hud_scale_overrides = %u\n", (unsigned)g_settings.hud_scale_disabled);
    fprintf(f, "hud_screen_edges = %d\n", g_settings.hud_screen_edges);
    fprintf(f, "ui_scale = %d\n", ui_scale_percent(g_settings.ui_scale));  // [XCDE] GitHub #121
    fprintf(f, "vulkan_api = %s\nfps_overlay = %d\n", g_settings.vulkan_api == 12 ? "1.2" : g_settings.vulkan_api == 13 ? "1.3" : g_settings.vulkan_api == 14 ? "1.4" : "auto", g_settings.fps_overlay);
    fprintf(f, "fps_overlay_style = %s\n", g_settings.fps_overlay_style == FPS_OVERLAY_SIMPLE ? "simple" : "detailed");
    fprintf(f, "fps_overlay_scale = %d\nfps_overlay_position = %s\n", perf_overlay_scale_percent(g_settings.fps_overlay_scale),  // GitHub #147
            perf_overlay_pos_ini[perf_overlay_pos_valid(g_settings.fps_overlay_pos)]);
    fprintf(f, "gpu_uuid = %s\ngpu_preset = %s\n", g_settings.gpu_uuid,
            xcde_quality_name(g_settings.quality_preset));
    fprintf(f, "low_memory = %d\ndynamic_min_height = %d\ndynamic_max_height = %d\neffects_off = %u\n",
            g_settings.gpu_performance, g_settings.dynamic_min_height, g_settings.dynamic_max_height, g_settings.effects_off);
    fprintf(f, "volume = %d\naudio_channels = %s\naudio_device = %s\nmute_unfocused = %d\nbg_fps = %d\nmovie_audio = %d\nbattle_overworld_subtitles = %d\nshow_fps = %d\n",
            (int)(g_settings.volume * 100 + 0.5f),
            audio_out_ini[audio_out_valid(g_settings.audio_channels)], g_settings.audio_device,
            g_settings.mute_unfocused, g_settings.bg_fps, g_settings.movie_audio, g_settings.battle_overworld_subtitles,
            g_settings.show_fps);
    fprintf(f, "hotkey_menu = %s\nmenu_pad_combo = %d\nhotkey_party = %s\nhotkey_screenshot = %s\nhotkey_hud_config = %s\nhotkey_hud = %s\nhotkey_textswap = %s\n",
            xcde_hotkey_ini(g_settings.hotkey_menu, XCDE_KEY_F1), g_settings.menu_pad_combo,
            xcde_hotkey_ini(g_settings.hotkey_party, XCDE_KEY_F2),
            xcde_hotkey_ini(g_settings.hotkey_screenshot, XCDE_KEY_F12),
            xcde_hotkey_ini(g_settings.hotkey_hud_config, XCDE_KEY_F3),
            xcde_hotkey_ini(g_settings.hotkey_hud, XCDE_KEY_F4),
            xcde_hotkey_ini(g_settings.hotkey_textswap, XCDE_KEY_F6));
    if (g_settings.fps) fprintf(f, "fps = %d\n", g_settings.fps); else fprintf(f, "fps = unlimited\n");
    fprintf(f, "fps_limiter = %s\n", xcde_fps_limiter_ini[xcde_fps_limiter_valid(g_settings.fps_limiter)]);
    fprintf(f, "language = %s\nlanguage2 = %s\ntext_swap = %d\ntextswap = %d\ntextswap_notify = %d\n", g_settings.language > 0 && g_settings.language < N_LANGUAGES ? g_language_codes[g_settings.language] : "auto", g_settings.language2 > 0 && g_settings.language2 < N_LANGUAGES ? g_language_codes[g_settings.language2] : "auto", 0, g_settings.textswap ? 1 : 0, g_settings.textswap_notify ? 1 : 0);  // [XCDE] swap latch is session-only (never persisted on)
    if (g_mod_order_n > 0) {
        fprintf(f, "mod_order = ");
        for (int i = 0; i < g_mod_order_n; i++) fprintf(f, "%s%s", i ? "," : "", g_mod_order[i]);
        fputc('\n', f);
    }
    for (int i = 0; i < g_nmods; i++) fprintf(f, "mod_%s = %d\n", g_mods[i].name, g_mods[i].on);
    snprintf(g_button_icons, sizeof g_button_icons, "%s", prompts_ini_name(g_settings.prompts));
    fprintf(f, "button_icons = %s\n", g_button_icons);
    if (g_game_dump[0]) fprintf(f, "game_dump = %s\n", g_game_dump);
    fprintf(f, "gamebuild_in_dump = %d\n", g_gamebuild_in_dump ? 1 : 0);
    bind_settings_save(f);
    if (!xcde_ini_commit(f, tmp, ini_path())) rt_logf("[settings] save failed; previous configuration kept\n");
}

// The language served to the game: the setting; "auto" stays English (what every test route was recorded with).
const char *settings_language(void) {
    if (g_settings.language > 0 && g_settings.language < N_LANGUAGES) return g_language_codes[g_settings.language];
    return "en-US";
}

const char *settings_language_name(void) {
    const char *c = settings_language();
    for (int i = 1; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}
