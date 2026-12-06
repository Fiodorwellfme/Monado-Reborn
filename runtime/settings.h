// User settings (larecomp.ini next to the executable's working directory), edited from the in-game menu.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "grass_lod.h"
#include "graphics_options.h"
#include "fps_limiter.h"
#include "audio_options.h"  // [XCDE] audio output channel mode (auto / stereo / 5.1)
#include "hotkeys.h"        // [XCDE] customizable overlay / party / screenshot / HUD hotkeys
#include "dpad_actions.h"   // [XCDE] GitHub #375: customizable Left/Right D-pad actions during exploration
#ifdef __cplusplus
extern "C" {
#endif

enum { HUD_PRESET_LIMIT = 16, HUD_PRESET_NAME_CAP = 48 };
typedef struct {
    char name[HUD_PRESET_NAME_CAP];
    uint32_t overrides;
} HudPreset;
unsigned settings_load_hud_presets(HudPreset presets[HUD_PRESET_LIMIT]);
bool settings_save_hud_presets(const HudPreset presets[HUD_PRESET_LIMIT], unsigned count);

enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1 };
enum { FULLSCREEN_BORDERLESS = 0, FULLSCREEN_EXCLUSIVE = 1 };  // [XCDE] fullscreen presentation style
enum { RES_MATCH = 0, /* 1..8 = 1x..8x */ RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12,
       RES_1_5 = 13 /* 1.5x the game's frame: 1080p for XCDE */ };
// (11 was 67% of the display: larecomp.ini "67%" now loads as RES_Q75)
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* Windows: AMD FSR 1 */,
       UPSCALE_FSR3 = 3 /* [XCDE] AMD FSR 3.1 (temporal) */, UPSCALE_DLSS = 4 /* [XCDE] NVIDIA DLSS (temporal) */,
       UPSCALE_FSR4_LITE = 5 /* [XCDE] T-FSR4-LITE: native Vulkan FSR 4.1.2 Lite INT8 (Linux) */ };
// [XCDE] temporal upscalers' quality mode: render size = output / ratio (1, 1.5, 1.7, 2, 3)
enum { UQ_NATIVE = 0, UQ_QUALITY = 1, UQ_BALANCED = 2, UQ_PERFORMANCE = 3, UQ_ULTRA = 4 };
#ifdef __APPLE__
#define UPSCALE_SHARP UPSCALE_METALFX  // each OS's non-bilinear upscaler (the default)
#else
#define UPSCALE_SHARP UPSCALE_FSR1
#endif
enum { AA_OFF = 0, AA_SMAA = 1, AA_SSAA_1_5X = 2, AA_SSAA_2X = 3, AA_COUNT = 4 };
static inline int xcde_aa_valid(int aa) { return aa >= AA_OFF && aa < AA_COUNT ? aa : AA_OFF; }
static inline bool xcde_ssaa_active(int aa) { return aa == AA_SSAA_1_5X || aa == AA_SSAA_2X; }
static inline double xcde_ssaa_factor(int aa) { return aa == AA_SSAA_2X ? 2.0 : aa == AA_SSAA_1_5X ? 1.5 : 1.0; }
static inline const char *xcde_aa_ini_name(int aa) {
    static const char *const names[AA_COUNT] = {"off", "smaa", "ssaa1.5", "ssaa2"};
    return names[xcde_aa_valid(aa)];
}
static inline int xcde_aa_parse(const char *v) {
    if (!v) return AA_OFF;
    if (!strcmp(v, "smaa")) return AA_SMAA;
    if (!strcmp(v, "ssaa1.5") || !strcmp(v, "ssaa_1.5") || !strcmp(v, "ssaa1.5x")) return AA_SSAA_1_5X;
    if (!strcmp(v, "ssaa2") || !strcmp(v, "ssaa_2") || !strcmp(v, "ssaa2x") || !strcmp(v, "ssaa")) return AA_SSAA_2X;
    return AA_OFF;
}
enum { PROMPTS_AUTO = 0, PROMPTS_NINTENDO = 1, PROMPTS_XBOX = 2, PROMPTS_PLAYSTATION = 3, PROMPTS_KEYBOARD = 4 };
enum { CHAOS_LETTERS_OFF = 0, CHAOS_LETTERS_EXPLORED = 1, CHAOS_LETTERS_MAP = 2 /* explored, all with the Map */ };
// System language served to the game (runtime/services/am.c GetDesiredLanguage, services/hid_set.c GetLanguageCode):
// the game picks its text language from it, as it would from the Switch's own system setting. LANG_AUTO follows the
// host locale ($LC_ALL / $LC_MESSAGES / $LANG); the rest are the codes of the languages the game has text for.
enum { LANG_AUTO = 0, N_LANGUAGES = 14 };
// Vulkan device policy: automatic chooses the best usable adapter; compatibility disables optional fast paths.
enum { GPU_PROFILE_AUTO = 0, GPU_PROFILE_COMPATIBILITY = 1 };
enum { GPU_GPL_AUTO = -1, GPU_GPL_OFF = 0, GPU_GPL_ON = 1 };
enum { OCCL_AUTO = -1, OCCL_OFF = 0, OCCL_ON = 1 };  // [XCDE] occlusion-culling override (see oq_enabled, exec.c)
extern const char *const g_language_codes[N_LANGUAGES];  // what the game is told: "ja", "en-US", "es", ...
extern const char *const g_language_names[N_LANGUAGES];  // for the menu ("Auto", "Japanese", ..., "Spanish")
enum { FPS_OVERLAY_DETAILED = 0, FPS_OVERLAY_SIMPLE = 1 };  // [XCDE] GitHub #39
typedef struct {
    int aspect;          // ASPECT_*: unlocked = fill the window (wider/taller views), original = 16:9 with bars
    bool fullscreen;
    int res_mode;        // RES_MATCH, 1..8 (N x the game's frame), RES_1_5 (1.5x), RES_DYNAMIC, RES_Q75/50/25 (share of the display)
    int upscaler;        // UPSCALE_*: how a lower internal resolution reaches the window (MetalFX: macOS, FSR 1: Windows)
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    float volume;        // master volume, 1 = 100%
    int audio_channels;  // [XCDE] AUDIO_OUT_*: auto (5.1 on >=6ch device, else stereo), stereo, 5.1 (live hot-swap)
    char audio_device[128]; // [XCDE] SDL3 playback device name (empty = system default; live hot-swap)
    bool mute_unfocused; // [XCDE] mute audio while the game window is unfocused
    int bg_fps;          // [XCDE] background FPS cap when unfocused: 0 = off, 15 (default), 30
    int fullscreen_mode; // [XCDE] FULLSCREEN_BORDERLESS (0) or FULLSCREEN_EXCLUSIVE (1)
    int display_index;   // [XCDE] preferred monitor index (-1 = automatic / current display)
    int hotkey_menu;     // [XCDE] overlay menu key (default XCDE_KEY_F1)
    bool menu_pad_combo; // [XCDE] Start + Select opens the overlay menu (default true)
    int hotkey_party;    // [XCDE] party switch key (default XCDE_KEY_F2)
    int hotkey_screenshot; // [XCDE] screenshot key (default XCDE_KEY_F12)
    int hotkey_hud_config; // [XCDE] HUD Scaling menu key (default XCDE_KEY_F3)
    int hotkey_hud;      // [XCDE] toggle field HUD visibility key (default XCDE_KEY_F4)
    int dpad_left_action;  // [XCDE] GitHub #375: XCDE_DPAD_ACTION_* for D-pad Left during exploration
    int dpad_right_action; // [XCDE] GitHub #375: XCDE_DPAD_ACTION_* for D-pad Right during exploration
    bool hide_hud;       // [XCDE] live runtime toggle (not saved): hide field/battle HUD for screenshots
    bool reverb;         // room reverb effect
    bool movie_audio;
    bool show_fps;
    bool fps_overlay;     // T258: on-screen native-FPS / frame-time display
    int fps_overlay_style; // GitHub #39: FPS_OVERLAY_DETAILED (default) or FPS_OVERLAY_SIMPLE (xcde.ini fps_overlay_style)
    int fps_overlay_scale; // GitHub #147: overlay size in % (0 = 100; runtime/perf_overlay_opts.h)
    int fps_overlay_pos;   // GitHub #147: PERF_POS_* corner (xcde.ini fps_overlay_position)
    bool upscaler_auto;   // T257: by GPU (runtime/upscaler_policy.h): DLSS on RTX, FSR 4 on RDNA 2-4 / Arc, FSR 3 on iGPUs and low end
    int vulkan_api;       // T256: 0 automatic, 12/13/14 requested backend route (restart)
    int fps;  // [XCDE] frame rate target: 30 (the game's own), 60, 120, 144..., custom 15..1000, 0 = unlimited (runtime/hle/framepace.c)
    int fps_limiter;  // [XCDE] FPS_LIMITER_*: default (game limiter) or early (RTSS / MangoHud style host cap)
    bool dpad_move;      // the d-pad (and arrow keys) move Link like the stick
    bool move_360;       // analog movement in any direction (the game snaps the stick to 8): runtime/hle/qol.c
    float run_speed;     // [XCDE] GitHub #100: player movement multiplier (1.0 original, 1.5, 2.0): runtime/hle/party.c
    bool run_speed_combat_default; // [XCDE] GitHub #365: keep default 1x movement speed during combat
    bool blur_removal;   // no tilt-shift blur at the top / bottom of the screen
    bool hide_hero_icon; // no Hero Mode icon on the HUD
    uint32_t hud_scale_disabled; // HUD scaling overrides relative to each group’s default.
    bool hud_screen_edges; // Move side HUD groups to the screen edges on ultrawide (default: centered).
    int ui_scale;        // [XCDE] GitHub #121: HUD size in % of the game's (50..100; xcde.ini ui_scale): runtime/ui_scale.h
    bool mirror_mode;    // the world mirrored left to right (Gameplay tab): renderers + runtime/hle/input.c
    int language;        // LANG_AUTO or an index into g_language_codes: the game's text language
    int prompts;         // PROMPTS_*: button glyphs (auto = dynamic by active input device): runtime/nvn/vulkan/prompt_swap.c
    bool inv_keys;       // randomizer: show every dungeon's keys on the pause menu's Items page
    bool tracker;        // randomizer: check tracker on the pause menu's Map page
    int chaos_letters;   // CHAOS_LETTERS_*: room-shuffle doorway letters on the dungeon map
    bool aspect_asked;   // the start screen's one-time "authentic 16:9 or unlocked?" question was answered
    bool menu_tip_seen;  // the start screen's one-time "how to open the menu" note was shown (first PLAY ever)
    // cheats (runtime/ui/cheats.mm), applied every frame while a save is loaded
    bool cheat_hearts;   // health kept full
    bool cheat_ammo;     // bombs / arrows / magic powder kept full (for the bags Link owns)
    bool cheat_rupees;   // rupees kept at 999
    bool cheat_hookshot; // hookshot latches onto any surface (Gameplay tab; runtime/hle/hookshot.c; seeds made with it: always)
    bool no_buff_drops;  // no Guardian Acorns / Pieces of Power (Gameplay tab; runtime/hle/qol.c; seeds made with it: always)
    // difficulty (runtime/ui/difficulty.mm)
    float diff_damage;   // damage taken multiplier (1 = normal)
    bool diff_ohko;      // any hit kills
    bool diff_hero;      // Hero Mode flag forced on in the loaded save (2x damage, no recovery hearts)
    // cosmetics (runtime/ui/cosmetics.mm; applied live by runtime/nvn/texpatch.c), never part of a seed
    int tunic;           // index into g_tunic_colours (0 = Default: the game's / the seed's own)
    int hearts;          // index into g_heart_colours (0 = Default red)
    char rando_seed[128];  // active randomizer seed (rando/<name>/), empty = vanilla
    bool dof_off;        // [XCDE] T183: skip the game's depth of field (xcde.ini depth_of_field = 0)
    bool vsync;          // [XCDE] FIFO presentation at 30 / 60 fps (xcde.ini vsync = 0/1, default 1)
    bool game_blur;      // [XCDE] the game's own AA / temporal AA / motion blur (lib_nx.ini; xcde.ini game_blur = 0/1)
    int upscale_quality; // [XCDE] UQ_*: FSR 3 / DLSS render size (xcde.ini upscale_quality = native|quality|balanced|performance|ultra)
    bool frame_gen;      // [XCDE] FSR 3 / DLSS frame generation (xcde.ini frame_gen = 0/1)
    float upscale_sharpness; // [XCDE] RCAS strength 0 (off) .. 1 (max); < 0: each upscaler's own default (xcde_sharpness)
    int ui_lang;         // [XCDE] launcher and F1-menu language: 0 Spanish, 1 English (xcde.ini launcher_lang = es | en)
    int stick_deadzone;  // [XCDE] % of the stick's travel read as centred (xcde.ini stick_deadzone = 0-30, default 0: raw)
    int cutscene_mode;   // [XCDE] T224: 0 cutscenes at the FPS setting, 1 at 30, 2 at 30 + FSR 3 frame generation (xcde.ini cutscenes = same|30|30fg)
    int gpu_index;       // Vulkan enumerated physical-device index; -1 = automatic (restart required)
    char gpu_uuid[33];   // [XCDE] T248: stable device UUID, empty = automatic/legacy index
    bool gpu_performance; // [XCDE] T251: opt-in lightweight preset
    int quality_preset;   // T259: balanced/performance/potato/custom, applied explicitly by either UI
    int dynamic_min_height, dynamic_max_height; // 0: legacy window-relative limits; otherwise absolute pixel heights
    unsigned effects_off; // T259: opt-in cosmetic switches, original game files are never changed
    int gpu_profile;     // GPU_PROFILE_*; compatibility disables optional pipeline-library, host-import and frame-generation paths
    int gpu_gpl;         // GPU_GPL_*; explicit graphics-pipeline-library override, restart required
    int occlusion;       // OCCL_*; occlusion-culling override (restart): auto = on, GitHub #14
    int grass_lod;       // [XCDE] GRASS_*: grass draw distance, applied on the next guest foliage pass (no restart)
    int environment_draw_distance;  // Percent. Published separately for the guest renderer.
    GraphicsOptions graphics;  // [XCDE] T-GRAPHICS-SCALABILITY: 0 = original everywhere; most apply live
    bool gpu_memory_budget; // use VK_EXT_memory_budget when exposed; informational allocator support
    bool input_rumble;   // [XCDE] hand rumble through to SDL when the game vibrates (hid cmds 201+hid_set.c)
    bool taa_off;        // [XCDE] remove only the game's temporal AA (lib_nx.ini tmaa): xcde.ini taa = 0 (default: removed)
    bool hdr_enabled;
    int hdr_tonemapper;      // 0 = Neutwo, 1 = PsychoV35
    int hdr_peak_nits;
    int hdr_ui_nits;
    int hdr_paper_white_nits;
    bool hdr_visions_paper_white;
    int hdr_saturation_percent;
    int hdr_gamma_percent;
    // [XCDE] Optional gameplay cheats (ported from Monado II; runtime/cheats_options.h): each off by default, live from F1.
    bool cheat_damage_dealt, cheat_damage_received, cheat_exp, cheat_ap, cheat_sp, cheat_gold, cheat_enemy_health, cheat_party_affinity;
    int cheat_damage_dealt_percent, cheat_damage_received_percent, cheat_exp_percent, cheat_ap_percent,
        cheat_sp_percent, cheat_gold_percent, cheat_enemy_health_percent;  // 100 = 1.00x (0..2000; enemy health 10..2000)
    bool cheat_quest_material_drops;
    int cheat_quest_material_drops_percent;  // 100..2000, increase only
    int cheat_party_affinity_percent;  // 100..2000, increase only
    bool cheat_no_fall_damage;
    bool cheat_high_jump; // [XCDE] T276: 8x jump height through the native jump impulse (runtime/hle/cheats_combat.c)
    bool camera_follow_jump; // [XCDE] T276: the field camera rises with the controlled character's jump (runtime/hle/party.c)
    bool auto_loot_enemy_drops; // [XCDE] GH-368: automatically collect defeated enemies' drops without spawning 3D chests
    bool suppress_loot_notifications; // [XCDE] GH-368: silently collect enemy chest drops without blocking popup (falls back when bag full)
    bool overflow_inventory_stash; // [XCDE] GH-379: store overflow crystals, gems, and equipment in a per-save stash with auto-refill
    bool quickstep_slot; // [XCDE] dedicated character-owned Quick Step gem slot (Monado II port, runtime/hle/quickstep_*.c), opt-in
    bool save_slots_99;  // [XCDE] 99 manual save slots (Monado II port, runtime/hle/expanded_saves.c): false = the native three + autosave
    bool skip_launcher;  // [XCDE] Launch the game directly instead of the launcher (xcde.ini skip_launcher)
} Settings;

enum { N_TUNIC_COLOURS = 13, N_HEART_COLOURS = 9 };
extern const char *const g_tunic_colours[N_TUNIC_COLOURS];
extern const char *const g_heart_colours[N_HEART_COLOURS];

extern Settings g_settings;
// [XCDE] What "Automatic" resolved to on this GPU (runtime/upscaler_policy.h, set once the Vulkan device exists;
// UPSCALE_FSR1 before). Re-reading xcde.ini (upscaler = auto) restores it instead of dropping back to FSR 1.
extern int g_upscaler_auto_choice;
extern int g_window_w, g_window_h;  // [XCDE] windowed size (xcde.ini "window = WxH")

void settings_load(void);
void settings_save(void);
bool settings_read_game_dump(char *out, size_t cap);  // [XCDE] remembered dump folder/package from xcde.ini (game_dump)
int settings_mod_priority(const char *name);  // [XCDE] lower index = applied earlier; later wins on conflict
bool settings_mod_enabled(const char *name);  // [XCDE] xcde.ini mod_<name> (a folder not listed is on)
void settings_mod_set(const char *name, bool on);                // [XCDE] F1 Mods tab; applies at the next start
void settings_mod_order_set(const char *const *names, int n);   // [XCDE] replaces mod_order (load order)
// The language code to serve the game ("es", "en-US", ...): the setting, or the host locale for LANG_AUTO
const char *settings_language(void);
// That code's name for the menu ("Spanish")
const char *settings_language_name(void);
#ifdef __cplusplus
}
#endif

// [XCDE] RCAS strength in FSR's 0..1 convention (attenuation = 2 - 2 * sharpness stops). Unset (< 0), each upscaler
// keeps its previous fixed value: FSR 1 sharpened at 0.2 stops (= 0.9), FSR 3's dispatch used 0.3.
static inline float xcde_sharpness(const Settings *s) {
    if (s->upscale_sharpness >= 0.0f) return s->upscale_sharpness > 1.0f ? 1.0f : s->upscale_sharpness;
    return s->upscaler == UPSCALE_FSR1 ? 0.9f : 0.3f;
}
