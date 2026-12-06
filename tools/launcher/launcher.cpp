// Monado launcher: edits xcde.ini (graphics, scaling, controls, audio, language) and starts the game.
// Standalone (SDL3 + Dear ImGui with the SDL renderer); the game reads the same file when its window opens
// (runtime/host/settings_ini.c). Build: tools/launcher/build.sh. Run: "Play Monado.bat" at the repository root.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <ctype.h>
#include <float.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include <string>
#include <sys/stat.h>
#include <algorithm>
#include <map>
#include <vector>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "../../runtime/host/ini_writer.h"
#include "../../runtime/host/utf8_path.h"  // [XCDE] T277: GitHub #218 - UTF-8 paths through the wide Windows APIs
#include "../../runtime/nvn/vulkan/gpu_scan.h"
#include "../../runtime/ui/gpu_picker.h"
#include "../../runtime/ui/monado_icon.h"
#include "../../runtime/ui/theme.h"
#include "../../runtime/ui/quality_controls.h"
#include "../../runtime/ui/cheats_controls.h"  // [XCDE] cheats: the same controls as the F1 menu
#include "../../runtime/cheats_options.h"      // [XCDE] cheats: shared xcde.ini parsing (xcde_cheat_enabled...)
#include "../../runtime/ui_scale.h"  // GitHub #121
#include "../../runtime/window_size.h"  // [XCDE] window size presets, shared with the F1 menu
#include "../../runtime/perf_overlay_opts.h"  // GitHub #147
#include "../../runtime/grass_lod.h"
#include "../../runtime/graphics_options.h"
#include "../../runtime/audio_options.h"  // [XCDE] audio output channel policy (auto / stereo / 5.1)
#include "../../runtime/hotkeys.h"        // [XCDE] customizable overlay / party / screenshot / HUD hotkeys
#include "../../runtime/dpad_actions.h"   // [XCDE] GitHub #375: customizable Left/Right D-pad actions during exploration
#include "../../runtime/key_names.h"      // [XCDE] RecompLauncher's key names (bind_keys_ lines)
#include "update_check.h"  // GitHub #119

// [XCDE] T275: the launcher does not link runtime/log.c; the shared settings code (graphics_options.h) logs through it.
// Keep the launcher's output as before (no timestamp): its console/log is the launcher's, not the game's.
extern "C" void rt_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
// GitHub #119: this package's version (the release workflow passes the tag: cmake -DMONADO_VERSION=14.0.1) and the
// repository whose releases the launcher checks. "dev" (a local build) checks only when asked.
#ifndef MONADO_VERSION
#define MONADO_VERSION "dev"
#endif
#ifndef MONADO_UPDATE_REPO
#define MONADO_UPDATE_REPO "Ivanprestef2/Monado-Reborn"
#endif
// [XCDE] GitHub #18: the build ids of the game NSOs this exe's code was lifted from (gen.py writes these
// with the functions). Older checkouts without them build fine, just without the version check below.
#if __has_include("../../generated/main/main_id.h")
#include "../../generated/main/main_id.h"
#endif
#if __has_include("../../generated/sdk/sdk_id.h")
#include "../../generated/sdk/sdk_id.h"
#endif

#ifdef _WIN32
#include <windows.h>
#define GAME_EXE "build/xcde.exe"
#define GAME_EXE_NAME "xcde.exe"
#define IS_WINDOWS true
#else
// [XCDE] T-LINUX: the same launcher on Linux. The game is build/linux/monado (scripts/build_linux.sh); processes are
// started with posix_spawn, folders and messages go through SDL3.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#define GAME_EXE "build/linux/monado"
#define GAME_EXE_NAME "monado"
#define IS_WINDOWS false
#endif

// [XCDE] T277 (GitHub #218): every path the launcher holds is UTF-8 (SDL_GetBasePath, the environment, the arguments).
// Windows' ANSI (…A) APIs and the CRT take narrow strings in the system code page, so under "C:\Users\João\" they read
// "JoÃ£o": CreateProcessA failed with error 267 before starting the game build or curl, and fopen() did not find
// xcde.ini. Everything the Windows code below hands to the OS goes through these helpers instead (utf8_path.h does the
// file functions; W()/U8() are the same conversion for process command lines, environment values and listings).
#ifdef _WIN32
static std::wstring W(const std::string &s) {  // UTF-8 -> UTF-16 (a command line is longer than XCDE_PATH_W)
    int n = xcde_utf8_to_wide(s.c_str(), NULL, 0);
    std::vector<wchar_t> b((size_t)(n > 0 ? n : 0) + 1, L'\0');
    if (n > 0) xcde_utf8_to_wide(s.c_str(), b.data(), b.size());
    return std::wstring(b.data());
}
static std::wstring W(const char *s) { return W(std::string(s)); }
static std::wstring WPath(const std::string &s) {  // (CreateProcess does not take the '/' the launcher builds paths with)
    std::wstring w = W(s);
    for (wchar_t &c : w) if (c == L'/') c = L'\\';
    return w;
}
static std::string U8(const wchar_t *s) {  // UTF-16 -> UTF-8 (a wide directory listing's file name)
    int n = xcde_utf8_from_wide(s, NULL, 0);
    std::vector<char> b((size_t)(n > 0 ? n : 0) + 1, '\0');
    if (n > 0) xcde_utf8_from_wide(s, b.data(), b.size());
    return std::string(b.data());
}
// getenv()/SetEnvironmentVariableA also convert through the code page: a PATH with the install folder in it would point
// at a folder that does not exist, and the game would not find the package's DLLs. env_get_u8 also distinguishes an
// unset variable from a set-but-empty one, which apply_env must preserve when a Diagnostics row is removed.
static bool env_get_u8(const char *name, std::string &value) {
    std::wstring wname = W(name);
    DWORD n = GetEnvironmentVariableW(wname.c_str(), NULL, 0);
    if (!n) return false;
    std::vector<wchar_t> w(n, L'\0');
    // A present-but-empty variable makes the second call return zero characters without an error. Clear the stale
    // ERROR_ENVVAR_NOT_FOUND from the sizing call so zero + ERROR_SUCCESS can be distinguished from disappearance.
    SetLastError(ERROR_SUCCESS);
    DWORD got = GetEnvironmentVariableW(wname.c_str(), w.data(), n);
    if (!got && GetLastError() != ERROR_SUCCESS) return false;
    value = got ? U8(w.data()) : std::string();
    return true;
}
static std::string env_u8(const char *name) {
    std::string value;
    return env_get_u8(name, value) ? value : std::string();
}
static void env_set_u8(const char *name, const std::string &value) {
    SetEnvironmentVariableW(W(name).c_str(), W(value).c_str());
}
static void env_unset_u8(const char *name) {
    SetEnvironmentVariableW(W(name).c_str(), nullptr);
}
static std::wstring env_w(const wchar_t *name) {  // (PATH itself: wide so its entries survive the conversion)
    DWORD n = GetEnvironmentVariableW(name, NULL, 0);
    if (!n) return std::wstring();
    std::vector<wchar_t> v(n, L'\0');
    GetEnvironmentVariableW(name, v.data(), n);
    return std::wstring(v.data());
}
static void shell_open(const std::string &path) {  // a file or folder in the desktop's handler
    ShellExecuteW(NULL, L"open", WPath(path).c_str(), NULL, NULL, SW_SHOWNORMAL);
}
static void shell_open_url(const std::string &url) {  // (as it is: "https://", not "https:\\")
    ShellExecuteW(NULL, L"open", W(url).c_str(), NULL, NULL, SW_SHOWNORMAL);
}
#else
static bool env_get_u8(const char *name, std::string &value) {
    const char *v = getenv(name);
    if (!v) return false;
    value = v;
    return true;
}
static std::string env_u8(const char *name) {
    std::string value;
    return env_get_u8(name, value) ? value : std::string();
}
static void env_set_u8(const char *name, const std::string &value) { setenv(name, value.c_str(), 1); }
static void env_unset_u8(const char *name) { unsetenv(name); }
#endif

// ------------------------------------------------------------------ settings (same keys as settings_ini.c)
// the Switch inputs, then the keyboard / mouse actions (runtime/input_bind.h BIND_ART1..: the arts palette, the party)
enum { NACT = 35, NPAD = 16, NSTICK = 24 };
static const char *const k_ini[NACT] = {"a", "b", "x", "y", "lstick", "rstick", "l", "r", "zl", "zr", "plus", "minus",
                                        "left", "up", "right", "down", "ls_up", "ls_down", "ls_left", "ls_right",
                                        "rs_up", "rs_down", "rs_left", "rs_right",
                                        "art1", "art2", "art3", "art4", "art5", "art6", "art7", "art8", "talent",
                                        "party_up", "party_down"};
static const char *const k_names[NACT] = {"A (acción, usar arte, aceptar)", "B (saltar, atrás)", "X (menú principal)", "Y (mapa)",
                                          "Pulsar stick izq.", "Pulsar stick der.", "L (objetivo anterior)", "R (objetivo siguiente)",
                                          "ZL (cámara)", "ZR (comandos de combate)", "+ (menú del sistema)", "- (Minus)",
                                          "Cruceta izquierda (arte)", "Cruceta arriba", "Cruceta derecha (arte)", "Cruceta abajo",
                                          "Avanzar", "Retroceder", "Izquierda", "Derecha",
                                          "Cámara arriba", "Cámara abajo", "Cámara izquierda", "Cámara derecha",
                                          "Arte 1 (izquierda)", "Arte 2", "Arte 3", "Arte 4 (junto al centro)",
                                          "Arte 5 (junto al centro)", "Arte 6", "Arte 7", "Arte 8 (derecha)",
                                          "Arte de talento (centro)", "Personaje de arriba", "Personaje de abajo"};
// mouse buttons / wheel bind like keys (runtime/input_bind.h BIND_MOUSE_*; their xcde.ini names)
enum { MOUSE_BASE = 0x400, MOUSE_END = MOUSE_BASE + 8, M_LEFT = MOUSE_BASE + 1, M_MIDDLE, M_RIGHT, M_X1, M_X2, M_WUP, M_WDOWN };
static const char *const k_mouse_ini[8] = {"", "Mouse Left", "Mouse Middle", "Mouse Right", "Mouse X1", "Mouse X2", "Wheel Up", "Wheel Down"};
static const char *const k_mouse_ui[8] = {"", "Ratón izq.", "Ratón central", "Ratón der.", "Ratón lateral 1", "Ratón lateral 2",
                                          "Rueda arriba", "Rueda abajo"};
// controller buttons by position (runtime/hle/bindings.c k_pad_ini; 26/27 = the analog triggers)
enum { PADB_LT = 26, PADB_RT, PADB_COUNT };
static const char *const k_pad_ini[PADB_COUNT] = {
    "south", "east", "west", "north", "back", "guide", "start", "lstick", "rstick", "lshoulder", "rshoulder",
    "dpad_up", "dpad_down", "dpad_left", "dpad_right", "misc1", "rpaddle1", "lpaddle1", "rpaddle2", "lpaddle2",
    "touchpad", "misc2", "misc3", "misc4", "misc5", "misc6", "ltrigger", "rtrigger"};
static const char *const k_pad_label[PADB_COUNT] = {
    "Abajo (Xbox A / PS Cruz / Switch B)", "Derecha (Xbox B / PS Círculo / Switch A)", "Izquierda (Xbox X / PS Cuadrado / Switch Y)",
    "Arriba (Xbox Y / PS Triángulo / Switch X)", "Back / View / Share", "Guide / Home", "Start / Menu / Options",
    "Pulsar stick izq.", "Pulsar stick der.", "LB / L1 / L", "RB / R1 / R", "Cruceta arriba", "Cruceta abajo",
    "Cruceta izquierda", "Cruceta derecha", "Misc 1", "Paleta der. 1", "Paleta izq. 1", "Paleta der. 2", "Paleta izq. 2",
    "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "LT / L2 / ZL", "RT / R2 / ZR"};
static const int k_def_pad[NPAD] = {1, 0, 3, 2, 7, 8, 9, 10, PADB_LT, PADB_RT, 6, 4, 13, 11, 14, 12};
// (runtime/hle/bindings.c DEF_KEY / DEF_KEY2: keyboard + mouse as an MMO)
static const int k_def_key[NACT] = {
    SDL_SCANCODE_F, SDL_SCANCODE_SPACE, SDL_SCANCODE_I, SDL_SCANCODE_M, SDL_SCANCODE_LSHIFT, M_MIDDLE,
    SDL_SCANCODE_Q, SDL_SCANCODE_E, SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_J,
    SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN,
    SDL_SCANCODE_W, SDL_SCANCODE_S, SDL_SCANCODE_A, SDL_SCANCODE_D, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_5,
    SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_6,
    SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_5, SDL_SCANCODE_6, SDL_SCANCODE_7,
    SDL_SCANCODE_8, SDL_SCANCODE_T, SDL_SCANCODE_Z, SDL_SCANCODE_X};
static const int k_def_key2[NACT] = {
    SDL_SCANCODE_RETURN, SDL_SCANCODE_BACKSPACE, 0, 0, 0, SDL_SCANCODE_KP_0, 0, SDL_SCANCODE_TAB, 0, 0, 0, 0,
    0, SDL_SCANCODE_R, 0, SDL_SCANCODE_G};
static const char *T(const char *es);  // (launcher language, below)
static const char *key_ini_name(int k) { return k > MOUSE_BASE && k < MOUSE_END ? k_mouse_ini[k - MOUSE_BASE] : k ? SDL_GetScancodeName((SDL_Scancode)k) : "none"; }
static const char *key_ui_name(int k) { return k > MOUSE_BASE && k < MOUSE_END ? T(k_mouse_ui[k - MOUSE_BASE]) : k ? SDL_GetScancodeName((SDL_Scancode)k) : T("(ninguna)"); }
static int key_from_ini(const char *v) {
    for (int i = 1; i < 8; i++) if (!strcmp(v, k_mouse_ini[i])) return MOUSE_BASE + i;
    if (!strcmp(v, "none")) return SDL_SCANCODE_UNKNOWN;
    int sc = SDL_GetScancodeFromName(v);
    const char *alias = sc ? nullptr : xcde_key_alias(v);  // [XCDE] RecompLauncher's name for it (key_names.h)
    return alias ? key_from_ini(alias) : sc;
}
// [XCDE] bind_keys_<input> = "F|Return" (both keys on one line, RecompLauncher's form; runtime/hle/bindings.c has the
// rules): false when a name can't be read or there are more than two keys, and the two-line form applies.
static bool keys_from_ini(const char *v, int *k1, int *k2) {
    int keys[2] = {0, 0}, n = 0;
    std::string s(v);
    size_t at = 0;
    while (at <= s.size()) {
        size_t bar = s.find('|', at);
        if (bar == std::string::npos) bar = s.size();
        std::string tok = s.substr(at, bar - at);
        at = bar + 1;
        size_t b = tok.find_first_not_of(" \t"), e = tok.find_last_not_of(" \t");
        if (b == std::string::npos) continue;
        tok = tok.substr(b, e - b + 1);
        int k = key_from_ini(tok.c_str());
        if ((!k && tok != "none") || n >= 2) return false;
        if (k) keys[n++] = k;
    }
    *k1 = keys[0];
    *k2 = keys[1];
    return true;
}

// [XCDE] Environment variables for the game (Diagnostics tab): NAME=VALUE lines in xcde_env.ini, applied to the game
// process when the launcher starts it (for example XCDE_RSC_PIXEL=1). A separate file because the in-game menu
// rewrites xcde.ini when the player applies settings (and xcde_ini_commit keeps old keys, so removals would survive).
enum { NENV = 32 };
struct EnvVar { char name[96]; char value[512]; };

struct Cfg {
    char gpu_uuid[33] = "";
    int vulkan_api = 0;
    bool fps_overlay = true, upscaler_auto = true;
    int fps_overlay_style = 0;  // GitHub #39: 0 detailed, 1 simple (xcde.ini fps_overlay_style)
    int fps_overlay_scale = 100, fps_overlay_pos = 0;  // GitHub #147: size in %, PERF_POS_* corner
    int gpu_index = -1;
    int quality_preset=0, dynamic_min_height=0, dynamic_max_height=0;
    unsigned effects_off=0;
    int gpu_profile = 0, gpu_gpl = -1;
    int occlusion = -1;     // [XCDE] -1 automatic (on), 0 off, 1 on (xcde.ini occlusion)
    int grass_lod = GRASS_DEFAULT;  // [XCDE] grass draw distance preset (xcde.ini grass_lod)
    int environment_draw_distance = 100;
    GraphicsOptions graphics = gfx_defaults();  // [XCDE] graphics options (xcde.ini keys in graphics_options.h)
    bool gpu_memory_budget = true, gpu_performance = false;
    bool fullscreen = false;
    int fullscreen_mode = FULLSCREEN_BORDERLESS;
    int display_index = -1;
    int aspect = ASPECT_UNLOCKED;
    int ui_scale = 100;     // GitHub #121: HUD size in % (50..100), runtime/ui_scale.h
    bool hud_screen_edges = false;  // Placement is edited in the in-game HUD Scaling menu.
    int win_w = 1280, win_h = 720;  // window size (xcde.ini "window = WxH"); preserves custom sizes
    int res = 0;            // index into k_res
    int upscaler = 1;       // 0 bilinear, 1 FSR 1, 2 FSR 3.1, 3 DLSS
    float sharpness = -1.0f;  // [XCDE] RCAS strength 0..1; < 0: each upscaler's default (xcde.ini upscale_sharpness)
    int uquality = 1;       // FSR 3 / DLSS: 0 native AA, 1 quality, 2 balanced, 3 performance, 4 ultra performance
    bool frame_gen = false;
    int antialias = AA_OFF;
    bool dof = true;        // the game's depth of field (T183)
    bool game_blur = false; // the game's own AA / temporal AA / motion blur (lib_nx.ini); off by default
    bool taa = false;       // the game's temporal AA alone (lib_nx.ini tmaa; false removes only it); off by default
    bool hdr_enabled = false;
    int hdr_tonemapper = 1;
    int hdr_gamma_percent = 120;
    int hdr_saturation_percent = 100;
    int hdr_peak_nits = 1000;
    int hdr_paper_white_nits = 350;
    int hdr_ui_nits = 250;
    bool vsync = true;      // FIFO presentation at 30 / 60 fps
    int cutscenes = 0;      // T224: 0 at the FPS setting, 1 at 30 (xcde.ini cutscenes = same | 30)
    bool cut_fg = false;    // T224: cutscenes at 30 + frame generation, gameplay without it (xcde.ini cutscenes = 30fg)
    bool party_switch = false;  // party mod: switch the controlled character (F2 / L2 + L1 / R1), runtime/hle/party.c
    int dpad_left_action = XCDE_DPAD_ACTION_NONE;   // [XCDE] GitHub #375: D-pad Left during exploration
    int dpad_right_action = XCDE_DPAD_ACTION_NONE;  // [XCDE] GitHub #375: D-pad Right during exploration
    bool quickstep_slot = false; // dedicated Quick Step gem slot (Monado II port), runtime/hle/quickstep_*.c
    bool save_slots_99 = true;   // 99 manual save slots (Monado II port), runtime/hle/expanded_saves.c; false = native
    float run_speed = 1.0f;     // GitHub #100: player movement multiplier (1, 1.5, 2), runtime/hle/party.c
    bool run_speed_combat_default = false; // GitHub #365: keep 1x movement speed during combat
    Settings cheats = {};       // [XCDE] Monado II cheats: only the cheat_* fields are used; the controls, keys and
                                // validation are the game's (runtime/cheats_options.h)
    bool show_fps = false;
    int fps = 30;           // target FPS (15..1000, 0 = unlimited)
    int fps_limiter = FPS_LIMITER_DEFAULT;  // [XCDE] default (game) or early (RTSS / MangoHud style)
    int bg_fps = 15;        // [XCDE] background FPS cap when unfocused: 0 = off, 15 (default), 30
    int volume = 100;
    int audio_channels = AUDIO_OUT_AUTO;  // [XCDE] AUDIO_OUT_*: auto / stereo / 5.1
    char audio_device[128] = "";  // [XCDE] SDL3 playback device name (empty = system default)
    bool mute_unfocused = false;  // [XCDE] mute audio when game window loses focus
    bool movie_audio = true;
    int lang = 0;           // index into k_langs
    int pad[NPAD];
    int key[NACT], key2[NACT];  // SDL_Scancode or mouse (MOUSE_BASE + ...)
    int mouse_look = 1;         // the mouse moves the camera: 0 no, 1 with the right button held, 2 always
    int mouse_sens = 50;
    int stick_deadzone = 0;     // % of the stick's travel read as centred (0: raw)
    bool mouse_invert = false;
    bool rumble = true;     // [XCDE] hand the game's controller vibration to SDL (xcde.ini rumble)
    int hotkey_menu = XCDE_KEY_F1;
    bool menu_pad_combo = true;
    int hotkey_party = XCDE_KEY_F2;
    int hotkey_screenshot = XCDE_KEY_F12;
    int hotkey_hud_config = XCDE_KEY_F3;
    int hotkey_hud = XCDE_KEY_F4;
    int ui_lang = 1;            // the launcher's own language: 0 Spanish, 1 English (xcde.ini launcher_lang)
    bool skip_launcher = false; // [XCDE] Skip launcher on next launch when game code is ready (xcde.ini skip_launcher)
    int icons = 0;              // button prompts: 0 auto (the connected controller, else the keyboard), 1 Switch, 2 Xbox, 3 PlayStation, 4 keyboard
    char game_dump[1024] = "";  // [XCDE] GitHub #259: chosen dump folder or .nup package (xcde.ini game_dump)
    bool gamebuild_in_dump = false;  // [XCDE] GitHub #259: store generated gamebuild/ in dump folder (or next to .nup/.nsp)
    EnvVar env[NENV] = {};      // [XCDE] environment variables for the game (xcde_env.ini)
    int nenv = 0;
};
// [XCDE] button prompt packs: romfs mods the player installs (GameBanana, CompC: "Xbox control layout" 694794,
// "PS5 DualSense control layout" 541180 - CC BY-NC-ND, so not shipped) in these folders; the launcher turns the one
// for the chosen / connected controller on (xcde.ini mod_<folder>) and keeps them out of the Mods tab.
// (keyboard: drawn by the game from the key bindings, runtime/services/kbicons.c - xcde.ini mod_icons_keyboard)
static const char *const k_icon_ini[] = {"auto", "switch", "xbox", "playstation", "keyboard"};
static const char *const k_icon_mod[] = {"icons_xbox", "icons_playstation"};
static bool is_icon_mod(const std::string &n) { return n == k_icon_mod[0] || n == k_icon_mod[1] || n == "icons_keyboard"; }
// 2 Xbox, 3 PlayStation, 4 keyboard (auto without a controller), else 1 (Switch)
static int icons_effective(int sel) {
    if (sel) return sel;
    int n = 0, t = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (ids && n > 0) t = SDL_GetGamepadTypeForID(ids[0]);
    SDL_free(ids);
    if (n <= 0) return 4;
    return t == SDL_GAMEPAD_TYPE_XBOX360 || t == SDL_GAMEPAD_TYPE_XBOXONE ? 2 :
           t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5 ? 3 : 1;
}
static const char *const k_ups_ini[] = {"bilinear", "fsr", "fsr3", "dlss", "fsr4lite"};
static const char *const k_uq_ini[] = {"native", "quality", "balanced", "performance", "ultra"};
static const char *const *const k_wins = xcde_window_size_names;  // [XCDE] runtime/window_size.h
static constexpr int k_nwins = XCDE_WINDOW_SIZE_COUNT;
static const char *const k_res_ini[] = {"match", "1", "1.5", "2", "3", "75%", "50%", "dynamic"};
static const char *const k_res_ui[] = {"Igual que la ventana (recomendado)", "1x - 720p (como Switch)", "1.5x - 1080p",
                                       "2x - 1440p", "3x - 2160p (4K)", "75% de la ventana", "50% de la ventana",
                                       "Dinámica (según rendimiento)"};
static const char *const k_lang_ini[] = {"auto", "en-US", "es", "fr", "de", "it", "ja", "ko", "zh-Hans", "zh-Hant"};
static const char *const k_lang_ui[] = {"Inglés (por defecto)", "Inglés", "Español", "Francés", "Alemán", "Italiano", "Japonés", "Coreano", "Chino simplificado", "Chino tradicional"};

static Cfg g;

// [XCDE] launcher language (xcde.ini launcher_lang = es | en): the Spanish text is the key, T() gives the English one.
static const char *const k_en[][2] = {
    {"A (acción, usar arte, aceptar)", "A (action, use art, confirm)"}, {"B (saltar, atrás)", "B (jump, back)"},
    {"X (menú principal)", "X (main menu)"}, {"Y (mapa)", "Y (map)"}, {"Pulsar stick izq.", "Left stick press"},
    {"Pulsar stick der.", "Right stick press"}, {"L (objetivo anterior)", "L (previous target)"},
    {"R (objetivo siguiente)", "R (next target)"}, {"ZL (cámara)", "ZL (camera)"}, {"ZR (comandos de combate)", "ZR (battle commands)"},
    {"+ (menú del sistema)", "+ (system menu)"}, {"Cruceta izquierda (arte)", "D-pad left (art)"}, {"Cruceta arriba", "D-pad up"},
    {"Cruceta derecha (arte)", "D-pad right (art)"}, {"Cruceta abajo", "D-pad down"}, {"Avanzar", "Forward"},
    {"Retroceder", "Back"}, {"Izquierda", "Left"}, {"Derecha", "Right"}, {"Cámara arriba", "Camera up"},
    {"Cámara abajo", "Camera down"}, {"Cámara izquierda", "Camera left"}, {"Cámara derecha", "Camera right"},
    {"Arte 1 (izquierda)", "Art 1 (left)"}, {"Arte 2", "Art 2"}, {"Arte 3", "Art 3"}, {"Arte 4 (junto al centro)", "Art 4 (next to centre)"},
    {"Arte 5 (junto al centro)", "Art 5 (next to centre)"}, {"Arte 6", "Art 6"}, {"Arte 7", "Art 7"}, {"Arte 8 (derecha)", "Art 8 (right)"},
    {"Arte de talento (centro)", "Talent art (centre)"}, {"Personaje de arriba", "Character above"}, {"Personaje de abajo", "Character below"},
    {"Ratón izq.", "Mouse left"}, {"Ratón central", "Mouse middle"}, {"Ratón der.", "Mouse right"}, {"Ratón lateral 1", "Mouse side 1"},
    {"Ratón lateral 2", "Mouse side 2"}, {"Rueda arriba", "Wheel up"}, {"Rueda abajo", "Wheel down"}, {"(ninguna)", "(none)"},
    {"Abajo (Xbox A / PS Cruz / Switch B)", "Bottom (Xbox A / PS Cross / Switch B)"},
    {"Derecha (Xbox B / PS Círculo / Switch A)", "Right (Xbox B / PS Circle / Switch A)"},
    {"Izquierda (Xbox X / PS Cuadrado / Switch Y)", "Left (Xbox X / PS Square / Switch Y)"},
    {"Arriba (Xbox Y / PS Triángulo / Switch X)", "Top (Xbox Y / PS Triangle / Switch X)"},
    {"Cruceta izquierda", "D-pad left"}, {"Cruceta derecha", "D-pad right"}, {"Paleta der. 1", "Right paddle 1"},
    {"Paleta izq. 1", "Left paddle 1"}, {"Paleta der. 2", "Right paddle 2"}, {"Paleta izq. 2", "Left paddle 2"},
    {"Igual que la ventana (recomendado)", "Match the window (recommended)"}, {"1x - 720p (como Switch)", "1x - 720p (like Switch)"},
    {"75% de la ventana", "75% of the window"}, {"50% de la ventana", "50% of the window"},
    {"Dinámica (según rendimiento)", "Dynamic (by performance)"},
    {"Inglés (por defecto)", "English (default)"}, {"Inglés", "English"}, {"Español", "Spanish"}, {"Francés", "French"},
    {"Alemán", "German"}, {"Italiano", "Italian"}, {"Japonés", "Japanese"}, {"Coreano", "Korean"},
    {"Chino simplificado", "Chinese (Simplified)"}, {"Chino tradicional", "Chinese (Traditional)"},
    {"Pantalla", "Display"}, {"Pantalla completa", "Fullscreen"}, {"Tamaño de la ventana", "Window size"},
    {"Resolución y escalado", "Resolution and scaling"}, {"Resolución interna", "Internal resolution"},
    {"El juego original renderiza a 720p. Más resolución = imagen más nítida y más carga para la GPU.",
     "The original game renders at 720p. More resolution = a sharper image and more GPU load."},
    {"Bilineal (suave)", "Bilinear (soft)"}, {"AMD FSR 1.0 (nítido)", "AMD FSR 1.0 (sharp)"},
    {"AMD FSR 3.1 (temporal, cualquier GPU)", "AMD FSR 3.1 (temporal, any GPU)"},
    {"NVIDIA DLSS (temporal, GPU RTX)", "NVIDIA DLSS (temporal, RTX GPU)"}, {"Escalado / antialiasing", "Upscaling / anti-aliasing"},
    {"FSR 1.0: escalado espacial, solo cuando la resolución interna es menor que la ventana.\n"
     "FSR 3.1 y DLSS: reconstrucción temporal - renderizan a menos resolución (según la calidad)\n"
     "y reconstruyen la imagen de la ventana con varios frames: más FPS y bordes sin dientes.\n"
     "Sustituyen al antialiasing temporal del juego. DLSS necesita una GPU NVIDIA RTX; si no\n"
     "está disponible se usa FSR 3.1.",
     "FSR 1.0: spatial upscaling, only when the internal resolution is below the window.\n"
     "FSR 3.1 and DLSS: temporal reconstruction - they render at a lower resolution (by quality)\n"
     "and rebuild the window's image from several frames: more FPS and smooth edges.\n"
     "They replace the game's temporal anti-aliasing. DLSS needs an NVIDIA RTX GPU; without\n"
     "one, FSR 3.1 is used."},
    {"Nativo (solo antialiasing: DLAA / FSR Native AA)", "Native (anti-aliasing only: DLAA / FSR Native AA)"},
    {"Calidad (67 %)", "Quality (67 %)"}, {"Equilibrado (59 %)", "Balanced (59 %)"}, {"Rendimiento (50 %)", "Performance (50 %)"},
    {"Ultra rendimiento (33 %)", "Ultra performance (33 %)"}, {"Calidad del escalado", "Upscaling quality"},
    {"Con FSR 3.1 o FSR 4, una escala fija (por ejemplo, 3x) define la resolución de salida.\n"
     "La calidad define el porcentaje de esa resolución que se renderiza.\n"
     "Con 'Igual que la ventana', la ventana define la salida (también para DLSS).",
     "With FSR 3.1 or FSR 4, a fixed scale (for example, 3x) sets the output resolution.\n"
     "Quality sets the percentage of that resolution to render.\n"
     "'Match the window' uses the window size as the output (also for DLSS)."},
    {"Generación de frames (FSR 3)", "Frame generation (FSR 3)"},
    {"Inserta un frame interpolado entre cada dos del juego en todo el juego: el doble de imágenes\n"
     "por segundo (p. ej. FPS 30 -> 60 en pantalla). La de AMD: funciona con FSR 3.1 y con DLSS.\n"
     "Añade algo de latencia. Se aplica al iniciar el juego.",
     "Inserts an interpolated frame between every two of the game's, everywhere: twice the images\n"
     "per second (e.g. 30 FPS -> 60 on screen). AMD's: works with FSR 3.1 and with DLSS.\n"
     "Adds some latency. Applied when the game starts."},
    {"Generación de frames solo en cinemáticas", "Frame generation in cutscenes only"},
    {"El juego va a tus FPS sin generación de frames; en las cinemáticas (donde el juego anima a\n"
     "los personajes a 30) baja a 30 parejos y la generación las lleva a 60 en pantalla.\n"
     "Pensado para jugar a 60 en un monitor de 60 Hz. Se aplica al iniciar el juego.",
     "The game runs at your FPS without frame generation; in cutscenes (where the game animates\n"
     "characters at 30) it drops to an even 30 and generation brings them to 60 on screen.\n"
     "Meant for playing at 60 on a 60 Hz monitor. Applied when the game starts."},
    {"Se aplica cuando la resolución interna es menor que la ventana.", "Applies when the internal resolution is below the window."},
    {"Calidad", "Quality"}, {"Antialiasing SMAA", "SMAA anti-aliasing"},
    {"Profundidad de campo (desenfoque del juego)", "Depth of field (the game's blur)"},
    {"El desenfoque de lo cercano y lo lejano que el juego aplica también en Switch.\n"
     "Desactivado: toda la escena nítida (y algo menos de trabajo para la GPU).",
     "The near / far blur the game also applies on Switch.\n"
     "Off: the whole scene sharp (and a bit less GPU work)."},
    {"Antialiasing y desenfoque de movimiento del juego", "The game's anti-aliasing and motion blur"},
    {"Antialiasing temporal (TAA) del juego", "The game's temporal anti-aliasing (TAA)"},
    {"Solo el TAA, sin tocar el desenfoque de movimiento ni el del pelo.\nDesactivado: quita el emborronado del TAA (combínalo con SMAA para los bordes).",
     "Only the TAA, leaving motion blur and hair blur alone.\nOff: removes the TAA smearing (combine with SMAA for the edges)."},
    {"El antialiasing temporal (TMAA), el desenfoque de movimiento y el del pelo que el juego\n"
     "aplica para los 720p de la Switch: a 1080p o más suavizan toda la imagen.\n"
     "Desactivado: imagen nítida (combínalo con SMAA para los bordes).",
     "The temporal anti-aliasing (TMAA), motion blur and hair blur the game applies for the\n"
     "Switch's 720p: at 1080p or more they soften the whole image.\n"
     "Off: a sharp image (combine it with SMAA for the edges)."},
    {"Mostrar FPS en la barra de título", "Show FPS in the title bar"}, {"Velocidad", "Speed"},
    {"30 (como en Switch)", "30 (like Switch)"}, {"Sin límite", "Unlímited"},
    {"Más de 30: la velocidad del mundo, el reloj y las escenas no cambian (probado a 60 y 120);\n"
     "la cámara queda un poco más lejos. El V-Sync forzado en el panel de NVIDIA / AMD o el límite\n"
     "de RivaTuner también limitan los FPS: déjalos en 'configuración de la aplicación' / 0.",
     "Above 30: world speed, the clock and scenes don't change (tested at 60 and 120);\n"
     "the camera sits a bit farther. V-Sync forced in the NVIDIA / AMD panel or a RivaTuner\n"
     "limit also cap the FPS: leave them on 'application setting' / 0."},
    {"V-Sync (con 30 / 60 FPS)", "V-Sync (at 30 / 60 FPS)"},
    {"Cada imagen se muestra exactamente una vez, sincronizada con la pantalla: movimiento\n"
     "fluido (sin imágenes repetidas o saltadas). Con más de 60 FPS o sin límite no se aplica.",
     "Each image is shown exactly once, in sync with the display: smooth motion\n"
     "(no repeated or skipped images). Not applied above 60 FPS or unlimited."},
    {"Como el resto del juego", "Like the rest of the game"}, {"30 estables (como en Switch)", "Steady 30 (like Switch)"},
    {"Cinemáticas", "Cutscenes"},
    {"Como el resto del juego: las cinemáticas en tiempo real se animan suavemente a tus FPS.\n"
     "30 estables: las cinemáticas van a 30 parejos como en Switch (con V-Sync en un monitor\n"
     "de 60 Hz cada imagen dura exactamente dos refrescos).\n"
     "Con 'Generación de frames solo en cinemáticas' también van a 30, con generación encima.",
     "Like the rest of the game: in-engine cutscenes animate smoothly at your FPS setting.\n"
     "Steady 30: cutscenes run at an even 30 like on Switch (with V-Sync on a 60 Hz monitor\n"
     "each image lasts exactly two refreshes).\n"
     "With 'Frame generation in cutscenes only' they also run at 30, with generation on top."},
    {"Pulsa %s para \"%s\"... (%d s, Supr = ninguna)", "Press %s for \"%s\"... (%d s, Del = none)"},
    {"un botón del mando", "a controller button"}, {"una tecla o un botón del ratón", "a key or a mouse button"},
    {"Haz clic en una asignación y pulsa la tecla, botón del ratón o del mando nuevo. Si ya estaba en uso, se intercambian.",
     "Click a binding and press the new key, mouse button or controller button. If it was in use, they swap."},
    {"Restaurar teclado", "Reset keyboard"}, {"Restaurar mando", "Reset controller"},
    {"   Mando conectado: %s", "   Controller connected: %s"}, {"   (ningún mando detectado)", "   (no controller detected)"},
    {"Cambiar de personaje como en Xenoblade 3 (mantén L2 y pulsa L1 / R1: el de arriba / abajo; F2)",
     "Switch characters like in Xenoblade 3 (hold L2 and press L1 / R1: the one above / below; F2)"},
    {"Pasa el control al siguiente miembro del grupo, en el campo y en combate. Cada uno se queda\n"
     "donde está y conserva sus recargas de artes; el anterior pasa a la IA. No funciona en menús ni\n"
     "escenas, y en combate salta a los miembros caídos.",
     "Hands control to the next party member, in the field and in battle. Each stays where it is\n"
     "and keeps its art cooldowns; the previous one goes to the AI. Not in menus or scenes,\n"
     "and in battle it skips downed members."},
    {"Ranura de gema Paso Veloz dedicada (Cambiar equipo, a la derecha de las botas)",
     "Dedicated Quick Step gem slot (Change Equipment, right of the boots)"},
    {"Cada personaje tiene una ranura extra solo para una gema Paso Veloz que ya tengas.\n"
     "Se guarda con cada partida (en una carpeta oculta junto a la partida). Actívalo antes de jugar.",
     "Each character gets an extra slot just for a Quick Step gem you already own.\n"
     "It is saved with each save file (in a hidden folder beside it). Turn it on before playing."},
    {"Automático (dinámico: mando / teclado)", "Automatic (dynamic: controller / keyboard)"},
    {"Teclado (las teclas asignadas)", "Keyboard (the bound keys)"}, {"Iconos de botones", "Button icons"},
    {"Falta el pack: descarga \"%s\" de GameBanana y pon su carpeta romfs en mods\\%s",
     "Pack missing: download \"%s\" from GameBanana and put its romfs folder in mods\\%s"},
    {"Automático cambia los iconos al instante al alternar entre mando y teclado/ratón.\n"
     "Switch, Xbox, PlayStation y Teclado se generan integrados (los packs en mods/icons_* siguen teniendo prioridad).",
     "Automatic switches icons live whenever you alternate between controller and keyboard/mouse.\n"
     "Switch, Xbox, PlayStation and Keyboard prompts are built in (custom packs in mods/icons_* still take priority)."},
    {"Manteniendo el botón derecho", "Holding the right button"}, {"Siempre", "Always"},
    {"Cámara con el ratón", "Mouse camera"},
    {"Siempre: el ratón mueve la cámara directamente y el cursor queda oculto dentro del juego.\n"
     "F1 (menú) o Alt+Tab lo liberan; al mover el ratón sobre el juego vuelve a capturarse.",
     "Always: the mouse moves the camera directly and the cursor is hidden in the game.\n"
     "F1 (menu) or Alt+Tab release it; moving the mouse over the game captures it again."},
    {"Sensibilidad", "Sensitivity"}, {"Invertir eje Y", "Invert Y axis"}, {"Zona muerta de los sticks (%)", "Stick dead zone (%)"},
    {"Para un mando con drift (el personaje o la cámara se mueven solos): esa parte del recorrido\n"
     "del stick cuenta como centrada. 0 = sin cambios (el juego ya tiene la suya).",
     "For a controller with drift (the character or camera move by themselves): that part of the\n"
     "stick's travel counts as centred. 0 = unchanged (the game has its own)."},
    {"Artes 1-8 y talento: en combate seleccionan el arte de ese hueco de la paleta y lo usan.",
     "Arts 1-8 and talent: in battle they select the art in that palette slot and use it."},
    {"Acción (botón de Switch)", "Action (Switch button)"}, {"Tecla", "Key"}, {"Tecla 2", "Key 2"}, {"Mando", "Controller"},
    {"(stick del mando)", "(controller stick)"}, {"(cruceta + A)", "(d-pad + A)"},
    {"Pon cada mod en su carpeta: mods\\<nombre>\\romfs\\... (la misma estructura que en Ryujinx / yuzu). "
     "Sus archivos reemplazan o añaden archivos del juego. Se aplican en orden alfabético: si dos mods "
     "cambian el mismo archivo, gana el último. Los mods de código (exefs, parches .pchtxt / IPS) no "
     "funcionan en esta versión recompilada.",
     "Put each mod in its own folder: mods\\<name>\\romfs\\... (the same layout as Ryujinx / yuzu). "
     "Its files replace or add game files. They apply in alphabetical order: if two mods change the "
     "same file, the last one wins. Code mods (exefs, .pchtxt / IPS patches) don't work in this "
     "recompiled version."},
    {"Abrir carpeta de mods", "Open mods folder"}, {"Actualizar lista", "Refresh list"}, {"No hay mods instalados.", "No mods installed."},
    {"Volumen", "Volume"}, {"Salida de audio", "Audio output"},
    {"Automático (5.1 si es compatible)", "Auto (5.1 if supported)"},
    {"Estéreo (2.0)", "Stereo (2.0)"}, {"Envolvente 5.1", "Surround 5.1"},
    {"Sonido de los vídeos", "Video sound"}, {"Idioma del juego", "Game language"}, {"Idioma", "Language"},
    {"Textos del juego. Solo los idiomas que incluya tu copia; si uno falla, vuelve a Inglés.",
     "The game's text. Only the languages your copy includes; if one fails, it goes back to English."},
    {"Recompilación nativa para PC · configuración", "Native PC recompilation · settings"},
    {"Gráficos", "Graphics"}, {"Controles", "Controls"}, {"Audio e idioma", "Audio and language"},
    {"Faltan los archivos del juego en targets/ (exefs y romfs de tu copia).", "The game files are missing in targets/ (exefs and romfs of your copy)."},
    {"Falta %s (compila el juego primero).", "%s is missing (build the game first)."},
    {"Listo. Guardado: save/   Ajustes: xcde.ini", "Ready. Saves: save/   Settings: xcde.ini"},
    {"Listo. La primera vez, JUGAR prepara los shaders antes (unos minutos)", "Ready. The first time, PLAY prepares the shaders first (a few minutes)"},
    {"Omitir", "Skip"}, {"Detener", "Stop"},
    {"Paso final: pipelines completos %llu de %llu (puedes pulsar Omitir: el juego los compila al jugar)",
     "Final pass: whole pipelines %llu of %llu (you can press Skip: the game compiles them while playing)"},
    {"Precompilación detenida (se puede seguir otro día: lo ya hecho se conserva)", "Precompilation stopped (it can go on another day: what's done is kept)"},
    {"JUGAR", "PLAY"}, {"Precompilar shaders", "Precompile shaders"},
    {"Traduce y compila todos los shaders del juego por adelantado, para que la primera visita\n"
     "a una zona no se detenga a compilarlos. Solo hace falta una vez (o tras actualizar el juego).",
     "Translates and compiles all of the game's shaders ahead of time, so the first visit to an\n"
     "area doesn't stop to compile them. Only needed once (or after updating the game)."},
    {"Guardar ajustes", "Save settings"}, {"Ajustes guardados en xcde.ini", "Settings saved to xcde.ini"},
    {"No se pudo escribir xcde.ini", "Could not write xcde.ini"}, {"Crear reporte", "Create report"},
    {"Junta en un .zip los logs de las dos últimas partidas, los ajustes (xcde.ini / xcde_env.ini)\n"
     "y el último informe de cierre inesperado (sin partidas guardadas ni archivos del juego), para adjuntarlo a un reporte.",
     "Puts in a .zip the logs of the last two sessions, the settings (xcde.ini / xcde_env.ini)\n"
     "and the latest crash report (no saves or game files), to attach to a bug report."},
    {"AMD FSR 4 Lite (temporal, nativo)", "AMD FSR 4 Lite (temporal, native)"},
    {"Salir", "Quit"}, {"No se pudo iniciar el juego (error ", "Could not start the game (error "},
    {"Juego iniciado. Registro: build/last_game.log", "Game started. Log: build/last_game.log"},
    {"No se pudo iniciar la precompilación (error ", "Could not start the precompilation (error "},
    {"Buscando shaders en los archivos del juego...", "Looking for shaders in the game files..."},
    {"Preparando shaders antes de la primera partida (solo esta vez)", "Preparing shaders before the first game (only this time)"},
    {"Precompilando shaders", "Precompiling shaders"}, {"Variantes conocidas (semilla)…", "Known variants (seed)…"},
    {"Archivos %llu de %llu · programas de shaders listos %llu de %llu", "Files %llu of %llu · shader programs ready %llu of %llu"},
    // [XCDE] T281: the precompile's four passes, its overall bar and its remaining time
    {"Fase %d de 4 · %s · %llu de %llu · quedan ~%d min", "Pass %d of 4 · %s · %llu of %llu · ~%d min left"},
    {"Buscando shaders en los archivos del juego", "Scanning the game files for shaders"},
    {"Compilando los programas de shaders", "Building the shader programs"},
    {"Variantes conocidas (semilla)", "Known variants (seed)"},
    {"Pipelines completos (optimizados)", "Whole optimized pipelines"},
    {"Los trabajos que fallaron se reintentarán en esta pasada (lista de fallidos borrada)", "The jobs that failed are retried in this pass (failed list cleared)"},
    {"El controlador gráfico falló en un shader: se salta y se sigue (intento ", "The graphics driver failed on a shader: it is skipped (attempt "},
    {"Shaders precompilados", "Shaders precompiled"},
    {"No se pudo verificar la caché de shaders. JUGAR reintenta; el juego puede compilarlos según los necesita.",
     "Could not verify the shader cache. PLAY retries; the game can compile shaders as it reaches them."},
    {"No se pudieron leer los archivos del juego; se omitió la precompilación de shaders.",
     "The game files could not be read, so shader precompilation was skipped."},
    {"La persistencia de SPIR-V está desactivada (LARECOMP_VK_NO_SPIRV_CACHE): la precompilación no se aplica y el juego compila los shaders al jugar.",
     "SPIR-V persistence is disabled (LARECOMP_VK_NO_SPIRV_CACHE): precompilation does not apply and the game compiles shaders while you play."},
    {"La precompilación falló (registro: build/last_precompile.log)", "Precompilation failed (log: build/last_precompile.log)"},
    {"No hay nada que reportar todavía (ni logs ni xcde.ini)", "Nothing to report yet (no logs or xcde.ini)"},
    {"No se pudo crear el reporte (falta tar.exe de Windows)", "Could not create the report (Windows' tar.exe is missing)"},
    {"No se pudo crear el reporte", "Could not create the report"}, {"Reporte creado: ", "Report created: "},
    {" (adjúntalo al reportar el problema)", " (attach it to the bug report)"},
    {"Velocidad al correr", "Run speed"}, {"Normal (x1)", "Normal (x1)"}, {"Rápida (x1.5)", "Fast (x1.5)"},
    {"Muy rápida (x2)", "Very fast (x2)"},
    {"Multiplica la velocidad del personaje controlado (también en combate). El juego sigue\n"
     "resolviendo el suelo y las colisiones; las animaciones mantienen su ritmo original.\n"
     "También se puede cambiar dentro del juego, en el menú, pestaña Trucos.",
     "Multiplies the controlled character's movement speed (in battle too). The game still\n"
     "resolves the ground and collisions; animations keep their original timing.\n"
     "It can also be changed in the game, in the menu's Cheats tab."},
    {"Vibración del mando", "Gamepad vibration"},
    {"Activa el motor del mando cuando el juego manda vibración (por ejemplo en combate).\n"
     "También se puede cambiar dentro del juego, en el menú, pestaña Controles.",
     "Turns on the controller's motor when the game sends vibration (for example in battle).\n"
     "It can also be changed in the game, in the menu's Controls tab."},
    {"Desactiva el culling por oclusión si desaparece el suelo o algún objeto con tu GPU/controlador.\n"
     "Automático: activado.",
     "Turn occlusion culling off if the floor or objects disappear on your GPU/driver.\n"
     "Automatic: on."},
    {"Idioma del launcher", "Launcher language"},
    {"Variables de entorno", "Environment variables"},
    {"Se pasan al juego al iniciar. Ejemplo: XCDE_RSC_PIXEL=1 (se aplica la próxima vez que pulses JUGAR).",
     "Passed to the game when it starts. Example: XCDE_RSC_PIXEL=1 (applied the next time you press PLAY)."},
    {"Se guardan en xcde_env.ini (también puedes editarlas ahí).", "Saved in xcde_env.ini (you can also edit them there)."},
    {"Añadir variable", "Add variable"}, {"Nombre", "Name"}, {"Valor", "Value"}, {"Quitar", "Remove"},
    {"No hay variables de entorno.", "No environment variables."},
    {"Nombre no válido: usa letras, números y _ (sin empezar por un número).",
     "Invalid name: use letters, digits and _ (not starting with a digit)."},
    {"No se pudieron guardar los ajustes", "Could not save the settings"},
    {"Partidas guardadas", "Save files"},
    {"99 ranuras de guardado manuales (además del autoguardado)", "99 manual save slots (plus the autosave)"},
    {"El juego muestra cuatro tarjetas y permite 99 partidas manuales. Desactivado, vuelve a\n"
     "sus 3 ranuras manuales nativas más el autoguardado.\n"
     "Se aplica al iniciar el juego. Las partidas de las ranuras 04-99 siguen en save/, pero\n"
     "no se listan hasta volver a activarlo.",
     "The game shows four cards and allows 99 manual saves. Off, it goes back to\n"
     "its native 3 manual slots plus the autosave.\n"
     "Applies when the game starts. Saves in slots 04-99 stay in save/ but\n"
     "are not listed until it is turned back on."},
};
static const char *T(const char *es) {
    if (g.ui_lang != 1) return es;
    for (const auto &e : k_en) if (!strcmp(e[0], es)) return e[1];
    return es;
}
// (combo lists: each element through T)
struct TList { const char *p[48]; };
static TList TL(const char *const *a, int n) { TList t{}; for (int i = 0; i < n && i < 48; i++) t.p[i] = T(a[i]); return t; }
static std::string g_root;  // repository root (where targets/, build/, xcde.ini live)

static std::string path(const char *rel) { return g_root + "/" + rel; }
static bool exists(const char *rel) {
    SDL_PathInfo pi;
    return SDL_GetPathInfo(path(rel).c_str(), &pi);
}
// The game executable: the one beside this launcher first (CMake writes both to the same folder, also with
// -DMONADO_OUT_DIR; the AppImage has both in usr/bin), else GAME_EXE under the root (build/xcde.exe on Windows,
// build/linux/monado on Linux, which AppRun links into the data folder).
static std::string g_exe_dir;  // (the launcher's own folder)
static std::string game_exe() {
    SDL_PathInfo pi;
    if (!g_exe_dir.empty()) {
        std::string beside = g_exe_dir + "/" + GAME_EXE_NAME;
        if (SDL_GetPathInfo(beside.c_str(), &pi) && pi.type == SDL_PATHTYPE_FILE) return beside;
    }
    return path(GAME_EXE);
}
static bool have_game_exe() {
    SDL_PathInfo pi;
    return SDL_GetPathInfo(game_exe().c_str(), &pi);
}
#ifndef _WIN32
// [XCDE] T-LINUX: start args[0] in g_root with stdout/stderr in log (truncated), in its own process group; 0 = failed.
static pid_t spawn_logged(const std::vector<std::string> &args, const std::string &log, bool background) {
    std::vector<char *> av;
    for (const std::string &a : args) av.push_back(const_cast<char *>(a.c_str()));
    av.push_back(NULL);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addchdir_np(&fa, g_root.c_str());
    if (!log.empty()) {
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
    }
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    pid_t pid = 0;
    int err = posix_spawnp(&pid, av[0], &fa, &at, av.data(), environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    if (err) { errno = err; return 0; }
    if (background) setpriority(PRIO_PROCESS, (id_t)pid, 10);
    return pid;
}
static void open_folder(const std::string &dir) {
    std::string url = "file://" + dir;
    if (!SDL_OpenURL(url.c_str())) spawn_logged({"xdg-open", dir}, "", false);
}
#endif
struct Mod { std::string name; bool on = true; bool present = true; };
static std::vector<Mod> g_mods;  // (mods tab; xcde.ini mod_<name>)
static std::vector<std::string> g_mod_order;

static int find(const char *const *list, int n, const char *v) {
    for (int i = 0; i < n; i++) if (!strcmp(list[i], v)) return i;
    return -1;
}

// [XCDE] game environment (Diagnostics tab). Only conventional names are passed to the OS: letters, digits and '_',
// not starting with a digit (Windows and POSIX both reject/ignore '=' and other separators).
static const char *const k_env_file = "xcde_env.ini";
static bool env_name_valid(const char *s) {
    if (!s || !*s || !(isalpha((unsigned char)*s) || *s == '_')) return false;
    for (s++; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '_')) return false;
    return true;
}
// Windows environment names are case-insensitive; POSIX names are not. Keep one original per name on both hosts.
static bool env_name_equal(const char *a, const char *b) {
#ifdef _WIN32
    return _stricmp(a, b) == 0;
#else
    return strcmp(a, b) == 0;
#endif
}
struct AppliedEnv { std::string name; bool was_set = false; std::string value; };
static std::vector<AppliedEnv> g_applied_env;
static const EnvVar *env_wanted(const char *name) {
    const EnvVar *wanted = nullptr;
    for (int i = 0; i < g.nenv; i++)
        if (env_name_valid(g.env[i].name) && env_name_equal(g.env[i].name, name)) wanted = &g.env[i];
    return wanted;  // (the last duplicate row wins, as when the rows are applied)
}
static AppliedEnv *env_applied(const char *name) {
    for (AppliedEnv &applied : g_applied_env) if (env_name_equal(applied.name.c_str(), name)) return &applied;
    return nullptr;
}
static void apply_env() {
    // A removed (or renamed) row must not leave its override in this process: later status probes and the game inherit
    // the launcher's environment. Restore the value from before the first apply, including a value that was empty.
    for (size_t i = 0; i < g_applied_env.size();) {
        AppliedEnv &applied = g_applied_env[i];
        if (env_wanted(applied.name.c_str())) { i++; continue; }
        if (applied.was_set) env_set_u8(applied.name.c_str(), applied.value);
        else env_unset_u8(applied.name.c_str());
        g_applied_env.erase(g_applied_env.begin() + i);
    }
    for (int i = 0; i < g.nenv; i++) {
        const char *name = g.env[i].name;
        if (!env_name_valid(name)) continue;
        AppliedEnv *applied = env_applied(name);
        if (!applied) {
            AppliedEnv original;
            original.name = name;
            original.was_set = env_get_u8(name, original.value);
            g_applied_env.push_back(original);
            applied = &g_applied_env.back();
        }
        env_set_u8(name, g.env[i].value);
    }
}
static void load_env() {
    g.nenv = 0;
    FILE *f = xcde_utf8_fopen(path(k_env_file).c_str(), "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f) && g.nenv < NENV) {
        char *s = line;
        if (strlen(s) >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) s += 3;  // (a UTF-8 BOM: the file was saved from Notepad)
        char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s || *s == '#' || *s == ';') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *name = s, *value = eq + 1;
        for (char *n = name + strlen(name); n > name && (n[-1] == ' ' || n[-1] == '\t'); ) *--n = 0;
        while (*value == ' ' || *value == '\t') value++;
        if (!env_name_valid(name) || strlen(name) >= sizeof g.env[0].name) continue;
        snprintf(g.env[g.nenv].name, sizeof g.env[0].name, "%s", name);
        snprintf(g.env[g.nenv].value, sizeof g.env[0].value, "%s", value);
        g.nenv++;
    }
    fclose(f);
}
static bool save_env() {
    std::string p = path(k_env_file);
    char tmp[1200];
    FILE *f = xcde_ini_begin(p.c_str(), tmp, sizeof tmp);
    if (!f) return false;
    fprintf(f, "# Monado environment variables (written by the launcher)\n");
    fprintf(f, "# NAME=VALUE lines; passed to the game when it starts (Diagnostics tab)\n");
    for (int i = 0; i < g.nenv; i++)
        if (env_name_valid(g.env[i].name)) fprintf(f, "%s=%s\n", g.env[i].name, g.env[i].value);
    bool ok = !ferror(f) && fflush(f) == 0;
    if (fclose(f) != 0) ok = false;
    if (ok) ok = xcde_atomic_replace(tmp, p.c_str()) != 0;
    if (!ok) xcde_utf8_remove(tmp);
    return ok;
}
// blank rows are editing space only: drop them when saving / applying / playing (they are never written to the file)
static void env_prune() {
    int n = 0;
    for (int i = 0; i < g.nenv; i++) {
        if (!g.env[i].name[0]) continue;
        if (n != i) g.env[n] = g.env[i];
        n++;
    }
    g.nenv = n;
}

static void load() {
    g.nenv = 0;
    load_env();
    // [XCDE] Monado II cheats: off, every multiplier at 1.00x (0 % would mean no damage / no awards once one is turned on)
    g.cheats = {};
    g.cheats.cheat_damage_dealt_percent = g.cheats.cheat_damage_received_percent = g.cheats.cheat_exp_percent =
        g.cheats.cheat_ap_percent = g.cheats.cheat_sp_percent = g.cheats.cheat_gold_percent =
        g.cheats.cheat_enemy_health_percent = g.cheats.cheat_quest_material_drops_percent =
        g.cheats.cheat_party_affinity_percent = 100;
    for (int i = 0; i < NPAD; i++) g.pad[i] = k_def_pad[i];
    for (int i = 0; i < NACT; i++) g.key[i] = k_def_key[i], g.key2[i] = k_def_key2[i];
    FILE *f = xcde_utf8_fopen(path("xcde.ini").c_str(), "r");
    if (!f) return;
    int layout = 1;  // (bind_layout: an older file's keyboard lines are the old layout - the new defaults replace them)
    bool joined[NACT] = {};  // (inputs set by a bind_keys_ line)
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        if (strlen(k) >= 3 && !memcmp(k, "\xEF\xBB\xBF", 3)) k += 3;  // (a UTF-8 BOM: the file was saved from Notepad)
        while (*k == ' ' || *k == '\t') k++;
        for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        while (*v == ' ' || *v == '\t') v++;
        for (char *e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;
        int i;
        if (!strcmp(k, "fullscreen")) g.fullscreen = atoi(v) != 0;
        else if (!strcmp(k, "fullscreen_mode")) g.fullscreen_mode = !strcmp(v, "exclusive") ? FULLSCREEN_EXCLUSIVE : FULLSCREEN_BORDERLESS;
        else if (!strcmp(k, "display_index")) g.display_index = std::clamp(atoi(v), -1, 15);
        else if (!strcmp(k, "aspect")) g.aspect = !strcmp(v, "original") ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
        else if (!strcmp(k, "hud_screen_edges")) g.hud_screen_edges = !strcmp(v, "1");
        else if (!strcmp(k, "ui_scale")) g.ui_scale = ui_scale_percent(atoi(v));
        else if (!strcmp(k, "window")) {
            int w, h;
            if (xcde_window_size_parse(v, &w, &h)) {
                g.win_w = w < 320 ? 320 : w;
                g.win_h = h < 180 ? 180 : h;
            }
        }
        else if (!strcmp(k, "resolution") && (i = find(k_res_ini, 8, v)) >= 0) g.res = i;
        else if (!strcmp(k, "upscaler")) { g.upscaler_auto = !strcmp(v, "auto"); g.upscaler = !strcmp(v, "fsr") || g.upscaler_auto ? 1 : !strcmp(v, "fsr3") ? 2 : !strcmp(v, "dlss") ? 3 : !strcmp(v, "fsr4lite") ? 4 : 0; }
        else if (!strcmp(k, "upscale_quality") && (i = find(k_uq_ini, 5, v)) >= 0) g.uquality = i;
        else if (!strcmp(k, "upscale_sharpness")) {
            float x = strcmp(v, "default") ? (float)atof(v) : -1.0f;
            g.sharpness = x < 0.0f ? -1.0f : x > 1.0f ? 1.0f : x;
        }
        else if (!strcmp(k, "frame_gen")) g.frame_gen = atoi(v) != 0;
        else if (!strcmp(k, "antialias")) g.antialias = xcde_aa_parse(v);
        else if (!strcmp(k, "depth_of_field")) g.dof = atoi(v) != 0;
        else if (!strcmp(k, "game_blur")) g.game_blur = atoi(v) != 0;
        else if (!strcmp(k, "taa")) g.taa = atoi(v) != 0;
        else if (!strcmp(k, "hdr_enabled")) g.hdr_enabled = atoi(v) != 0;
        else if (!strcmp(k, "hdr_tonemapper")) g.hdr_tonemapper = atoi(v);
        else if (!strcmp(k, "hdr_gamma_percent")) g.hdr_gamma_percent = atoi(v);
        else if (!strcmp(k, "hdr_saturation_percent")) g.hdr_saturation_percent = atoi(v);
        else if (!strcmp(k, "hdr_peak_nits")) g.hdr_peak_nits = atoi(v);
        else if (!strcmp(k, "hdr_paper_white_nits")) g.hdr_paper_white_nits = atoi(v);
        else if (!strcmp(k, "hdr_ui_nits")) g.hdr_ui_nits = atoi(v);
        else if (!strcmp(k, "vsync")) g.vsync = atoi(v) != 0;
        else if (!strcmp(k, "cutscenes")) { g.cutscenes = !strcmp(v, "30") || !strcmp(v, "30fg") ? 1 : 0; g.cut_fg = !strcmp(v, "30fg"); }
        else if (!strcmp(k, "party_switch")) g.party_switch = atoi(v) != 0;
        else if (!strcmp(k, "dpad_left_action")) g.dpad_left_action = xcde_dpad_action_parse(v);    // [XCDE] GitHub #375
        else if (!strcmp(k, "dpad_right_action")) g.dpad_right_action = xcde_dpad_action_parse(v);  // [XCDE] GitHub #375
        else if (!strcmp(k, "quickstep_slot")) g.quickstep_slot = !strcmp(v, "1") || !strcmp(v, "true");
        else if (!strcmp(k, "save_slots_99")) g.save_slots_99 = !strcmp(v, "1") || !strcmp(v, "true");
        else if (!strcmp(k, "run_speed")) { float x = (float)atof(v); g.run_speed = x < 1.0f ? 1.0f : x > 2.0f ? 2.0f : x; }
        else if (!strcmp(k, "run_speed_combat_default")) g.run_speed_combat_default = xcde_cheat_enabled(v);  // [XCDE] GitHub #365
        // [XCDE] Monado II cheats: the same keys and value rules as the game (runtime/host/settings_ini.c)
#define LOAD_CHEAT(name, minimum) \
        else if (!strcmp(k, "cheat_" #name)) g.cheats.cheat_##name = xcde_cheat_enabled(v); \
        else if (!strcmp(k, "cheat_" #name "_percent")) g.cheats.cheat_##name##_percent = xcde_cheat_percent(v, minimum);
        XCDE_CHEAT_MULTIPLIERS(LOAD_CHEAT)
#undef LOAD_CHEAT
        else if (!strcmp(k, "cheat_no_fall_damage")) g.cheats.cheat_no_fall_damage = xcde_cheat_enabled(v);
        else if (!strcmp(k, "cheat_high_jump")) g.cheats.cheat_high_jump = xcde_cheat_enabled(v);  // [XCDE] T276
        else if (!strcmp(k, "camera_follow_jump")) g.cheats.camera_follow_jump = xcde_cheat_enabled(v);  // [XCDE] T276: camera follows jumps
        else if (!strcmp(k, "auto_loot_enemy_drops")) g.cheats.auto_loot_enemy_drops = xcde_cheat_enabled(v);  // [XCDE] GH-368
        else if (!strcmp(k, "suppress_loot_notifications")) g.cheats.suppress_loot_notifications = xcde_cheat_enabled(v);  // [XCDE] GH-368
        else if (!strcmp(k, "overflow_inventory_stash")) g.cheats.overflow_inventory_stash = xcde_cheat_enabled(v);  // [XCDE] GH-379
        else if (!strcmp(k, "show_fps")) g.show_fps = atoi(v) != 0;
        else if (!strcmp(k, "vulkan_api")) g.vulkan_api = !strcmp(v, "1.2") ? 12 : !strcmp(v, "1.3") ? 13 : !strcmp(v, "1.4") ? 14 : 0;
        else if (!strcmp(k, "fps_overlay")) g.fps_overlay = atoi(v) != 0;
        else if (!strcmp(k, "fps_overlay_style")) g.fps_overlay_style = !strcmp(v, "simple") ? 1 : 0;
        else if (!strcmp(k, "fps_overlay_scale")) g.fps_overlay_scale = perf_overlay_scale_percent(atoi(v));
        else if (!strcmp(k, "fps_overlay_position")) g.fps_overlay_pos = perf_overlay_pos_parse(v);
        else if (!strcmp(k, "gpu_uuid")) snprintf(g.gpu_uuid, sizeof g.gpu_uuid, "%s", v);
        else if (!strcmp(k, "gpu_index")) g.gpu_index = std::clamp(atoi(v), -1, 255);
        else if (!strcmp(k, "gpu_profile")) g.gpu_profile = !strcmp(v, "compatibility");
        else if (!strcmp(k, "gpu_gpl")) g.gpu_gpl = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -1;
        else if (!strcmp(k, "gpu_memory_budget")) g.gpu_memory_budget = atoi(v) != 0;
        else if (!strcmp(k, "occlusion")) g.occlusion = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -1;
        else if (!strcmp(k, "environment_draw_distance")) g.environment_draw_distance = xcde_environment_distance_parse(v);
        else if (!strcmp(k, "grass_lod")) g.grass_lod = grass_lod_parse(v);
        else if (!strcmp(k, "rumble")) g.rumble = atoi(v) != 0;
        else if (gfx_load_key(&g.graphics, k, v)) {}  // [XCDE]
        else if (!strcmp(k, "gpu_preset")) { g.quality_preset=xcde_quality_parse(v); g.gpu_performance=xcde_quality_is_performance(g.quality_preset); }
        else if (!strcmp(k, "low_memory")) g.gpu_performance=atoi(v)!=0;
        else if (!strcmp(k, "dynamic_min_height")) g.dynamic_min_height=std::clamp(atoi(v),0,4320);
        else if (!strcmp(k, "dynamic_max_height")) g.dynamic_max_height=std::clamp(atoi(v),0,4320);
        else if (!strcmp(k, "effects_off")) g.effects_off=(unsigned)strtoul(v,nullptr,10)&31u;
        else if (!strcmp(k, "fps")) g.fps = xcde_fps_parse(v);
        else if (!strcmp(k, "fps_limiter")) g.fps_limiter = xcde_fps_limiter_parse(v);
        else if (!strcmp(k, "bg_fps")) { int b = atoi(v); g.bg_fps = (b == 15 || b == 30) ? b : 0; }
        else if (!strcmp(k, "volume")) g.volume = atoi(v);
        else if (!strcmp(k, "audio_channels")) g.audio_channels = audio_out_parse(v);
        else if (!strcmp(k, "audio_device")) snprintf(g.audio_device, sizeof g.audio_device, "%s", v);
        else if (!strcmp(k, "mute_unfocused")) g.mute_unfocused = atoi(v) != 0;
        else if (!strcmp(k, "hotkey_menu")) g.hotkey_menu = xcde_hotkey_parse(v, XCDE_KEY_F1, false);
        else if (!strcmp(k, "menu_pad_combo")) g.menu_pad_combo = atoi(v) != 0;
        else if (!strcmp(k, "hotkey_party")) g.hotkey_party = xcde_hotkey_parse(v, XCDE_KEY_F2, true);
        else if (!strcmp(k, "hotkey_screenshot")) g.hotkey_screenshot = xcde_hotkey_parse(v, XCDE_KEY_F12, true);
        else if (!strcmp(k, "hotkey_hud_config")) g.hotkey_hud_config = xcde_hotkey_parse(v, XCDE_KEY_F3, true);
        else if (!strcmp(k, "hotkey_hud")) g.hotkey_hud = xcde_hotkey_parse(v, XCDE_KEY_F4, true);
        else if (!strcmp(k, "movie_audio")) g.movie_audio = atoi(v) != 0;
        else if (!strcmp(k, "language") && (i = find(k_lang_ini, 10, v)) >= 0) g.lang = i;
        else if (!strcmp(k, "mod_order")) {
            g_mod_order.clear();
            const char *p = v;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == ',') p++;
                if (!*p) break;
                const char *st = p;
                while (*p && *p != ',') p++;
                const char *en_ = p;
                while (en_ > st && (en_[-1] == ' ' || en_[-1] == '\t')) en_--;
                if (en_ > st) g_mod_order.emplace_back(st, (size_t)(en_ - st));
            }
        }
        else if (!strncmp(k, "mod_", 4)) g_mods.push_back(Mod{k + 4, atoi(v) != 0, false});
        else if (!strncmp(k, "bind_pad_", 9) && (i = find(k_ini, NPAD, k + 9)) >= 0) {
            int h = find(k_pad_ini, PADB_COUNT, v);
            if (h >= 0) g.pad[i] = h;
        } else if (!strncmp(k, "bind_key_", 9) && (i = find(k_ini, NACT, k + 9)) >= 0) {
            if (!joined[i]) g.key[i] = key_from_ini(v);
        } else if (!strncmp(k, "bind_key2_", 10) && (i = find(k_ini, NACT, k + 10)) >= 0) {
            if (!joined[i]) g.key2[i] = key_from_ini(v);
        } else if (!strncmp(k, "bind_keys_", 10) && (i = find(k_ini, NACT, k + 10)) >= 0) {
            int k1, k2;  // (wins over the two-line form wherever it is: see keys_from_ini)
            if (keys_from_ini(v, &k1, &k2)) g.key[i] = k1, g.key2[i] = k2, joined[i] = true;
        } else if (!strcmp(k, "bind_layout")) layout = atoi(v);
        else if (!strcmp(k, "mouse_look")) g.mouse_look = std::clamp(atoi(v), 0, 2);
        else if (!strcmp(k, "mouse_sens")) g.mouse_sens = std::clamp(atoi(v), 1, 100);
        else if (!strcmp(k, "stick_deadzone")) g.stick_deadzone = std::clamp(atoi(v), 0, 30);
        else if (!strcmp(k, "launcher_lang")) g.ui_lang = !strcmp(v, "es") ? 0 : 1;
        else if (!strcmp(k, "skip_launcher")) g.skip_launcher = atoi(v) != 0 || !strcmp(v, "true");
        else if (!strcmp(k, "mouse_invert")) g.mouse_invert = atoi(v) != 0;
        else if (!strcmp(k, "button_icons") && (i = find(k_icon_ini, 5, v)) >= 0) g.icons = i;
        else if (!strcmp(k, "game_dump")) snprintf(g.game_dump, sizeof g.game_dump, "%s", v);
        else if (!strcmp(k, "gamebuild_in_dump")) g.gamebuild_in_dump = atoi(v) != 0;
    }
    fclose(f);
    g.hotkey_hud_config = xcde_hotkey_hud_config_resolve(g.hotkey_hud_config, g.hotkey_menu, g.hotkey_party,
                                                         g.hotkey_screenshot, g.hotkey_hud);
    gfx_fold_effects_off(&g.graphics, &g.effects_off);  // [XCDE] the old effect checkboxes -> their Off choices
    if (layout < 2) for (int i = 0; i < NACT; i++) if (!joined[i]) g.key[i] = k_def_key[i], g.key2[i] = k_def_key2[i];
}

static bool save() {
    env_prune();  // [XCDE] blank environment rows are not settings
    std::string settings_path = path("xcde.ini");
    char tmp[1200];
    FILE *f = xcde_ini_begin(settings_path.c_str(), tmp, sizeof tmp);
    if (!f) return false;
    fprintf(f, "# Monado settings (written by the launcher)\n");
    fprintf(f, "gpu_uuid = %s\ngpu_index = %d\ngpu_profile = %s\ngpu_gpl = %s\ngpu_memory_budget = %d\ngpu_preset = %s\n",
        g.gpu_uuid, g.gpu_index, g.gpu_profile ? "compatibility" : "auto", g.gpu_gpl < 0 ? "auto" : g.gpu_gpl ? "on" : "off",
        g.gpu_memory_budget, xcde_quality_name(g.quality_preset));
    fprintf(f, "occlusion = %s\n", g.occlusion == 1 ? "on" : g.occlusion == 0 ? "off" : "auto");
    fprintf(f, "environment_draw_distance = %d\n", g.environment_draw_distance);
    fprintf(f, "grass_lod = %s\n", grass_lod_ini[grass_lod_valid(g.grass_lod)]);
    gfx_save(f, &g.graphics);  // [XCDE]
    fprintf(f,"low_memory = %d\ndynamic_min_height = %d\ndynamic_max_height = %d\neffects_off = %u\n",g.gpu_performance,g.dynamic_min_height,g.dynamic_max_height,g.effects_off);
    fprintf(f, "fullscreen = %d\nfullscreen_mode = %s\ndisplay_index = %d\nwindow = %dx%d\nresolution = %s\nupscaler = %s\nantialias = %s\nshow_fps = %d\n",
            g.fullscreen, g.fullscreen_mode == FULLSCREEN_EXCLUSIVE ? "exclusive" : "borderless", g.display_index,
            g.win_w, g.win_h, k_res_ini[g.res], g.upscaler_auto ? "auto" : k_ups_ini[g.upscaler], xcde_aa_ini_name(g.antialias), g.show_fps);
    fprintf(f, "aspect = %s\n", g.aspect == ASPECT_ORIGINAL ? "original" : "auto");
    fprintf(f, "ui_scale = %d\n", ui_scale_percent(g.ui_scale));
    fprintf(f, "hud_screen_edges = %d\n", g.hud_screen_edges);
    fprintf(f, "vulkan_api = %s\nfps_overlay = %d\n", g.vulkan_api == 12 ? "1.2" : g.vulkan_api == 13 ? "1.3" : g.vulkan_api == 14 ? "1.4" : "auto", g.fps_overlay);
    fprintf(f, "fps_overlay_style = %s\n", g.fps_overlay_style == 1 ? "simple" : "detailed");
    fprintf(f, "fps_overlay_scale = %d\nfps_overlay_position = %s\n", perf_overlay_scale_percent(g.fps_overlay_scale),
            perf_overlay_pos_ini[perf_overlay_pos_valid(g.fps_overlay_pos)]);
    fprintf(f, "upscale_quality = %s\nframe_gen = %d\n", k_uq_ini[g.uquality], g.frame_gen);
    if (g.sharpness < 0.0f) fprintf(f, "upscale_sharpness = default\n");
    else fprintf(f, "upscale_sharpness = %.3f\n", g.sharpness);
    fprintf(f, "depth_of_field = %d\n", g.dof);
    fprintf(f, "game_blur = %d\n", g.game_blur);
    fprintf(f, "taa = %d\n", g.taa);
    fprintf(f, "hdr_enabled = %d\nhdr_tonemapper = %d\nhdr_gamma_percent = %d\nhdr_saturation_percent = %d\n",
            g.hdr_enabled, g.hdr_tonemapper, g.hdr_gamma_percent, g.hdr_saturation_percent);
    fprintf(f, "hdr_peak_nits = %d\nhdr_paper_white_nits = %d\nhdr_ui_nits = %d\n",
            g.hdr_peak_nits, g.hdr_paper_white_nits, g.hdr_ui_nits);
    fprintf(f, "vsync = %d\n", g.vsync);
    fprintf(f, "cutscenes = %s\n", g.cut_fg ? "30fg" : g.cutscenes ? "30" : "same");
    fprintf(f, "party_switch = %d\n", g.party_switch);
    fprintf(f, "dpad_left_action = %s\ndpad_right_action = %s\n",
            xcde_dpad_action_ini_name(g.dpad_left_action),
            xcde_dpad_action_ini_name(g.dpad_right_action));  // [XCDE] GitHub #375
    fprintf(f, "quickstep_slot = %d\n", g.quickstep_slot);
    fprintf(f, "save_slots_99 = %d\n", g.save_slots_99);
    fprintf(f, "skip_launcher = %d\n", g.skip_launcher);
    fprintf(f, "run_speed = %.2f\n", g.run_speed);
    fprintf(f, "run_speed_combat_default = %d\n", g.run_speed_combat_default);  // [XCDE] GitHub #365
    // [XCDE] Monado II cheats: out-of-range multipliers are written as 1.00x, as the game does (settings_ini.c)
#define SAVE_CHEAT(name, minimum) fprintf(f, "cheat_" #name " = %d\ncheat_" #name "_percent = %d\n", \
        g.cheats.cheat_##name, xcde_cheat_percent_bound(g.cheats.cheat_##name##_percent, minimum));
    XCDE_CHEAT_MULTIPLIERS(SAVE_CHEAT)
#undef SAVE_CHEAT
    fprintf(f, "cheat_no_fall_damage = %d\n", g.cheats.cheat_no_fall_damage);
    fprintf(f, "cheat_high_jump = %d\n", g.cheats.cheat_high_jump);  // [XCDE] T276: jump height x8
    fprintf(f, "camera_follow_jump = %d\n", g.cheats.camera_follow_jump);  // [XCDE] T276: camera follows jumps
    fprintf(f, "auto_loot_enemy_drops = %d\n", g.cheats.auto_loot_enemy_drops);  // [XCDE] GH-368
    fprintf(f, "suppress_loot_notifications = %d\n", g.cheats.suppress_loot_notifications);  // [XCDE] GH-368
    fprintf(f, "overflow_inventory_stash = %d\n", g.cheats.overflow_inventory_stash);  // [XCDE] GH-379
    fprintf(f, "volume = %d\naudio_channels = %s\naudio_device = %s\nmute_unfocused = %d\nbg_fps = %d\nmovie_audio = %d\nlanguage = %s\n",
            g.volume, audio_out_ini[audio_out_valid(g.audio_channels)], g.audio_device, g.mute_unfocused, g.bg_fps, g.movie_audio, k_lang_ini[g.lang]);
    fprintf(f, "hotkey_menu = %s\nmenu_pad_combo = %d\nhotkey_party = %s\nhotkey_screenshot = %s\nhotkey_hud_config = %s\nhotkey_hud = %s\n",
            xcde_hotkey_ini(g.hotkey_menu, XCDE_KEY_F1), g.menu_pad_combo,
            xcde_hotkey_ini(g.hotkey_party, XCDE_KEY_F2),
            xcde_hotkey_ini(g.hotkey_screenshot, XCDE_KEY_F12),
            xcde_hotkey_ini(g.hotkey_hud_config, XCDE_KEY_F3),
            xcde_hotkey_ini(g.hotkey_hud, XCDE_KEY_F4));
    if (g.fps > 0) fprintf(f, "fps = %d\n", xcde_fps_clamp(g.fps)); else fprintf(f, "fps = unlimited\n");
    fprintf(f, "fps_limiter = %s\n", xcde_fps_limiter_ini[xcde_fps_limiter_valid(g.fps_limiter)]);
    {   // [XCDE] Mod load order (lowest -> highest priority; later wins on file conflict)
        bool first = true;
        for (const Mod &m : g_mods) {
            if (is_icon_mod(m.name)) continue;
            if (first) { fprintf(f, "mod_order = %s", m.name.c_str()); first = false; }
            else fprintf(f, ",%s", m.name.c_str());
        }
        if (!first) fputc('\n', f);
    }
    for (const Mod &m : g_mods) if (!is_icon_mod(m.name)) fprintf(f, "mod_%s = %d", m.name.c_str(), m.on), fputc(10, f);
    int ic = icons_effective(g.icons);
    fprintf(f, "button_icons = %s\nmod_%s = %d\nmod_%s = %d\nmod_icons_keyboard = %d\n", k_icon_ini[g.icons], k_icon_mod[0], ic == 2,
            k_icon_mod[1], ic == 3, ic == 4);
    for (int i = 0; i < NPAD; i++) fprintf(f, "bind_pad_%s = %s\n", k_ini[i], k_pad_ini[g.pad[i]]);
    fprintf(f, "bind_layout = 2\n");
    for (int i = 0; i < NACT; i++) {
        fprintf(f, "bind_key_%s = %s\n", k_ini[i], key_ini_name(g.key[i]));
        fprintf(f, "bind_key2_%s = %s\n", k_ini[i], key_ini_name(g.key2[i]));
    }
    for (int i = 0; i < NACT; i++) {  // [XCDE] RecompLauncher's one-line form, after the two-line one (bindings.c)
        const char *a = g.key[i] ? xcde_key_ini_safe(key_ini_name(g.key[i])) : "";
        const char *b = g.key2[i] ? xcde_key_ini_safe(key_ini_name(g.key2[i])) : "";
        fprintf(f, "bind_keys_%s = %s%s%s\n", k_ini[i], a, *a && *b ? "|" : "", b);
    }
    fprintf(f, "mouse_look = %d\nmouse_sens = %d\nmouse_invert = %d\n", g.mouse_look, g.mouse_sens, g.mouse_invert);
    fprintf(f, "stick_deadzone = %d\nrumble = %d\n", g.stick_deadzone, g.rumble);
    fprintf(f, "launcher_lang = %s\n", g.ui_lang ? "en" : "es");
    if (g.game_dump[0]) fprintf(f, "game_dump = %s\n", g.game_dump);
    fprintf(f, "gamebuild_in_dump = %d\n", g.gamebuild_in_dump ? 1 : 0);
    if (xcde_ini_commit(f, tmp, settings_path.c_str()) == 0) return false;
    return save_env();  // [XCDE] the game's environment (xcde_env.ini)
}


// [XCDE] GitHub #18: game files from another game version can't run on this build (the recompiled code
// matches exactly one NSO revision): find it out here so the player sees a clear message in the launcher
// instead of a window-less game whose log only says "no function at ..." deep in nn::init::Start.
static char g_mismatch_desc[8] = "";    // "" = ok, else the exefs file that differs ("main" / "sdk")
static char g_mismatch_got[65], g_mismatch_want[65];
static bool abs_exists(const std::string &p) {
    SDL_PathInfo pi;
    return !p.empty() && SDL_GetPathInfo(p.c_str(), &pi);
}
static bool abs_is_dir(const std::string &p) {
    SDL_PathInfo pi;
    return !p.empty() && SDL_GetPathInfo(p.c_str(), &pi) && pi.type == SDL_PATHTYPE_DIRECTORY;
}
static bool abs_is_file(const std::string &p) {
    SDL_PathInfo pi;
    return !p.empty() && SDL_GetPathInfo(p.c_str(), &pi) && pi.type == SDL_PATHTYPE_FILE;
}
static bool is_nup_package(const std::string &p) {
    if (!abs_is_file(p)) return false;
    FILE *f = xcde_utf8_fopen(p.c_str(), "rb");
    if (!f) return false;
    char magic[4] = {};
    bool ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "NUP\x01", 4);
    fclose(f);
    return ok;
}
// [XCDE] GitHub #259: effective dump path (chosen in xcde.ini, else targets/ in the data/install folder).
static std::string effective_dump_dir() {
    if (g.game_dump[0]) return g.game_dump;
    return path("targets");
}
static std::string effective_dump_arg() {
    if (g.game_dump[0]) return g.game_dump;
    return "targets";
}
static bool dump_is_valid(const std::string &p) {
    if (is_nup_package(p)) return true;
    return abs_exists(p + "/exefs/main") || abs_is_dir(p + "/exefs");
}

static bool nso_matches(const std::string &full_path, const char *want, char got[65]) {
    FILE *f = xcde_utf8_fopen(full_path.c_str(), "rb");
    if (!f) return true;  // (the file is missing: the game-files message covers that case)
    uint8_t hdr[0x60];
    bool ok = fread(hdr, 1, sizeof hdr, f) == sizeof hdr && !memcmp(hdr, "NSO0", 4);
    fclose(f);
    if (!ok) return true;  // (not a plain NSO: let the runtime's own loader explain)
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        got[2 * i] = hex[hdr[0x40 + i] >> 4];
        got[2 * i + 1] = hex[hdr[0x40 + i] & 15];
    }
    got[64] = 0;
    for (int l = 64; l >= 2 && got[l - 1] == '0' && got[l - 2] == '0'; l -= 2) got[l - 2] = 0;  // (nso.py's rstrip)
    return !memcmp(got, want, strlen(want));
}
static void check_game_version() {
    std::string dump = effective_dump_dir();
    if (is_nup_package(dump)) return;
#ifdef XCDE_GAME_MAIN_ID
    std::string main_nso = dump + "/exefs/main";
    if (abs_exists(main_nso) && !nso_matches(main_nso, XCDE_GAME_MAIN_ID, g_mismatch_got)) {
        snprintf(g_mismatch_desc, sizeof g_mismatch_desc, "main");
        snprintf(g_mismatch_want, sizeof g_mismatch_want, "%s", XCDE_GAME_MAIN_ID);
        return;
    }
#endif
#ifdef XCDE_GAME_SDK_ID
    std::string sdk_nso = dump + "/exefs/sdk";
    if (abs_exists(sdk_nso) && !nso_matches(sdk_nso, XCDE_GAME_SDK_ID, g_mismatch_got)) {
        snprintf(g_mismatch_desc, sizeof g_mismatch_desc, "sdk");
        snprintf(g_mismatch_want, sizeof g_mismatch_want, "%s", XCDE_GAME_SDK_ID);
    }
#endif
}

static std::string g_status;
static bool g_mod_dirty;
static bool g_dump_saved;   // [XCDE] GitHub #259: dump_poll() persisted game_dump to xcde.ini; sync saved_cfg
static bool g_launched_ok;  // (launch() started the game: the launcher closes)
static float g_scale = 1;

// [XCDE] T-LINUX-DUMP-PICKER & GitHub #259: choose the dump folder with the desktop's folder dialog.
// Recorded in xcde.ini (`game_dump`) so direct launches (Steam Deck Game Mode, --play, or running the game binary)
// remember where the dump lives even without the launcher open or without symlinks. On POSIX, targets/ is also kept
// linked best-effort when targets/ is not a real folder.
static SDL_Mutex *g_dump_lock;
static bool g_dump_pending, g_dump_ready;
static std::string g_dump_selected, g_dump_error;
static void SDLCALL dump_selected(void *, const char *const *files, int) {
    SDL_LockMutex(g_dump_lock);
    g_dump_selected = files && files[0] ? files[0] : "";
    g_dump_error = files ? "" : std::string("Could not open the folder dialog: ") + SDL_GetError();
    g_dump_ready = true;
    SDL_UnlockMutex(g_dump_lock);
}
static void pc_forget();  // [XCDE] T282: drops the memoized precompile status (defined with the shader precompile below)
static void dump_poll() {
    if (!g_dump_lock) return;
    SDL_LockMutex(g_dump_lock);
    bool ready = g_dump_ready;
    std::string chosen = g_dump_selected, error = g_dump_error;
    g_dump_ready = false;
    SDL_UnlockMutex(g_dump_lock);
    if (!ready) return;
    g_dump_pending = false;
    if (!error.empty()) { g_status = error; return; }
    if (chosen.empty()) return;  // (cancel: keep the current dump)
    while (chosen.size() > 1 && (chosen.back() == '/' || chosen.back() == '\\')) chosen.pop_back();
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo((chosen + "/exefs/main").c_str(), &pi) || !SDL_GetPathInfo((chosen + "/romfs").c_str(), &pi) ||
        pi.type != SDL_PATHTYPE_DIRECTORY) {
        g_status = g.ui_lang ? "Not a dump: choose the folder that contains exefs/main and romfs/." :
                               "No es un volcado: elige la carpeta que contiene exefs/main y romfs/.";
        return;
    }
    snprintf(g.game_dump, sizeof g.game_dump, "%s", chosen.c_str());
#ifndef _WIN32
    std::string link = path("targets");
    struct stat ls;
    if (lstat(link.c_str(), &ls) != 0 || S_ISLNK(ls.st_mode)) {
        xcde_utf8_remove(link.c_str());
        (void)symlink(chosen.c_str(), link.c_str());  // best-effort: exFAT/FAT32 SD cards may not support symlinks
    }
#endif
    if (save()) g_dump_saved = true;
    g_mismatch_desc[0] = 0;
    check_game_version();  // [XCDE] GitHub #18: the version check again, for the new files
    pc_forget();  // [XCDE] T282: other game files: the precompiled shader cache is not known to be current any more
    g_status = g.ui_lang ? "Game dump selected and saved to xcde.ini." : "Volcado del juego seleccionado y guardado en xcde.ini.";
}

static void launch_game_process() {
    apply_env();  // [XCDE] the variables from the Diagnostics tab (xcde_env.ini); the game inherits them
    std::string dump_arg = effective_dump_arg();
#ifdef _WIN32
    std::string exe = game_exe();
    std::string cmd = "\"" + exe + "\" \"" + dump_arg + "\"";
    // the game's DLLs (SDL3, Vulkan loader, FFmpeg, opus) come from MSYS2
    std::wstring p = WPath(g_root) + L"\\build;C:\\msys64\\ucrt64\\bin;" + env_w(L"PATH");  // [portable] the folder's own DLLs first
    SetEnvironmentVariableW(L"PATH", p.c_str());
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    std::string log = path("build/last_game.log");
    // [XCDE] T260: the previous run's log is kept (last_game.prev.log): the report needs the run that failed
    MoveFileExW(WPath(log).c_str(), WPath(path("build/last_game.prev.log")).c_str(), MOVEFILE_REPLACE_EXISTING);
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE h = CreateFileW(WPath(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = h;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    std::wstring wexe = WPath(exe), wcmd = W(cmd);
    BOOL ok = CreateProcessW(wexe.c_str(), wcmd.data(), NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, WPath(g_root).c_str(), &si, &pi);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) { g_status = std::string(T("No se pudo iniciar el juego (error ")) + exe + ", " + std::to_string(GetLastError()) + ")"; return; }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    g_status = T("Juego iniciado. Registro: build/last_game.log");
    g_launched_ok = true;
#else
    std::string exe = game_exe(), log = path("build/last_game.log");
    xcde_utf8_rename(log.c_str(), path("build/last_game.prev.log").c_str());  // [XCDE] T260: keep the previous run's log
    pid_t pid = spawn_logged({exe, dump_arg}, log, false);
    if (!pid) { g_status = std::string(T("No se pudo iniciar el juego (error ")) + exe + ", " + strerror(errno) + ")"; return; }
    g_status = T("Juego iniciado. Registro: build/last_game.log");
    g_launched_ok = true;
#endif
}

static void launch() {
    if (!save()) { g_status = T("No se pudieron guardar los ajustes"); return; }
    launch_game_process();
}

// ------------------------------------------------------------------ shader precompilation (T187)
// "Precompilar shaders" runs `build/xcde.exe --precompile targets` (runtime/nvn/vulkan/precompile.c): it translates every
// shader in the game's files into cache/spirv, so the first visit to an area doesn't stop to compile. It reports
// progress in cache/precompile_progress.txt and writes cache/precompile_done.txt at the end. JUGAR runs it first
// when it was never done (once, a few minutes; "Omitir" skips it).
// [XCDE] T281: cache/precompile_progress.txt now covers the four passes ("<phase> <overall done> <overall total> <this
// pass done> <this pass total>"), so the bar moves for the seed and whole-pipeline passes too and the text can show the
// time left. The manual "Precompile shaders" button also retries the crash skip list (a cancel used to write its
// in-flight jobs there as if the driver had crashed; pc_stop now deletes that file instead).
#ifdef _WIN32
static HANDLE g_pc_proc;
#else
static pid_t g_pc_proc;  // [XCDE] T-LINUX
#endif
static bool g_pc_then_play, g_pc_play_now;
static Uint64 g_pc_t0;  // [XCDE] T281: when the run started (time left estimate)
static float g_pc_frac;
static std::string g_pc_text;

// [XCDE] T211: "already done for this build" was the done stamp's build/xcde.exe size and time, so a new build
// precompiled again (the translator fixes that change SPIR-V made that safe).
// [XCDE] T282: "this build" is now the runtime's answer, not the executable's file stamp. `xcde --precompile-status
// targets` (runtime/nvn/vulkan/precompile_sig.c) compares the translator/SPIR-V compiler fingerprint, the environment
// switches, the precompile's pass switches and the game files with the stamp's `sig` line, without scanning or starting
// Vulkan: a rebuild that cannot change the shaders (launcher, UI, gameplay code) keeps the precompiled cache, which used
// to be redone after every build. CURRENT and STALE are memoized; UNKNOWN is kept distinct and retried after a short
// backoff when the probe itself was quick, or only by PLAY when it was slow, never reported as prepared. pc_forget drops
// the memo when the executable, game files, settings or environment rows may have changed.
enum { PC_STATUS_CURRENT, PC_STATUS_STALE, PC_STATUS_UNREADABLE, PC_STATUS_DISABLED, PC_STATUS_UNKNOWN };
static constexpr Uint64 PC_UNKNOWN_RETRY_MS = 5000;
static constexpr Uint64 PC_UNKNOWN_SLOW_MS = 1000;  // (a probe this slow must never be retried automatically)
static int g_pc_current = -1;  // -1: not asked yet; otherwise one of PC_STATUS_*
static Uint64 g_pc_retry_at;
static bool g_pc_no_auto_retry;  // UNKNOWN after a slow/hung probe: only PLAY or another explicit action retries
static void pc_forget() { g_pc_current = -1; g_pc_retry_at = 0; g_pc_no_auto_retry = false; }

// [XCDE] T282 review: the memoized answer must not outlive a rebuilt executable (the base code stat'ed it on every call).
// A changed exe only drops the memo: the next answer still comes from the runtime, so an unrelated rebuild (same
// fingerprint) keeps the precompiled shaders.
static Sint64 g_pc_exe_size = -1, g_pc_exe_mtime = -1;
static void pc_check_exe() {
    SDL_PathInfo pi;
    Sint64 sz = -1, mt = -1;
    if (SDL_GetPathInfo(game_exe().c_str(), &pi)) {
        sz = (Sint64)pi.size;
        mt = (Sint64)(pi.modify_time / SDL_NS_PER_SECOND);
    }
    if (sz != g_pc_exe_size || mt != g_pc_exe_mtime) { g_pc_exe_size = sz; g_pc_exe_mtime = mt; pc_forget(); }
}

// [XCDE] T282: the runtime's answer. 0/1 are "current" / "needs preparing"; 2 means the game files cannot be read;
// 3 means SPIR-V persistence is disabled, so precompilation is not applicable; anything else (including a spawn
// failure, timeout or unexpected exit) is UNKNOWN. UNREADABLE, DISABLED and UNKNOWN never start a precompile that
// cannot be verified; the game can still compile shaders as it reaches them.
static int pc_status_now() {
    apply_env();  // [XCDE] T282 review: the signature covers xcde_env.ini options: ask with the same env pc_start uses
    if (!have_game_exe()) return PC_STATUS_UNKNOWN;  // (no executable yet: the builder makes it; there is nothing to verify)
    std::string log = path("build/last_precompile_status.log");
    std::string dump_arg = effective_dump_arg();
#ifdef _WIN32
    std::string exe = game_exe();
    std::string cmd = "\"" + exe + "\" --precompile-status \"" + dump_arg + "\"";
    std::wstring p = WPath(g_root) + L"\\build;C:\\msys64\\ucrt64\\bin;" + env_w(L"PATH");  // [portable] the folder's own DLLs first
    SetEnvironmentVariableW(L"PATH", p.c_str());
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE h = CreateFileW(WPath(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = h;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    std::wstring wexe = WPath(exe), wcmd = W(cmd);
    BOOL ok = CreateProcessW(wexe.c_str(), wcmd.data(), NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, WPath(g_root).c_str(), &si, &pi);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) return PC_STATUS_UNKNOWN;  // (cannot ask it: do not start a precompile that would fail the same way)
    DWORD code = 1;
    bool answered = WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0;  // (a hung status check must not freeze the launcher)
    if (answered) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (!answered) return PC_STATUS_UNKNOWN;
    return code == 0 ? PC_STATUS_CURRENT : code == 1 ? PC_STATUS_STALE : code == 2 ? PC_STATUS_UNREADABLE :
           code == 3 ? PC_STATUS_DISABLED : PC_STATUS_UNKNOWN;
#else
    pid_t pid = spawn_logged({game_exe(), "--precompile-status", dump_arg}, log, false);
    if (!pid) return PC_STATUS_UNKNOWN;  // (cannot ask it: do not start a precompile that would fail the same way)
    int st = 0;
    for (int i = 0; i < 300; i++) {  // (up to 30 s: a game-files walk from a slow disk)
        if (waitpid(pid, &st, WNOHANG) == pid) {
            if (!WIFEXITED(st)) return PC_STATUS_UNKNOWN;
            int code = WEXITSTATUS(st);
            return code == 0 ? PC_STATUS_CURRENT : code == 1 ? PC_STATUS_STALE : code == 2 ? PC_STATUS_UNREADABLE :
                   code == 3 ? PC_STATUS_DISABLED : PC_STATUS_UNKNOWN;
        }
        SDL_Delay(100);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return PC_STATUS_UNKNOWN;
#endif
}
static bool pc_running();  // (defined below; a status probe must not run while the precompile writes the cache)
static int pc_status(bool force = false) {
    pc_check_exe();
    if (g_pc_current < 0 || (force && g_pc_current != PC_STATUS_CURRENT)) {
        if (pc_running()) return PC_STATUS_STALE;  // (a running precompile is not prepared yet)
        Uint64 started = SDL_GetTicks();
        if (!force && g_pc_current == PC_STATUS_UNKNOWN &&
            (g_pc_no_auto_retry || started < g_pc_retry_at)) return PC_STATUS_UNKNOWN;
        int status = pc_status_now();
        Uint64 finished = SDL_GetTicks();
        g_pc_current = status;
        // [review] A 30 s status timeout used to leave the retry deadline in the past, so the footer started another
        // blocking probe on the very next frame. Time the backoff from the end of the probe, and never repeat a slow one
        // automatically: UNKNOWN stays visible and PLAY retries explicitly.
        g_pc_no_auto_retry = status == PC_STATUS_UNKNOWN && finished - started >= PC_UNKNOWN_SLOW_MS;
        g_pc_retry_at = status == PC_STATUS_UNKNOWN && !g_pc_no_auto_retry ? finished + PC_UNKNOWN_RETRY_MS : 0;
    }
    return g_pc_current;
}
static bool pc_done(bool force = false) { return pc_status(force) == PC_STATUS_CURRENT; }
// The runtime treats any presence (including a set-but-empty value) as persistence disabled. This checks the applied
// environment directly, so the explicit button needs no full status walk and follows a Diagnostics edit immediately.
static bool pc_persistence_disabled() {
    std::string value;
    return env_get_u8("LARECOMP_VK_NO_SPIRV_CACHE", value);  // (set-but-empty also disables persistence)
}
// A Diagnostics row is a signature input. Do not keep a verified answer from before the edit, but do not spawn a status
// walk per keystroke either: STALE/DISABLED is the conservative answer until PLAY or Apply asks the runtime.
static void pc_env_changed() {
    g_pc_current = pc_persistence_disabled() ? PC_STATUS_DISABLED : PC_STATUS_STALE;
    g_pc_retry_at = 0;
    g_pc_no_auto_retry = false;
    g_status.clear();  // (the footer must not keep the previous "shaders prepared" line after an input changed)
}
static bool pc_running() {
#ifdef _WIN32
    return g_pc_proc != NULL;
#else
    return g_pc_proc != 0;
#endif
}
static const char *pc_idle_text(int status) {
    switch (status) {
    case PC_STATUS_CURRENT: return T("Listo. Guardado: save/   Ajustes: xcde.ini");
    case PC_STATUS_UNREADABLE: return T("No se pudieron leer los archivos del juego; se omitió la precompilación de shaders.");
    case PC_STATUS_DISABLED: return T("La persistencia de SPIR-V está desactivada (LARECOMP_VK_NO_SPIRV_CACHE): la precompilación no se aplica y el juego compila los shaders al jugar.");
    case PC_STATUS_UNKNOWN: return T("No se pudo verificar la caché de shaders. JUGAR reintenta; el juego puede compilarlos según los necesita.");
    default: return T("Listo. La primera vez, JUGAR prepara los shaders antes (unos minutos)");
    }
}

// [XCDE] T282 review: XCDE_PRECOMPILE_FORCE=1 for the explicit "Precompile shaders" child, restored as soon as it is
// spawned. The runtime then redoes the passes even when the stamp matches and clears the crash / in-flight lists itself
// (precompile.c); the launcher no longer deletes the done stamp before it knows the child even started, so a failed
// spawn (antivirus lock, a missing DLL) cannot throw away a valid cache.
struct PcForce {
    bool on, was_set;
    std::string old;
    explicit PcForce(bool f) : on(f), was_set(false) {
        if (!on) return;
        was_set = env_get_u8("XCDE_PRECOMPILE_FORCE", old);
        env_set_u8("XCDE_PRECOMPILE_FORCE", "1");
    }
    ~PcForce() {
        if (!on) return;
        if (was_set) env_set_u8("XCDE_PRECOMPILE_FORCE", old);
        else env_unset_u8("XCDE_PRECOMPILE_FORCE");
    }
    PcForce(const PcForce &) = delete;
    PcForce &operator=(const PcForce &) = delete;
};

static bool pc_start(bool then_play, bool fresh = false) {
    apply_env();  // [XCDE] the Diagnostics tab variables also reach the shader precompiler
    if (pc_running()) return false;
    if (pc_persistence_disabled()) {  // (the button is disabled too; this also guards the --shot path, without a status walk)
        g_status = pc_idle_text(PC_STATUS_DISABLED);
        if (then_play) g_pc_play_now = true;
        return false;
    }
    pc_forget();
    g_pc_t0 = SDL_GetTicks();
    std::string dump_arg = effective_dump_arg();
#ifdef _WIN32
    std::string exe = game_exe();
    std::string cmd = "\"" + exe + "\" --precompile \"" + dump_arg + "\"";
    std::wstring p = WPath(g_root) + L"\\build;C:\\msys64\\ucrt64\\bin;" + env_w(L"PATH");  // [portable] the folder's own DLLs first
    SetEnvironmentVariableW(L"PATH", p.c_str());
    SDL_CreateDirectory(path("cache").c_str());
    xcde_utf8_remove(path("cache/precompile_progress.txt").c_str());
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    std::string log = path("build/last_precompile.log");
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE h = CreateFileW(WPath(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = h;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    std::wstring wexe = WPath(exe), wcmd = W(cmd);
    BOOL ok;
    DWORD spawn_err = 0;
    { PcForce force(fresh);  // [review] the child gets XCDE_PRECOMPILE_FORCE=1; a failed spawn leaves the stamps alone
      ok = CreateProcessW(wexe.c_str(), wcmd.data(), NULL, NULL, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL,
                          WPath(g_root).c_str(), &si, &pi);
      spawn_err = GetLastError(); }  // (PcForce's destructor calls SetEnvironmentVariableW and may replace the error)
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) {
        g_status = std::string(T("No se pudo iniciar la precompilación (error ")) + std::to_string(spawn_err) + ")";
        g_pc_then_play = then_play;
        if (then_play) g_pc_play_now = true;  // (a failed optional preparation must not strand PLAY)
        return false;
    }
    CloseHandle(pi.hThread);
    g_pc_proc = pi.hProcess;
    g_pc_then_play = then_play;
    g_pc_frac = 0;
    g_pc_text = T("Buscando shaders en los archivos del juego...");
    g_status = then_play ? T("Preparando shaders antes de la primera partida (solo esta vez)") : T("Precompilando shaders");
#else
    SDL_CreateDirectory(path("cache").c_str());
    xcde_utf8_remove(path("cache/precompile_progress.txt").c_str());
    pid_t pid = 0;
    int spawn_err = 0;
    { PcForce force(fresh);  // [review] the child gets XCDE_PRECOMPILE_FORCE=1; a failed spawn leaves the stamps alone
      pid = spawn_logged({game_exe(), "--precompile", dump_arg}, path("build/last_precompile.log"), true);
      spawn_err = errno; }  // (PcForce's destructor calls setenv/unsetenv and may replace the error)
    if (!pid) {
        g_status = std::string(T("No se pudo iniciar la precompilación (error ")) + strerror(spawn_err) + ")";
        g_pc_then_play = then_play;
        if (then_play) g_pc_play_now = true;
        return false;
    }
    g_pc_proc = pid;
    g_pc_then_play = then_play;
    g_pc_frac = 0;
    g_pc_text = T("Buscando shaders en los archivos del juego...");
    g_status = then_play ? T("Preparando shaders antes de la primera partida (solo esta vez)") : T("Precompilando shaders");
#endif
    g_pc_play_now = false;
    return true;
}

static void pc_stop() {
    // [XCDE] T281: a stop the user asked for (Omitir / Detener / closing the launcher) is NOT a driver crash: the
    // precompile leaves cache/precompile_inflight.bin behind, and the next run used to move those ~4 jobs to the
    // crash skip list forever. Delete it: they are simply retried next run (a genuine crash leaves its own file and
    // the retry logic below still skips those jobs).
    // [XCDE] T282 review: pc_forget afterwards (the stopped run left no stamp, so the cache is no longer current), and on
    // Windows retry the delete for a moment: TerminateProcess is asynchronous and a still-open file would be moved to
    // the crash skip list by the next run, the very thing this function exists to prevent.
#ifdef _WIN32
    if (!g_pc_proc) return;
    TerminateProcess(g_pc_proc, 1);
    WaitForSingleObject(g_pc_proc, 2000);
    CloseHandle(g_pc_proc);
    g_pc_proc = NULL;
    for (int i = 0; i < 20; i++) {
        if (xcde_utf8_remove(path("cache/precompile_inflight.bin").c_str()) == 0 || !exists("cache/precompile_inflight.bin")) break;
        SDL_Delay(100);
    }
#else
    if (!g_pc_proc) return;
    kill(-g_pc_proc, SIGTERM);  // (its process group: the driver's shader threads too)
    bool ended = false;
    for (int i = 0; i < 20 && !ended; i++) { ended = waitpid(g_pc_proc, NULL, WNOHANG) == g_pc_proc; if (!ended) SDL_Delay(100); }
    if (!ended) { kill(-g_pc_proc, SIGKILL); waitpid(g_pc_proc, NULL, 0); }
    g_pc_proc = 0;
    xcde_utf8_remove(path("cache/precompile_inflight.bin").c_str());
#endif
    pc_forget();
}

// (every frame while it runs) progress from the file; at the end, the result and JUGAR if it was waiting
static void pc_poll() {
    if (!g_pc_proc) return;
    static Uint64 last;
    Uint64 now = SDL_GetTicks();
    if (now - last < 200) return;
    last = now;
    FILE *f = xcde_utf8_fopen(path("cache/precompile_progress.txt").c_str(), "r");
    if (f) {
        char phase[16] = "";
        unsigned long long od = 0, ot = 0, pd = 0, pt = 0;
        if (fscanf(f, "%15s %llu %llu %llu %llu", phase, &od, &ot, &pd, &pt) == 5 && ot) {
            // [XCDE] T281: "<phase> <overall done> <overall total> <this pass done> <this pass total>" (precompile.c):
            // the bar is the whole job (all four passes), the text the current pass and the time left.
            float frac = (float)od / (float)ot;
            g_pc_frac = frac > 1.0f ? 1.0f : frac < 0.0f ? 0.0f : frac;
            if (!strcmp(phase, "done")) {
                g_pc_frac = 1.0f;
                g_pc_text = T("Shaders precompilados");
            } else {
                const char *name = !strcmp(phase, "scan") ? T("Buscando shaders en los archivos del juego")
                                 : !strcmp(phase, "build") ? T("Compilando los programas de shaders")
                                 : !strcmp(phase, "seed") ? T("Variantes conocidas (semilla)")
                                 : T("Pipelines completos (optimizados)");
                int pass = !strcmp(phase, "scan") ? 1 : !strcmp(phase, "build") ? 2 : !strcmp(phase, "seed") ? 3 : 4;
                Uint64 elapsed = SDL_GetTicks() - g_pc_t0;
                int left_min = g_pc_frac > 0.02f ? (int)((float)elapsed / 60000.0f * (1.0f - g_pc_frac) / g_pc_frac + 0.5f) : 0;
                char t[256];
                snprintf(t, sizeof t, T("Fase %d de 4 · %s · %llu de %llu · quedan ~%d min"), pass, name, pd, pt, left_min);
                g_pc_text = t;
            }
        }
        fclose(f);
    }
#ifdef _WIN32
    if (WaitForSingleObject(g_pc_proc, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    GetExitCodeProcess(g_pc_proc, &code);
    CloseHandle(g_pc_proc);
    g_pc_proc = NULL;
#else
    int st = 0;
    if (waitpid(g_pc_proc, &st, WNOHANG) != g_pc_proc) return;
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    g_pc_proc = 0;
#endif
    // [XCDE] T240: a run that died while the driver was building (cache/precompile_inflight.bin left behind) starts
    // again by itself - the new run skips what was being built (precompile.c crash-safe) - up to 3 times
    static int retries;
    pc_forget();  // [XCDE] T282: the run wrote its stamp and cache: ask the runtime again instead of the memoized answer
    int status = pc_status();
    bool verified = code == 0 && status == PC_STATUS_CURRENT;
    // Only a verified stale cache is safe to rebuild. An unreadable dump (or a status probe that could not answer) must
    // not turn a driver retry into another doomed full pass.
    if (!verified && status == PC_STATUS_STALE && exists("cache/precompile_inflight.bin") && retries < 3) {
        retries++;
        bool then_play = g_pc_then_play;
        if (pc_start(then_play)) {
            g_status = std::string(T("El controlador gráfico falló en un shader: se salta y se sigue (intento ")) + std::to_string(retries + 1) + ")";
            return;
        }
        retries = 0;
        return;  // (pc_start kept its spawn error and finalized then_play)
    }
    retries = 0;
    if (code == 0 && (status == PC_STATUS_UNKNOWN || status == PC_STATUS_UNREADABLE || status == PC_STATUS_DISABLED))
        g_status = pc_idle_text(status);
    else g_status = verified ? T("Shaders precompilados") : T("La precompilación falló (registro: build/last_precompile.log)");
    if (g_pc_then_play) g_pc_play_now = true;
}

// ------------------------------------------------------------------ game code (release packages)
// [XCDE] A release package ships the runtime without recompiled game code (CMake MONADO_RELEASE). On first start the
// launcher runs the packaged builder (tools/gamebuild/gamebuild.py, frozen as monado-gamebuild): it lifts the code from the
// player's own targets/exefs and links gamebuild/lasgame.{dll,so} in this folder, which the runtime loads
// (runtime/gamelib.c). Source builds have the code in the executable: no gamebuild/link.json, and everything below
// reports ready.
#ifdef _WIN32
static HANDLE g_gc_proc;
static HANDLE g_gc_job;
#define GC_LIB "lasgame.dll"
#define GC_TOOL "monado-gamebuild.exe"
#else
static pid_t g_gc_proc;
#define GC_LIB "lasgame.so"
#define GC_TOOL "monado-gamebuild"
#endif
static bool g_gc_then_play, g_gc_play_now, g_gc_auto;
static float g_gc_frac;
static std::string g_gc_text;
// Time left: measured from the first progress the builder reports (a resumed build skips the chunks it already
// compiled, so its first seconds say nothing about the speed of the rest), smoothed so the number does not jump.
static Uint64 g_gc_t0;
static float g_gc_f0 = -1, g_gc_eta = -1;
static std::string gc_eta_text(Uint64 now, float frac) {
    if (g_gc_f0 < 0) { g_gc_t0 = now; g_gc_f0 = frac; }
    float seconds = (float)(now - g_gc_t0) / 1000.0f, moved = frac - g_gc_f0;
    if (seconds < 8 || moved < 0.02f) return g.ui_lang ? "estimating time left" : "calculando el tiempo restante";
    float eta = seconds * (1.0f - frac) / moved;
    g_gc_eta = g_gc_eta < 0 || eta < g_gc_eta ? eta : g_gc_eta * 0.9f + eta * 0.1f;
    int left = (int)(g_gc_eta + 0.5f);
    char t[64];
    if (left < 60) snprintf(t, sizeof t, "%s", g.ui_lang ? "less than a minute left" : "menos de un minuto");
    else if (left < 120) snprintf(t, sizeof t, "%s", g.ui_lang ? "about 1 minute left" : "1 minuto aprox.");
    else snprintf(t, sizeof t, g.ui_lang ? "about %d minutes left" : "%d minutos aprox.", (left + 30) / 60);
    return t;
}
static std::string gc_dir() {  // the packaged builder and its resources (read-only)
    std::string env = env_u8("XCDE_GAMEBUILD_DIR");  // (AppRun: inside the AppImage)
    if (!env.empty()) return env;
    return path("build/gamebuild");                  // (Windows ZIP: <package>/build/gamebuild)
}
static bool gc_available() {
    SDL_PathInfo pi;
    return SDL_GetPathInfo((gc_dir() + "/link.json").c_str(), &pi);
}
static std::string read_line(const std::string &file) {
    std::string line;
    FILE *f = xcde_utf8_fopen(file.c_str(), "r");
    if (!f) return line;
    char buf[128];
    if (fgets(buf, sizeof buf, f)) line = buf;
    fclose(f);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return line;
}
static std::string g_gc_active_out;  // [XCDE] GitHub #259: output dir of the currently running gamebuild
// [XCDE] GitHub #259: where generated game code is written/read. Default: <data root>/gamebuild.
// When gamebuild_in_dump is ticked: <dump folder>/gamebuild (or <parent>/gamebuild next to a .nup/.nsp file).
static std::string gc_out_dir() {
    if (g.gamebuild_in_dump) {
        std::string dump = effective_dump_dir();
        if (dump_is_valid(dump)) {
#ifndef _WIN32
            char resolved[PATH_MAX];
            if (realpath(dump.c_str(), resolved)) dump = resolved;
#endif
            if (abs_is_file(dump)) {
                size_t slash = dump.find_last_of("/\\");
                if (slash != std::string::npos) dump = slash == 0 ? "/" : dump.substr(0, slash);
            }
            while (dump.size() > 1 && (dump.back() == '/' || dump.back() == '\\')) dump.pop_back();
            return dump + "/gamebuild";
        }
    }
    return path("gamebuild");
}
// A library this runtime accepts: <gc_out_dir>/<lib>.id (written by the builder) equals the package's gamelib-id.txt.
static bool gc_ready() {
    if (!gc_available()) return true;
    std::string out = gc_out_dir();
    if (!abs_exists(out + "/" GC_LIB)) return false;
    std::string id = read_line(out + "/" GC_LIB ".id");
    return !id.empty() && id == read_line(gc_dir() + "/gamelib-id.txt");
}
static bool gc_running() {
#ifdef _WIN32
    return g_gc_proc != NULL;
#else
    return g_gc_proc != 0;
#endif
}
static bool gc_start(bool then_play) {
    if (gc_running() || pc_running() || !gc_available() || gc_ready()) return false;
    std::string tool = gc_dir() + "/" GC_TOOL;
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(tool.c_str(), &pi)) {
        g_status = g.ui_lang ? "The package is incomplete: build/gamebuild/" GC_TOOL " is missing." :
                               "El paquete está incompleto: falta build/gamebuild/" GC_TOOL ".";
        return false;
    }
    std::string root = effective_dump_dir(), out = gc_out_dir(), log = path("build/last_gamebuild.log");
    SDL_CreateDirectory(out.c_str());
    SDL_CreateDirectory(path("build").c_str());
    xcde_utf8_remove((out + "/progress.txt").c_str());
    g_gc_active_out = out;
#ifdef _WIN32
    std::string cmd = "\"" + tool + "\" --root \"" + root + "\" --out \"" + out + "\" --resources \"" + gc_dir() + "\"";
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi2 = {};
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE h = CreateFileW(WPath(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = h;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    std::wstring wtool = WPath(tool), wcmd = W(cmd);
    BOOL ok = CreateProcessW(wtool.c_str(), wcmd.data(), NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED, NULL,
                             WPath(g_root).c_str(), &si, &pi2);
    DWORD err = GetLastError();
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) {
        if (job) CloseHandle(job);
        g_status = std::string(g.ui_lang ? "Could not start the game code build (error " : "No se pudo preparar el código del juego (error ") + std::to_string(err) + ")";
        return false;
    }
    if (job && !AssignProcessToJobObject(job, pi2.hProcess)) {
        CloseHandle(job);
        job = NULL;
    }
    ResumeThread(pi2.hThread);
    CloseHandle(pi2.hThread);
    g_gc_proc = pi2.hProcess;
    g_gc_job = job;
#else
    pid_t pid = spawn_logged({tool, "--root", root, "--out", out, "--resources", gc_dir()}, log, true);
    if (!pid) { g_status = std::string(g.ui_lang ? "Could not start the game code build (" : "No se pudo preparar el código del juego (") + strerror(errno) + ")"; return false; }
    g_gc_proc = pid;
#endif
    g_gc_then_play = then_play;
    g_gc_frac = 0;
    g_gc_f0 = g_gc_eta = -1;
    g_gc_text = g.ui_lang ? "Reading the game files..." : "Leyendo los archivos del juego...";
    g_status = g.ui_lang ? "Preparing the game code from your game files (only once, a few minutes)" :
                           "Preparando el código del juego desde tus archivos (solo una vez, unos minutos)";
    return true;
}
static void gc_stop() {  // (closing the launcher: the builder keeps what it compiled and continues next time)
    if (!gc_running()) return;
#ifdef _WIN32
    if (g_gc_job) TerminateJobObject(g_gc_job, 1);
    else TerminateProcess(g_gc_proc, 1);
    WaitForSingleObject(g_gc_proc, 2000);
    CloseHandle(g_gc_proc);
    g_gc_proc = NULL;
    if (g_gc_job) CloseHandle(g_gc_job);
    g_gc_job = NULL;
#else
    kill(-g_gc_proc, SIGTERM);
    bool ended = false;
    for (int i = 0; i < 20 && !ended; i++) { ended = waitpid(g_gc_proc, NULL, WNOHANG) == g_gc_proc; if (!ended) SDL_Delay(100); }
    if (!ended) { kill(-g_gc_proc, SIGKILL); waitpid(g_gc_proc, NULL, 0); }
    g_gc_proc = 0;
#endif
}
static void gc_poll() {
    if (!gc_running()) return;
    static Uint64 last;
    Uint64 now = SDL_GetTicks();
    if (now - last < 250) return;
    last = now;
    std::string prog = (g_gc_active_out.empty() ? gc_out_dir() : g_gc_active_out) + "/progress.txt";
    FILE *f = xcde_utf8_fopen(prog.c_str(), "r");
    if (f) {
        char phase[24] = "";
        unsigned long long done = 0, total = 0;
        if (fscanf(f, "%23s %llu %llu", phase, &done, &total) == 3 && total) {
            int step = !strcmp(phase, "generate") ? 0 : !strcmp(phase, "compile") ? 1 : 2;
            // Line 2 (builders from v16.1): the whole build's progress weighted by how long each step takes. An older
            // builder has none: each step is a third of the bar, as before, with no time estimate.
            float overall = -1;
            char line[256];
            while (fgets(line, sizeof line, f))
                if (sscanf(line, "overall %f", &overall) == 1) break;
            bool timed = overall >= 0;
            g_gc_frac = timed ? overall : (step + (float)done / (float)total) / 3.0f;
            char t[224];
            if (step == 0) snprintf(t, sizeof t, g.ui_lang ? "Reading the game code: %llu of %llu" : "Leyendo el código del juego: %llu de %llu", done, total);
            else if (step == 1) snprintf(t, sizeof t, g.ui_lang ? "Compiling the game code: %llu of %llu files" : "Compilando el código del juego: %llu de %llu archivos", done, total);
            else snprintf(t, sizeof t, "%s", g.ui_lang ? "Linking the game code..." : "Enlazando el código del juego...");
            g_gc_text = t;
            if (timed && step < 2) g_gc_text += " (" + gc_eta_text(now, g_gc_frac) + ")";
        }
        fclose(f);
    }
#ifdef _WIN32
    if (WaitForSingleObject(g_gc_proc, 0) != WAIT_OBJECT_0) return;
    DWORD code = 1;
    GetExitCodeProcess(g_gc_proc, &code);
    CloseHandle(g_gc_proc);
    g_gc_proc = NULL;
    if (g_gc_job) CloseHandle(g_gc_job);
    g_gc_job = NULL;
#else
    int st = 0;
    if (waitpid(g_gc_proc, &st, WNOHANG) != g_gc_proc) return;
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    g_gc_proc = 0;
#endif
    bool ok = code == 0 && gc_ready();
    if (ok) {
        pc_forget();  // [XCDE] T282: the builder may have just made build/xcde.exe: ask it again (it is the precompile's)
        g_status = g.ui_lang ? "Game code ready." : "Código del juego listo.";
        if (g_gc_then_play) g_gc_play_now = true;
        return;
    }
    // GitHub #104: a builder that dies in native code (unicorn, capstone) prints nothing, so the exit code is the only
    // clue to what happened: it goes on the status line and at the end of build/last_gamebuild.log.
    char why[200];
#ifdef _WIN32
    const char *what = code == 1 ? (g.ui_lang ? "the builder reported an error" : "el constructor informó de un error")
                     : code == 0xC0000409 ? (g.ui_lang ? "stopped by Windows: a security mitigation (Exploit protection, antivirus) or a stack check"
                                                       : "detenido por Windows: una protección (Exploit protection, antivirus) o una comprobación de pila")
                     : code == 0xC0000005 ? (g.ui_lang ? "crashed: access violation" : "se cerró: violación de acceso")
                     : code == 0xC00000FD ? (g.ui_lang ? "crashed: stack overflow" : "se cerró: desbordamiento de pila")
                     : code == 0xC000001D ? (g.ui_lang ? "crashed: illegal instruction" : "se cerró: instrucción no válida")
                     : code == 0 ? (g.ui_lang ? "finished, but the library is missing or from another version"
                                              : "terminó, pero la biblioteca falta o es de otra versión")
                     : (g.ui_lang ? "ended unexpectedly" : "terminó de forma inesperada");
    snprintf(why, sizeof why, "exit 0x%08lX, %s", (unsigned long)code, what);
#else
    if (WIFSIGNALED(st)) snprintf(why, sizeof why, "%s %d (%s)", g.ui_lang ? "killed by signal" : "terminado por la señal",
                                  WTERMSIG(st), strsignal(WTERMSIG(st)));
    else snprintf(why, sizeof why, "exit %d%s", code, code == 1 ? (g.ui_lang ? ", the builder reported an error" : ", el constructor informó de un error")
                  : code == 0 ? (g.ui_lang ? ", but the library is missing or from another version" : ", pero la biblioteca falta o es de otra versión") : "");
#endif
    if (FILE *lf = xcde_utf8_fopen(path("build/last_gamebuild.log").c_str(), "a")) {
        fprintf(lf, "\n[launcher] game code build failed: %s\n", why);
        fclose(lf);
    }
    g_status = std::string(g.ui_lang ? "Preparing the game code failed (" : "Falló la preparación del código del juego (") + why +
               (g.ui_lang ? "; log: build/last_gamebuild.log)" : "; registro: build/last_gamebuild.log)");
}

// ------------------------------------------------------------------ FSR 4
// [XCDE] Both platforms ship FSR 4.1.2 directly — no on-PC preparation step:
// - Linux: amd_fidelityfx_upscaler_vk.so (auz466/fsr4up-vk; FP8 default on RDNA 4, FSR 4 Lite on RDNA 2/3 & Intel Arc).
// - Windows: AMD's signed amd_fidelityfx_upscaler_vk.dll (FidelityFX SDK 2.4.0).
static void fp_stop() {}
static void fp_poll() {}
static void fp_section() {
#ifdef _WIN32
    ImGui::TextDisabled("%s", g.ui_lang ?
        "FSR 4 (AMD FidelityFX SDK 2.4.0): bundled (RDNA 2/3/4, Van Gogh, Strix Point)." :
        "FSR 4 (AMD FidelityFX SDK 2.4.0): incluido (RDNA 2/3/4, Van Gogh, Strix Point).");
#else
    ImGui::TextDisabled("%s", g.ui_lang ?
        "FSR 4 (fsr4up-vk): bundled (FP8 on RDNA 4; FSR 4 Lite on RDNA 2/3 & Intel Arc)." :
        "FSR 4 (fsr4up-vk): incluido (FP8 en RDNA 4; FSR 4 Lite en RDNA 2/3 e Intel Arc).");
#endif
}

// ------------------------------------------------------------------ remapping capture
static int cap_dev = -1, cap_slot = -1;  // dev 0 keyboard, 1 controller, 2 keyboard (second key)
static Uint64 cap_until, cap_since;

// a key / mouse input for the slot being captured: one already in use elsewhere (either column) takes the slot's old one
static void capture_key(int k) {
    int *t = cap_dev == 2 ? g.key2 : g.key, *o = cap_dev == 2 ? g.key : g.key2;
    for (int i = 0; i < NACT; i++) {
        if (t[i] == k && i != cap_slot) t[i] = t[cap_slot];
        if (o[i] == k) o[i] = t[cap_slot];
    }
    t[cap_slot] = k;
    cap_dev = -1;
}

static bool capture_event(const SDL_Event &e) {
    if (cap_dev < 0) return false;
    if (e.type == SDL_EVENT_KEY_DOWN) {
        if (e.key.scancode == SDL_SCANCODE_DELETE && cap_dev != 1) { capture_key(0); return true; }  // (Supr: none)
        if (e.key.scancode == SDL_SCANCODE_ESCAPE && SDL_GetTicks() - cap_since < 700) { cap_dev = -1; return true; }
        if (cap_dev != 1) capture_key(e.key.scancode);
        else if (e.key.scancode == SDL_SCANCODE_ESCAPE) cap_dev = -1;
        return true;
    }
    // mouse buttons / wheel (not the click that started the capture)
    if (cap_dev != 1 && e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && SDL_GetTicks() - cap_since > 250) {
        capture_key(MOUSE_BASE + (e.button.button < 6 ? e.button.button : 5));
        return true;
    }
    if (cap_dev != 1 && e.type == SDL_EVENT_MOUSE_WHEEL && e.wheel.y) {
        capture_key(e.wheel.y > 0 ? M_WUP : M_WDOWN);
        return true;
    }
    if (cap_dev == 1 && e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        int h = e.gbutton.button;
        for (int i = 0; i < NPAD; i++) if (g.pad[i] == h && i != cap_slot) g.pad[i] = g.pad[cap_slot];
        g.pad[cap_slot] = h;
        cap_dev = -1;
        return true;
    }
    if (cap_dev == 1 && e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.value > 20000 &&
        (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
        int h = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? PADB_LT : PADB_RT;
        for (int i = 0; i < NPAD; i++) if (g.pad[i] == h && i != cap_slot) g.pad[i] = g.pad[cap_slot];
        g.pad[cap_slot] = h;
        cap_dev = -1;
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ UI

// [XCDE] T259: adapt the legacy launcher model at one boundary; policy lives in quality_policy.h.
static Settings quality_settings() {
    Settings v{};
    static const int resolutions[]={RES_MATCH,1,RES_1_5,2,3,RES_Q75,RES_Q50,RES_DYNAMIC};
    static const int upscalers[]={UPSCALE_BILINEAR,UPSCALE_FSR1,UPSCALE_FSR3,UPSCALE_DLSS,UPSCALE_FSR4_LITE};
    v.quality_preset=g.quality_preset; v.gpu_performance=g.gpu_performance;
    v.res_mode=resolutions[std::clamp(g.res,0,7)]; v.upscaler=upscalers[std::clamp(g.upscaler,0,4)];
    v.upscaler_auto=g.upscaler_auto; v.antialias=xcde_aa_valid(g.antialias);
    v.upscale_quality=g.uquality;
    v.dof_off=!g.dof; v.game_blur=g.game_blur; v.taa_off=!g.taa; v.frame_gen=g.frame_gen;
    v.dynamic_min_height=g.dynamic_min_height; v.dynamic_max_height=g.dynamic_max_height;
    v.effects_off=g.effects_off; v.grass_lod=grass_lod_valid(g.grass_lod); v.graphics=g.graphics;
    v.fps=xcde_fps_clamp(g.fps); v.fps_limiter=xcde_fps_limiter_valid(g.fps_limiter);
    v.cutscene_mode=g.cut_fg ? 2 : g.cutscenes ? 1 : 0; return v;
}
static void quality_from_settings(const Settings &v) {
    static const int resolutions[]={RES_MATCH,1,RES_1_5,2,3,RES_Q75,RES_Q50,RES_DYNAMIC};
    static const int upscalers[]={UPSCALE_BILINEAR,UPSCALE_FSR1,UPSCALE_FSR3,UPSCALE_DLSS,UPSCALE_FSR4_LITE};
    for (int i=0;i<8;i++) if (resolutions[i]==v.res_mode) g.res=i;
    for (int i=0;i<5;i++) if (upscalers[i]==v.upscaler) g.upscaler=i;
    g.fps=xcde_fps_clamp(v.fps); g.fps_limiter=xcde_fps_limiter_valid(v.fps_limiter);
    g.quality_preset=v.quality_preset; g.gpu_performance=v.gpu_performance;
    g.upscaler_auto=v.upscaler_auto; g.antialias=xcde_aa_valid(v.antialias);
    g.uquality=v.upscale_quality;
    g.dof=!v.dof_off; g.game_blur=v.game_blur; g.taa=!v.taa_off; g.frame_gen=v.frame_gen;
    g.dynamic_min_height=v.dynamic_min_height; g.dynamic_max_height=v.dynamic_max_height; g.effects_off=v.effects_off;
    g.grass_lod=grass_lod_valid(v.grass_lod); g.graphics=v.graphics;
    g.cut_fg=v.cutscene_mode==2; g.cutscenes=v.cutscene_mode ? 1 : 0;
}
// ------------------------------------------------------------------ GitHub #119: update check
// At start (unless turned off) and on "Check for updates": the system's curl fetches the latest published release from
// the GitHub API into build/update_check.json, in the background; a newer one shows a banner with its notes, the
// package for this platform (opened in the browser) and its release page. Nothing is replaced: the package folder also
// holds the game code built from the player's dump, saves and settings. The choices live in launcher_update.ini
// (not xcde.ini: the game rewrites that file with its own keys).
static void llog(const char *fmt, ...);
static const char *const k_upd_file = "launcher_update.ini";
static bool g_upd_auto = true;     // check when the launcher starts (launcher_update.ini check_on_start)
static std::string g_upd_skip;     // a version the player chose to skip (launcher_update.ini skip_version)
enum UpdState { UPD_IDLE, UPD_RUNNING, UPD_NEWER, UPD_CURRENT, UPD_FAILED };
static UpdState g_upd_state = UPD_IDLE;
static bool g_upd_manual, g_upd_banner_closed;
static UpdRelease g_upd_rel;
static std::string g_upd_error;
#ifdef _WIN32
static HANDLE g_upd_proc;
#else
static pid_t g_upd_proc;
#endif
static bool upd_is_release_build() { UpdVersion v; return upd_version_parse(MONADO_VERSION, v); }
static void upd_load() {
    FILE *f = xcde_utf8_fopen(path(k_upd_file).c_str(), "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        std::string k = line, v = eq + 1;
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        while (!v.empty() && (v[0] == ' ' || v[0] == '\t')) v.erase(0, 1);
        while (!v.empty() && (v.back() == ' ' || v.back() == '\r' || v.back() == '\n' || v.back() == '\t')) v.pop_back();
        if (k == "check_on_start") g_upd_auto = atoi(v.c_str()) != 0;
        else if (k == "skip_version") g_upd_skip = v;
    }
    fclose(f);
}
static void upd_save() {
    FILE *f = xcde_utf8_fopen(path(k_upd_file).c_str(), "w");
    if (!f) return;
    fprintf(f, "# Monado launcher: update check (GitHub #119)\ncheck_on_start = %d\nskip_version = %s\n", g_upd_auto,
            g_upd_skip.c_str());
    fclose(f);
}
static void open_url(const std::string &url) {
#ifdef _WIN32
    if (!SDL_OpenURL(url.c_str())) shell_open_url(url);
#else
    if (!SDL_OpenURL(url.c_str())) spawn_logged({"xdg-open", url}, "", false);
#endif
}
static std::string upd_releases_page() { return "https://github.com/" MONADO_UPDATE_REPO "/releases"; }
static void upd_start(bool manual) {
    if (g_upd_state == UPD_RUNNING) return;
    g_upd_manual = manual;
    g_upd_banner_closed = false;
    g_upd_error.clear();
    std::string out = path("build/update_check.json"), log = path("build/update_check.log");
    xcde_utf8_remove(out.c_str());
    const std::string url = "https://api.github.com/repos/" MONADO_UPDATE_REPO "/releases/latest";
    // [XCDE] T277: -o is relative (the child's working folder is the root, below): curl.exe is not ours and may decode
    // its argv in the system code page, where an absolute UTF-8 path would be "JoÃ£o" again (GitHub #218).
    std::vector<std::string> args = {"-fsSL", "--max-time", "20", "-H", "Accept: application/vnd.github+json",
                                     "-A", "Monado-launcher/" MONADO_VERSION, "-o", "build/update_check.json", url};
#ifdef _WIN32
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    std::string exe = U8(n ? sys : L"C:\\Windows\\System32") + "\\curl.exe";  // (Windows 10 1803+)
    std::string cmd = "\"" + exe + "\"";
    for (const std::string &a : args) cmd += " \"" + a + "\"";
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE h = CreateFileW(WPath(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) { si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = si.hStdError = h; }
    std::wstring wexe = WPath(exe), wcmd = W(cmd);
    BOOL ok = CreateProcessW(wexe.c_str(), wcmd.data(), NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, WPath(g_root).c_str(), &si, &pi);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok) {
        g_upd_state = UPD_FAILED;
        g_upd_error = "curl.exe could not be started (error " + std::to_string(GetLastError()) + ")";
        return;
    }
    CloseHandle(pi.hThread);
    g_upd_proc = pi.hProcess;
#else
    // AppImage: its LD_LIBRARY_PATH points at the bundled libraries, which are not the host curl's - drop those
    // entries for the child (restored right after)
    std::string ld = env_u8("LD_LIBRARY_PATH"), appdir = env_u8("APPDIR");
    std::string old_ld = ld;
    if (!ld.empty() && !appdir.empty()) {
        std::string kept, item;
        for (size_t i = 0; i <= old_ld.size(); i++) {
            if (i < old_ld.size() && old_ld[i] != ':') { item += old_ld[i]; continue; }
            if (!item.empty() && item.compare(0, appdir.size(), appdir) != 0) kept += (kept.empty() ? "" : ":") + item;
            item.clear();
        }
        if (kept.empty()) unsetenv("LD_LIBRARY_PATH");
        else setenv("LD_LIBRARY_PATH", kept.c_str(), 1);
    }
    std::vector<std::string> av = {"curl"};
    av.insert(av.end(), args.begin(), args.end());
    pid_t pid = spawn_logged(av, log, true);
    int spawn_err = errno;
    if (!ld.empty() && !appdir.empty()) setenv("LD_LIBRARY_PATH", old_ld.c_str(), 1);
    if (!pid) {
        g_upd_state = UPD_FAILED;
        g_upd_error = std::string("curl could not be started (") + strerror(spawn_err) + ")";
        return;
    }
    g_upd_proc = pid;
#endif
    g_upd_state = UPD_RUNNING;
}
static void upd_stop() {  // (closing the launcher)
#ifdef _WIN32
    if (g_upd_proc) { TerminateProcess(g_upd_proc, 1); CloseHandle(g_upd_proc); g_upd_proc = NULL; }
#else
    if (g_upd_proc) { kill(-g_upd_proc, SIGTERM); waitpid(g_upd_proc, NULL, 0); g_upd_proc = 0; }
#endif
}
static void upd_poll() {
    if (g_upd_state != UPD_RUNNING) return;
    int code;
#ifdef _WIN32
    if (WaitForSingleObject(g_upd_proc, 0) != WAIT_OBJECT_0) return;
    DWORD c = 1;
    GetExitCodeProcess(g_upd_proc, &c);
    CloseHandle(g_upd_proc);
    g_upd_proc = NULL;
    code = (int)c;
#else
    int st = 0;
    if (waitpid(g_upd_proc, &st, WNOHANG) != g_upd_proc) return;
    g_upd_proc = 0;
    code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
    std::string json;
    if (FILE *f = xcde_utf8_fopen(path("build/update_check.json").c_str(), "rb")) {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0 && json.size() < (4u << 20)) json.append(b, n);
        fclose(f);
    }
    std::string err;
    if (code != 0 || json.empty()) {
        g_upd_state = UPD_FAILED;
        std::string why = read_line(path("build/update_check.log"));  // (curl's own message, e.g. a TLS or DNS error)
        g_upd_error = why.empty() ? "curl ended with code " + std::to_string(code) : why;
    } else if (!upd_parse_release(json, IS_WINDOWS, g_upd_rel, err)) {
        g_upd_state = UPD_FAILED;
        g_upd_error = err;
    } else {
        // (a development build is not offered releases: it is newer or older than any of them)
        g_upd_state = upd_is_release_build() && upd_compare(g_upd_rel.tag.c_str(), MONADO_VERSION) > 0 ? UPD_NEWER : UPD_CURRENT;
    }
    llog("update check: %s (latest %s, this %s%s%s)", g_upd_state == UPD_NEWER ? "newer release" :
         g_upd_state == UPD_CURRENT ? "up to date" : "failed", g_upd_rel.tag.c_str(), MONADO_VERSION,
         g_upd_error.empty() ? "" : ": ", g_upd_error.c_str());
}
static std::string upd_size_text(long long b) {
    char s[32];
    snprintf(s, sizeof s, "%.0f MB", b / 1048576.0);
    return s;
}
static void upd_notes_popup() {
    ImGui::SetNextWindowSize(ImVec2(680 * g_scale, 480 * g_scale), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("##update_notes", NULL, ImGuiWindowFlags_NoSavedSettings)) return;
    ImGui::TextColored(monado_teal(), "%s", upd_latin1(g_upd_rel.title.empty() ? g_upd_rel.tag : g_upd_rel.title).c_str());
    ImGui::TextDisabled(g.ui_lang ? "Version %s - you have %s" : "Versión %s - tienes la %s",
                        upd_display(g_upd_rel.tag).c_str(), upd_display(MONADO_VERSION).c_str());
    ImGui::Separator();
    static std::string shown_tag, notes;
    if (shown_tag != g_upd_rel.tag) { shown_tag = g_upd_rel.tag; notes = upd_plain_notes(g_upd_rel.notes, 12000); }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));  // (not the banner's colour, which is pushed around it)
    ImGui::BeginChild("notes", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 1.4f), ImGuiChildFlags_Borders);
    ImGui::TextWrapped("%s", notes.empty() ? (g.ui_lang ? "(this release has no notes)" : "(esta versión no tiene notas)")
                                           : notes.c_str());
    ImGui::EndChild();
    ImGui::PopStyleColor();
    if (!g_upd_rel.asset_url.empty()) {
        if (ImGui::Button(g.ui_lang ? "Download" : "Descargar")) open_url(g_upd_rel.asset_url);
        ImGui::SetItemTooltip("%s (%s)", g_upd_rel.asset_name.c_str(), upd_size_text(g_upd_rel.asset_size).c_str());
        ImGui::SameLine();
    }
    if (ImGui::Button(g.ui_lang ? "Open release page" : "Abrir la página de la versión"))
        open_url(g_upd_rel.page.empty() ? upd_releases_page() : g_upd_rel.page);
    ImGui::SameLine();
    if (ImGui::Button(g.ui_lang ? "Close" : "Cerrar")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
// (under the header, every frame) the banner for a newer release
static void upd_banner() {
    upd_poll();
    bool skipped = !g_upd_manual && !g_upd_skip.empty() && upd_plain(g_upd_skip) == upd_plain(g_upd_rel.tag);
    if (g_upd_state == UPD_NEWER && !g_upd_banner_closed && !skipped) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.22f, 0.24f, 1));
        ImGui::BeginChild("update_banner", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(monado_teal(), g.ui_lang ? "Monado %s is available" : "Monado %s ya está disponible",
                           upd_display(g_upd_rel.tag).c_str());
        ImGui::SameLine();
        ImGui::TextDisabled(g.ui_lang ? "(you have %s)" : "(tienes la %s)", upd_display(MONADO_VERSION).c_str());
        ImGui::SameLine();
        if (ImGui::Button(g.ui_lang ? "What's new" : "Novedades")) ImGui::OpenPopup("##update_notes");
        ImGui::SameLine();
        if (ImGui::Button(g.ui_lang ? "Download" : "Descargar"))
            open_url(!g_upd_rel.asset_url.empty() ? g_upd_rel.asset_url : g_upd_rel.page.empty() ? upd_releases_page() : g_upd_rel.page);
        ImGui::SetItemTooltip("%s", g.ui_lang ?
            "Opens the download in your browser. To update, extract the new package (or replace the AppImage); keep your\n"
            "save/ folder and xcde.ini. The game code is built again from your dump on the first start." :
            "Abre la descarga en el navegador. Para actualizar, extrae el paquete nuevo (o sustituye el AppImage);\n"
            "conserva la carpeta save/ y xcde.ini. El código del juego se vuelve a preparar desde tu volcado al iniciar.");
        ImGui::SameLine();
        if (ImGui::Button(g.ui_lang ? "Skip this version" : "Omitir esta versión")) {
            g_upd_skip = upd_plain(g_upd_rel.tag);
            upd_save();
            g_upd_banner_closed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button(g.ui_lang ? "Later" : "Más tarde")) g_upd_banner_closed = true;
        upd_notes_popup();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
}
// (Home tab) the version, the startup setting and a manual check
static void upd_section() {
    ImGui::SeparatorText(g.ui_lang ? "Updates" : "Actualizaciones");
    ImGui::TextDisabled(g.ui_lang ? "This version: %s" : "Esta versión: %s", upd_display(MONADO_VERSION).c_str());
    if (ImGui::Checkbox(g.ui_lang ? "Check for updates when the launcher starts" : "Buscar actualizaciones al abrir el launcher",
                        &g_upd_auto)) upd_save();
    ImGui::SetItemTooltip("%s", g.ui_lang ? "Asks GitHub for the latest release (" MONADO_UPDATE_REPO "). Nothing is installed by itself." :
                                            "Pregunta a GitHub por la última versión (" MONADO_UPDATE_REPO "). No se instala nada solo.");
    ImGui::BeginDisabled(g_upd_state == UPD_RUNNING);
    if (ImGui::Button(g_upd_state == UPD_RUNNING ? (g.ui_lang ? "Checking..." : "Buscando...") :
                      (g.ui_lang ? "Check for updates" : "Buscar actualizaciones"))) upd_start(true);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(g.ui_lang ? "Releases page" : "Página de versiones")) open_url(upd_releases_page());
    switch (g_upd_state) {
    case UPD_NEWER:
        ImGui::TextColored(monado_teal(), g.ui_lang ? "Monado %s is available." : "Monado %s ya está disponible.",
                           upd_plain(g_upd_rel.tag).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(g.ui_lang ? "Show" : "Ver")) { g_upd_manual = true; g_upd_banner_closed = false; }
        break;
    case UPD_CURRENT:
        if (upd_is_release_build())
            ImGui::TextWrapped(g.ui_lang ? "You have the latest version (%s)." : "Tienes la última versión (%s).",
                               upd_plain(g_upd_rel.tag).c_str());
        else
            ImGui::TextWrapped(g.ui_lang ? "The latest release is %s (this is a development build)." :
                               "La última versión publicada es la %s (este es un build de desarrollo).",
                               upd_plain(g_upd_rel.tag).c_str());
        break;
    case UPD_FAILED:
        ImGui::TextWrapped(g.ui_lang ? "Could not check for updates: %s" : "No se pudo buscar actualizaciones: %s",
                           g_upd_error.c_str());
        break;
    default: break;
    }
}

static XcdeGpu *adapters;
static uint32_t adapter_count;
static bool probed;
static char gpu_error[512];
static void ensure_adapters() { if (!probed) { adapters=xcde_gpu_scan(&adapter_count,gpu_error,sizeof gpu_error); probed=true; } }
static void tab_home() {
    ensure_adapters();
    ImGui::SeparatorText(g.ui_lang ? "Ready to play" : "Preparar partida");
    const XcdeGpuInfo *gpu=xcde_gpu_preference(adapters,adapter_count,g.gpu_uuid,g.gpu_index);
    ImGui::TextDisabled("%s",g.ui_lang ? "Selected graphics adapter" : "Adaptador gráfico seleccionado");
    ImGui::TextWrapped("%s",gpu ? gpu->name : (g.ui_lang ? "No compatible adapter detected" : "Sin adaptador compatible detectado"));
    if (*gpu_error) ImGui::TextWrapped("%s",gpu_error);
    ImGui::Spacing();
    Settings v=quality_settings(); monado_quality_controls(&v,g.ui_lang!=0); quality_from_settings(v);
    ImGui::Spacing();
    ImGui::TextWrapped("%s",g.ui_lang ? "For modest hardware, start with Potato and a 30 FPS target. Quality and frame rate are independent." :
        "En equipos modestos, empieza con Patata y un objetivo de 30 FPS. La calidad y los FPS se eligen por separado.");
    ImGui::SeparatorText(g.ui_lang ? "Shader preparation" : "Preparación de shaders");
    int pc = pc_status();  // (memoized; UNKNOWN retries after a short backoff only when the probe was quick)
    if (pc == PC_STATUS_CURRENT)
        ImGui::TextWrapped("%s", g.ui_lang ? "Prepared for this build and these game files. New areas can still need additional variants." :
            "Preparados para este build y estos archivos del juego. Algunas zonas aún pueden necesitar variantes adicionales.");
    else if (pc == PC_STATUS_UNREADABLE)
        ImGui::TextWrapped("%s", T("No se pudieron leer los archivos del juego; se omitió la precompilación de shaders."));
    else if (pc == PC_STATUS_DISABLED)
        ImGui::TextWrapped("%s", pc_idle_text(pc));
    else if (pc == PC_STATUS_UNKNOWN)
        ImGui::TextWrapped("%s", T("No se pudo verificar la caché de shaders. JUGAR reintenta; el juego puede compilarlos según los necesita."));
    else
        ImGui::TextWrapped("%s", g.ui_lang ? "Play prepares the shader cache first. Progress can be resumed." :
            "Jugar prepara primero la cache de shaders. El progreso se puede retomar.");
    {
        const bool gc_ok = gc_ready();
        bool skip_ui = gc_ok ? g.skip_launcher : false;
        ImGui::SeparatorText(g.ui_lang ? "Startup" : "Inicio");
        ImGui::BeginDisabled(!gc_ok);
        if (ImGui::Checkbox(g.ui_lang ? "Skip launcher on startup" : "Omitir launcher al iniciar", &skip_ui))
            g.skip_launcher = skip_ui;
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
            ImGui::SetTooltip("%s", !gc_ok
                ? (g.ui_lang ? "Build the game code first (click Play once) before enabling this option."
                             : "Prepara primero el código del juego (pulsa Jugar una vez) antes de activar esta opción.")
                : (g.ui_lang ? "Starts the game directly on launch instead of opening the launcher.\nTo open the launcher again, untick this option in the in-game F1 menu (Start + Select on gamepad) and click Apply, or launch with --launcher."
                             : "Inicia el juego directamente al abrir en lugar de mostrar el launcher.\nPara volver a abrir el launcher, desmarca esta opción en el menú F1 del juego (Start + Select en mando) y pulsa Aplicar, o inicia con --launcher."));
    }
    ImGui::SeparatorText(g.ui_lang ? "Game files" : "Archivos del juego");
    {
        std::string shown_dump = g.game_dump[0] ? std::string(g.game_dump) : path("targets");
        ImGui::TextDisabled("%s", g.ui_lang ? "Game dump path (remembered in xcde.ini)" : "Ruta del volcado (guardada en xcde.ini)");
        ImGui::TextWrapped("%s", shown_dump.c_str());
        ImGui::BeginDisabled(gc_running());
        if (ImGui::Checkbox(g.ui_lang ? "Store generated game code in dump folder (or next to .nup/.nsp)"
                                      : "Guardar código del juego en la carpeta del volcado (o junto al .nup/.nsp)",
                            &g.gamebuild_in_dump)) {
            g_gc_auto = false;
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", g.ui_lang
            ? "Places the generated gamebuild/ folder inside your dump folder (or next to your .nup/.nsp file) instead of the app data folder."
            : "Guarda la carpeta generada gamebuild/ dentro de tu carpeta del volcado (o junto al archivo .nup/.nsp) en lugar de la carpeta de datos.");
    }
    upd_section();  // GitHub #119
}
static void make_report();
static uint64_t dir_size_bytes(const std::string &dir) {
    uint64_t total = 0;
    struct Ctx { uint64_t *total; };
    Ctx ctx{&total};
    SDL_EnumerateDirectory(dir.c_str(), [](void *ud, const char *dirname, const char *fname) -> SDL_EnumerationResult {
        if (!fname || fname[0] == '.') return SDL_ENUM_CONTINUE;
        std::string full = std::string(dirname) + fname;
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(full.c_str(), &pi)) {
            if (pi.type == SDL_PATHTYPE_FILE) *static_cast<Ctx *>(ud)->total += pi.size;
            else if (pi.type == SDL_PATHTYPE_DIRECTORY) *static_cast<Ctx *>(ud)->total += dir_size_bytes(full);
        }
        return SDL_ENUM_CONTINUE;
    }, &ctx);
    return total;
}

static void open_or_create_folder(const char *rel) {
    std::string p = path(rel);
    SDL_CreateDirectory(p.c_str());
#ifdef _WIN32
    shell_open(p);
#else
    open_folder(p);
#endif
}

static void clear_loose_spv_dir(const std::string &dir) {
    // A loose SPIR-V entry is a file directly in cache/spirv. Do not recurse: a directory there is not ours to delete.
    SDL_EnumerateDirectory(dir.c_str(), [](void *, const char *dirname, const char *fname) -> SDL_EnumerationResult {
        if (!fname || !*fname) return SDL_ENUM_CONTINUE;
        std::string full = std::string(dirname) + fname;
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(full.c_str(), &pi) && pi.type == SDL_PATHTYPE_FILE) SDL_RemovePath(full.c_str());
        return SDL_ENUM_CONTINUE;
    }, NULL);
    SDL_RemovePath(dir.c_str());
}
static void clear_shader_cache() {
    static const char *const files[] = {
        "cache/spirv.pack", "cache/spirv.idx", "cache/vk_pipelines.bin", "cache/variants.bin",
        "cache/precompile_inflight.bin", "cache/precompile_progress.txt", "cache/precompile_skip.txt",
        "cache/precompile_done.txt", "cache/precompile_loose_done.txt"
    };
    for (const char *f : files) SDL_RemovePath(path(f).c_str());
    clear_loose_spv_dir(path("cache/spirv"));  // (loose SPIR-V mode: the individual .spv files are the cache)
    pc_forget();  // (the cache the memoized CURRENT/STALE answer described is gone)
    g_status.clear();  // (and the footer must not keep the old "shaders prepared" line)
}

static void tab_diagnostics() {
    const bool en = g.ui_lang != 0;
    if (ImGui::Button(T("Crear reporte"))) make_report();
    ImGui::TextWrapped("%s",en ? "Includes configuration and logs; excludes saves and game files." : "Incluye configuración y registros; excluye partidas y archivos del juego.");

    ImGui::SeparatorText(en ? "Cache & Maintenance" : "Caché y mantenimiento");
    static uint64_t cache_bytes = 0;
    static bool cache_measured = false, confirm_clear = false, cache_cleared = false;
    static Uint64 confirm_at = 0;
    if (!cache_measured) { cache_bytes = dir_size_bytes(path("cache")); cache_measured = true; }
    ImGui::Text(en ? "Shader / pipeline cache size: %.1f MiB" : "Tamaño de la caché de shaders / pipelines: %.1f MiB",
                (double)cache_bytes / (1024.0 * 1024.0));
    ImGui::BeginDisabled(pc_running() || gc_running());
    if (ImGui::Button(en ? "Clear shader cache" : "Limpiar caché de shaders")) {
        if (confirm_clear) {
            clear_shader_cache();
            cache_bytes = dir_size_bytes(path("cache"));
            confirm_clear = false;
            cache_cleared = true;
        } else {
            confirm_clear = true;
            cache_cleared = false;
            confirm_at = SDL_GetTicks();
        }
    }
    ImGui::EndDisabled();
    if (confirm_clear && SDL_GetTicks() - confirm_at > 3000) confirm_clear = false;
    if (confirm_clear) { ImGui::SameLine(); ImGui::TextColored(ImVec4(1, 0.75f, 0.25f, 1), "%s", en ? "Click again to confirm." : "Pulsa otra vez para confirmar."); }
    else if (cache_cleared) { ImGui::SameLine(); ImGui::TextDisabled("%s", en ? "Cache cleared." : "Caché limpiada."); }
    if (ImGui::Button(en ? "Open logs folder" : "Abrir carpeta de registros")) open_or_create_folder("build");
    ImGui::SameLine();
    if (ImGui::Button(en ? "Open screenshots" : "Abrir capturas")) open_or_create_folder("screenshots");
    ImGui::SameLine();
    if (ImGui::Button(en ? "Open saves folder" : "Abrir partidas")) open_or_create_folder("save");

    // [XCDE] environment variables for the game: NAME=VALUE rows, saved to xcde_env.ini and applied when PLAY starts
    // the game (or the shader precompiler). Useful for the XCDE_* diagnostic switches (e.g. XCDE_RSC_PIXEL=1).
    ImGui::SeparatorText(T("Variables de entorno"));
    ImGui::TextWrapped("%s", T("Se pasan al juego al iniciar. Ejemplo: XCDE_RSC_PIXEL=1 (se aplica la próxima vez que pulses JUGAR)."));
    ImGui::TextDisabled("%s", T("Se guardan en xcde_env.ini (también puedes editarlas ahí)."));
    ImGui::TextWrapped("%s", en
        ? "Grass optimizations are enabled by default. Set XCDE_FOLIAGE_BLOCK_REUSE, XCDE_FOLIAGE_CELL_BULK, or XCDE_FOLIAGE_BATCH to 0 to disable the corresponding optimization."
        : "Las optimizaciones de la hierba están activadas por defecto. Pon XCDE_FOLIAGE_BLOCK_REUSE, XCDE_FOLIAGE_CELL_BULK o XCDE_FOLIAGE_BATCH a 0 para desactivar la optimización correspondiente.");
    int focus_row = -1;  // (an existing blank row is reused instead of adding another one)
    bool env_changed = false;
    ImGui::BeginDisabled(g.nenv >= NENV);
    if (ImGui::Button(T("Añadir variable"))) {
        for (int i = 0; i < g.nenv; i++) if (!g.env[i].name[0]) { focus_row = i; break; }
        if (focus_row < 0) {
            EnvVar &e = g.env[g.nenv++];
            memset(&e, 0, sizeof e);
            focus_row = g.nenv - 1;
        }
        env_changed = true;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%d / %d", g.nenv, NENV);
    if (ImGui::BeginTable("env_vars", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(T("Nombre"), ImGuiTableColumnFlags_WidthStretch, 0.36f);
        ImGui::TableSetupColumn(T("Valor"), ImGuiTableColumnFlags_WidthStretch, 0.64f);
        ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed, 88 * g_scale);
        ImGui::TableHeadersRow();
        int remove = -1;
        for (int i = 0; i < g.nenv; i++) {
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (i == focus_row) ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##name", g.env[i].name, sizeof g.env[i].name, ImGuiInputTextFlags_CharsNoBlank);
            if (ImGui::IsItemDeactivatedAfterEdit()) env_changed = true;
            ImGui::TableSetColumnIndex(1);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##value", g.env[i].value, sizeof g.env[i].value);
            if (ImGui::IsItemDeactivatedAfterEdit()) env_changed = true;
            ImGui::TableSetColumnIndex(2);
            if (ImGui::SmallButton(T("Quitar"))) remove = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (remove >= 0) {
            for (int i = remove; i + 1 < g.nenv; i++) g.env[i] = g.env[i + 1];
            g.nenv--;
            env_changed = true;
        }
    }
    if (env_changed) {
        apply_env();  // (the rows are status/precompile inputs: make the edit effective before the next action)
        pc_env_changed();
    }
    if (!g.nenv) ImGui::TextDisabled("%s", T("No hay variables de entorno."));
    bool bad_name = false;
    for (int i = 0; i < g.nenv; i++) if (g.env[i].name[0] && !env_name_valid(g.env[i].name)) bad_name = true;
    if (bad_name) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", T("Nombre no válido: usa letras, números y _ (sin empezar por un número)."));

    ensure_adapters();
    ImGui::SeparatorText(g.ui_lang ? "Adapter diagnostics" : "Diagnóstico del adaptador");
    for (uint32_t i=0;i<adapter_count;i++) {
        const XcdeGpuInfo &v=adapters[i].info;
        ImGui::TextWrapped("%s",v.name); ImGui::TextWrapped("%s",v.reason);
        ImGui::Text("Vulkan %u.%u | driver %u | max buffer %u MiB",VK_API_VERSION_MAJOR(v.api),VK_API_VERSION_MINOR(v.api),v.driver,v.max_storage_range>>20);
        ImGui::Separator();
    }
    ImGui::TextWrapped("%s",g.ui_lang ? "Gameplay compatibility is verified per GPU and driver. Capability detection alone is not certification." :
        "La compatibilidad jugable se comprueba por GPU y controlador. Detectar capacidades no certifica el juego.");
    ImGui::TextWrapped("%s",g.ui_lang ? "Frame metrics: start using Play Monado (performance metrics).bat. Reports distinguish native FPS, GPU work and waits." :
        "Metricas: inicia con Play Monado (performance metrics).bat. El informe distingue FPS nativos, trabajo GPU y esperas.");
}

static void tab_graphics() {
    Settings initial=quality_settings();
    Settings editable=initial; monado_quality_controls(&editable,g.ui_lang!=0); quality_from_settings(editable);
    XcdeQuality before=xcde_quality_current(&editable); int preset_before=g.quality_preset;

    ensure_adapters();
    const XcdeGpuInfo *selected_gpu=xcde_gpu_preference(adapters,adapter_count,g.gpu_uuid,g.gpu_index);
    static uint32_t loader_api=xcde_vk_loader_version();
    bool route_fallback;
    int route=selected_gpu ? xcde_vulkan_route(selected_gpu->vulkan_routes,10+(int)VK_API_VERSION_MINOR(loader_api),g.vulkan_api,&route_fallback) : 0;
#ifdef _WIN32
    bool dlss_files=exists("build/sl.interposer.dll") && exists("build/sl.common.dll") && exists("build/sl.dlss.dll") && exists("build/nvngx_dlss.dll");
#else
    auto linux_dlss_runtime_present = []() {
        auto file_exists = [](const char *p) {
            if (!p || !*p) return false;
            if (p[0] == '/') {
                SDL_PathInfo pi;
                return SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_FILE;
            }
            return exists(p);
        };
        bool has_adapter = false, has_ngx = false;
        std::string env_lib = env_u8("MONADO_DLSS_LIBRARY");
        if (file_exists(env_lib.c_str())) has_adapter = true;
        if (!has_adapter && file_exists("build/linux/libmonado_dlss.so")) has_adapter = true;
        std::string env_dir = env_u8("MONADO_DLSS_DIR");
        char probe[4096];
        if (!env_dir.empty() && snprintf(probe, sizeof probe, "%s/libnvidia-ngx-dlss.so.310.9.1", env_dir.c_str()) < (int)sizeof probe && file_exists(probe))
            has_ngx = true;
        if (!has_ngx && (file_exists("dlss/libnvidia-ngx-dlss.so.310.9.1") || file_exists("build/linux/libnvidia-ngx-dlss.so.310.9.1")))
            has_ngx = true;
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0 && (size_t)n < sizeof exe) {
            exe[n] = 0;
            if (char *slash = strrchr(exe, '/')) {
                *slash = 0;
                if (!has_adapter) {
                    if ((snprintf(probe, sizeof probe, "%s/libmonado_dlss.so", exe) < (int)sizeof probe && file_exists(probe)) ||
                        (snprintf(probe, sizeof probe, "%s/../lib/libmonado_dlss.so", exe) < (int)sizeof probe && file_exists(probe)))
                        has_adapter = true;
                }
                if (!has_ngx) {
                    if ((snprintf(probe, sizeof probe, "%s/libnvidia-ngx-dlss.so.310.9.1", exe) < (int)sizeof probe && file_exists(probe)) ||
                        (snprintf(probe, sizeof probe, "%s/../share/monado/dlss/libnvidia-ngx-dlss.so.310.9.1", exe) < (int)sizeof probe && file_exists(probe)) ||
                        (snprintf(probe, sizeof probe, "%s/../lib/libnvidia-ngx-dlss.so.310.9.1", exe) < (int)sizeof probe && file_exists(probe)))
                        has_ngx = true;
                }
            }
        }
        return has_adapter && has_ngx;
    };
    bool dlss_files=linux_dlss_runtime_present();
#endif
    bool dlss_candidate=selected_gpu && selected_gpu->vendor==0x10de && route>=13 && dlss_files;
    if (ImGui::CollapsingHeader(g.ui_lang ? "Advanced GPU / Vulkan (restart)" : "GPU / Vulkan avanzado (reiniciar)")) {
    ImGui::SeparatorText("GPU / Vulkan");
    xcde_gpu_picker(g.ui_lang ? "Graphics adapter" : "Adaptador gráfico", g.gpu_uuid, sizeof g.gpu_uuid,
                    &g.gpu_index, adapters, adapter_count, g.ui_lang != 0);
    xcde_vulkan_picker(selected_gpu, loader_api, &g.vulkan_api, g.ui_lang != 0);
    if (*gpu_error) ImGui::TextWrapped("%s", gpu_error);
    if (ImGui::Button(g.ui_lang ? "Refresh adapters" : "Actualizar adaptadores")) { free(adapters); adapters = nullptr; probed = false; }
    {   // [XCDE] Occlusion culling override (oq_enabled in exec.c): automatic = on, overridable here
        // and from the in-game menu (xcde.ini occlusion = auto | off | on, read at startup).
        static const char *occl_ui[] = {"Automático (activada)", "Desactivada", "Activada"};
        static const char *occl_en[] = {"Automatic (on)", "Off", "On"};
        int occl = g.occlusion == 0 ? 1 : g.occlusion == 1 ? 2 : 0;
        if (monado_combo(g.ui_lang ? "Occlusion culling (restart)" : "Culling por oclusión (al reiniciar)",
                         &occl, g.ui_lang ? occl_en : occl_ui, 3))
            g.occlusion = occl == 1 ? 0 : occl == 2 ? 1 : -1;
        ImGui::SetItemTooltip("%s", T("Desactiva el culling por oclusión si desaparece el suelo o algún objeto con tu GPU/controlador.\n"
                                "Automático: activado."));
    }
    ImGui::TextDisabled(g.ui_lang ? "GPU changes apply on next launch." : "Los cambios GPU se aplican al iniciar el juego.");
    }
    ImGui::SeparatorText(T("Pantalla"));
    ImGui::Checkbox(T("Pantalla completa"), &g.fullscreen);
    {
        const char *fs_modes[] = {g.ui_lang ? "Borderless (desktop)" : "Sin bordes (escritorio)",
                                  g.ui_lang ? "Exclusive fullscreen" : "Pantalla completa exclusiva"};
        int fm = g.fullscreen_mode == FULLSCREEN_EXCLUSIVE ? 1 : 0;
        ImGui::SetNextItemWidth(260 * g_scale);
        if (monado_combo(g.ui_lang ? "Fullscreen mode" : "Modo pantalla completa", &fm, fs_modes, 2))
            g.fullscreen_mode = fm ? FULLSCREEN_EXCLUSIVE : FULLSCREEN_BORDERLESS;
    }
    {   // [XCDE] Display / Monitor picker
        int ndisp = 0;
        SDL_DisplayID *disps = SDL_GetDisplays(&ndisp);
        char dpreview[128];
        if (g.display_index < 0 || !disps || g.display_index >= ndisp) {
            snprintf(dpreview, sizeof dpreview, "%s", g.ui_lang ? "Automatic (current display)" : "Automático (pantalla actual)");
        } else {
            const char *dn = SDL_GetDisplayName(disps[g.display_index]);
            snprintf(dpreview, sizeof dpreview, "%d: %s", g.display_index + 1, dn ? dn : "Display");
        }
        ImGui::SetNextItemWidth(300 * g_scale);
        if (monado_begin_combo(g.ui_lang ? "Display / Monitor" : "Monitor / Pantalla", dpreview)) {
            if (ImGui::Selectable(g.ui_lang ? "Automatic (current display)" : "Automático (pantalla actual)", g.display_index < 0))
                g.display_index = -1;
            for (int i = 0; disps && i < ndisp && i < 16; i++) {
                const char *dn = SDL_GetDisplayName(disps[i]);
                char item[144];
                snprintf(item, sizeof item, "%d: %s", i + 1, dn ? dn : "Display");
                if (ImGui::Selectable(item, g.display_index == i)) g.display_index = i;
            }
            ImGui::EndCombo();
        }
        SDL_free(disps);
    }
    const char *aspects[] = {g.ui_lang ? "Automatic" : "Automático", g.ui_lang ? "Original 16:9" : "16:9 original"};
    monado_combo(g.ui_lang ? "Aspect ratio" : "Relación de aspecto", &g.aspect, aspects, 2);
    ImGui::SetNextItemWidth(260 * g_scale);
    ImGui::SliderInt(g.ui_lang ? "HUD size" : "Tamaño del HUD", &g.ui_scale, UI_SCALE_MIN, 100, "%d %%");  // GitHub #121
    g.ui_scale = ui_scale_percent(g.ui_scale);
    ImGui::SetItemTooltip("%s", g.ui_lang
        ? "Shrinks the field and battle HUD towards its corners. Menus keep the game's own size.\nAlso in the game's F1 menu, Graphics tab (applies at once)."
        : "Reduce el HUD de exploración y combate hacia sus esquinas. Los menús mantienen el tamaño del juego.\nTambién en el menú F1 del juego, pestaña Gráficos (se aplica al instante).");
    ImGui::SetNextItemWidth(260 * g_scale);
    {
        int wi = xcde_window_size_index(g.win_w, g.win_h);
        char current[48];
        if (wi >= 0) snprintf(current, sizeof current, "%s", k_wins[wi]);
        else snprintf(current, sizeof current, g.ui_lang ? "Custom (%dx%d)" : "Personalizado (%dx%d)", g.win_w, g.win_h);
        if (monado_begin_combo(T("Tamaño de la ventana"), current)) {
            for (int i = 0; i < k_nwins; i++) {
                if (ImGui::Selectable(k_wins[i], i == wi)) {
                    int w, h;
                    if (xcde_window_size_parse(k_wins[i], &w, &h)) {
                        g.win_w = w;
                        g.win_h = h;
                    }
                }
                if (i == wi) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }
    ImGui::SeparatorText(T("Resolución y escalado"));
    ImGui::SetNextItemWidth(360 * g_scale);
    monado_combo(T("Resolución interna"), &g.res, TL(k_res_ui, 8).p, 8);
    ImGui::TextDisabled("%s", T("El juego original renderiza a 720p. Más resolución = imagen más nítida y más carga para la GPU."));
    const char *ups[] = {"Bilineal (suave)", "AMD FSR 1.0 (nítido)", "AMD FSR 3.1 (temporal, cualquier GPU)",
                         "NVIDIA DLSS (temporal, GPU RTX)", "AMD FSR 4 Lite (temporal, nativo)"};
    const int nups = 5;  // [XCDE] T-FSR4-LITE: the native component (Linux and Windows)
    ImGui::SetNextItemWidth(320 * g_scale);
    const char *up_preview = g.upscaler_auto ? (g.ui_lang ? "Automatic (DLSS / FSR 4 / FSR 3 by GPU)" : "Automático (DLSS / FSR 4 / FSR 3 según la GPU)") : T(ups[g.upscaler]);
    if (monado_begin_combo(T("Escalado / antialiasing"), up_preview)) {
        if (ImGui::Selectable(g.ui_lang ? "Automatic (recommended)" : "Automático (recomendado)", g.upscaler_auto)) g.upscaler_auto = true;
        // [XCDE] runtime/upscaler_policy.h decides at launch
        ImGui::SetItemTooltip("%s", g.ui_lang ? "DLSS on NVIDIA RTX; FSR 4 on AMD RDNA 4, and on RDNA 2/3 and Intel Arc cards with 8 GB or more; FSR 3.1 on integrated GPUs and smaller cards." :
            "DLSS en NVIDIA RTX; FSR 4 en AMD RDNA 4, y en RDNA 2/3 e Intel Arc con 8 GB o más; FSR 3.1 en GPU integradas y tarjetas menores.");
        for (int i = 0; i < nups; ++i) {
            ImGui::BeginDisabled(i == 3 && !dlss_candidate);
            if (ImGui::Selectable(T(ups[i]), !g.upscaler_auto && g.upscaler == i)) { g.upscaler_auto = false; g.upscaler = i; }
            ImGui::EndDisabled();
            if (i == 3 && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
#ifdef _WIN32
                ImGui::SetTooltip("%s", g.ui_lang ? "Requires NVIDIA RTX, Vulkan 1.3+ and official DLLs. SDK confirms support at launch." :
                    "Requiere NVIDIA RTX, Vulkan 1.3+ y DLL oficiales. El SDK confirma compatibilidad al iniciar.");
#else
                ImGui::SetTooltip("%s", g.ui_lang ? "Requires NVIDIA RTX, Vulkan 1.3+ and the Linux NVIDIA NGX DLSS runtime. SDK confirms support at launch." :
                    "Requiere NVIDIA RTX, Vulkan 1.3+ y el runtime NVIDIA NGX DLSS para Linux. El SDK confirma compatibilidad al iniciar.");
#endif
        }
        ImGui::EndCombo();
    }
#ifdef _WIN32
    if (!dlss_files) ImGui::TextDisabled(g.ui_lang ? "DLSS: official NVIDIA runtime not installed." : "DLSS: falta el paquete oficial NVIDIA.");
#else
    if (!dlss_files) ImGui::TextDisabled(g.ui_lang ? "DLSS: Linux NVIDIA NGX runtime not installed (run setup_linux_dlss.py or place libnvidia-ngx-dlss.so.310.9.1 in dlss/)."
                                                   : "DLSS: falta el runtime NVIDIA NGX para Linux (ejecuta setup_linux_dlss.py o coloca libnvidia-ngx-dlss.so.310.9.1 en dlss/).");
#endif
    if (!g.upscaler_auto && g.upscaler == 4) fp_section();  // [XCDE] FSR 4 Lite's model files (prepared on this PC)
    else if (dlss_candidate) ImGui::TextDisabled(g.ui_lang ? "DLSS runtime installed; GPU/driver checked on launch." : "DLSS instalado; la GPU/controlador se comprueba al iniciar.");
    ImGui::SetItemTooltip("%s", T("FSR 1.0: escalado espacial, solo cuando la resolución interna es menor que la ventana.\n"
                          "FSR 3.1 y DLSS: reconstrucción temporal - renderizan a menos resolución (según la calidad)\n"
                          "y reconstruyen la imagen de la ventana con varios frames: más FPS y bordes sin dientes.\n"
                          "Sustituyen al antialiasing temporal del juego. DLSS necesita una GPU NVIDIA RTX; si no\n"
                          "está disponible se usa FSR 3.1."));
    if (g.upscaler == 1 || g.upscaler == 2 || g.upscaler == 4) {  // [XCDE] RCAS strength (FSR 1 / FSR 3 / FSR 4 Lite), also live in F1
        float sharp = g.sharpness >= 0.0f ? g.sharpness : g.upscaler == 1 ? 0.9f : 0.3f;
        ImGui::SetNextItemWidth(320 * g_scale);
        if (ImGui::SliderFloat(g.ui_lang ? "Sharpening (RCAS)" : "Nitidez (RCAS)", &sharp, 0.0f, 1.0f, "%.2f")) g.sharpness = sharp;
        ImGui::SetItemTooltip("%s", g.ui_lang ? "0 = off, 1 = maximum. Default: FSR 1 0.90, FSR 3 / FSR 4 Lite 0.30 (as before)."
                                              : "0 = desactivada, 1 = máxima. Predeterminada: FSR 1 0,90, FSR 3 / FSR 4 Lite 0,30 (como antes).");
        if (g.sharpness >= 0.0f) {
            ImGui::SameLine();
            if (ImGui::SmallButton(g.ui_lang ? "Default" : "Predeterminada")) g.sharpness = -1.0f;
        }
    }
    if (g.upscaler >= 2 || (g.upscaler_auto && dlss_candidate)) {
        const char *uq[] = {"Nativo (solo antialiasing: DLAA / FSR Native AA)", "Calidad (67 %)", "Equilibrado (59 %)",
                            "Rendimiento (50 %)", "Ultra rendimiento (33 %)"};
        ImGui::SetNextItemWidth(320 * g_scale);
        monado_combo(T("Calidad del escalado"), &g.uquality, TL(uq, 5).p, 5);
        ImGui::SetItemTooltip("%s", T("Con FSR 3.1 o FSR 4, una escala fija (por ejemplo, 3x) define la resolución de salida.\n"
                                      "La calidad define el porcentaje de esa resolución que se renderiza.\n"
                                      "Con 'Igual que la ventana', la ventana define la salida (también para DLSS)."));
#ifndef __linux__  // [XCDE] no frame generation on Linux (the runtime ignores frame_gen / cutscenes = 30fg there)
        ImGui::Checkbox(T("Generación de frames (FSR 3)"), &g.frame_gen);
        ImGui::SetItemTooltip("%s", T("Inserta un frame interpolado entre cada dos del juego en todo el juego: el doble de imágenes\n"
                              "por segundo (p. ej. FPS 30 -> 60 en pantalla). La de AMD: funciona con FSR 3.1 y con DLSS.\n"
                              "Añade algo de latencia. Se aplica al iniciar el juego."));
        ImGui::BeginDisabled(g.frame_gen);
        ImGui::Checkbox(T("Generación de frames solo en cinemáticas"), &g.cut_fg);
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", T("El juego va a tus FPS sin generación de frames; en las cinemáticas (donde el juego anima a\n"
                              "los personajes a 30) baja a 30 parejos y la generación las lleva a 60 en pantalla.\n"
                              "Pensado para jugar a 60 en un monitor de 60 Hz. Se aplica al iniciar el juego."));
#endif
    } else {
        ImGui::TextDisabled("%s", T("Se aplica cuando la resolución interna es menor que la ventana."));
    }
    // [XCDE] One place per option, grouped as in Monado-Reborn: anti-aliasing, shadows, detail, effects, indicators.
    const bool en = g.ui_lang != 0;
    ImGui::SeparatorText("Antialiasing");
    {
        static const char *aa_es[] = {"Desactivado", "SMAA", "SSAA 1,5x (2,25x p\xC3\xADxeles)", "SSAA 2x (4x p\xC3\xADxeles)"};
        static const char *aa_en[] = {"Off", "SMAA", "SSAA 1.5x (2.25x pixels)", "SSAA 2x (4x pixels)"};
        g.antialias = xcde_aa_valid(g.antialias);
        ImGui::SetNextItemWidth(320 * g_scale);
        monado_combo(en ? "Anti-aliasing" : "Antialiasing", &g.antialias, en ? aa_en : aa_es, AA_COUNT);
        ImGui::SetItemTooltip("%s", en
            ? "SMAA: lightweight edge smoothing.\nSSAA 1.5x / 2x: renders above display resolution and downsamples with Lanczos-2\n(sharpest image, no temporal blur, high GPU cost; overrides FSR 3 / FSR 4 / DLSS)."
            : "SMAA: suavizado ligero de bordes.\nSSAA 1,5x / 2x: renderiza por encima de la resoluci\xC3\xB3n de pantalla y reduce con Lanczos-2\n(imagen m\xC3\xA1s n\xC3\xADtida, sin emborronado temporal, alto coste de GPU; sustituye a FSR 3 / FSR 4 / DLSS).");
    }
    ImGui::Checkbox(T("Antialiasing y desenfoque de movimiento del juego"), &g.game_blur);
    ImGui::SetItemTooltip("%s", T("El antialiasing temporal (TMAA), el desenfoque de movimiento y el del pelo que el juego\n"
                          "aplica para los 720p de la Switch: a 1080p o más suavizan toda la imagen.\n"
                          "Desactivado: imagen nítida (combínalo con SMAA para los bordes)."));
    ImGui::Checkbox(T("Antialiasing temporal (TAA) del juego"), &g.taa);
    ImGui::SetItemTooltip("%s", T("Solo el TAA, sin tocar el desenfoque de movimiento ni el del pelo.\nDesactivado: quita el emborronado del TAA (combínalo con SMAA para los bordes)."));
    ImGui::SeparatorText(en ? "Shadows" : "Sombras");
    monado_gfx_group(&g.graphics, gfx_ui_shadows, en, 260 * g_scale);
    ImGui::SeparatorText(en ? "Detail" : "Detalle");
    g.grass_lod = grass_lod_valid(g.grass_lod);
    const char *const *grass_labels = en ? grass_lod_labels : grass_lod_labels_es;
    ImGui::SetNextItemWidth(260 * g_scale);
    if (monado_begin_combo(en ? "Grass distance" : "Distancia de la hierba", grass_labels[g.grass_lod])) {
        for (int i = 0; i < GRASS_PRESET_COUNT; ++i) {
            if (grass_lod_retired(i)) continue;
            if (ImGui::Selectable(grass_labels[i], i == g.grass_lod)) g.grass_lod = i;
            if (i == g.grass_lod) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("%s", en
        ? "Scales grass, flowers, and other foliage. Higher settings increase rendering cost.\n"
          "Above 4x the CPU work grows with the covered area (10x: 100 times Original): very CPU heavy."
        : "Escala la distancia de la hierba, las flores y el resto de la vegetación. Los valores más altos aumentan el coste de renderizado.\n"
          "Por encima de 4x el trabajo de la CPU crece con el área cubierta (10x: 100 veces Original): muy exigente para la CPU.");
    ImGui::SetNextItemWidth(260 * g_scale);
    ImGui::SliderInt(en ? "Environment Draw Distance" : "Distancia de dibujado del entorno",
                     &g.environment_draw_distance, XCDE_DRAW_DISTANCE_MIN_PERCENT,
                     XCDE_DRAW_DISTANCE_MAX_PERCENT, "%d%%", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("%s", en
        ? "Scales visibility and LOD transitions for environment props."
        : "Escala la visibilidad y las transiciones LOD de los objetos del entorno.");
    monado_gfx_group(&g.graphics, gfx_ui_detail, en, 260 * g_scale);
    ImGui::SeparatorText(en ? "Effects" : "Efectos");
    ImGui::Checkbox(T("Profundidad de campo (desenfoque del juego)"), &g.dof);
    ImGui::SetItemTooltip("%s", T("El desenfoque de lo cercano y lo lejano que el juego aplica también en Switch.\n"
                          "Desactivado: toda la escena nítida (y algo menos de trabajo para la GPU)."));
    monado_gfx_group(&g.graphics, gfx_ui_effects, en, 260 * g_scale);
    ImGui::TextDisabled("%s", en ? "Original keeps the game's (and mods') own values. Also in F1 (live, except \"restart\")."
                                 : "Original conserva los valores del juego (y de los mods). También en F1 (en vivo, salvo \"al reiniciar\").");
    ImGui::SeparatorText("HDR");
    ImGui::Checkbox(en ? "Enable HDR" : "Activar HDR", &g.hdr_enabled);
    ImGui::SeparatorText(en ? "Indicators" : "Indicadores");
    {   // [XCDE] GitHub #39: off / simple (FPS + frame time) / detailed (frame-time graph, lows, GPU / CPU / memory)
        const char *modes_en[] = {"Off", "Simple", "Detailed"}, *modes_es[] = {"Desactivado", "Simple", "Detallado"};
        int mode = !g.fps_overlay ? 0 : g.fps_overlay_style == 1 ? 1 : 2;
        if (monado_combo(g.ui_lang ? "Performance overlay" : "Superposición de rendimiento", &mode, g.ui_lang ? modes_en : modes_es, 3)) {
            g.fps_overlay = mode != 0;
            if (mode) g.fps_overlay_style = mode == 1 ? 1 : 0;
        }
        ImGui::SetItemTooltip("%s", g.ui_lang ? "Simple: FPS and frame time. Detailed: frame-time graph, 1% / 0.1% lows, GPU and CPU load, memory and render resolution."
                                              : "Simple: FPS y tiempo por frame. Detallado: gráfica de tiempos, mínimos 1% / 0.1%, carga de GPU y CPU, memoria y resolución.");
        if (mode) {  // GitHub #147: size and corner (also live in F1)
            ImGui::SliderInt(g.ui_lang ? "Overlay size" : "Tamaño de la superposición", &g.fps_overlay_scale, PERF_OVERLAY_SCALE_MIN, PERF_OVERLAY_SCALE_MAX, "%d %%");
            g.fps_overlay_scale = perf_overlay_scale_percent(g.fps_overlay_scale);
            const char *pos_en[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
            const char *pos_es[] = {"Arriba a la izquierda", "Arriba a la derecha", "Abajo a la izquierda", "Abajo a la derecha"};
            g.fps_overlay_pos = perf_overlay_pos_valid(g.fps_overlay_pos);
            monado_combo(g.ui_lang ? "Overlay position" : "Posición de la superposición", &g.fps_overlay_pos, g.ui_lang ? pos_en : pos_es, PERF_POS_COUNT);
        }
    }
    ImGui::Checkbox(T("Mostrar FPS en la barra de título"), &g.show_fps);
    ImGui::SeparatorText(T("Velocidad"));
    ImGui::Checkbox(T("V-Sync (con 30 / 60 FPS)"), &g.vsync);
    ImGui::SetItemTooltip("%s", T("Cada imagen se muestra exactamente una vez, sincronizada con la pantalla: movimiento\n"
                          "fluido (sin imágenes repetidas o saltadas). Con más de 60 FPS o sin límite no se aplica."));
    static const char *cut_ui[] = {"Como el resto del juego", "30 estables (como en Switch)"};
    ImGui::SetNextItemWidth(320 * g_scale);
    monado_combo(T("Cinemáticas"), &g.cutscenes, TL(cut_ui, 2).p, 2);
    ImGui::SetItemTooltip("%s", T("Como el resto del juego: las cinemáticas en tiempo real se animan suavemente a tus FPS.\n"
                          "30 estables: las cinemáticas van a 30 parejos como en Switch (con V-Sync en un monitor\n"
                          "de 60 Hz cada imagen dura exactamente dos refrescos).\n"
                          "Con 'Generación de frames solo en cinemáticas' también van a 30, con generación encima."));
    {   // [XCDE] Background FPS cap when unfocused
        const char *bg_en[] = {"Off (uncapped)", "15 FPS", "30 FPS"};
        const char *bg_es[] = {"Desactivado", "15 FPS", "30 FPS"};
        int bi = g.bg_fps == 15 ? 1 : g.bg_fps == 30 ? 2 : 0;
        ImGui::SetNextItemWidth(260 * g_scale);
        if (monado_combo(g.ui_lang ? "Background FPS limit" : "Límite de FPS en segundo plano", &bi, g.ui_lang ? bg_en : bg_es, 3))
            g.bg_fps = bi == 1 ? 15 : bi == 2 ? 30 : 0;
        ImGui::SetItemTooltip("%s", g.ui_lang ? "Caps frame rate while the window is unfocused to reduce GPU/CPU load."
                                              : "Limita los FPS cuando la ventana está en segundo plano para reducir la carga.");
    }
    editable=quality_settings();
    if (g.quality_preset==preset_before && !xcde_quality_equal(before,xcde_quality_current(&editable))) g.quality_preset=QUALITY_CUSTOM;
    if (ImGui::Button(g.ui_lang ? "Restore graphics" : "Restaurar gráficos")) {
        xcde_quality_apply(&editable,QUALITY_BALANCED); quality_from_settings(editable);
        g.environment_draw_distance = 100;
        g.sharpness = -1.0f;
    }

}

static void tab_controls() {
    if (cap_dev >= 0) {
        int left = (int)((cap_until - SDL_GetTicks()) / 1000) + 1;
        if (SDL_GetTicks() > cap_until) cap_dev = -1;
        ImGui::TextColored(ImVec4(1, 0.8f, 0.2f, 1), T("Pulsa %s para \"%s\"... (%d s, Supr = ninguna)"),
                           cap_dev == 1 ? T("un botón del mando") : T("una tecla o un botón del ratón"), T(k_names[cap_slot]), left);
    } else {
        ImGui::TextDisabled("%s", T("Haz clic en una asignación y pulsa la tecla, botón del ratón o del mando nuevo. Si ya estaba en uso, se intercambian."));
    }
    if (ImGui::Button(T("Restaurar teclado"))) for (int i = 0; i < NACT; i++) g.key[i] = k_def_key[i], g.key2[i] = k_def_key2[i];
    ImGui::SameLine();
    if (ImGui::Button(T("Restaurar mando"))) for (int i = 0; i < NPAD; i++) g.pad[i] = k_def_pad[i];
    ImGui::SameLine();
    static uint64_t pad_at; static std::string pad_name;
    if (!pad_at || SDL_GetTicks()-pad_at>500) {
        int npads=0; SDL_JoystickID *ids=SDL_GetGamepads(&npads);
        const char *name=npads>0 ? SDL_GetGamepadNameForID(ids[0]) : nullptr;
        pad_name=name ? name : ""; SDL_free(ids); pad_at=SDL_GetTicks();
    }
    if (!pad_name.empty()) ImGui::Text(T("   Mando conectado: %s"),pad_name.c_str());
    else ImGui::TextDisabled("%s", T("   (ningún mando detectado)"));
    ImGui::Checkbox(T("Cambiar de personaje como en Xenoblade 3 (mantén L2 y pulsa L1 / R1: el de arriba / abajo; F2)"), &g.party_switch);
    ImGui::SetItemTooltip("%s", T("Pasa el control al siguiente miembro del grupo, en el campo y en combate. Cada uno se queda\n"
                          "donde está y conserva sus recargas de artes; el anterior pasa a la IA. No funciona en menús ni\n"
                          "escenas, y en combate salta a los miembros caídos."));
    ImGui::Checkbox(T("Ranura de gema Paso Veloz dedicada (Cambiar equipo, a la derecha de las botas)"), &g.quickstep_slot);
    ImGui::SetItemTooltip("%s", T("Cada personaje tiene una ranura extra solo para una gema Paso Veloz que ya tengas.\n"
                          "Se guarda con cada partida (en una carpeta oculta junto a la partida). Actívalo antes de jugar."));
    ImGui::Checkbox(T("Vibración del mando"), &g.rumble);  // [XCDE] the game's vibration -> SDL gamepad rumble
    ImGui::SetItemTooltip("%s", T("Activa el motor del mando cuando el juego manda vibración (por ejemplo en combate).\n"
                            "También se puede cambiar dentro del juego, en el menú, pestaña Controles."));
    {
        static const char *ic_ui[] = {"Automático (dinámico: mando / teclado)", "Switch", "Xbox", "PlayStation",
                                      "Teclado (las teclas asignadas)"};
        ImGui::SetNextItemWidth(340 * g_scale);
        monado_combo(T("Iconos de botones"), &g.icons, TL(ic_ui, 5).p, 5);
        ImGui::SetItemTooltip("%s", T("Automático cambia los iconos al instante al alternar entre mando y teclado/ratón.\n"
                              "Switch, Xbox, PlayStation y Teclado se generan integrados (los packs en mods/icons_* siguen teniendo prioridad)."));
    }
    {
        static const char *ml_ui[] = {"No", "Manteniendo el botón derecho", "Siempre"};
        ImGui::SetNextItemWidth(260 * g_scale);
        monado_combo(T("Cámara con el ratón"), &g.mouse_look, TL(ml_ui, 3).p, 3);
        ImGui::SetItemTooltip("%s", T("Siempre: el ratón mueve la cámara directamente y el cursor queda oculto dentro del juego.\n"
                              "F1 (menú) o Alt+Tab lo liberan; al mover el ratón sobre el juego vuelve a capturarse."));
    }
    ImGui::BeginDisabled(!g.mouse_look);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140 * g_scale);
    ImGui::SliderInt(T("Sensibilidad"), &g.mouse_sens, 1, 100);
    ImGui::SameLine();
    ImGui::Checkbox(T("Invertir eje Y"), &g.mouse_invert);
    ImGui::EndDisabled();
    ImGui::SetNextItemWidth(140 * g_scale);
    ImGui::SliderInt(T("Zona muerta de los sticks (%)"), &g.stick_deadzone, 0, 30);
    ImGui::SetItemTooltip("%s", T("Para un mando con drift (el personaje o la cámara se mueven solos): esa parte del recorrido\n"
                          "del stick cuenta como centrada. 0 = sin cambios (el juego ya tiene la suya)."));
    {
        const bool en = g.ui_lang != 0;
        const char *dp_labels[XCDE_DPAD_ACTION_COUNT];
        for (int i = 0; i < XCDE_DPAD_ACTION_COUNT; i++) dp_labels[i] = xcde_dpad_action_label(i, en);
        g.dpad_left_action = xcde_dpad_action_valid(g.dpad_left_action);
        g.dpad_right_action = xcde_dpad_action_valid(g.dpad_right_action);
        ImGui::SetNextItemWidth(240 * g_scale);
        monado_combo(en ? "Exploration D-pad Left" : "Cruceta izquierda (exploración)", &g.dpad_left_action, dp_labels, XCDE_DPAD_ACTION_COUNT);
        ImGui::SetItemTooltip("%s", en
            ? "Action triggered by pressing D-pad Left during normal field exploration (e.g. Change Time).\nBattle Arts navigation, menus, and L/R/ZL/ZR combos stay unchanged."
            : "Acción al pulsar Cruceta izquierda durante la exploración en el campo (p. ej. Cambiar hora).\nLa navegación de artes en combate, menús y combos con L/R/ZL/ZR no cambian.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(240 * g_scale);
        monado_combo(en ? "Exploration D-pad Right" : "Cruceta derecha (exploración)", &g.dpad_right_action, dp_labels, XCDE_DPAD_ACTION_COUNT);
        ImGui::SetItemTooltip("%s", en
            ? "Action triggered by pressing D-pad Right during normal field exploration (e.g. Change Time).\nBattle Arts navigation, menus, and L/R/ZL/ZR combos stay unchanged."
            : "Acción al pulsar Cruceta derecha durante la exploración en el campo (p. ej. Cambiar hora).\nLa navegación de artes en combate, menús y combos con L/R/ZL/ZR no cambian.");
    }
    if (ImGui::CollapsingHeader(g.ui_lang ? "Overlay, Party Switch, Screenshot & HUD Hotkeys" : "Atajos de menú, cambio de personaje, captura y HUD")) {
        auto hk_combo = [](const char *label, int *sc, int fb, bool allow_none, bool en) {
            ImGui::SetNextItemWidth(180 * g_scale);
            if (monado_begin_combo(label, xcde_hotkey_label(*sc, fb, en))) {
                for (int i = allow_none ? 0 : 1; i < XCDE_HOTKEY_COUNT; i++) {
                    const char *txt = i == 0 ? (en ? "None" : "Ninguna") : xcde_hotkey_choices[i].label;
                    bool sel = (*sc == xcde_hotkey_choices[i].scancode);
                    const int *const all[] = {&g.hotkey_menu, &g.hotkey_party, &g.hotkey_screenshot,
                                              &g.hotkey_hud_config, &g.hotkey_hud};
                    ImGui::BeginDisabled(xcde_hotkey_taken(xcde_hotkey_choices[i].scancode, sc, all, 5));
                    if (ImGui::Selectable(txt, sel)) *sc = xcde_hotkey_choices[i].scancode;
                    ImGui::EndDisabled();
                    if (sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
        };
        const bool en = g.ui_lang != 0;
        hk_combo(en ? "Overlay menu key" : "Tecla del menú de opciones", &g.hotkey_menu, XCDE_KEY_F1, false, en);
        ImGui::SameLine();
        ImGui::Checkbox(en ? "Start + Select opens overlay" : "Start + Select abre el menú", &g.menu_pad_combo);
        hk_combo(en ? "Party switch key" : "Tecla cambio de personaje", &g.hotkey_party, XCDE_KEY_F2, true, en);
        ImGui::SameLine();
        hk_combo(en ? "Screenshot key" : "Tecla captura de pantalla", &g.hotkey_screenshot, XCDE_KEY_F12, true, en);
        hk_combo(en ? "HUD Scaling menu key" : "Tecla del menú de escala del HUD", &g.hotkey_hud_config, XCDE_KEY_F3, true, en);
        hk_combo(en ? "Toggle field HUD key" : "Tecla ocultar/mostrar HUD", &g.hotkey_hud, XCDE_KEY_F4, true, en);
    }
    ImGui::TextDisabled("%s", T("Artes 1-8 y talento: en combate seleccionan el arte de ese hueco de la paleta y lo usan."));
    if (ImGui::BeginTable("binds", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetContentRegionAvail().y))) {
        ImGui::TableSetupColumn(T("Acción (botón de Switch)"), ImGuiTableColumnFlags_WidthFixed, 220 * g_scale);
        ImGui::TableSetupColumn(T("Tecla"), ImGuiTableColumnFlags_WidthFixed, 130 * g_scale);
        ImGui::TableSetupColumn(T("Tecla 2"), ImGuiTableColumnFlags_WidthFixed, 130 * g_scale);
        ImGui::TableSetupColumn(T("Mando"));
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        for (int i = 0; i < NACT; i++) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(T(k_names[i]));
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            char lbl[96];
            for (int c = 0; c < 2; c++) {
                int dev = c ? 2 : 0, k = c ? g.key2[i] : g.key[i];
                snprintf(lbl, sizeof lbl, "%s##k%d", cap_dev == dev && cap_slot == i ? "..." : key_ui_name(k), c);
                if (ImGui::Button(lbl, ImVec2(120 * g_scale, 0))) { cap_dev = dev; cap_slot = i; cap_since = SDL_GetTicks(); cap_until = cap_since + 5000; }
                ImGui::TableNextColumn();
            }
            if (i < NPAD) {
                snprintf(lbl, sizeof lbl, "%s##p", cap_dev == 1 && cap_slot == i ? "..." : T(k_pad_label[g.pad[i]]));
                if (ImGui::Button(lbl, ImVec2(-1, 0))) { cap_dev = 1; cap_slot = i; cap_since = SDL_GetTicks(); cap_until = cap_since + 5000; }
            } else if (i < NSTICK) {
                ImGui::TextDisabled("%s", T("(stick del mando)"));
            } else if (i < NACT - 2) {
                ImGui::TextDisabled("%s", T("(cruceta + A)"));
            } else {
                ImGui::TextDisabled(i == NACT - 2 ? "(L2 + L1)" : "(L2 + R1)");
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// Cheats: options that are not part of the original game. The game reads them from xcde.ini at launch
// (runtime/host/settings_ini.c); the F1 menu changes the same keys live.
static void tab_cheats() {
    ImGui::TextDisabled(g.ui_lang ? "Options that are not part of the original game. They apply when the game starts."
                                  : "Opciones que no forman parte del juego original. Se aplican al iniciar el juego.");
    ImGui::SeparatorText(T("Partidas guardadas"));
    ImGui::Checkbox(T("99 ranuras de guardado manuales (además del autoguardado)"), &g.save_slots_99);
    ImGui::SetItemTooltip("%s", T("El juego muestra cuatro tarjetas y permite 99 partidas manuales. Desactivado, vuelve a\n"
                                  "sus 3 ranuras manuales nativas más el autoguardado.\n"
                                  "Se aplica al iniciar el juego. Las partidas de las ranuras 04-99 siguen en save/, pero\n"
                                  "no se listan hasta volver a activarlo."));
    ImGui::SeparatorText(g.ui_lang ? "Movement" : "Movimiento");
    static const char *rs_ui[] = {"Normal (x1)", "Rápida (x1.5)", "Muy rápida (x2)"};
    static const float rs_val[] = {1.0f, 1.5f, 2.0f};
    int rsi = g.run_speed >= 1.75f ? 2 : g.run_speed >= 1.25f ? 1 : 0;
    ImGui::SetNextItemWidth(340 * g_scale);
    if (monado_combo(T("Velocidad al correr"), &rsi, TL(rs_ui, 3).p, 3)) g.run_speed = rs_val[rsi];
    ImGui::SetItemTooltip("%s", T("Multiplica la velocidad del personaje controlado (también en combate). El juego sigue\n"
                            "resolviendo el suelo y las colisiones; las animaciones mantienen su ritmo original.\n"
                            "También se puede cambiar dentro del juego, en el menú, pestaña Trucos."));
    ImGui::BeginDisabled(g.run_speed <= 1.0f);
    ImGui::Checkbox(g.ui_lang ? "Default speed during combat" : "Velocidad normal en combate", &g.run_speed_combat_default);
    ImGui::SetItemTooltip("%s", g.ui_lang
        ? "Uses the game's normal (x1) movement speed during combat while keeping the run speed multiplier in the field."
        : "Usa la velocidad normal (x1) del juego durante el combate manteniendo el multiplicador de velocidad al explorar.");
    ImGui::EndDisabled();
    // [XCDE] Monado II cheats, with the F1 menu's own controls (runtime/ui/cheats_controls.h): Combat, Rewards and
    // Exploration. live = false: the game is not running, so they apply at the next launch.
    monado_cheat_controls(&g.cheats, g.ui_lang != 0);
    ImGui::TextWrapped("%s", g.ui_lang ? "You can also change them in the F1 menu during play, where they apply at once."
                                       : "También puedes cambiarlos en el menú F1 durante la partida, donde se aplican al momento.");
}

// Mods: every folder in mods/ with a romfs/ inside (runtime/services/romfs_virtual.c applies them alphabetically,
// a later one wins for the same file); xcde.ini mod_<folder> = 0/1, on by default.
#ifndef _WIN32
// [XCDE] T-LINUX: the names in dir matching pattern (SDL_GlobDirectory, sorted as the Windows listing order is unspecified)
static std::vector<std::string> list_dir(const char *rel, const char *pattern) {
    std::vector<std::string> out;
    int n = 0;
    char **names = SDL_GlobDirectory(path(rel).c_str(), pattern, 0, &n);
    for (int i = 0; names && i < n; i++) out.push_back(names[i]);
    SDL_free(names);
    std::sort(out.begin(), out.end());
    return out;
}
#endif
static void scan_mods() {
    std::vector<Mod> found;
#ifndef _WIN32
    for (const std::string &name : list_dir("mods", "*")) {
        SDL_PathInfo pi;
        if (name[0] == '.' || !SDL_GetPathInfo(path(("mods/" + name + "/romfs").c_str()).c_str(), &pi) ||
            pi.type != SDL_PATHTYPE_DIRECTORY) continue;
        Mod m{name, true};
        for (const Mod &o : g_mods) if (o.name == m.name) m.on = o.on;
        found.push_back(m);
    }
#else
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(WPath(path("mods\\*")).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            std::string name = U8(fd.cFileName);
            std::string rf = path(("mods\\" + name + "\\romfs").c_str());
            DWORD a = GetFileAttributesW(WPath(rf).c_str());
            if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) continue;
            Mod m{name, true};
            for (const Mod &o : g_mods) if (o.name == m.name) m.on = o.on;
            found.push_back(m);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
#endif
    auto mod_prio = [](const std::string &name) -> int {
        for (size_t i = 0; i < g_mod_order.size(); i++) if (g_mod_order[i] == name) return (int)i;
        return 0x7fffffff;
    };
    std::sort(found.begin(), found.end(), [&](const Mod &a, const Mod &b) {
        int pa = mod_prio(a.name), pb = mod_prio(b.name);
        if (pa != pb) return pa < pb;
        return a.name < b.name;
    });
    for (const Mod &o : g_mods) {  // (keep the settings of folders not present now)
        bool here = false;
        for (const Mod &m : found) here |= m.name == o.name;
        if (!here) { Mod k = o; k.present = false; found.push_back(k); }
    }
    g_mods = found;
}

// [XCDE] "Crear reporte": reports\xcde_report_<date>.zip with what a bug report needs - the last two game logs (this
// run's and the previous one, build\last_game*.log), every other build\*.log, xcde.ini / xcde_env.ini and the newest crash report (crash\, text + minidump).
// No saves or game files. Zipped by the tar.exe that Windows 10+ ships; the folder opens when it is done.
static void make_report() {
#ifndef _WIN32
    // [XCDE] T-LINUX: the same files, zipped by bsdtar (libarchive's tar: -a picks the format from .zip)
    std::vector<std::string> files;
    for (const char *f : {"build/last_game.log", "build/last_game.prev.log", "build/last_precompile.log", "build/launcher.log",
                          "build/lasrecomp.log", "build/lasrecomp.prev.log", "xcde.ini", "xcde_env.ini"})
        if (exists(f)) files.push_back(f);
    for (const std::string &n : list_dir("build", "*.log")) {
        std::string rel = "build/" + n;
        if (std::find(files.begin(), files.end(), rel) == files.end()) files.push_back(rel);
    }
    std::vector<std::string> crashes = list_dir("crash", "crash_*.txt");
    if (!crashes.empty()) files.push_back("crash/" + crashes.back());  // (crash_<stamp>.txt sorts by date)
    if (files.empty()) { g_status = T("No hay nada que reportar todavía (ni logs ni xcde.ini)"); return; }
    SDL_CreateDirectory(path("reports").c_str());
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", localtime(&now));
    std::string zip = std::string("reports/xcde_report_") + stamp + ".zip";
    std::vector<std::string> args = {"bsdtar", "-a", "-c", "-f", zip};
    for (const std::string &f : files) args.push_back(f);
    pid_t pid = spawn_logged(args, "", false);
    int st = 1;
    if (!pid || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) {
        g_status = "Could not create the report (bsdtar from libarchive is needed)";
        return;
    }
    g_status = std::string(T("Reporte creado: ")) + zip + T(" (adjúntalo al reportar el problema)");
    open_folder(path("reports"));
#else
    std::vector<std::string> files;
    for (const char *f : {"build/last_game.log", "build/last_game.prev.log", "build/last_precompile.log", "build/launcher.log",
                          "build/lasrecomp.log", "build/lasrecomp.prev.log", "xcde.ini", "xcde_env.ini"})
        if (GetFileAttributesW(WPath(path(f)).c_str()) != INVALID_FILE_ATTRIBUTES) files.push_back(f);
    WIN32_FIND_DATAW fd;
    {   // [XCDE] T260: any other build\*.log (the report only had xcde.ini: the game log is build\last_game.log, not lasrecomp.log)
        HANDLE hl = FindFirstFileW(WPath(path("build/*.log")).c_str(), &fd);
        if (hl != INVALID_HANDLE_VALUE) {
            do {
                std::string rel = std::string("build/") + U8(fd.cFileName);
                bool dup = false;
                for (const std::string &f : files) if (_stricmp(f.c_str(), rel.c_str()) == 0) dup = true;
                if (!dup) files.push_back(rel);
            } while (FindNextFileW(hl, &fd));
            FindClose(hl);
        }
    }
    std::string newest;
    HANDLE h = FindFirstFileW(WPath(path("crash/crash_*.txt")).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::string name = U8(fd.cFileName);
            if (newest.empty() || name > newest) newest = name;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!newest.empty()) {  // (crash_<stamp>.txt sorts by date)
        files.push_back("crash/" + newest);
        std::string dmp = "crash/" + newest.substr(0, newest.size() - 4) + ".dmp";
        if (GetFileAttributesW(WPath(path(dmp.c_str())).c_str()) != INVALID_FILE_ATTRIBUTES) files.push_back(dmp);
    }
    if (files.empty()) { g_status = T("No hay nada que reportar todavía (ni logs ni xcde.ini)"); return; }
    SDL_CreateDirectory(path("reports").c_str());
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", localtime(&now));
    std::string zip = std::string("reports/xcde_report_") + stamp + ".zip";
    wchar_t sys[MAX_PATH];
    std::string sysdir = GetSystemDirectoryW(sys, MAX_PATH) ? U8(sys) : "C:\\Windows\\System32";
    std::string tar = sysdir + "\\tar.exe";
    std::string cmd = "\"" + tar + "\" -a -c -f \"" + zip + "\"";
    for (const std::string &f : files) cmd += " \"" + f + "\"";
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    std::wstring wtar = WPath(tar), wcmd = W(cmd);
    if (!CreateProcessW(wtar.c_str(), wcmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, WPath(g_root).c_str(), &si, &pi)) {
        g_status = T("No se pudo crear el reporte (falta tar.exe de Windows)");
        return;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (code) { g_status = T("No se pudo crear el reporte"); return; }
    g_status = std::string(T("Reporte creado: ")) + zip + T(" (adjúntalo al reportar el problema)");
    shell_open(path("reports"));
#endif
}

struct ModConflict { std::string file; std::vector<std::string> mods; };
static std::vector<ModConflict> g_mod_conflicts;
static bool g_conflicts_dirty = true;

static void collect_mod_files(const std::string &base, const std::string &rel, const std::string &mod_name,
                              std::map<std::string, std::vector<std::string>> &owners) {
    struct Ctx {
        const std::string *base, *rel, *mod_name;
        std::map<std::string, std::vector<std::string>> *owners;
    };
    std::string dir = rel.empty() ? base : base + "/" + rel;
    Ctx ctx{&base, &rel, &mod_name, &owners};
    SDL_EnumerateDirectory(dir.c_str(), [](void *ud, const char *dirname, const char *fname) -> SDL_EnumerationResult {
        if (!fname || fname[0] == '.') return SDL_ENUM_CONTINUE;
        Ctx *c = static_cast<Ctx *>(ud);
        std::string full = std::string(dirname) + fname;
        std::string r = c->rel->empty() ? std::string(fname) : (*c->rel + "/" + fname);
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(full.c_str(), &pi)) {
            if (pi.type == SDL_PATHTYPE_FILE) (*c->owners)[r].push_back(*c->mod_name);
            else if (pi.type == SDL_PATHTYPE_DIRECTORY) collect_mod_files(*c->base, r, *c->mod_name, *c->owners);
        }
        return SDL_ENUM_CONTINUE;
    }, &ctx);
}

static void scan_mod_conflicts() {
    g_mod_conflicts.clear();
    std::map<std::string, std::vector<std::string>> owners;
    for (const Mod &m : g_mods) {
        if (!m.present || !m.on || is_icon_mod(m.name)) continue;
        collect_mod_files(path(("mods/" + m.name + "/romfs").c_str()), "", m.name, owners);
    }
    for (auto &kv : owners)
        if (kv.second.size() > 1) g_mod_conflicts.push_back(ModConflict{kv.first, std::move(kv.second)});
    g_conflicts_dirty = false;
}

static void sync_mod_order() {
    g_mod_order.clear();
    for (const Mod &m : g_mods) if (!is_icon_mod(m.name)) g_mod_order.push_back(m.name);
    g_mod_dirty = true;
    g_conflicts_dirty = true;
}

static void tab_mods() {
    const bool en = g.ui_lang != 0;
    static bool scanned;
    if (!scanned) { scanned = true; scan_mods(); g_conflicts_dirty = true; }
    if (g_conflicts_dirty) scan_mod_conflicts();
    ImGui::TextWrapped("%s", en
        ? "Place each mod in mods/<name>/romfs/... (same layout as Ryujinx / yuzu). Mods load from top to bottom: if two mods change the same file, the lower one wins. Code mods (exefs, .pchtxt / IPS) do not apply."
        : "Pon cada mod en mods/<nombre>/romfs/... (misma estructura que Ryujinx / yuzu). Los mods se aplican de arriba a abajo: si dos mods cambian el mismo archivo, gana el de más abajo. Los mods de código (exefs, .pchtxt / IPS) no funcionan.");
    if (ImGui::Button(T("Abrir carpeta de mods"))) open_or_create_folder("mods");
    ImGui::SameLine();
    if (ImGui::Button(T("Actualizar lista"))) { scan_mods(); g_conflicts_dirty = true; }
    if (!g_mod_conflicts.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), en ? "  %zu file conflict(s)" : "  %zu conflicto(s) de archivos",
                           g_mod_conflicts.size());
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(en ? "Overlapping files (bottom-most mod wins):" : "Archivos repetidos (gana el mod más abajo):");
            for (size_t i = 0; i < g_mod_conflicts.size() && i < 12; i++) {
                const auto &c = g_mod_conflicts[i];
                ImGui::BulletText("%s -> %s", c.file.c_str(), c.mods.back().c_str());
            }
            if (g_mod_conflicts.size() > 12) ImGui::TextDisabled("... (+%zu)", g_mod_conflicts.size() - 12);
            ImGui::EndTooltip();
        }
    }
    ImGui::Separator();
    std::vector<size_t> visible;
    for (size_t i = 0; i < g_mods.size(); i++)
        if (g_mods[i].present && !is_icon_mod(g_mods[i].name)) visible.push_back(i);
    if (visible.empty()) {
        ImGui::TextDisabled("%s", T("No hay mods instalados."));
        return;
    }
    for (size_t vi = 0; vi < visible.size(); vi++) {
        size_t idx = visible[vi];
        Mod &m = g_mods[idx];
        ImGui::PushID((int)idx);
        ImGui::BeginDisabled(vi == 0);
        if (ImGui::SmallButton("^")) { std::swap(g_mods[idx], g_mods[visible[vi - 1]]); sync_mod_order(); ImGui::EndDisabled(); ImGui::PopID(); break; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(vi + 1 == visible.size());
        if (ImGui::SmallButton("v")) { std::swap(g_mods[idx], g_mods[visible[vi + 1]]); sync_mod_order(); ImGui::EndDisabled(); ImGui::PopID(); break; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Checkbox(m.name.c_str(), &m.on)) { g_mod_dirty = true; g_conflicts_dirty = true; }
        if (m.on) {
            int nconf = 0;
            for (const auto &c : g_mod_conflicts)
                for (const auto &mn : c.mods) if (mn == m.name) { nconf++; break; }
            if (nconf > 0) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), en ? "[%d conflict%s]" : "[%d conflicto%s]",
                                   nconf, nconf == 1 ? "" : "s");
            }
        }
        ImGui::PopID();
    }
}

static void tab_audio() {
    const bool en = g.ui_lang != 0;
    ImGui::SeparatorText(T("Audio"));
    ImGui::SetNextItemWidth(300 * g_scale);
    ImGui::SliderInt(T("Volumen"), &g.volume, 0, 200, "%d%%");
    {   // [XCDE] Audio output device picker
        static bool audio_inited;
        if (!audio_inited) { SDL_InitSubSystem(SDL_INIT_AUDIO); audio_inited = true; }
        int ndev = 0;
        SDL_AudioDeviceID *devs = SDL_GetAudioPlaybackDevices(&ndev);
        const char *cur = g.audio_device[0] ? g.audio_device : (en ? "System default" : "Predeterminado del sistema");
        ImGui::SetNextItemWidth(340 * g_scale);
        if (monado_begin_combo(en ? "Audio device" : "Dispositivo de audio", cur)) {
            if (ImGui::Selectable(en ? "System default" : "Predeterminado del sistema", !g.audio_device[0]))
                g.audio_device[0] = 0;
            for (int i = 0; devs && i < ndev; i++) {
                const char *dn = SDL_GetAudioDeviceName(devs[i]);
                if (!dn || !*dn) continue;
                if (ImGui::Selectable(dn, !strcmp(g.audio_device, dn)))
                    snprintf(g.audio_device, sizeof g.audio_device, "%s", dn);
            }
            ImGui::EndCombo();
        }
        SDL_free(devs);
    }
    static const char *audio_modes[] = {"Automático (5.1 si es compatible)", "Estéreo (2.0)", "Envolvente 5.1"};
    ImGui::SetNextItemWidth(300 * g_scale);
    int am = audio_out_valid(g.audio_channels);
    if (monado_combo(T("Salida de audio"), &am, TL(audio_modes, AUDIO_OUT_COUNT).p, AUDIO_OUT_COUNT))
        g.audio_channels = audio_out_valid(am);
    ImGui::SetItemTooltip("%s", g.ui_lang
        ? "Auto uses 5.1 LPCM surround on 5.1/7.1 devices and Stereo otherwise.\nThe Switch game mixes up to 5.1 (SDL maps 5.1 onto 7.1 devices)."
        : "Automático usa sonido envolvente 5.1 LPCM en dispositivos 5.1/7.1 y estéreo en el resto.\nEl juego de Switch mezcla hasta 5.1 (SDL adapta 5.1 a dispositivos 7.1).");
    ImGui::Checkbox(en ? "Mute audio when unfocused" : "Silenciar audio en segundo plano", &g.mute_unfocused);
    ImGui::Checkbox(T("Sonido de los vídeos"), &g.movie_audio);
    ImGui::SeparatorText(T("Idioma del juego"));
    ImGui::SetNextItemWidth(260 * g_scale);
    monado_combo(T("Idioma"), &g.lang, TL(k_lang_ui, 10).p, 10);
    ImGui::TextDisabled("%s", T("Textos del juego. Solo los idiomas que incluya tu copia; si uno falla, vuelve a Inglés."));
}

// [XCDE] start-up trace (build/launcher.log) and a visible error instead of a silent exit: a PC where the launcher "did
// nothing" (no window, no message) had no way to tell why.
static FILE *g_llog;
static void llog(const char *fmt, ...) {
    if (!g_llog) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_llog, fmt, ap);
    va_end(ap);
    fputc('\n', g_llog);
    fflush(g_llog);
}
static int fail(const char *what) {
    char msg[1024];
    snprintf(msg, sizeof msg, "%s\n\n%s\n\n(build\\launcher.log)", what, SDL_GetError());
    llog("ERROR: %s: %s", what, SDL_GetError());
#ifdef _WIN32
    MessageBoxW(NULL, W(msg).c_str(), L"Monado - Launcher", MB_OK | MB_ICONERROR);
#else
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Monado - Launcher", msg, NULL);
#endif
    return 1;
}
#ifdef _WIN32
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *e) {
    char msg[256];
    snprintf(msg, sizeof msg, "The launcher crashed (exception %#lx at %p).\n\n(build\\launcher.log)",
             e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    llog("CRASH: exception %#lx at %p", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    MessageBoxW(NULL, W(msg).c_str(), L"Monado - Launcher", MB_OK | MB_ICONERROR);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

#ifndef _WIN32
// [XCDE] GitHub #232: resolve a scalable system font via fontconfig so Linux distros with non-Arch/Debian
// font paths (e.g. Fedora, NixOS) don't fall back to ImGui's 13px bitmap ProggyClean font.
static std::string fc_match_font(const char *pattern) {
    std::string cmd = std::string("fc-match -f '%{file}' '") + pattern + "' 2>/dev/null";
    FILE *p = popen(cmd.c_str(), "r");
    if (!p) return {};
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, p);
    pclose(p);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = '\0';
    if (n < 4) return {};
    const char *ext = buf + n - 4;
    if (strcasecmp(ext, ".ttf") != 0 && strcasecmp(ext, ".otf") != 0 && strcasecmp(ext, ".ttc") != 0) return {};
    SDL_PathInfo pi;
    return SDL_GetPathInfo(buf, &pi) ? std::string(buf) : std::string();
}
#endif

// [XCDE] Launcher fonts: body 17 px and headings 34 px at the window's display scale, rasterized at the physical
// pixel density (HiDPI/Wayland/macOS-style scaling) and drawn back at 1/density. Rebuilt when the window changes scale.
static ImFont *g_heading_font;
static void launcher_fonts(ImGuiIO &io, float scale, float density) {
    io.Fonts->Clear();
    ImFontConfig cfg; cfg.OversampleH = 2; cfg.OversampleV = 2;
#ifdef _WIN32
    static const char *body_files[] = {"C:\\Windows\\Fonts\\segoeui.ttf"};
    static const char *head_files[] = {"C:\\Windows\\Fonts\\seguisb.ttf", "C:\\Windows\\Fonts\\segoeui.ttf"};
#else
    static bool fc_checked = false;
    static std::string fc_body, fc_head;
    if (!fc_checked) {
        fc_checked = true;
        fc_body = fc_match_font("sans-serif:weight=regular");
        fc_head = fc_match_font("sans-serif:weight=semibold");
        if (fc_head.empty()) fc_head = fc_match_font("sans-serif:weight=bold");
    }
    static const char *body_files[] = {"/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                       "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf", "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
                                       "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
                                       "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                       "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
                                       "/usr/share/fonts/liberation/LiberationSans-Regular.ttf", "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf"};
    static const char *head_files[] = {"/usr/share/fonts/noto/NotoSans-SemiBold.ttf", "/usr/share/fonts/truetype/noto/NotoSans-SemiBold.ttf",
                                       "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                       "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf", "/usr/share/fonts/google-noto/NotoSans-SemiBold.ttf",
                                       "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
                                       "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                                       "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
                                       "/usr/share/fonts/liberation/LiberationSans-Bold.ttf", "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Bold.ttf"};
#endif
    auto add = [&](const char *const *files, size_t n, float px) -> ImFont * {
        for (size_t i = 0; i < n; i++) {
            SDL_PathInfo pi;
            if (SDL_GetPathInfo(files[i], &pi)) {
                if (ImFont *f = io.Fonts->AddFontFromFileTTF(files[i], px, &cfg)) return f;
            }
        }
        return nullptr;
    };
    ImFont *body = nullptr;
#ifndef _WIN32
    if (!fc_body.empty()) body = io.Fonts->AddFontFromFileTTF(fc_body.c_str(), 17.0f * scale * density, &cfg);
#endif
    if (!body) body = add(body_files, sizeof body_files / sizeof *body_files, 17.0f * scale * density);
    if (!body) { ImFontConfig d; d.SizePixels = 13.0f * scale * density; body = io.Fonts->AddFontDefault(&d); }
    ImFont *head = nullptr;
#ifndef _WIN32
    if (!fc_head.empty()) head = io.Fonts->AddFontFromFileTTF(fc_head.c_str(), 34.0f * scale * density, &cfg);
#endif
    if (!head) head = add(head_files, sizeof head_files / sizeof *head_files, 34.0f * scale * density);
    g_heading_font = head ? head : body;
    io.FontGlobalScale = 1.0f / density;
}

// [XCDE] Header banner: original vector scenery (gradient, two ridges, a ring-and-blade emblem). No image assets.
static void launcher_header(float scale) {
    ImVec2 hp = ImGui::GetCursorScreenPos();
    float hw = ImGui::GetContentRegionAvail().x, hh = 132 * scale;
    ImDrawList *art = ImGui::GetWindowDrawList();
    art->AddRectFilledMultiColor(hp, ImVec2(hp.x + hw, hp.y + hh),
        IM_COL32(25,39,52,255), IM_COL32(25,55,66,255), IM_COL32(9,19,27,255), IM_COL32(14,22,33,255));
    for (int layer = 0; layer < 2; layer++) {
        ImVec2 ridge[7] = {{hp.x+hw*.54f,hp.y+hh}, {hp.x+hw*.62f,hp.y+hh*.67f}, {hp.x+hw*.70f,hp.y+hh*.80f},
            {hp.x+hw*.77f,hp.y+hh*(.38f+layer*.14f)}, {hp.x+hw*.87f,hp.y+hh*.68f}, {hp.x+hw,hp.y+hh*.53f}, {hp.x+hw,hp.y+hh}};
        art->AddConcavePolyFilled(ridge, 7, layer ? IM_COL32(16,30,38,255) : IM_COL32(37,66,75,255));
    }
    ImVec2 ring(hp.x + hw - 100 * scale, hp.y + hh * .43f);
    art->AddCircle(ring, 29*scale, IM_COL32(219,48,76,255), 48, 9*scale);
    art->AddLine(ImVec2(ring.x+18*scale, ring.y-24*scale), ImVec2(ring.x+39*scale, ring.y-57*scale), IM_COL32(219,48,76,255), 10*scale);
    art->AddLine(ImVec2(ring.x-16*scale, ring.y+25*scale), ImVec2(ring.x-36*scale, ring.y+59*scale), IM_COL32(219,48,76,255), 6*scale);
    art->AddCircle(ring, 15*scale, IM_COL32(95,221,230,255), 48, 2*scale);
    ImGui::SetCursorScreenPos(ImVec2(hp.x + 22*scale, hp.y + 19*scale));
    ImGui::TextColored(monado_teal(), "%s", g.ui_lang ? "NATIVE PC EDITION" : "EDICIÓN NATIVA PARA PC");
    ImGui::SetCursorScreenPos(ImVec2(hp.x + 22*scale, ImGui::GetCursorScreenPos().y));
    ImGui::PushFont(g_heading_font);
    ImGui::TextUnformatted("MONADO");
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(hp.x + 22*scale, ImGui::GetCursorScreenPos().y));
    ImGui::TextDisabled("Xenoblade Chronicles: Definitive Edition");
    ImGui::SetCursorScreenPos(ImVec2(hp.x, hp.y + hh + 14*scale));
}

int main(int argc, char **argv) {
    // root: the folder above the launcher's build/ folder (or the working directory)
    const char *base = SDL_GetBasePath();
    g_root = base ? base : ".";
    while (!g_root.empty() && (g_root.back() == '/' || g_root.back() == '\\')) g_root.pop_back();
    g_exe_dir = g_root;
#ifndef _WIN32
    if (g_root.size() > 6 && g_root.compare(g_root.size() - 6, 6, "/linux") == 0) g_root.resize(g_root.size() - 6);  // build/linux/
#endif
    if (g_root.size() > 6 && (g_root.compare(g_root.size() - 6, 6, "\\build") == 0 || g_root.compare(g_root.size() - 6, 6, "/build") == 0))
        g_root.resize(g_root.size() - 6);
#ifndef _WIN32
    // [XCDE] T-LINUX-APPIMAGE: a read-only package (AppImage) names the writable folder with the same layout instead
    std::string data_root = env_u8("LARECOMP_DATA_ROOT");
    if (!data_root.empty()) g_root = data_root;
#endif
    // --shot <file.bmp> [tab] [precompile]: render a few frames of that tab, save the window as a BMP and quit (tests)
    const char *shot = argc > 2 && !strcmp(argv[1], "--shot") ? argv[2] : NULL;
    int shot_tab = argc > 3 ? atoi(argv[3]) : 0, frame_no = 0;
    bool shot_pc = shot && argc > 4 && !strcmp(argv[4], "precompile");  // (... <tab> precompile: the bar after ~5 s of a run)
    bool force_launcher = false;
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--launcher")) force_launcher = true;
#ifdef _WIN32
    g_llog = xcde_utf8_fopen((g_root + "\\build\\launcher.log").c_str(), "w");
    SetUnhandledExceptionFilter(crash_filter);
#else
    g_llog = xcde_utf8_fopen((g_root + "/build/launcher.log").c_str(), "w");
#endif
    llog("launcher start, root %s", g_root.c_str());
    load();
    check_game_version();  // [XCDE] GitHub #18: refuse launching on another game version's files
    if (!shot && !force_launcher && g.skip_launcher && exists("targets/exefs/main") && have_game_exe() &&
        !*g_mismatch_desc && gc_ready()) {
        llog("skip_launcher enabled and gamebuild ready: starting game directly");
        launch_game_process();
        if (g_launched_ok) {
            if (g_llog) fclose(g_llog);
            return 0;
        }
        llog("skip_launcher direct launch failed (%s): falling back to launcher window", g_status.c_str());
    }
    monado_prepare_window_icon_hints();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        llog("SDL_Init with gamepads failed (%s): video only", SDL_GetError());
        if (!SDL_Init(SDL_INIT_VIDEO)) return fail("Could not start SDL (video).");
    }
    SDL_Window *win = SDL_CreateWindow("Monado - Launcher", 1100, 820, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!win) return fail("Could not create the launcher window.");
    monado_apply_window_icon(win);
    SDL_Renderer *ren = SDL_CreateRenderer(win, NULL);
    if (!ren) {  // (an old or missing graphics driver: the CPU renderer still shows the launcher)
        llog("GPU renderer failed (%s): software renderer", SDL_GetError());
        ren = SDL_CreateRenderer(win, "software");
    }
    if (!ren) return fail("Could not create a renderer for the launcher window (graphics driver?).");
    llog("renderer %s", SDL_GetRendererName(ren));
    SDL_SetRenderVSync(ren, 1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
    // Windows reports the scale as display scale with density 1; Wayland/macOS as pixel density with scale 1.
    float density = SDL_GetWindowPixelDensity(win);
    if (density <= 0) density = 1;
    float scale = shot && argc>6 ? (float)atof(argv[6]) : SDL_GetWindowDisplayScale(win) / density;
    if (scale <= 0) scale = 1;
    g_scale = scale;
    {   // [XCDE] Steam Deck (1280x800): 820 px tall put the bottom row (Play) under the screen edge in Desktop Mode.
        // Fit the usable area of the window's display (taskbar and title bar left out), never below 640x480.
        int ww = (int)(1100 * scale), wh = (int)(820 * scale), mw = 820, mh = 620;
        SDL_Rect ub;
        if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(win), &ub) && ub.w > 0 && ub.h > 0) {
            int t = 0, l = 0, b = 0, r = 0;
            SDL_GetWindowBordersSize(win, &t, &l, &b, &r);  // (0 while hidden on some backends: keep a margin)
            if (t <= 0) t = 32;
            int aw = std::max(640, ub.w - l - r), ah = std::max(480, ub.h - t - b);
            ww = std::min(ww, aw); wh = std::min(wh, ah);
            mw = std::min(mw, ww); mh = std::min(mh, wh);
            llog("launcher window %dx%d (usable display area %dx%d)", ww, wh, ub.w, ub.h);
        }
        SDL_SetWindowMinimumSize(win, mw, mh);
        SDL_SetWindowSize(win, ww, wh);
    }
    if (shot && argc>5) { int h=std::clamp(atoi(argv[5]),540,2160); SDL_SetWindowSize(win,h*16/9,h); }
    SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    launcher_fonts(io, scale, density);
    monado_launcher_theme(scale);
    ImGui_ImplSDL3_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer3_Init(ren);
    upd_load();
    // GitHub #119 (in the background). Not when RecompLauncher started us (RECOMPLAUNCHER=1): it installs every new
    // release itself, so a banner sending the player to download one by hand would only confuse them.
    bool from_recomplauncher = !env_u8("RECOMPLAUNCHER").empty();
    if (!shot && g_upd_auto && upd_is_release_build() && !from_recomplauncher) upd_start(false);
    if (shot && argc>4 && !strcmp(argv[4],"es")) g.ui_lang=0;
    bool have_game = dump_is_valid(effective_dump_dir());
    bool have_exe = have_game_exe();
    bool run = true, launched = false;
    Cfg saved_cfg; memcpy(&saved_cfg,&g,sizeof g);
    // [review] The status probe and the precompile child read xcde.ini, not the in-memory settings: a changed GPU policy
    // must reach the file before either asks the runtime whether the cache is current, or the probe would approve (or the
    // child warm) the previous policy and the game would start with the new one. PLAY and the explicit precompile save
    // pending settings first; a failed save keeps the error and does not start either.
    auto save_pending = [&]() -> bool {
        if (g_mod_dirty || memcmp(&saved_cfg, &g, sizeof g) != 0) {
            pc_forget();  // (the memoized answer described the old settings and/or environment)
            if (!save()) { g_status = T("No se pudieron guardar los ajustes"); return false; }
            memcpy(&saved_cfg, &g, sizeof g);
            g_mod_dirty = false;
        }
        return true;
    };
    static const int shot_section[] = {1, 2, 4, 5, 0, 6, 3};  // --shot tab: graphics, controls, audio, mods, home, diagnostics, cheats
    int section=shot ? (shot_tab >= 0 && shot_tab < 7 ? shot_section[shot_tab] : 0) : 0;
    uint64_t last_input=SDL_GetTicks(); bool got_event=false;
    // [XCDE] T282 review: answer "shaders prepared?" once before the window appears. The status walk measured 71-72 ms on
    // the full dump, but a cold / network drive can take seconds: do it before the first frame instead of freezing one,
    // and only then show the window. --shot keeps its frames deterministic (and starts the forced run below).
    if (!shot) { pc_done(); SDL_ShowWindow(win); }
    if (shot_pc) pc_start(false, true);  // [review] the --shot precompile path must show a bar: force a run (the cache is current)
    while (run) {
        SDL_Event e;
        got_event=false;
        while (SDL_PollEvent(&e)) {
            got_event=true; last_input=SDL_GetTicks();
            if (capture_event(e)) continue;
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) run = false;
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) SDL_OpenGamepad(e.gdevice.which);
        }
        if (!shot) {  // the window moved to a monitor with another scale: re-rasterize the fonts and resize the style
            float nd = SDL_GetWindowPixelDensity(win); if (nd <= 0) nd = 1;
            float ns = SDL_GetWindowDisplayScale(win) / nd; if (ns <= 0) ns = 1;
            if (fabsf(nd - density) > 0.01f || fabsf(ns - scale) > 0.01f) {
                ImGui_ImplSDLRenderer3_DestroyFontsTexture();
                launcher_fonts(io, ns, nd);
                ImGui::GetStyle().ScaleAllSizes(ns / scale);
                scale = ns; density = nd; g_scale = scale;
            }
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("main", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        launcher_header(scale);
        upd_banner();  // GitHub #119: a newer release
        if (g_dump_pending) {
            dump_poll();
            if (g_dump_saved) { memcpy(&saved_cfg, &g, sizeof g); g_dump_saved = false; }
            have_game = dump_is_valid(effective_dump_dir());  // (the dump may have changed)
            g_gc_auto = false;
        }
        ImGui::BeginDisabled(pc_running() || gc_running() || g_dump_pending);
        if (ImGui::Button(g_dump_pending ? "..." : g.ui_lang ? "Select game dump" : "Elegir volcado del juego")) {
            if (!g_dump_lock) g_dump_lock = SDL_CreateMutex();
            g_dump_pending = true;
            SDL_ShowOpenFolderDialog(dump_selected, nullptr, win, NULL, false);
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", g.ui_lang ? "The folder with exefs/ and romfs/ (version 2.0.0). Saved in xcde.ini."
                                              : "La carpeta con exefs/ y romfs/ (versión 2.0.0). Se guarda en xcde.ini.");
        ImGui::SameLine();
        ImGui::TextUnformatted(have_game ? (g.ui_lang ? "Game files found" : "Archivos del juego encontrados")
                                         : (g.ui_lang ? "Select your game files" : "Elige los archivos del juego"));
        ImGui::SameLine();
        {   // [XCDE] the launcher's own language (Spanish / English), saved with the settings
            static const char *ll[] = {"Español", "English"};
            const char *lbl = T("Idioma del launcher");
            float w = 150 * scale + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(lbl).x;
            ImGui::SetCursorPosX(fmaxf(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - w));
            ImGui::SetNextItemWidth(150 * scale);
            ImGui::Combo(lbl, &g.ui_lang, ll, 2);
        }
        float bottom = ImGui::GetFrameHeightWithSpacing() * (pc_running() ? 3.3f : 2.2f) + ImGui::GetStyle().ItemSpacing.y;

        ImGui::BeginChild("navigation",ImVec2(224*scale,-bottom),0,ImGuiWindowFlags_AlwaysUseWindowPadding);
        ImGui::TextDisabled("%s", g.ui_lang ? "CONFIGURATION" : "CONFIGURACIÓN");
        ImGui::Spacing();
        const char *es[]={"Inicio","Gráficos","Controles","Trucos","Audio e idioma","Mods","Diagnóstico"};
        const char *en[]={"Home","Graphics","Controls","Cheats","Audio & language","Mods","Diagnostics"};
        static int shown_section = -1;
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(.50f,.13f,.19f,1));  // the selected page: the crimson accent
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(.65f,.18f,.24f,1));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(.75f,.20f,.26f,1));
        for (int i=0;i<7;i++) if (ImGui::Selectable(g.ui_lang ? en[i] : es[i],section==i,0,ImVec2(0,38*scale))) section=i;
        ImGui::PopStyleColor(3);
        ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();
        ImGui::TextColored(monado_teal(), "MONADO");
        ImGui::TextWrapped("%s", g.ui_lang ? "Your world. Your setup." : "Tu mundo. Tu configuración.");
        ImGui::EndChild(); ImGui::SameLine();
        if (shown_section != section) { ImGui::SetNextWindowScroll(ImVec2(0, 0)); shown_section = section; }
        ImGui::BeginChild("content",ImVec2(0,-bottom),0,ImGuiWindowFlags_AlwaysUseWindowPadding);
        ImGui::PushItemWidth(fminf(340*scale,ImGui::GetContentRegionAvail().x*0.60f));
        switch(section) {
        case 0: tab_home(); break; case 1: tab_graphics(); break; case 2: tab_controls(); break;
        case 3: tab_cheats(); break; case 4: tab_audio(); break; case 5: tab_mods(); break; default: tab_diagnostics(); break;
        }
        ImGui::PopItemWidth(); ImGui::EndChild();
        ImGui::Separator();
        int frame_pc_status = pc_status();  // (the central backoff keeps a slow UNKNOWN probe from freezing every frame)
        if (!have_game) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", T("Faltan los archivos del juego en targets/ (exefs y romfs de tu copia)."));
        else if (!have_exe) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), T("Falta %s (compila el juego primero)."), GAME_EXE);
        else if (*g_mismatch_desc) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), g.ui_lang ?
            "The game files in targets\\exefs\\%s are from another game version (their build id is %s).\n"
            "This build only works with the game version inside this package (build id %s). Restore the\n"
            "package's original targets\\exefs (the exact same game version) and start again." :
            "Los archivos targets\\exefs\\%s son de otra versión del juego (su build id es %s).\n"
            "Este build solo funciona con la versión que trae el paquete (build id %s). Restaura los\n"
            "targets\\exefs originales del paquete (esa misma versión del juego) y vuelve a empezar.",
            g_mismatch_desc, g_mismatch_got, g_mismatch_want);
        else ImGui::TextDisabled(T("%s"), g_status.empty() ? pc_idle_text(frame_pc_status) : g_status.c_str());
        pc_poll();
        gc_poll();
        fp_poll();
        // [XCDE] release packages: prepare the game code once, as soon as the game files are there
        if (!shot && have_game && have_exe && !*g_mismatch_desc && !g_gc_auto && gc_available() && !gc_ready() &&
            !gc_running() && !pc_running())
            g_gc_auto = gc_start(false);
        if (gc_running()) ImGui::ProgressBar(g_gc_frac, ImVec2(-1, 0), g_gc_text.c_str());
        if (g_gc_play_now) {
            g_gc_play_now = false;
            if (save_pending()) {
                if (pc_status(true) == PC_STATUS_STALE) pc_start(true);
                else { launch(); launched = g_launched_ok; if (launched) run = false; }
            }
        }
        if (pc_running()) {
            ImGui::ProgressBar(g_pc_frac, ImVec2(-150 * scale, 0), g_pc_text.c_str());
            ImGui::SameLine();
            if (ImGui::Button(g_pc_then_play ? T("Omitir") : T("Detener"), ImVec2(-1, 0))) {
                pc_stop();
                g_status = T("Precompilación detenida (se puede seguir otro día: lo ya hecho se conserva)");
                if (g_pc_then_play) g_pc_play_now = true;
            }
        }
        if (g_pc_play_now) {
            g_pc_play_now = false;
            launch();
            launched = g_launched_ok;
            if (launched) run = false;
        }
        ImGui::BeginDisabled(!have_game || !have_exe || launched || pc_running() || gc_running() || *g_mismatch_desc);
        ImGui::PushStyleColor(ImGuiCol_Button, monado_crimson());
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90f, 0.20f, 0.30f, 1));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.96f, 0.30f, 0.38f, 1));
        if (ImGui::Button(T("JUGAR"), ImVec2(200 * scale, 0))) {
            if (save_pending()) {  // (the status probe and the precompile must read the settings PLAY is about to use)
                if (!gc_ready()) gc_start(true);
                else if (pc_status(true) == PC_STATUS_STALE) pc_start(true);
                else { launch(); launched = g_launched_ok; if (launched) run = false; }
            }
        }
        ImGui::PopStyleColor(3);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(pc_running() || gc_running() || !have_exe || *g_mismatch_desc || pc_persistence_disabled());
        if (ImGui::Button(T("Precompilar shaders"))) {  // [XCDE] T281: also retries the jobs on the crash skip list
            bool retry = exists("cache/precompile_skip.txt");
            if (save_pending() && pc_start(false, true) && retry)
                g_status = T("Los trabajos que fallaron se reintentarán en esta pasada (lista de fallidos borrada)");
        }
        ImGui::SetItemTooltip("%s", g.ui_lang ? "Prepare every shader ahead of time, so new areas don't stop to compile them. Progress is kept."
                                              : "Prepara todos los shaders por adelantado, para que las zonas nuevas no se paren a compilarlos. El progreso se conserva.");
        ImGui::EndDisabled();
        ImGui::SameLine();
        bool pending=g_mod_dirty || memcmp(&saved_cfg,&g,sizeof g)!=0;
        if (ImGui::Button(g.ui_lang ? "Apply" : "Aplicar")) {
            if (save()) { memcpy(&saved_cfg,&g,sizeof g); g_mod_dirty=false; g_status=T("Ajustes guardados en xcde.ini"); pc_forget(); }
            else g_status=T("No se pudieron guardar los ajustes");
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Salir"))) run=false;
        if (pending) { ImGui::SameLine(); ImGui::TextColored(monado_rgb(0xE4C477),"%s",g.ui_lang ? "Unsaved" : "Sin guardar"); }
        ImGui::End();
        ImGui::Render();
        // [XCDE] HiDPI: ImGui's vertices are in window coordinates, the renderer draws in pixels. The SDL renderer backend
        // scales only the clip rectangles, so on a scaled display (Wayland / macOS: pixel density 1.5 or 2) the UI was
        // drawn into a corner at 1/density and clipped. Scale the renderer to the framebuffer every frame (resizes and
        // monitor changes included).
        const ImVec2 fb_scale = ImGui::GetDrawData()->FramebufferScale;
        SDL_SetRenderScale(ren, fb_scale.x, fb_scale.y);
        SDL_SetRenderDrawColor(ren, 9, 13, 18, 255);
        SDL_RenderClear(ren);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), ren);
        if (shot && ++frame_no == (shot_pc ? 300 : 5)) {
            SDL_Surface *sf = SDL_RenderReadPixels(ren, NULL);
            if (sf) { SDL_SaveBMP(sf, shot); SDL_DestroySurface(sf); }
            run = false;
        }
        SDL_RenderPresent(ren);
        // T261: event-aware idle throttling; input immediately wakes the launcher.
        if (!shot && !pc_running() && !got_event && SDL_GetTicks()-last_input>1500) {
            SDL_Event wake; if (SDL_WaitEventTimeout(&wake,(SDL_GetWindowFlags(win)&SDL_WINDOW_MINIMIZED) ? 250 : 80)) SDL_PushEvent(&wake);
        }
    }
    upd_stop();
    if (!launched) { pc_stop(); gc_stop(); fp_stop(); }  // (closing the launcher stops a precompilation; what it wrote is kept)
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
