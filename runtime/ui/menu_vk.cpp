#include <array>
#include <atomic>
#include "../fps_meter.h"
#include "gpu_picker.h"
// [XCDE] In-game settings overlay (runtime/ui/menu.h; Windows / Vulkan): F1 opens and closes it (Esc closes), the
// launcher's options over the running game. Dear ImGui drawn by its Vulkan backend into the window image after the
// game image (device.c calls menu_render inside that rendering). Events arrive on the main thread and are queued for
// the render thread, which owns the ImGui context; while the menu is open the game sees no keyboard / mouse / pad
// input. Options that the renderer reads every frame apply at once (resolution, upscaler and its quality, SMAA, depth
// of field, volume, FPS in the title, V-Sync); the others are saved to xcde.ini and apply at the next start
// (marked "al reiniciar"). "Guardar" writes xcde.ini (settings_save) for the launcher and the next start.
#include <SDL3/SDL.h>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <string>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif

#include "imgui.h"
#include "theme.h"
#include "quality_controls.h"
#include "cheats_controls.h"  // [XCDE] optional cheats (Monado II port)
#include "imgui_impl_vulkan.h"
#include "../window_size.h"  // [XCDE] window size presets, shared with the launcher

extern "C" {
#include "../nvn/vulkan/vk.h"
#include "../settings.h"
#include "../upscaler_policy.h"
#include "../hle/foliage_distance.h"
#include "../graphics_options.h"
#include "../ui_scale.h"  // [XCDE] GitHub #121
#include "../cheats_options.h"
#include "../hle/overflow_stash.h"  // [XCDE] GH-379
#include "../input_bind.h"
#include "menu.h"
#include "../services/voice_subtitles.h"
float vk_subtitle_portrait_opacity(void);
const char *vk_subtitle_plate_caption(unsigned row);
float vk_subtitle_hud_scale(void);
int party_subtitle_speaker_slot(const char *caption);
bool party_subtitle_retired(const char *caption);
bool party_subtitle_native_managed(const char *caption);
float party_subtitle_format(const char *caption, char *text, size_t capacity);
extern bool g_party_switch;
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
void input_reset(void);
void vk_request_swapchain_recreate(void);
bool dlss_available(void);
const char *dlss_status(void);
bool diag_deterministic(void);
bool tmp_jitter_active(void);  // a temporal upscaler is selected: the game's TAA is off (runtime/hle/graphics.c)
void plat_terminate(void);  // [XCDE] GitHub #22: the F1 menu's "exit the game" button (the platform's immediate exit)
void plat_restart(void);    // [XCDE] the Mods tab's "Restart game" (runtime/platform.h; returns only on failure)
#include "../services/romfs_virtual.h"  // [XCDE] the Mods tab: the mods this run loaded
void audio_notify_device_change(void);  // [XCDE] live 5.1/stereo hot-swap (runtime/services/audio.c)
const SDL_DisplayMode *xcde_pick_exclusive_mode(SDL_Window *win, SDL_DisplayMode *out);
// [XCDE] GitHub #39: what the performance overlay (perf_overlay.h) reads
int xcde_present_fps(void);
float vk_display_hz_cached(void);
bool tmp_fg_active(void);
const char *tmp_overlay_info(uint32_t *render_w, uint32_t *render_h, uint32_t *out_w, uint32_t *out_h);
}
#include "mod_conflicts.h"  // [XCDE] the Mods tab: files two enabled mods both ship (shared with the launcher)


#ifndef _WIN32
// [XCDE] Resolve a scalable system font through fontconfig. This covers Linux distributions
// whose font packages install fonts outside the traditional Arch/Debian paths (e.g. Fedora).
static std::string fc_match_font(const char *pattern) {
    const std::string cmd = std::string("fc-match -f '%{file}' '") + pattern + "' 2>/dev/null";
    FILE *pipe = popen(cmd.c_str(), "r");
    if (!pipe) return {};

    char path[1024];
    size_t n = fread(path, 1, sizeof(path) - 1, pipe);
    pclose(pipe);
    path[n] = '\0';
    while (n > 0 && (path[n - 1] == '\n' || path[n - 1] == '\r' || path[n - 1] == ' '))
        path[--n] = '\0';

    if (n < 4) return {};
    const char *ext = path + n - 4;
    if (strcasecmp(ext, ".ttf") != 0 && strcasecmp(ext, ".otf") != 0 && strcasecmp(ext, ".ttc") != 0)
        return {};

    SDL_PathInfo info;
    return SDL_GetPathInfo(path, &info) ? std::string(path) : std::string();
}
#endif

static XcdeFpsMeter fps_meter;
#include "perf_overlay.h"
extern "C" void menu_fps_tick(uint64_t now_ns) { xcde_fps_tick(&fps_meter, now_ns); perf_frame_tick(now_ns); }
extern "C" void menu_frame_info(uint32_t w, uint32_t h) { perf_game_w = (int)w; perf_game_h = (int)h; }
static std::mutex q_lock;
struct QueuedEvent { SDL_Event e; SDL_Keymod mods; char text[64]; };
static QueuedEvent q[256];
static int q_n;
static volatile bool open_, want_window, want_size, want_display, want_text_input;
#include "overlay_skin.h"

// Advances in the notification's standard font, before the pane's text scale.
extern "C" unsigned subtitle_glyph_advance(uint32_t code) {
    static const auto advances = [] {
        std::array<uint8_t, 65536> widths{};
        const auto font = overlay_romfs::read(voice_subtitle_standard_font());
        if (font.size() < 52 || memcmp(font.data(), "LAFT", 4)) return widths;
        const auto offset = overlay_romfs::word(font, 12);
        const auto count = overlay_romfs::word(font, 20);
        const auto reduction = overlay_romfs::word(font, 48);
        if (uint64_t(offset) + 4ull * count > font.size() || reduction > 64) return widths;
        for (unsigned i = 0; i < count; ++i) {
            const auto metric = overlay_romfs::word(font, offset + 4 * i);
            widths[metric & 0xffff] = std::max(1, int(metric >> 24) - int(reduction));
        }
        return widths;
    }();
    if (code >= advances.size() || !advances[code]) return 24;
    return advances[code];
}

#include "overlay_layout.h"
#include "hud_scale_preview.h"
static bool fs_applied = false, fs_init, text_input_on = false;
static int fs_mode_applied = FULLSCREEN_BORDERLESS;

static std::mutex toast_lock;
static char toast_msg[320];
static uint64_t toast_until_ns;
static const uint64_t TOAST_DUR_NS = 2800000000ull, TOAST_FADE_NS = 600000000ull;

extern "C" void menu_toast(const char *msg) {
    if (!msg || !*msg) return;
    std::lock_guard<std::mutex> g(toast_lock);
    snprintf(toast_msg, sizeof toast_msg, "%s", msg);
    toast_until_ns = SDL_GetTicksNS() + TOAST_DUR_NS;
}

static bool is_input(Uint32 t) {
    switch (t) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        return true;
    default: return false;
    }
}

extern "C" bool menu_handle_event(const SDL_Event *e) {
    const int mk = g_settings.hotkey_menu > 0 ? g_settings.hotkey_menu : XCDE_KEY_F1;
    const int hud_key = g_settings.hotkey_hud_config;
    const bool debug_key = e->type == SDL_EVENT_KEY_DOWN && hud_key != XCDE_KEY_NONE &&
                           hud_key != mk && int(e->key.scancode) == hud_key;
    static SDL_JoystickID shortcut_device;
    static unsigned held;
    constexpr unsigned hud_chord = 3u;
    constexpr unsigned options_chord = 12u;
    bool debug_pad = false;
    bool options_pad = false;
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST ||
        (e->type == SDL_EVENT_GAMEPAD_REMOVED && e->gdevice.which == shortcut_device)) {
        held = 0;
    }
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        unsigned bit = 0;
        switch (e->gbutton.button) {
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: bit = 1u; break;
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: bit = 2u; break;
        case SDL_GAMEPAD_BUTTON_START: bit = 4u; break;
        case SDL_GAMEPAD_BUTTON_BACK: bit = 8u; break;
        }
        if (bit && (!held || e->gbutton.which == shortcut_device)) {
            const unsigned previous = held;
            shortcut_device = e->gbutton.which;
            if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) held |= bit;
            else held &= ~bit;
            debug_pad = (previous & hud_chord) != hud_chord && (held & hud_chord) == hud_chord;
            options_pad = g_settings.menu_pad_combo && (previous & options_chord) != options_chord &&
                          (held & options_chord) == options_chord;
        }
    }
    if (debug_key || debug_pad) {
        if (debug_pad || !e->key.repeat) {
            const bool was_debug = hud_debug_enabled.load();
            if (was_debug) open_ = false;
            hud_debug_enabled.store(!was_debug);
            hud_debug_space_since = 0;
            hud_debug_step = false;
            input_reset();
        }
        return true;
    }
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) hud_debug_space_since = 0;
    if (hud_debug_enabled && (e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) &&
        e->key.scancode == SDL_SCANCODE_SPACE) {
        if (e->type == SDL_EVENT_KEY_UP) hud_debug_space_since = 0;
        else if (!e->key.repeat) {
            hud_debug_space_since = SDL_GetTicksNS();
            hud_debug_step = true;
        }
        return true;
    }
    const bool key_pressed = e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat;
    if (options_pad || (key_pressed && (int)e->key.scancode == mk)) {
        const bool switching_from_hud = hud_debug_enabled.exchange(false);
        open_ = switching_from_hud || !open_;
        input_reset();
        return true;
    }
    if (open_ && key_pressed && e->key.scancode == SDL_SCANCODE_ESCAPE) {
        if (menu_hud_preview_active() && hud_preview_fullscreen.exchange(false)) return true;
        open_ = false;
        input_reset();
        return true;
    }
    if (!open_ || !is_input(e->type)) return false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_EAST)
        input_consume_menu_back(e->gbutton.which);
    std::lock_guard<std::mutex> g(q_lock);
    if (q_n < 256) {
        QueuedEvent &dst = q[q_n++];
        dst.e = *e;
        dst.mods = SDL_GetModState();
        dst.text[0] = 0;
        // SDL3's SDL_TextInputEvent::text is a transient pointer valid only during the event poll.
        if (e->type == SDL_EVENT_TEXT_INPUT && e->text.text) snprintf(dst.text, sizeof dst.text, "%s", e->text.text);
    }
    return true;
}

extern "C" bool menu_is_open(void) { return open_; }

extern "C" void menu_apply_window_requests(void *sdl_window) {
    if (!fs_init) { fs_init = true; fs_applied = g_settings.fullscreen; fs_mode_applied = g_settings.fullscreen_mode; }
    if (!sdl_window) return;
    SDL_Window *win = (SDL_Window *)sdl_window;
    if (want_display) {
        want_display = false;
        if (g_settings.display_index >= 0) {
            int ndisp = 0;
            SDL_DisplayID *disps = SDL_GetDisplays(&ndisp);
            if (disps && g_settings.display_index < ndisp) {
                SDL_Rect r;
                if (SDL_GetDisplayBounds(disps[g_settings.display_index], &r)) {
                    bool was_fs = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;
                    if (was_fs) SDL_SetWindowFullscreen(win, false);
                    int ww = g_window_w, wh = g_window_h;
                    SDL_GetWindowSize(win, &ww, &wh);
                    SDL_SetWindowPosition(win, r.x + (r.w - ww) / 2, r.y + (r.h - wh) / 2);
                    if (was_fs) want_window = true;
                }
            }
            SDL_free(disps);
        }
    }
    if (want_window) {
        want_window = false;
        bool mode_changed = fs_applied && g_settings.fullscreen && fs_mode_applied != g_settings.fullscreen_mode;
        if (g_settings.fullscreen) {
            if (mode_changed) {
                // Tear down the previous fullscreen mode cleanly (Wayland/X11 keep stale viewport/mouse scale otherwise).
                SDL_SetWindowFullscreen(win, false);
                SDL_SyncWindow(win);
            }
            if (g_settings.fullscreen_mode == FULLSCREEN_EXCLUSIVE) {
                SDL_DisplayMode dm;
                SDL_SetWindowFullscreenMode(win, xcde_pick_exclusive_mode(win, &dm));
            } else {
                SDL_SetWindowFullscreenMode(win, NULL);
            }
            SDL_SetWindowFullscreen(win, true);
            SDL_SyncWindow(win);
            vk_request_swapchain_recreate();
        } else {
            SDL_SetWindowFullscreen(win, false);
            SDL_SyncWindow(win);
            vk_request_swapchain_recreate();
        }
        fs_applied = g_settings.fullscreen;
        fs_mode_applied = g_settings.fullscreen_mode;
    }
    // [XCDE] a size chosen while fullscreen waits for the window: fullscreen covers the display, not this size.
    if (want_size) {
        Uint32 flags = SDL_GetWindowFlags(win);
        if (!(flags & SDL_WINDOW_FULLSCREEN)) {
            want_size = false;
            if (flags & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(win);
            SDL_SetWindowSize(win, g_window_w, g_window_h);
        }
    }
    bool need_text = open_ && want_text_input;
    if (need_text != text_input_on) {
        if (need_text) SDL_StartTextInput(win);
        else SDL_StopTextInput(win);
        text_input_on = need_text;
    }
}

extern "C" void menu_test_open(void) { open_ = true; }

static ImGuiKey key_of(SDL_Scancode s) {
    switch (s) {
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_ESCAPE: return ImGuiKey_Escape;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    default: return ImGuiKey_None;
    }
}
static ImGuiKey pad_key(Uint8 b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// Events queued by the main thread -> ImGui IO (render thread). Mouse positions: window points -> pixels.
static bool overlay_back_requested;
static bool focus_tabs_requested;
static ImGuiWindow *options_body_window;
static ImGuiID compact_selector_id;
static constexpr ImGuiKey menu_directions[] = {
    ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
    ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown,
};
static bool dpad_down[IM_ARRAYSIZE(menu_directions)];
static bool left_stick_down[IM_ARRAYSIZE(menu_directions)];

static void update_menu_direction(ImGuiIO &io, int direction) {
    io.AddKeyEvent(menu_directions[direction], dpad_down[direction] || left_stick_down[direction]);
}

static void overlay_controller_back() {
    ImGuiContext &g = *GImGui;
    if (g.ActiveId) ImGui::ClearActiveID();
    if (g.OpenPopupStack.Size > 0) {
        ImGui::ClosePopupToLevel(g.OpenPopupStack.Size-1, true);
        return;
    }
    if (menu_hud_preview_active() && hud_preview_fullscreen.exchange(false)) {
        hud_selecting = false;
        return;
    }
    ImGuiWindow *child = g.NavWindow ? g.NavWindow->RootWindowForNav : nullptr;
    if (overlay_font && options_body_window && child == options_body_window &&
        (!compact_selector_id || g.NavId != compact_selector_id)) {
        focus_tabs_requested = true;
        return;
    }
    if (hud_preview_open && child && child->ParentWindow && (child->Flags & ImGuiWindowFlags_ChildWindow)) {
        ImGuiWindow *parent = child->ParentWindow;
        ImGui::FocusWindow(parent);
        ImGui::SetNavID(child->ChildId, ImGuiNavLayer_Main, 0,
                        ImGui::WindowRectAbsToRel(parent, child->Rect()));
        ImGui::SetNavCursorVisibleAfterMove();
        return;
    }
    if (hud_preview_open && !hud_debug_started) {
        hud_preview_open = false;
        return;
    }
    open_ = false;
    input_reset();
}

static void feed(ImGuiIO &io, float w, float h) {
    QueuedEvent ev[256];
    int n;
    {
        std::lock_guard<std::mutex> g(q_lock);
        n = q_n;
        memcpy(ev, q, sizeof(QueuedEvent) * n);
        q_n = 0;
    }
    for (int i = 0; i < n; i++) {
        const SDL_Event &e = ev[i].e;
        float sx = 1, sy = 1;
        SDL_Window *win = nullptr;
        if (e.type == SDL_EVENT_MOUSE_MOTION) win = SDL_GetWindowFromID(e.motion.windowID);
        else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) win = SDL_GetWindowFromID(e.button.windowID);
        else if (e.type == SDL_EVENT_MOUSE_WHEEL) win = SDL_GetWindowFromID(e.wheel.windowID);
        if (win) {
            int ww = 0, wh = 0;
            SDL_GetWindowSize(win, &ww, &wh);
            if (ww > 0 && wh > 0) { sx = (float)w / ww; sy = (float)h / wh; }
        }
        switch (e.type) {
        case SDL_EVENT_MOUSE_MOTION: io.AddMousePosEvent(e.motion.x * sx, e.motion.y * sy); break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
            io.AddKeyEvent(ImGuiMod_Ctrl, (ev[i].mods & SDL_KMOD_CTRL) != 0);
            io.AddKeyEvent(ImGuiMod_Shift, (ev[i].mods & SDL_KMOD_SHIFT) != 0);
            int b = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            io.AddMousePosEvent(e.button.x * sx, e.button.y * sy);
            io.AddMouseButtonEvent(b, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            // The cursor may never have moved since the overlay opened.
            if (win) io.AddMousePosEvent(e.wheel.mouse_x * sx, e.wheel.mouse_y * sy);
            const float direction = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.f : 1.f;
            io.AddMouseWheelEvent(e.wheel.x * direction, e.wheel.y * direction);
            break;
        }
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: {
            io.AddKeyEvent(ImGuiMod_Ctrl, (e.key.mod & SDL_KMOD_CTRL) != 0);
            io.AddKeyEvent(ImGuiMod_Shift, (e.key.mod & SDL_KMOD_SHIFT) != 0);
            ImGuiKey k = key_of(e.key.scancode);
            if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_KEY_DOWN);
            break;
        }
        case SDL_EVENT_TEXT_INPUT: if (ev[i].text[0]) io.AddInputCharactersUTF8(ev[i].text); break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
            if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                const int first = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX ? 0 : 2;
                // Release closer to center than we engage, to avoid direction chatter.
                for (int i = 0; i < 2; ++i) {
                    const int dir = first + i;
                    const int axis = i == 0 ? -int(e.gaxis.value) : int(e.gaxis.value);
                    left_stick_down[dir] = axis >= (left_stick_down[dir] ? 9000 : 12000);
                    update_menu_direction(io, dir);
                }
                break;
            }
            if (e.gaxis.axis != SDL_GAMEPAD_AXIS_RIGHTY) break;
            constexpr float deadzone = 8000.f;
            const float value = e.gaxis.value;
            const auto update = [&](ImGuiKey key, float axis) {
                const float strength = ImSaturate((axis - deadzone) / (32767.f - deadzone));
                io.AddKeyAnalogEvent(key, strength > 0.f, strength);
            };
            update(ImGuiKey_GamepadRStickUp, -value);
            update(ImGuiKey_GamepadRStickDown, value);
            break;
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
            ImGuiKey k = pad_key(e.gbutton.button);
            if (e.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) {
                if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) overlay_back_requested = true;
            } else if (k != ImGuiKey_None) {
                const bool down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                const auto *dir = std::find(std::begin(menu_directions), std::end(menu_directions), k);
                if (dir == std::end(menu_directions)) {
                    io.AddKeyEvent(k, down);
                } else {
                    const int index = int(dir - std::begin(menu_directions));
                    dpad_down[index] = down;
                    update_menu_direction(io, index);
                }
            }
            break;
        }
        default: break;
        }
    }
}

// [XCDE] the menu's language follows the launcher's (xcde.ini launcher_lang; g_settings.ui_lang 1 = English): the
// Spanish text is the key, T() gives the English one.
static const char *const k_en[][2] = {
    {"AMD FSR 4 Lite (temporal, nativo)", "AMD FSR 4 Lite (temporal, native)"},  // [XCDE] T-FSR4-LITE
    {"Igual que la ventana (recomendado)", "Match the window (recommended)"}, {"1x - 720p (como Switch)", "1x - 720p (like Switch)"},
    {"75 % de la ventana", "75 % of the window"}, {"50 % de la ventana", "50 % of the window"},
    {"Dinámica (según objetivo FPS)", "Dynamic (follows FPS target)"}, {"Opciones  (F1 / Esc para volver al juego)", "Options  (F1 / Esc to go back to the game)"},
    {"Gráficos", "Graphics"}, {"Pantalla", "Display"}, {"Pantalla completa", "Fullscreen"},
    {"Tamaño de la ventana", "Window size"}, {"Personalizado (%dx%d)", "Custom (%dx%d)"},
    {"Resolución y escalado", "Resolution and scaling"}, {"Resolución interna", "Internal resolution"},
    {"Bilineal (suave)", "Bilinear (soft)"}, {"AMD FSR 1.0 (nítido)", "AMD FSR 1.0 (sharp)"}, {"Escalado / antialiasing", "Upscaling / anti-aliasing"},
    {"DLSS se carga al iniciar el juego: hasta reiniciar se usa FSR 3.1.", "DLSS loads when the game starts: FSR 3.1 is used until a restart."},
    {"Nativo (solo antialiasing)", "Native (anti-aliasing only)"}, {"Calidad (67 %)", "Quality (67 %)"}, {"Equilibrado (59 %)", "Balanced (59 %)"},
    {"Rendimiento (50 %)", "Performance (50 %)"}, {"Ultra rendimiento (33 %)", "Ultra performance (33 %)"}, {"Calidad del escalado", "Upscaling quality"},
    {"Generación de frames (FSR 3; activarla por primera vez: al reiniciar)", "Frame generation (FSR 3; the first time it is enabled: after a restart)"},
    {"Calidad", "Quality"}, {"Antialiasing SMAA", "SMAA anti-aliasing"},
    {"Profundidad de campo", "Depth of field"},
    {"Antialiasing y desenfoque de movimiento del juego (al reiniciar)", "The game's anti-aliasing and motion blur (after a restart)"},
    {"Antialiasing temporal (TAA) del juego", "The game's temporal anti-aliasing (TAA)"},
    {"Mostrar FPS en la barra de título", "Show FPS in the title bar"}, {"Velocidad", "Speed"}, {"30 (como en Switch)", "30 (like Switch)"},
    {"Sin límite", "Unlímited"}, {"FPS (al reiniciar)", "FPS (after a restart)"}, {"V-Sync (con 30 / 60 FPS)", "V-Sync (at 30 / 60 FPS)"},
    {"Volumen", "Volume"}, {"Audio de los vídeos (al reiniciar)", "Video sound (after a restart)"},
    {"Velocidad al correr", "Run speed"}, {"Normal (x1)", "Normal (x1)"}, {"Rápida (x1.5)", "Fast (x1.5)"},
    {"Muy rápida (x2)", "Very fast (x2)"}, {"Controles", "Controls"}, {"Trucos", "Cheats"},
    {"La asignación de teclas y botones se cambia en el launcher (Play Monado.bat), pestaña Controles.",
     "Keys and buttons are remapped in the launcher, Controls tab."},
    {"GPU / Vulkan", "GPU / Vulkan"}, {"Adaptador Vulkan activo", "Active Vulkan adapter"},
    {"Índice de GPU (-1 = automático)", "GPU index (-1 = automatic)"},
    {"Perfil gráfico", "Graphics profile"}, {"Automático (recomendado)", "Automatic (recommended)"},
    {"Compatibilidad (desactiva rutas opcionales rápidas)", "Compatibility (disables optional fast paths)"},
    {"Bibliotecas de pipelines", "Pipeline libraries"}, {"Según el controlador", "Driver default"},
    {"Desactivadas", "Disabled"}, {"Activadas si son compatibles", "Enabled when supported"},
    {"Presupuesto de memoria Vulkan", "Vulkan memory budget"},
    {"Estos cambios requieren reiniciar el juego.", "These changes require restarting the game."},
    {"Memoria local reportada", "Reported local memory"}, {"Memoria compartida / no local", "Shared / non-local memory"},
    {"Guardar", "Save"}, {"Volver al juego", "Back to the game"}, {"Guardado en xcde.ini", "Saved to xcde.ini"},
    {"Presupuesto de memoria (VMA / controlador)", "Memory budget (VMA / driver)"},
    {"GPU integrada: la memoria del sistema es compartida; el tamaño del heap Vulkan no equivale a VRAM dedicada.",
     "Integrated GPU: system memory is shared; the Vulkan heap size is not dedicated VRAM."},
    {"Selección y compatibilidad (al reiniciar)", "Selection and compatibility (after a restart)"},
    {"Culling por oclusión (al reiniciar)", "Occlusion culling (after a restart)"},
    {"Automático (activada)", "Automatic (on)"},
    {"Desactivada", "Off"}, {"Activada", "On"},
    {"Salida de audio", "Audio output"},
    {"Automático (5.1 si es compatible)", "Auto (5.1 if supported)"},
    {"Estéreo (2.0)", "Stereo (2.0)"},
    {"Envolvente 5.1", "Surround 5.1"},
};
static const char *T(const char *es) {
    if (g_settings.ui_lang != 1) return es;
    for (const auto &e : k_en) if (!strcmp(e[0], es)) return e[1];
    return es;
}
struct TList { const char *p[8]; };
static TList TL(const char *const *a, int n) { TList t{}; for (int i = 0; i < n && i < 8; i++) t.p[i] = T(a[i]); return t; }

static const char *const k_res_ui[] = {"Igual que la ventana (recomendado)", "1x - 720p (como Switch)", "1.5x - 1080p",
                                       "2x - 1440p", "3x - 2160p", "75 % de la ventana", "50 % de la ventana",
                                       "Dinámica (según objetivo FPS)"};
static const int k_res_mode[] = {RES_MATCH, 1, RES_1_5, 2, 3, RES_Q75, RES_Q50, RES_DYNAMIC};

static bool overlay_field_combo(const char *label, const char *preview) {
    if (!overlay_font) return monado_begin_combo(label, preview);
    overlay_preview_label_y = ImGui::GetCursorScreenPos().y;
    const float available = ImGui::GetContentRegionAvail().x;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float field_width = available * .53f;
    if (ImGui::CalcTextSize(label).x < available - field_width - spacing &&
        ImGui::CalcTextSize(preview).x + ImGui::GetFrameHeight() * 1.35f < field_width) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(0, available - field_width - ImGui::GetItemRectSize().x);
    } else {
        ImGui::TextWrapped("%s", label);
    }
    ImGui::SetNextItemWidth(-1);
    const std::string id = std::string("##") + label;
    return overlay_begin_combo(id.c_str(), preview);
}

static bool overlay_choices(const char *label, int *value, const char *const *items, int count) {
    if (!overlay_font) return monado_combo(label, value, items, count);
    bool changed = false;
    if (overlay_field_combo(label, *value >= 0 && *value < count ? items[*value] : "")) {
        for (int i = 0; i < count; ++i) {
            const bool selected = i == *value;
            if (ImGui::Selectable(items[i], selected)) {
                *value = i;
                changed = !selected;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

static void hotkey_combo(const char *label, int *scancode, int fallback, bool allow_none, bool en) {
    const char *cur = xcde_hotkey_label(*scancode, fallback, en);
    if (overlay_field_combo(label, cur)) {
        for (int i = allow_none ? 0 : 1; i < XCDE_HOTKEY_COUNT; i++) {
            const char *txt = i == 0 ? (en ? "None" : "Ninguna") : xcde_hotkey_choices[i].label;
            bool sel = (*scancode == xcde_hotkey_choices[i].scancode);
            const int *const all[] = {&g_settings.hotkey_menu, &g_settings.hotkey_party, &g_settings.hotkey_screenshot,
                                      &g_settings.hotkey_hud_config, &g_settings.hotkey_hud};
            ImGui::BeginDisabled(xcde_hotkey_taken(xcde_hotkey_choices[i].scancode, scancode, all, 5));
            if (ImGui::Selectable(txt, sel)) *scancode = xcde_hotkey_choices[i].scancode;
            ImGui::EndDisabled();
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
}

static void performance_overlay_controls(Settings *settings, bool en) {
    const char *modes_en[] = {"Off", "Simple", "Detailed"}, *modes_es[] = {"Desactivado", "Simple", "Detallado"};
    overlay_preview_zone = true;  // (the overlay shows over the faded menu while these are adjusted)
    int mode = !settings->fps_overlay ? 0 : settings->fps_overlay_style == FPS_OVERLAY_SIMPLE ? 1 : 2;
    if (overlay_choices(en ? "Performance overlay" : "Superposición de rendimiento", &mode,
                     en ? modes_en : modes_es, 3)) {
        settings->fps_overlay = mode != 0;
        if (mode) settings->fps_overlay_style = mode == 1 ? FPS_OVERLAY_SIMPLE : FPS_OVERLAY_DETAILED;
    }
    ImGui::SetItemTooltip("%s", en
        ? "Simple: FPS and frame time. Detailed: frame-time graph, 1% / 0.1% lows, GPU time and waits, GPU / CPU load, memory and render resolution."
        : "Simple: FPS y tiempo por frame. Detallado: gráfica de tiempos, mínimos 1% / 0.1%, tiempo y esperas de GPU, carga de GPU / CPU, memoria y resolución.");
    if (mode) {  // [XCDE] GitHub #147: size and corner, live
        int sc = perf_overlay_scale_percent(settings->fps_overlay_scale);
        if (overlay_slider(en ? "Overlay size" : "Tamaño de la superposición", &sc, PERF_OVERLAY_SCALE_MIN, PERF_OVERLAY_SCALE_MAX, "%d%%", 0))
            settings->fps_overlay_scale = perf_overlay_scale_percent(sc);
        const char *pos_en[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        const char *pos_es[] = {"Arriba a la izquierda", "Arriba a la derecha", "Abajo a la izquierda", "Abajo a la derecha"};
        int pos = perf_overlay_pos_valid(settings->fps_overlay_pos);
        if (overlay_choices(en ? "Overlay position" : "Posición de la superposición", &pos, en ? pos_en : pos_es, PERF_POS_COUNT))
            settings->fps_overlay_pos = pos;
    }
    overlay_preview_zone = false;
}

// [XCDE] Mods tab: the mods/<name>/romfs folders (runtime/services/romfs_virtual.c), switched on/off and ordered like
// the launcher's Mods tab (xcde.ini mod_<name>, mod_order). The game's files are built into one image at boot and the
// game keeps what it loaded, so changes apply at the next start; "Restart game" saves and starts it again.
struct MenuMod { std::string name; bool on; };
static std::vector<MenuMod> menu_mods;
static bool menu_mods_scanned;
static std::vector<XcdeModConflict> menu_mod_conflicts;  // (enabled mods, current order: what the next start applies)
static bool menu_conflicts_dirty = true;
static bool menu_is_icon_mod(const char *name) { return !strncmp(name, "icons_", 6); }  // (the launcher's prompt packs)
static void menu_mods_scan_conflicts() {
    char base_buf[1100];
    const std::string base = rvfs_mods_dir(base_buf, sizeof base_buf);
    std::vector<std::pair<std::string, std::string>> on;
    for (const MenuMod &m : menu_mods) if (m.on) on.emplace_back(m.name, base + "/" + m.name);
    menu_mod_conflicts = xcde_mod_conflicts(on);
    menu_conflicts_dirty = false;
}
static void menu_mods_scan() {
    static char names[RVFS_MODS_MAX][RVFS_MOD_NAME];
    const int n = rvfs_mod_folders(names, RVFS_MODS_MAX);
    menu_mods.clear();
    for (int i = 0; i < n; i++)
        if (!menu_is_icon_mod(names[i])) menu_mods.push_back(MenuMod{names[i], settings_mod_enabled(names[i])});
    menu_mods_scanned = true;
    menu_conflicts_dirty = true;
}
// The mods this run applied, in order, vs. the ones the settings would apply now.
static bool menu_mods_restart_needed() {
    const RvfsMod *boot;
    const int nb = rvfs_boot_mods(&boot);
    size_t k = 0;
    for (int i = 0; i < nb; i++) {
        if (!boot[i].on || menu_is_icon_mod(boot[i].name)) continue;
        while (k < menu_mods.size() && !menu_mods[k].on) k++;
        if (k == menu_mods.size() || menu_mods[k].name != boot[i].name) return true;
        k++;
    }
    while (k < menu_mods.size() && !menu_mods[k].on) k++;
    return k != menu_mods.size();
}
static const RvfsMod *menu_boot_mod(const std::string &name) {
    const RvfsMod *boot;
    const int nb = rvfs_boot_mods(&boot);
    for (int i = 0; i < nb; i++) if (name == boot[i].name) return &boot[i];
    return nullptr;
}
static bool mods_section(bool en) {  // true: a setting changed
    if (!menu_mods_scanned) menu_mods_scan();
    if (menu_conflicts_dirty) menu_mods_scan_conflicts();
    bool changed = false;
    ImGui::TextWrapped("%s", en
        ? "Mods in mods/(name)/romfs/... (the Ryujinx / yuzu layout). They load from top to bottom: when two mods change the same file, the lower one wins. Changes apply when the game starts again."
        : "Mods en mods/(nombre)/romfs/... (la estructura de Ryujinx / yuzu). Se aplican de arriba a abajo: si dos mods cambian el mismo archivo, gana el de más abajo. Los cambios se aplican al volver a iniciar el juego.");
    ImGui::TextWrapped("%s", en
        ? "BDAT patches (mods/(name)/bdat/(file).json) change single table values instead of whole .bdat files, so several of them combine."
        : "Los parches BDAT (mods/(nombre)/bdat/(archivo).json) cambian valores sueltos de las tablas en vez del .bdat entero, así que varios se combinan.");
    if (overlay_button(en ? "Refresh list" : "Actualizar lista")) menu_mods_scan();
    ImGui::SetItemTooltip("%s", en ? "Looks for mod folders added or removed since the game started."
                                   : "Busca carpetas de mods añadidas o quitadas desde que se inició el juego.");
    if (!menu_mod_conflicts.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), en ? "%zu file conflict(s)" : "%zu conflicto(s) de archivos",
                           menu_mod_conflicts.size());
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(en ? "Files more than one enabled mod changes (the lowest mod wins):"
                                      : "Archivos que cambia más de un mod activo (gana el mod más abajo):");
            for (size_t i = 0; i < menu_mod_conflicts.size() && i < 12; i++) {
                const XcdeModConflict &c = menu_mod_conflicts[i];
                ImGui::BulletText("%s -> %s", c.file.c_str(), c.mods.back().c_str());
            }
            if (menu_mod_conflicts.size() > 12) ImGui::TextDisabled("... (+%zu)", menu_mod_conflicts.size() - 12);
            ImGui::EndTooltip();
        }
    }
    ImGui::SeparatorText(en ? "Installed mods" : "Mods instalados");
    if (menu_mods.empty()) ImGui::TextDisabled("%s", en ? "No mods installed." : "No hay mods instalados.");
    const char *up = en ? "Up" : "Subir", *down = en ? "Down" : "Bajar";
    const float move_w = ImMax(ImGui::CalcTextSize(up).x, ImGui::CalcTextSize(down).x) + ImGui::GetStyle().FramePadding.x * 4;
    int move_from = -1, move_to = -1;
    for (int i = 0; i < (int)menu_mods.size(); i++) {
        MenuMod &m = menu_mods[i];
        ImGui::PushID(i);
        ImGui::BeginDisabled(i == 0);
        if (overlay_button(up, ImVec2(move_w, 0))) move_from = i, move_to = i - 1;
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(i + 1 == (int)menu_mods.size());
        if (overlay_button(down, ImVec2(move_w, 0))) move_from = i, move_to = i + 1;
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (overlay_checkbox(m.name.c_str(), &m.on)) { settings_mod_set(m.name.c_str(), m.on); changed = true; menu_conflicts_dirty = true; }
        const RvfsMod *b = menu_boot_mod(m.name);
        ImGui::SameLine();
        if (!b) ImGui::TextDisabled("%s", en ? "(new: restart to load)" : "(nuevo: reinicia para cargarlo)");
        else if (b->on) {
            ImGui::TextDisabled(en ? "(loaded: %d replaced, %d added)" : "(cargado: %d reemplazados, %d añadidos)",
                                b->replaced, b->added);
            if (b->bdat_cells) {  // [XCDE] BDAT patches (runtime/services/bdat_patch.h)
                ImGui::SameLine();
                ImGui::TextDisabled(en ? "(%d BDAT values)" : "(%d valores BDAT)", b->bdat_cells);
            }
        }
        else ImGui::TextDisabled("%s", en ? "(not loaded)" : "(no cargado)");
        int nconf = 0, lost = 0;
        if (m.on) xcde_mod_conflict_counts(menu_mod_conflicts, m.name, &nconf, &lost);
        if (nconf > 0) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), en ? "[%d conflict%s]" : "[%d conflicto%s]",
                               nconf, nconf == 1 ? "" : "s");
            ImGui::SetItemTooltip(en ? "%d of these files are replaced by a mod lower in the list; this mod wins the other %d."
                                     : "%d de estos archivos los reemplaza un mod más abajo; este mod gana los otros %d.",
                                  lost, nconf - lost);
        }
        ImGui::PopID();
    }
    if (move_from >= 0) {
        std::swap(menu_mods[move_from], menu_mods[move_to]);
        std::vector<const char *> order;
        for (const MenuMod &m : menu_mods) order.push_back(m.name.c_str());
        settings_mod_order_set(order.data(), (int)order.size());
        changed = true;
        menu_conflicts_dirty = true;
    }
    ImGui::Spacing();
    const bool pending = menu_mods_restart_needed();
    if (pending)
        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s", en ? "Restart the game to apply the mod changes."
                                                                       : "Reinicia el juego para aplicar los cambios de mods.");
    {   // (a confirm, as Exit: press again within 2 s)
        static Uint32 asked_at;
        static bool sure;
        static bool failed;
        if (overlay_button(en ? "Restart game" : "Reiniciar juego")) {
            if (sure) { settings_save(); plat_restart(); failed = true; sure = false; }
            else { asked_at = SDL_GetTicks(); sure = true; failed = false; }
        }
        ImGui::SetItemTooltip("%s", en
            ? "Saves the settings and starts the game again (back to the title screen). Progress since your last in-game save is lost."
            : "Guarda los ajustes y vuelve a iniciar el juego (a la pantalla de título). Se pierde el progreso desde tu último guardado.");
        if (sure && SDL_GetTicks() - asked_at > 2000) sure = false;
        if (sure) { ImGui::SameLine(); ImGui::TextDisabled(en ? "Sure? press again." : "\xC2\xBFSeguro? pulsa otra vez."); }
        else if (failed) { ImGui::SameLine(); ImGui::TextDisabled(en ? "Could not restart: start the game again yourself." : "No se pudo reiniciar: vuelve a iniciar el juego."); }
    }
    return changed;
}

static void ui(void) {
    static bool saved_note, dirty;
    overlay_preview_hot = false;
    overlay_preview_zone = false;
    Settings opening=g_settings, quality_before=g_settings;
    bool open_party = g_party_switch;
    int open_w = g_window_w, open_h = g_window_h, open_ml = g_mouse_look, open_ms = g_mouse_sens;
    bool open_mi = g_mouse_invert;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vp->Size, ImGuiCond_Always);
    const bool skinned = overlay_font != nullptr;
    monado_combo_skin = skinned ? overlay_choices : nullptr;
    static int section;
    bool focus_section = false;
    bool reset_section_scroll = false;
    bool focus_footer = false;
    compact_selector_id = 0;
    const char *sections[] = {T("Gráficos"), T("Audio"), "HUD", T("Controles"), T("Trucos"), "Mods",
                              g_settings.ui_lang ? "Advanced" : "Avanzado"};
    const ImGuiWindowFlags fixed = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
    if (!skinned) ImGui::SetNextWindowBgAlpha(0.92f);
    const char *window = skinned ? "##monado-options" : T("Opciones  (F1 / Esc para volver al juego)");
    if (skinned) ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::Begin(window, nullptr, fixed | (skinned ? ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground : 0));
    if (skinned) ImGui::PopStyleVar();
    const bool focus_tabs = focus_tabs_requested || (skinned && ImGui::IsWindowAppearing());
    focus_tabs_requested = false;
    if (focus_tabs) ImGui::NavMoveRequestCancel();
    const char *save_settings = g_settings.ui_lang ? "Save settings" : "Guardar ajustes";
    const char *exit = g_settings.ui_lang ? "Exit the game" : "Salir del juego";
    ImGuiContext &nav = *GImGui;
    const bool footer_focused = nav.NavWindow == ImGui::GetCurrentWindow() &&
        (nav.NavId == ImGui::GetID(save_settings) || nav.NavId == ImGui::GetID(exit)) &&
        nav.NavCursorVisible && nav.NavInputSource == ImGuiInputSource_Gamepad;
    const float footer_height = skinned ? 88.f : ImGui::GetFrameHeightWithSpacing() * 2;
    const float footer_gap = ImGui::GetStyle().ItemSpacing.y;
    const float body_reserve = footer_height + footer_gap;
    if (skinned) {
        overlay_title(g_settings.ui_lang ? OptionsTitleShadow : OptionsTitleShadowEs);
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const bool sidebar = avail.x >= 33 * ImGui::GetFontSize();
        if (sidebar) {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetWindowPos().x, start.y));
            const ImVec2 size(avail.x * .32f + start.x - ImGui::GetCursorScreenPos().x,
                              ImMax(1.f, avail.y - body_reserve));
            ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
            ImGui::BeginChild("sections", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            ImGuiWindow *tabs = ImGui::GetCurrentWindow();
            constexpr int last_tab = IM_ARRAYSIZE(sections) - 1;
            const bool gamepad_move = nav.NavMoveSubmitted &&
                                      nav.NavInputSource == ImGuiInputSource_Gamepad;
            focus_footer = gamepad_move && nav.NavWindow == tabs &&
                           nav.NavId == ImGui::GetID(sections[last_tab]) &&
                           nav.NavMoveDir == ImGuiDir_Down;
            const bool from_footer = gamepad_move && footer_focused && nav.NavMoveDir == ImGuiDir_Up;
            if (focus_footer || from_footer) ImGui::NavMoveRequestCancel();
            const int tab_to_focus = from_footer ? last_tab : focus_tabs ? section : -1;
            for (int i = 0; i < IM_ARRAYSIZE(sections); ++i) {
                const bool navigating_tabs = nav.NavWindow == tabs && nav.NavCursorVisible && nav.NavId != 0;
                const bool selected = tab_to_focus >= 0 ? i == tab_to_focus :
                    !focus_footer && !footer_focused &&
                    (navigating_tabs ? nav.NavId == ImGui::GetID(sections[i]) : i == section);
                const float width = ImGui::GetContentRegionAvail().x;
                const OverlaySprite &sprite = overlay_art[MenuIdle];
                const ImVec2 bar(width, width * sprite.height / sprite.width);
                if (overlay_button(sections[i], bar, selected ? OverlayButton::SelectedMenu : OverlayButton::Menu)) {
                    reset_section_scroll = true;
                    focus_section = GImGui->ActiveId == ImGui::GetItemID() &&
                                    (GImGui->ActiveIdSource == ImGuiInputSource_Keyboard ||
                                     GImGui->ActiveIdSource == ImGuiInputSource_Gamepad);
                    section = i;
                }
                if (gamepad_move && nav.NavWindow == tabs && nav.NavId == ImGui::GetItemID() &&
                    nav.NavMoveDir == ImGuiDir_Right) {
                    ImGui::NavMoveRequestCancel();
                    section = i;
                    focus_section = true;
                }
                if (i == tab_to_focus) {
                    ImGui::FocusWindow(tabs);
                    ImGui::SetFocusID(ImGui::GetItemID(), tabs);
                    ImGui::SetNavCursorVisibleAfterMove();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::SameLine();
        }
        const ImVec2 body(ImGui::GetContentRegionAvail().x,
                          ImMax(1.f, ImGui::GetContentRegionAvail().y - body_reserve));
        constexpr float inset = 13.f;
        const ImVec2 panel = ImGui::GetCursorScreenPos();
        overlay_panel(ImGui::GetWindowDrawList(), panel, body);
        ImGui::SetCursorScreenPos(ImVec2(panel.x+inset,panel.y+inset));
        reset_section_scroll |= focus_section || ImGui::IsWindowAppearing();
        if (reset_section_scroll) ImGui::SetNextWindowScroll(ImVec2(0,0));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8.f);
        const ImVec4 widget_cursor = ImGui::GetStyleColorVec4(ImGuiCol_NavCursor);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
        ImGui::BeginChild("options_body", ImVec2(body.x-inset*2,body.y-inset*2),
                          ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
        ImGui::PopStyleVar();
        ImGui::PushStyleColor(ImGuiCol_NavCursor, widget_cursor);
        if (!sidebar) {
            compact_selector_id = ImGui::GetID("##sections");
            const bool dropdown = overlay_begin_combo("##sections", sections[section]);
            if (focus_tabs && !dropdown) {
                ImGuiWindow *body_window = ImGui::GetCurrentWindow();
                ImGui::FocusWindow(body_window);
                ImGui::SetFocusID(compact_selector_id, body_window);
                ImGui::SetNavCursorVisibleAfterMove();
            }
            if (dropdown) {
                bool picked_section = false;
                for (int i = 0; i < IM_ARRAYSIZE(sections); ++i) {
                    if (ImGui::Selectable(sections[i], section == i)) {
                        section = i;
                        picked_section = true;
                    }
                }
                ImGui::EndCombo();
                if (picked_section) ImGui::SetScrollY(0.f);
            }
        }
    } else {
        ImGui::BeginChild("options_body", ImVec2(0, -footer_height), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_AlwaysVerticalScrollbar);
    }
    options_body_window = ImGui::GetCurrentWindow();
    if (focus_section) {
        ImGui::FocusWindow(ImGui::GetCurrentWindow());
        ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true);
        ImGui::SetNavCursorVisibleAfterMove();
    }
    const auto show_section = [&](int i) {
        if (skinned) return i == section;
        if (!ImGui::BeginTabItem(sections[i])) return false;
        static int unskinned_section = -1;
        if (unskinned_section != i) ImGui::SetScrollY(0.f);
        unskinned_section = i;
        return true;
    };
    ImGui::PushStyleColor(ImGuiCol_Separator, IM_COL32(59, 98, 111, 255));
    if (skinned || ImGui::BeginTabBar("tabs")) {
        if (show_section(0)) {
            const bool en = g_settings.ui_lang != 0;
            ImGui::SeparatorText(T("Pantalla"));
            if (overlay_checkbox(T("Pantalla completa"), &g_settings.fullscreen)) want_window = true;
            {
                const char *fs_modes[] = {en ? "Borderless (desktop)" : "Sin bordes (escritorio)",
                                          en ? "Exclusive fullscreen" : "Pantalla completa exclusiva"};
                int fm = g_settings.fullscreen_mode == FULLSCREEN_EXCLUSIVE ? 1 : 0;
                if (overlay_choices(en ? "Fullscreen mode" : "Modo pantalla completa", &fm, fs_modes, 2)) {
                    g_settings.fullscreen_mode = fm ? FULLSCREEN_EXCLUSIVE : FULLSCREEN_BORDERLESS;
                    if (g_settings.fullscreen) want_window = true;
                }
                ImGui::SetItemTooltip("%s", en
                    ? "Borderless: instant Alt+Tab, uses desktop mode.\nExclusive: dedicated display mode (switches live when fullscreen)."
                    : "Sin bordes: Alt+Tab instantáneo, usa el modo del escritorio.\nExclusiva: modo dedicado de pantalla (cambia al instante en pantalla completa).");
            }
            {   // [XCDE] Monitor / display picker
                int ndisp = 0;
                SDL_DisplayID *disps = SDL_GetDisplays(&ndisp);
                char dpreview[128];
                if (g_settings.display_index < 0 || !disps || g_settings.display_index >= ndisp) {
                    snprintf(dpreview, sizeof dpreview, "%s", en ? "Automatic (current display)" : "Automático (pantalla actual)");
                } else {
                    const char *dn = SDL_GetDisplayName(disps[g_settings.display_index]);
                    snprintf(dpreview, sizeof dpreview, "%d: %s", g_settings.display_index + 1, dn ? dn : "Display");
                }
                if (overlay_field_combo(en ? "Display / Monitor" : "Monitor / Pantalla", dpreview)) {
                    if (ImGui::Selectable(en ? "Automatic (current display)" : "Automático (pantalla actual)", g_settings.display_index < 0))
                        g_settings.display_index = -1;
                    for (int i = 0; disps && i < ndisp && i < 16; i++) {
                        const char *dn = SDL_GetDisplayName(disps[i]);
                        char item[144];
                        snprintf(item, sizeof item, "%d: %s", i + 1, dn ? dn : "Display");
                        if (ImGui::Selectable(item, g_settings.display_index == i)) {
                            g_settings.display_index = i;
                            want_display = true;
                        }
                    }
                    ImGui::EndCombo();
                }
                SDL_free(disps);
            }
            {   // [XCDE] same window size presets as the launcher, applied to the window at once
                int wi = xcde_window_size_index(g_window_w, g_window_h);
                char current[48];
                if (wi >= 0) snprintf(current, sizeof current, "%s", xcde_window_size_names[wi]);
                else snprintf(current, sizeof current, T("Personalizado (%dx%d)"), g_window_w, g_window_h);
                if (overlay_field_combo(T("Tamaño de la ventana"), current)) {
                    for (int i = 0; i < XCDE_WINDOW_SIZE_COUNT; i++) {
                        if (ImGui::Selectable(xcde_window_size_names[i], i == wi)) {
                            int w, h;
                            if (xcde_window_size_parse(xcde_window_size_names[i], &w, &h)) {
                                g_window_w = w;
                                g_window_h = h;
                                want_size = true;
                            }
                        }
                        if (i == wi) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip("%s", g_settings.ui_lang
                    ? "The game window's size when it is not fullscreen (also saved for the next start).\nIn fullscreen it applies when you leave it."
                    : "Tamaño de la ventana del juego cuando no está a pantalla completa (también se guarda para el próximo inicio).\nA pantalla completa se aplica al salir de ella.");
            }
            const char *aspects[] = {g_settings.ui_lang ? "Automatic" : "Automático",
                                     g_settings.ui_lang ? "Original 16:9" : "16:9 original"};
            overlay_preview_zone = true;
            overlay_choices(g_settings.ui_lang ? "Aspect ratio" : "Relación de aspecto", &g_settings.aspect, aspects, 2);
            overlay_preview_zone = false;
            if (overlay_checkbox(T("V-Sync (con 30 / 60 FPS)"), &g_settings.vsync)) vk_request_swapchain_recreate();
            if (monado_quality_controls(&g_settings, en, performance_overlay_controls)) {
                if (g_settings.upscaler_auto) g_settings.upscaler = g_upscaler_auto_choice;
                xcde_graphics_publish(&g_settings.graphics);
                xcde_foliage_set_preset(g_settings.grass_lod);
            }
            quality_before = g_settings;
            overlay_preview_zone = true;  // (HDR through Effects: every control here changes the picture)
            ImGui::SeparatorText("HDR");
            overlay_checkbox(en ? "Enable HDR" : "Activar HDR", &g_settings.hdr_enabled);
            if (g_settings.hdr_enabled) {
                if (!g_vk.hdr_output)
                    ImGui::TextDisabled("%s", en ? "Current output is SDR" : "La salida actual es SDR");
                const char *tone_mappers[] = {"Neutwo", "PsychoV35"};
                overlay_choices(en ? "HDR tone mapper" : "Mapeo tonal HDR",
                             &g_settings.hdr_tonemapper, tone_mappers, IM_ARRAYSIZE(tone_mappers));
                float gamma = g_settings.hdr_gamma_percent / 100.0f;
                if (overlay_slider(en ? "HDR gamma" : "Gamma HDR", &gamma, 0.50f, 2.00f,
                                       "%.2f", ImGuiSliderFlags_AlwaysClamp))
                    g_settings.hdr_gamma_percent = (int)lroundf(gamma * 100.0f);
                ImGui::SetItemTooltip("%s", en
                    ? "Above 1.00 darkens HDR scene and UI midtones. Black and reference whites are preserved."
                    : "Por encima de 1,00 oscurece los tonos medios de la escena y la interfaz en HDR. Conserva el negro y los blancos de referencia.");
                overlay_slider(en ? "HDR saturation" : "Saturación HDR",
                                 &g_settings.hdr_saturation_percent, 0, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp);
                if (overlay_slider(g_settings.ui_lang ? "Maximum brightness" : "Brillo máximo",
                                     &g_settings.hdr_peak_nits, 400, 4000, "%d nits", 0)) {
                    if (g_settings.hdr_peak_nits < g_settings.hdr_paper_white_nits)
                        g_settings.hdr_peak_nits = g_settings.hdr_paper_white_nits;
                }
                ImGui::SetItemTooltip("%s", g_settings.ui_lang
                    ? "HDR display peak used by the experimental scene tone map. Takes effect live; click Save settings to keep it."
                    : "Pico HDR usado por el mapeo experimental de escena. Se aplica al instante; pulsa Guardar ajustes para conservarlo.");
                overlay_slider(g_settings.ui_lang ? "Paper white brightness" : "Brillo de blanco papel",
                                 &g_settings.hdr_paper_white_nits, 80, 500, "%d nits", 0);
                if (g_settings.hdr_paper_white_nits > g_settings.hdr_peak_nits)
                    g_settings.hdr_paper_white_nits = g_settings.hdr_peak_nits;
                ImGui::SetItemTooltip("%s", g_settings.ui_lang
                    ? "Diffuse white level for the experimental scene tone map. Takes effect live; click Save settings to keep it."
                    : "Nivel de blanco difuso para el mapeo experimental de escena. Se aplica al instante; pulsa Guardar ajustes para conservarlo.");
                overlay_checkbox(en ? "Visions use Paper White brightness" : "Las visiones usan el brillo de blanco papel",
                                &g_settings.hdr_visions_paper_white);
                overlay_slider(en ? "UI brightness" : "Brillo de la interfaz",
                                 &g_settings.hdr_ui_nits, 80, 500, "%d nits", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::SeparatorText(T("Resolución y escalado"));
            int ri = 0;
            for (int i = 0; i < 8; i++) if (k_res_mode[i] == g_settings.res_mode) ri = i;
            if (overlay_choices(T("Resolución interna"), &ri, TL(k_res_ui, 8).p, 8)) g_settings.res_mode = k_res_mode[ri];
            if ((g_settings.res_mode >= 1 && g_settings.res_mode <= 8) || g_settings.res_mode == RES_1_5)
                // [XCDE] GitHub #22: an Nx internal resolution keeps the window's shape only horizontally: in a wider-than-
                // 16:9 window (16:10, 21:9, 32:9) the fixed line count must stretch to fill it, and the image goes soft.
                ImGui::TextWrapped(g_settings.ui_lang
                    ? "An Nx resolution keeps the Switch's line count: in windows wider or taller than 16:9 it is stretched. \"Same as the window\" stays sharp."
                    : "Una resolución Nx mantiene las líneas de la Switch: en ventanas m\xC3\xA1s anchas o altas que 16:9 se estira. \xC2\xABIgual que la ventana\xC2\xBB lo mantiene n\xC3\xADtido.");
            static const char *ups[] = {"Bilineal (suave)", "AMD FSR 1.0 (nítido)", "AMD FSR 3.1 (temporal)", "NVIDIA DLSS (temporal, RTX)",
                                        "AMD FSR 4 Lite (temporal, nativo)"};
            static const int upv[] = {UPSCALE_BILINEAR, UPSCALE_FSR1, UPSCALE_FSR3, UPSCALE_DLSS, UPSCALE_FSR4_LITE};
            const int nups = 5;  // [XCDE] T-FSR4-LITE: the native component (Linux and Windows)
            int ui_ = 0;
            for (int i = 0; i < nups; i++) if (upv[i] == g_settings.upscaler) ui_ = i;
            char auto_preview[96];  // [XCDE] runtime/upscaler_policy.h: what Automatic picked on this GPU
            snprintf(auto_preview, sizeof auto_preview, g_settings.ui_lang ? "Automatic (%s)" : "Automático (%s)",
                     xcde_upscaler_name(g_upscaler_auto_choice));
            const char *preview = g_settings.upscaler_auto ? auto_preview : T(ups[ui_]);
            if (overlay_field_combo(T("Escalado / antialiasing"), preview)) {
                if (ImGui::Selectable(g_settings.ui_lang ? "Automatic (restart)" : "Automático (reiniciar)", g_settings.upscaler_auto)) {
                    g_settings.upscaler_auto = true;
                    g_settings.upscaler = g_upscaler_auto_choice;
                }
                for (int i = 0; i < nups; ++i) {
                    bool unavailable = i == 3 && !dlss_available();
                    ImGui::BeginDisabled(unavailable);
                    if (ImGui::Selectable(T(ups[i]), !g_settings.upscaler_auto && ui_ == i)) { g_settings.upscaler_auto = false; g_settings.upscaler = upv[i]; }
                    ImGui::EndDisabled();
                    if (unavailable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
                        ImGui::SetTooltip("%s", dlss_status());
                }
                ImGui::EndCombo();
            }
            if (g_settings.upscaler == UPSCALE_FSR1 || g_settings.upscaler == UPSCALE_FSR3 || g_settings.upscaler == UPSCALE_FSR4_LITE) {  // [XCDE] RCAS strength, live
                float sharp = xcde_sharpness(&g_settings);
                if (overlay_slider(g_settings.ui_lang ? "Sharpening (RCAS)" : "Nitidez (RCAS)", &sharp, 0.0f, 1.0f, "%.2f", 0))
                    g_settings.upscale_sharpness = sharp;
                ImGui::SetItemTooltip("%s", g_settings.ui_lang ? "0 = off, 1 = maximum. Applies at once." : "0 = desactivada, 1 = máxima. Se aplica al instante.");
                if (g_settings.upscale_sharpness >= 0.0f) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton(g_settings.ui_lang ? "Default" : "Predeterminada")) g_settings.upscale_sharpness = -1.0f;
                }
            }
            if (g_settings.upscaler == UPSCALE_FSR3 || g_settings.upscaler == UPSCALE_DLSS || g_settings.upscaler == UPSCALE_FSR4_LITE || (g_settings.upscaler_auto && g_upscaler_auto_choice != UPSCALE_FSR1)) {
                static const char *uq[] = {"Nativo (solo antialiasing)", "Calidad (67 %)", "Equilibrado (59 %)", "Rendimiento (50 %)",
                                           "Ultra rendimiento (33 %)"};
                overlay_choices(T("Calidad del escalado"), &g_settings.upscale_quality, TL(uq, 5).p, 5);
                ImGui::SetItemTooltip("%s", g_settings.ui_lang
                    ? "With FSR 3.1 or FSR 4, a fixed scale sets the output resolution. Quality sets the render percentage."
                    : "Con FSR 3.1 o FSR 4, la escala fija define la salida. La calidad define el porcentaje renderizado.");
#ifndef __linux__  // [XCDE] no frame generation on Linux (temporal_fg.inc tmp_frame_gen_wanted)
                ImGui::BeginDisabled(g_settings.upscaler != UPSCALE_FSR3);
                overlay_checkbox(T("Generación de frames (FSR 3; activarla por primera vez: al reiniciar)"), &g_settings.frame_gen);
                ImGui::EndDisabled();
#endif
            }
            // [XCDE] One place per option, grouped as in the launcher: anti-aliasing, shadows, detail, effects, indicators.
            ImGui::SeparatorText("Antialiasing");
            {
                static const char *aa_es[] = {"Desactivado", "SMAA", "SSAA 1,5x (2,25x p\xC3\xADxeles)", "SSAA 2x (4x p\xC3\xADxeles)"};
                static const char *aa_en[] = {"Off", "SMAA", "SSAA 1.5x (2.25x pixels)", "SSAA 2x (4x pixels)"};
                int aa = xcde_aa_valid(g_settings.antialias);
                if (overlay_choices(en ? "Anti-aliasing" : "Antialiasing", &aa, en ? aa_en : aa_es, AA_COUNT))
                    g_settings.antialias = aa;
                ImGui::SetItemTooltip("%s", en
                    ? "SMAA: lightweight edge smoothing.\nSSAA 1.5x / 2x: renders above display resolution and downsamples with Lanczos-2\n(sharpest image, no temporal blur, high GPU cost; overrides FSR 3 / FSR 4 / DLSS)."
                    : "SMAA: suavizado ligero de bordes.\nSSAA 1,5x / 2x: renderiza por encima de la resoluci\xC3\xB3n de pantalla y reduce con Lanczos-2\n(imagen m\xC3\xA1s n\xC3\xADtida, sin emborronado temporal, alto coste de GPU; sustituye a FSR 3 / FSR 4 / DLSS).");
            }
            overlay_checkbox(T("Antialiasing y desenfoque de movimiento del juego (al reiniciar)"), &g_settings.game_blur);
            {   // [XCDE] live (runtime/hle/graphics.c xcde_game_taa_off); a temporal upscaler replaces it
                bool by_upscaler = tmp_jitter_active();
                bool taa = !g_settings.taa_off && !by_upscaler;
                ImGui::BeginDisabled(by_upscaler);
                if (overlay_checkbox(T("Antialiasing temporal (TAA) del juego"), &taa)) g_settings.taa_off = !taa;
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
                    ImGui::SetTooltip("%s", by_upscaler
                        ? (en ? "Off while FSR 3 / FSR 4 / DLSS is selected: the upscaler does the anti-aliasing."
                              : "Desactivado con FSR 3 / FSR 4 / DLSS: el escalador hace el antialiasing.")
                        : (en ? "Applies at once. Smooths edges and small highlights; a little softer image."
                              : "Se aplica al instante. Suaviza bordes y brillos pequeños; imagen algo más suave."));
            }
            ImGui::SeparatorText(en ? "Shadows" : "Sombras");
            if (monado_gfx_group(&g_settings.graphics, gfx_ui_shadows, en)) xcde_graphics_publish(&g_settings.graphics);  // (live; the ones marked "restart" apply at the next start)
            ImGui::SeparatorText(en ? "Detail" : "Detalle");
            {   // [XCDE] grass draw distance: applied on the next foliage pass, no restart
                const char *const *labels = g_settings.ui_lang ? grass_lod_labels : grass_lod_labels_es;
                float grass_scale = xcde_foliage_requested_scale();
                int grass_choice = grass_lod_from_scale(grass_scale);
                char custom_grass[48];
                snprintf(custom_grass, sizeof custom_grass, g_settings.ui_lang ? "Custom (%.2fx)" : "Personalizada (%.2fx)", grass_scale);
                if (overlay_field_combo(g_settings.ui_lang ? "Grass distance" : "Distancia de la hierba",
                                      grass_choice < 0 ? custom_grass : labels[grass_choice])) {
                    for (int i = 0; i < GRASS_PRESET_COUNT; ++i) {
                        if (grass_lod_retired(i)) continue;
                        if (ImGui::Selectable(labels[i], i == grass_choice)) { g_settings.grass_lod = i; xcde_foliage_set_preset(i); }
                        if (i == grass_choice) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip("%s", g_settings.ui_lang
                    ? "Scales grass, flowers, and other foliage while playing. Higher settings increase rendering cost.\n"
                      "Above 4x the CPU work grows with the covered area (10x: 100 times Original): very CPU heavy."
                    : "Escala la distancia de la hierba, las flores y el resto de la vegetación durante el juego. Los valores más altos aumentan el coste de renderizado.\n"
                      "Por encima de 4x el trabajo de la CPU crece con el área cubierta (10x: 100 veces Original): muy exigente para la CPU.");
            }
            if (overlay_slider<int>(en ? "Environment Draw Distance" : "Distancia de dibujado del entorno",
                               &g_settings.environment_draw_distance, XCDE_DRAW_DISTANCE_MIN_PERCENT,
                               XCDE_DRAW_DISTANCE_MAX_PERCENT, "%d%%", ImGuiSliderFlags_AlwaysClamp))
                xcde_set_prop_lod_percent(g_settings.environment_draw_distance);
            ImGui::SetItemTooltip("%s", en
                ? "Scales visibility and LOD transitions for environment props while playing."
                : "Escala la visibilidad y las transiciones LOD de los objetos del entorno durante el juego.");
            if (monado_gfx_group(&g_settings.graphics, gfx_ui_detail, en)) xcde_graphics_publish(&g_settings.graphics);
            ImGui::SeparatorText(en ? "Effects" : "Efectos");
            bool dof = !g_settings.dof_off;
            if (overlay_checkbox(T("Profundidad de campo"), &dof)) g_settings.dof_off = !dof;
            if (monado_gfx_group(&g_settings.graphics, gfx_ui_effects, en)) xcde_graphics_publish(&g_settings.graphics);
            ImGui::TextDisabled("%s", en ? "Original keeps the game's (and mods') own values."
                                         : "Original conserva los valores del juego (y de los mods).");
            overlay_preview_zone = false;
            if (overlay_button(g_settings.ui_lang ? "Restore graphics" : "Restaurar gráficos")) {
                xcde_quality_apply(&g_settings,QUALITY_BALANCED);
                g_settings.environment_draw_distance = 100;
                xcde_set_prop_lod_percent(g_settings.environment_draw_distance);
                if (g_settings.upscaler_auto) g_settings.upscaler = g_upscaler_auto_choice;
                g_settings.upscale_sharpness = -1.0f;
                xcde_graphics_publish(&g_settings.graphics);
                xcde_foliage_set_preset(g_settings.grass_lod);
                quality_before=g_settings;
            }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(1)) {
            const bool en = g_settings.ui_lang != 0;
            int vol = (int)lroundf(g_settings.volume * 100);
            if (overlay_slider(T("Volumen"), &vol, 0, 200, "%d %%", 0)) g_settings.volume = vol / 100.0f;
            {   // [XCDE] Audio output device picker (live hot-swap)
                int ndev = 0;
                SDL_AudioDeviceID *devs = SDL_GetAudioPlaybackDevices(&ndev);
                const char *cur = g_settings.audio_device[0] ? g_settings.audio_device : (en ? "System default" : "Predeterminado del sistema");
                if (overlay_field_combo(en ? "Audio device" : "Dispositivo de audio", cur)) {
                    if (ImGui::Selectable(en ? "System default" : "Predeterminado del sistema", !g_settings.audio_device[0])) {
                        g_settings.audio_device[0] = 0;
                        audio_notify_device_change();
                    }
                    for (int i = 0; devs && i < ndev; i++) {
                        const char *dn = SDL_GetAudioDeviceName(devs[i]);
                        if (!dn || !*dn) continue;
                        bool sel = !strcmp(g_settings.audio_device, dn);
                        if (ImGui::Selectable(dn, sel)) {
                            snprintf(g_settings.audio_device, sizeof g_settings.audio_device, "%s", dn);
                            audio_notify_device_change();
                        }
                    }
                    ImGui::EndCombo();
                }
                SDL_free(devs);
            }
            static const char *audio_modes[] = {"Automático (5.1 si es compatible)", "Estéreo (2.0)", "Envolvente 5.1"};
            int am = audio_out_valid(g_settings.audio_channels);
            if (overlay_choices(T("Salida de audio"), &am, TL(audio_modes, AUDIO_OUT_COUNT).p, AUDIO_OUT_COUNT)) {
                g_settings.audio_channels = audio_out_valid(am);
                audio_notify_device_change();
            }
            ImGui::SetItemTooltip("%s", g_settings.ui_lang
                ? "Auto uses 5.1 LPCM surround on 5.1/7.1 devices and Stereo otherwise.\nThe Switch game mixes up to 5.1 (SDL maps 5.1 onto 7.1 devices). Applies live."
                : "Automático usa sonido envolvente 5.1 LPCM en dispositivos 5.1/7.1 y estéreo en el resto.\nEl juego de Switch mezcla hasta 5.1 (SDL adapta 5.1 a dispositivos 7.1). Se aplica al instante.");
            overlay_checkbox(en ? "Mute audio when unfocused" : "Silenciar audio en segundo plano", &g_settings.mute_unfocused);
            overlay_checkbox(T("Audio de los vídeos (al reiniciar)"), &g_settings.movie_audio);
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(2)) {
            const bool en = g_settings.ui_lang != 0;
            ImGui::SeparatorText(en ? "HUD scaling" : "Escala del HUD");
            {   // [XCDE] GitHub #121: HUD size, live (runtime/ui_scale.h)
                int hs = ui_scale_percent(g_settings.ui_scale);
                overlay_preview_zone = true;
                if (overlay_slider(g_settings.ui_lang ? "HUD size" : "Tamaño del HUD", &hs, UI_SCALE_MIN, 100, "%d%%", 0))
                    g_settings.ui_scale = ui_scale_percent(hs);
                overlay_preview_zone = false;
                ImGui::SetItemTooltip("%s", g_settings.ui_lang
                    ? "Shrinks the field and battle HUD towards its corners (minimap, party, arts palette, hints).\nMenus keep the game's own size. Applies at once."
                    : "Reduce el HUD de exploración y combate hacia sus esquinas (minimapa, grupo, paleta de artes, ayudas).\nLos menús mantienen el tamaño del juego. Se aplica al instante.");
                if (overlay_button(en ? "Configure HUD scaling" : "Configurar escala del HUD"))
                    hud_preview_begin();
                overlay_preview_zone = true;
                overlay_checkbox(en ? "Hide HUD" : "Ocultar HUD", &g_settings.hide_hud);
                overlay_preview_zone = false;
            }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(3)) {
            const bool en = g_settings.ui_lang != 0;
            ImGui::TextWrapped("%s", en
                ? "Full button/key remapping is in the launcher's Controls tab. The options below apply live."
                : "La asignación completa de teclas y botones está en la pestaña Controles del launcher. Las opciones de abajo se aplican al instante.");
            ImGui::SeparatorText(en ? "Gamepad & Camera" : "Mando y cámara");
            {
                const char *pr_en[] = {"Auto (dynamic)", "Switch", "Xbox", "PlayStation", "Keyboard"};
                const char *pr_es[] = {"Automático (dinámico)", "Switch", "Xbox", "PlayStation", "Teclado"};
                overlay_choices(en ? "Button icons" : "Iconos de botones", &g_settings.prompts, en ? pr_en : pr_es, 5);
            }
            overlay_checkbox(en ? "Gamepad vibration" : "Vibración del mando", &g_settings.input_rumble);
            overlay_checkbox(en ? "XC3-style party switch (L2 + L1/R1 or hotkey)" : "Cambio de personaje estilo XC3 (L2 + L1/R1 o atajo)", &g_party_switch);
            overlay_slider(en ? "Stick deadzone (%)" : "Zona muerta de sticks (%)", &g_settings.stick_deadzone, 0, 30, "%d", 0);
            ImGui::SeparatorText(en ? "Exploration D-pad Shortcuts" : "Atajos de cruceta (exploración)");
            {
                const char *dp_labels[XCDE_DPAD_ACTION_COUNT];
                for (int i = 0; i < XCDE_DPAD_ACTION_COUNT; i++) dp_labels[i] = xcde_dpad_action_label(i, en);
                g_settings.dpad_left_action = xcde_dpad_action_valid(g_settings.dpad_left_action);
                g_settings.dpad_right_action = xcde_dpad_action_valid(g_settings.dpad_right_action);
                overlay_choices(en ? "D-pad Left (exploration)" : "Cruceta izquierda (exploración)", &g_settings.dpad_left_action, dp_labels, XCDE_DPAD_ACTION_COUNT);
                ImGui::SetItemTooltip("%s", en
                    ? "Action triggered by pressing D-pad Left during normal field exploration.\nBattle Arts navigation, menus, and L/R/ZL/ZR combos stay unchanged."
                    : "Acción al pulsar Cruceta izquierda durante la exploración en el campo.\nLa navegación de artes en combate, menús y combos con L/R/ZL/ZR no cambian.");
                overlay_choices(en ? "D-pad Right (exploration)" : "Cruceta derecha (exploración)", &g_settings.dpad_right_action, dp_labels, XCDE_DPAD_ACTION_COUNT);
                ImGui::SetItemTooltip("%s", en
                    ? "Action triggered by pressing D-pad Right during normal field exploration.\nBattle Arts navigation, menus, and L/R/ZL/ZR combos stay unchanged."
                    : "Acción al pulsar Cruceta derecha durante la exploración en el campo.\nLa navegación de artes en combate, menús y combos con L/R/ZL/ZR no cambian.");
            }
            {
                const char *ml_en[] = {"Off", "Hold right mouse button", "Always"};
                const char *ml_es[] = {"No", "Manteniendo el botón derecho", "Siempre"};
                overlay_choices(en ? "Mouse camera" : "Cámara con el ratón", &g_mouse_look, en ? ml_en : ml_es, 3);
            }
            ImGui::BeginDisabled(!g_mouse_look);
            overlay_slider(en ? "Mouse sensitivity" : "Sensibilidad del ratón", &g_mouse_sens, 1, 100, "%d", 0);
            overlay_checkbox(en ? "Invert mouse Y-axis" : "Invertir eje Y del ratón", &g_mouse_invert);
            ImGui::EndDisabled();
            ImGui::SeparatorText(en ? "Hotkeys" : "Atajos de teclado");
            hotkey_combo(en ? "Overlay menu key" : "Tecla del menú de opciones", &g_settings.hotkey_menu, XCDE_KEY_F1, false, en);
            overlay_checkbox(en ? "Open overlay with Start + Select" : "Abrir menú con Start + Select", &g_settings.menu_pad_combo);
            hotkey_combo(en ? "Party switch key" : "Tecla de cambio de personaje", &g_settings.hotkey_party, XCDE_KEY_F2, true, en);
            hotkey_combo(en ? "Screenshot key" : "Tecla de captura de pantalla", &g_settings.hotkey_screenshot, XCDE_KEY_F12, true, en);
            hotkey_combo(en ? "HUD Scaling menu key" : "Tecla del menú de escala del HUD", &g_settings.hotkey_hud_config, XCDE_KEY_F3, true, en);
            hotkey_combo(en ? "Hide HUD" : "Ocultar HUD", &g_settings.hotkey_hud, XCDE_KEY_F4, true, en);
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(4)) {
            const bool en = g_settings.ui_lang != 0;
            ImGui::SeparatorText(en ? "Exploration" : "Exploración");
            static const char *rs_ui[] = {"Normal (x1)", "Rápida (x1.5)", "Muy rápida (x2)"};
            static const float rs_val[] = {1.0f, 1.5f, 2.0f};
            int rsi = g_settings.run_speed >= 1.75f ? 2 : g_settings.run_speed >= 1.25f ? 1 : 0;
            if (overlay_choices(T("Velocidad al correr"), &rsi, TL(rs_ui, 3).p, 3)) g_settings.run_speed = rs_val[rsi];
            ImGui::SetItemTooltip("%s", g_settings.ui_lang
                ? "Multiplies the controlled character's movement speed (in battle too). The game still resolves the ground and collisions."
                : "Multiplica la velocidad del personaje controlado (también en combate). El juego sigue resolviendo el suelo y las colisiones.");
            ImGui::BeginDisabled(g_settings.run_speed <= 1.0f);
            overlay_checkbox(en ? "Default speed during combat" : "Velocidad normal en combate", &g_settings.run_speed_combat_default);
            ImGui::SetItemTooltip("%s", en
                ? "Uses the game's normal (x1) movement speed during combat while keeping the run speed multiplier in the field."
                : "Usa la velocidad normal (x1) del juego durante el combate manteniendo el multiplicador de velocidad al explorar.");
            ImGui::EndDisabled();
            bool cheats_changed = monado_cheat_exploration(&g_settings, en);
            cheats_changed |= monado_cheat_controls(&g_settings, en, overlay_slider<int>);
            if (cheats_changed) xcde_cheats_publish(&g_settings);
            // [XCDE] GH-379: Overflow Inventory Stash viewer & management
            const size_t stash_total = xcde_overflow_stash_total_count();
            if (g_settings.overflow_inventory_stash || stash_total > 0) {
                ImGui::SeparatorText(en ? "Overflow Inventory Stash" : "Almacén de inventario desbordado");
                size_t by_type[10];
                xcde_overflow_stash_counts(by_type);
                ImGui::TextWrapped(en
                    ? "Stashed: %zu total (Weapons %zu, Head %zu, Torso %zu, Arm %zu, Leg %zu, Foot %zu, Crystals %zu, Gems %zu)"
                    : "Guardados: %zu en total (Armas %zu, Cabeza %zu, Torso %zu, Brazos %zu, Piernas %zu, Pies %zu, Cristales %zu, Gemas %zu)",
                    stash_total, by_type[2], by_type[4], by_type[5], by_type[6],
                    by_type[7], by_type[8], by_type[9], by_type[3]);
                if (ImGui::Button(en ? "Refill bag now" : "Rellenar bolsa ahora"))
                    xcde_overflow_stash_request_refill();
                static int stash_filter = 0;
                const char *filter_names_en[] = {"All", "Weapons", "Head", "Torso", "Arm", "Leg", "Foot", "Crystals", "Gems"};
                const char *filter_names_es[] = {"Todos", "Armas", "Cabeza", "Torso", "Brazos", "Piernas", "Pies", "Cristales", "Gemas"};
                const uint16_t filter_types[] = {0, 2, 4, 5, 6, 7, 8, 9, 3};
                ImGui::SameLine();
                ImGui::SetNextItemWidth(140.f);
                ImGui::Combo("##stash_filter", &stash_filter, en ? filter_names_en : filter_names_es, 9);
                if (stash_total > 0) {
                    ImGui::SameLine();
                    if (ImGui::Button(en ? "Clear filtered" : "Vaciar filtro"))
                        (void)xcde_overflow_stash_clear_category(filter_types[stash_filter]);
                    static XcdeStashItem stash_view[256];
                    const size_t shown = xcde_overflow_stash_snapshot(stash_view, 256, filter_types[stash_filter]);
                    if (ImGui::BeginTable("##overflow_stash_tbl", 4,
                                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                          ImVec2(0.f, 180.f))) {
                        ImGui::TableSetupColumn(en ? "Category" : "Categoría", ImGuiTableColumnFlags_WidthFixed, 90.f);
                        ImGui::TableSetupColumn(en ? "Item ID" : "ID objeto", ImGuiTableColumnFlags_WidthFixed, 90.f);
                        ImGui::TableSetupColumn(en ? "Info" : "Info", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableSetupColumn(en ? "Actions" : "Acciones", ImGuiTableColumnFlags_WidthFixed, 150.f);
                        ImGui::TableHeadersRow();
                        for (size_t i = 0; i < shown; ++i) {
                            const XcdeStashItem &it = stash_view[i];
                            ImGui::PushID((int)it.seq);
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            int cat_idx = 0;
                            for (int k = 1; k < 9; ++k) if (filter_types[k] == it.item_type) { cat_idx = k; break; }
                            ImGui::TextUnformatted(en ? filter_names_en[cat_idx] : filter_names_es[cat_idx]);
                            ImGui::TableNextColumn();
                            ImGui::Text("#%u (0x%04X)", (unsigned)it.item_id, (unsigned)it.item_id);
                            ImGui::TableNextColumn();
                            if (it.item_type == 3 || it.item_type == 9)
                                ImGui::Text(en ? "Rank %u" : "Rango %u", (unsigned)it.raw[0x16]);
                            else
                                ImGui::Text(en ? "Slots %u" : "Ranuras %u", (unsigned)it.raw[0x15]);
                            ImGui::TableNextColumn();
                            if (ImGui::SmallButton(en ? "To Bag" : "A bolsa"))
                                xcde_overflow_stash_request_withdraw(it.seq);
                            ImGui::SameLine();
                            if (ImGui::SmallButton(en ? "Discard" : "Tirar"))
                                (void)xcde_overflow_stash_discard(it.seq);
                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }
                    if (shown == 256)
                        ImGui::TextDisabled(en ? "Showing first 256 matching stashed items." : "Mostrando los primeros 256 objetos del filtro.");
                }
            }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(5)) {
            if (mods_section(g_settings.ui_lang != 0)) { saved_note = false; dirty = true; }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(6)) {
            const bool en = g_settings.ui_lang != 0;
            overlay_checkbox(en ? "Skip launcher on startup" : "Omitir launcher al iniciar", &g_settings.skip_launcher);
            ImGui::SetItemTooltip("%s", en
                ? "Starts the game directly on launch instead of opening the launcher.\nUntick and click Save settings to show the launcher again on the next launch."
                : "Inicia el juego directamente al abrir en lugar de mostrar el launcher.\nDesmárcalo y pulsa Guardar ajustes para volver a mostrar el launcher en el próximo inicio.");
            {   // [XCDE] Background FPS cap when unfocused
                const char *bg_en[] = {"Off (uncapped)", "15 FPS", "30 FPS"};
                const char *bg_es[] = {"Desactivado", "15 FPS", "30 FPS"};
                int bi = g_settings.bg_fps == 15 ? 1 : g_settings.bg_fps == 30 ? 2 : 0;
                if (overlay_choices(en ? "Background FPS limit" : "Límite de FPS en segundo plano", &bi, en ? bg_en : bg_es, 3))
                    g_settings.bg_fps = bi == 1 ? 15 : bi == 2 ? 30 : 0;
                ImGui::SetItemTooltip("%s", en ? "Caps frame rate while the window is unfocused to reduce GPU/CPU load."
                                               : "Limita los FPS cuando la ventana está en segundo plano para reducir la carga.");
            }
            {   // [XCDE] Cutscenes FPS mode (parity with launcher)
                const char *cut_en[] = {"Same as game", "Steady 30 FPS (like Switch)", "30 FPS + Frame Gen (restart)"};
                const char *cut_es[] = {"Como el resto del juego", "30 estables (como en Switch)", "30 FPS + Frame Gen (al reiniciar)"};
                int cm = g_settings.cutscene_mode < 0 || g_settings.cutscene_mode > 2 ? 0 : g_settings.cutscene_mode;
#ifdef __linux__  // [XCDE] no frame generation on Linux: 30fg runs as plain 30, so list (and show) it as that
                const int ncut = 2;
                if (cm == 2) cm = 1;
#else
                const int ncut = 3;
#endif
                if (overlay_choices(en ? "Cutscene speed" : "Velocidad de las cinemáticas", &cm, en ? cut_en : cut_es, ncut)) g_settings.cutscene_mode = cm;
            }
            overlay_checkbox(T("Mostrar FPS en la barra de título"), &g_settings.show_fps);
            ImGui::SeparatorText(T("Adaptador Vulkan activo"));
            ImGui::TextWrapped("%s", g_vk.props.deviceName);
            const char *vendor = g_vk.props.vendorID == 0x1002 ? "AMD" : g_vk.props.vendorID == 0x10de ? "NVIDIA" :
                                 g_vk.props.vendorID == 0x8086 ? "Intel" : "Unknown";
            ImGui::Text("%s | vendor 0x%04x | device 0x%04x", vendor, g_vk.props.vendorID, g_vk.props.deviceID);
            ImGui::TextWrapped("Driver %u: %s (%s)", g_vk.props.driverVersion,
                               g_vk.driver_props.driverName, g_vk.driver_props.driverInfo);
            ImGui::Text("Vulkan %u.%u.%u | adapter index %u", VK_API_VERSION_MAJOR(g_vk.props.apiVersion),
                        VK_API_VERSION_MINOR(g_vk.props.apiVersion), VK_API_VERSION_PATCH(g_vk.props.apiVersion), g_vk.phys_index);
            VkPhysicalDeviceMemoryProperties mp=g_vk.memory_props;
            VkDeviceSize local = 0, shared = 0;
            for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
                bool host_visible = false;
                for (uint32_t t = 0; t < mp.memoryTypeCount; ++t)
                    if (mp.memoryTypes[t].heapIndex == i && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
                        host_visible = true;
                if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && !host_visible) local += mp.memoryHeaps[i].size;
                else shared += mp.memoryHeaps[i].size;
            }
            ImGui::Text("%s: %.0f MiB", T("Memoria local reportada"), (double)local / (1024.0 * 1024.0));
            ImGui::Text("%s: %.0f MiB", T("Memoria compartida / no local"), (double)shared / (1024.0 * 1024.0));
            if (g_vk.vma) {
                static VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
                static uint64_t budget_at; uint64_t now=SDL_GetTicksNS();
                if (!budget_at || now-budget_at>=500000000ull) { vmaGetHeapBudgets(g_vk.vma, budgets); budget_at=now; }
                ImGui::SeparatorText(T("Presupuesto de memoria (VMA / controlador)"));
                for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
                    const double used_mb = (double)budgets[i].usage / (1024.0 * 1024.0);
                    const double budget_mb = (double)budgets[i].budget / (1024.0 * 1024.0);
                    const double ours_mb = (double)budgets[i].statistics.allocationBytes / (1024.0 * 1024.0);
                    if (budget_mb > 0.0) {
                        ImGui::Text("Heap %u%s: %.0f / %.0f MiB | Monado: %.0f MiB", i,
                                    (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " (local)" : " (host)",
                                    used_mb, budget_mb, ours_mb);
                        const float pressure = (float)(budgets[i].usage / (double)budgets[i].budget);
                        ImGui::ProgressBar(pressure < 0.0f ? 0.0f : pressure > 1.0f ? 1.0f : pressure,
                                           ImVec2(-1.0f, 0.0f), "");
                    } else {
                        ImGui::Text("Heap %u: presupuesto no disponible | Monado: %.0f MiB", i, ours_mb);
                    }
                }
            }
            if (g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                ImGui::TextWrapped(T("GPU integrada: la memoria del sistema es compartida; el tamaño del heap Vulkan no equivale a VRAM dedicada."));
            ImGui::SeparatorText(T("Selección y compatibilidad (al reiniciar)"));
            xcde_gpu_picker(g_settings.ui_lang ? "Graphics adapter" : "Adaptador gráfico", g_settings.gpu_uuid,
                            sizeof g_settings.gpu_uuid, &g_settings.gpu_index, g_vk_adapters, g_vk_adapter_count, g_settings.ui_lang != 0);
            const XcdeGpuInfo *selected_gpu = xcde_gpu_preference(g_vk_adapters, g_vk_adapter_count, g_settings.gpu_uuid, g_settings.gpu_index);
            xcde_vulkan_picker(selected_gpu, g_vk.loader_api_version, &g_settings.vulkan_api, g_settings.ui_lang != 0);
            ImGui::Text(g_settings.ui_lang ? "Active route: Vulkan %u.%u" : "Ruta activa: Vulkan %u.%u",
                        VK_API_VERSION_MAJOR(g_vk.api_version), VK_API_VERSION_MINOR(g_vk.api_version));
            ImGui::TextWrapped("DLSS: %s", dlss_status());
            static const char *profiles[] = {"Automático (recomendado)", "Compatibilidad (desactiva rutas opcionales rápidas)"};
            int profile = g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY ? 1 : 0;
            if (overlay_choices(T("Perfil gráfico"), &profile, TL(profiles, 2).p, 2))
                g_settings.gpu_profile = profile ? GPU_PROFILE_COMPATIBILITY : GPU_PROFILE_AUTO;
            static const char *gpl_modes[] = {"Según el controlador", "Desactivadas", "Activadas si son compatibles"};
            int gpl = g_settings.gpu_gpl == GPU_GPL_OFF ? 1 : g_settings.gpu_gpl == GPU_GPL_ON ? 2 : 0;
            if (overlay_choices(T("Bibliotecas de pipelines"), &gpl, TL(gpl_modes, 3).p, 3))
                g_settings.gpu_gpl = gpl == 1 ? GPU_GPL_OFF : gpl == 2 ? GPU_GPL_ON : GPU_GPL_AUTO;
            // [XCDE] Occlusion culling override (oq_enabled in exec.c): automatic = on, overridable here.
            static const char *occl_modes[] = {"Automático (activada)", "Desactivada", "Activada"};
            int occl = g_settings.occlusion == OCCL_OFF ? 1 : g_settings.occlusion == OCCL_ON ? 2 : 0;
            if (overlay_choices(T("Culling por oclusión (al reiniciar)"), &occl, TL(occl_modes, 3).p, 3))
                g_settings.occlusion = occl == 1 ? OCCL_OFF : occl == 2 ? OCCL_ON : OCCL_AUTO;
            overlay_checkbox(T("Presupuesto de memoria Vulkan"), &g_settings.gpu_memory_budget);
            ImGui::TextDisabled(T("Estos cambios requieren reiniciar el juego."));
            if (!skinned) ImGui::EndTabItem();
        }
        if (!skinned) ImGui::EndTabBar();
    }
    ImGui::PopStyleColor();
    static float scroll_remainder = 0.f;
    const float stick = ImGui::GetKeyData(ImGuiKey_GamepadRStickDown)->AnalogValue -
                        ImGui::GetKeyData(ImGuiKey_GamepadRStickUp)->AnalogValue;
    if (stick == 0.f || focus_section || GImGui->OpenPopupStack.Size > 0) {
        scroll_remainder = 0.f;
    } else if (options_body_window->ScrollTarget.y == FLT_MAX) {
        // ImGui rounds the scroll position each frame. Retain the lost fraction at low speeds.
        const float current = ImGui::GetScrollY();
        const float delta = stick * ImGui::GetFontSize() * 26.f * ImMin(ImGui::GetIO().DeltaTime, .05f);
        const float target = ImClamp(current + delta + scroll_remainder, 0.f, ImGui::GetScrollMaxY());
        const float rounded = IM_ROUND(target);
        scroll_remainder = target - rounded;
        if (rounded != current) ImGui::SetScrollY(rounded);
    }
    if (skinned) {
        ImGuiWindow *child = ImGui::GetCurrentWindow();
        const auto &rgb = overlay_art[FrameCenter].rgba;
        const auto fade = [&](float y, bool top) {
            const ImRect clip = child->InnerClipRect;
            const ImU32 solid = IM_COL32(rgb[0],rgb[1],rgb[2],255);
            const ImU32 clear = solid & ~IM_COL32_A_MASK;
            const float width = child->ScrollbarY ? ImGui::GetWindowScrollbarRect(child, ImGuiAxis_Y).Min.x : clip.Max.x;
            child->DrawList->AddRectFilledMultiColor(ImVec2(clip.Min.x,y), ImVec2(width,y+27),
                top ? solid : clear, top ? solid : clear, top ? clear : solid, top ? clear : solid);
        };
        if (child->Scroll.y > 1.f) fade(child->InnerClipRect.Min.y, true);
        if (child->Scroll.y + 1.f < child->ScrollMax.y) fade(child->InnerClipRect.Max.y-27, false);
    }
    if (skinned) ImGui::PopStyleColor();
    ImGui::EndChild();
    if (skinned) ImGui::PopStyleColor();
    if (g_settings.quality_preset==quality_before.quality_preset && !xcde_quality_equal(xcde_quality_current(&quality_before),xcde_quality_current(&g_settings))) { g_settings.quality_preset=QUALITY_CUSTOM; saved_note=false; dirty=true; }
    if (memcmp(&opening,&g_settings,sizeof g_settings)!=0 || open_party!=g_party_switch || open_w!=g_window_w ||
        open_h!=g_window_h || open_ml!=g_mouse_look || open_ms!=g_mouse_sens || open_mi!=g_mouse_invert) {
        saved_note = false;
        dirty = true;
    }
    if (skinned) {
        const ImVec2 p(ImGui::GetCursorScreenPos().x, ImGui::GetWindowPos().y + ImGui::GetWindowHeight()
                       - ImGui::GetStyle().WindowPadding.y - footer_height);
        overlay_panel(ImGui::GetWindowDrawList(), p, ImVec2(ImGui::GetContentRegionAvail().x, footer_height));
        ImGui::SetCursorScreenPos(ImVec2(p.x+24.f,p.y+(footer_height-ImGui::GetFrameHeight())*.5f));
    } else {
        ImGui::Separator();
    }
    if (skinned && footer_focused && nav.NavMoveSubmitted) {
        const bool at_left = nav.NavId == ImGui::GetID(save_settings) && nav.NavMoveDir == ImGuiDir_Left;
        const bool at_right = nav.NavId == ImGui::GetID(exit) && nav.NavMoveDir == ImGuiDir_Right;
        if (at_left || at_right) ImGui::NavMoveRequestCancel();
    }
    if (overlay_button(save_settings)) { settings_save(); saved_note = true; dirty = false; }
    if (focus_footer) {
        ImGuiWindow *footer = ImGui::GetCurrentWindow();
        ImGui::FocusWindow(footer);
        ImGui::SetFocusID(ImGui::GetItemID(), footer);
        ImGui::SetNavCursorVisibleAfterMove();
    }
    ImGui::SameLine();
    {   // [XCDE] GitHub #22: a close-the-game option where the settings are (a confirm: press again within 2 s).
        static Uint32 asked_at;
        static bool sure;
        if (overlay_button(exit)) {
            if (sure) { settings_save(); plat_terminate(); }
            else { asked_at = SDL_GetTicks(); sure = true; }
        }
        if (sure && SDL_GetTicks() - asked_at > 2000) sure = false;  // (timed out)
        if (sure) { ImGui::SameLine(); ImGui::TextDisabled(g_settings.ui_lang ? "Sure? press again." : "\xC2\xBFSeguro? pulsa otra vez."); }
    }
    if (saved_note) { ImGui::SameLine(); ImGui::TextDisabled(T("Guardado en xcde.ini")); }
    else if (dirty) { ImGui::SameLine(); ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s", g_settings.ui_lang ? "Unsaved changes (click Save settings)" : "Cambios sin guardar (pulsa Guardar ajustes)"); }
    if (skinned) {
        const char *back = g_settings.ui_lang ? "Back" : "Atrás";
        const bool gamepad = input_using_gamepad();
        const float width = overlay_back_prompt_width(back, gamepad);
        const float x = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - width - 18.f;
        if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x < ImGui::GetWindowPos().x + x) {
            ImGui::SameLine(x);
            overlay_back_prompt(back, gamepad);
        }
    }
    monado_combo_skin = nullptr;
    ImGui::End();
}

// [XCDE] Launch hint: for the first seconds of play, a small note at the top that F1 (Start + Select on a controller)
// opens the settings overlay. It fades out, and goes away for good once the menu has been opened.
static const uint64_t HINT_NS = 7000000000ull, HINT_FADE_NS = 1000000000ull;
static uint64_t hint_t0;
static bool hint_done;

static void launch_hint(float s, uint64_t now) {
    uint64_t t = now - hint_t0;
    float a = t + HINT_FADE_NS > HINT_NS ? (float)(HINT_NS - t) / HINT_FADE_NS : 1.0f;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Size.x * 0.5f, 24 * s), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.85f * a);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * s, 10 * s));
    ImGui::Begin("##launch-hint", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    const char *mk = xcde_hotkey_label(g_settings.hotkey_menu, XCDE_KEY_F1, g_settings.ui_lang != 0);
    if (g_settings.menu_pad_combo)
        ImGui::Text(g_settings.ui_lang ? "Press %s (or Start + Select) to open the settings overlay"
                                       : "Pulsa %s (o Start + Select) para abrir el men\xC3\xBA de opciones", mk);
    else
        ImGui::Text(g_settings.ui_lang ? "Press %s to open the settings overlay"
                                       : "Pulsa %s para abrir el men\xC3\xBA de opciones", mk);
    ImGui::End();
    ImGui::PopStyleVar(2);
}

static void draw_toast(float s, uint64_t now) {
    char msg[320];
    uint64_t rem = 0;
    {
        std::lock_guard<std::mutex> g(toast_lock);
        if (!toast_until_ns || now >= toast_until_ns) return;
        rem = toast_until_ns - now;
        snprintf(msg, sizeof msg, "%s", toast_msg);
    }
    float a = rem < TOAST_FADE_NS ? (float)rem / (float)TOAST_FADE_NS : 1.0f;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Size.x * 0.5f, 24 * s), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.88f * a);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * s, 10 * s));
    ImGui::Begin("##toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::TextUnformatted(msg);
    ImGui::End();
    ImGui::PopStyleVar(2);
}

static float overlay_srgb_to_linear(float value) {
    return value <= 0.04045f ? value / 12.92f : powf((value + 0.055f) / 1.055f, 2.4f);
}

static float overlay_pq(float normalized_luminance) {
    const float p = powf(normalized_luminance, 0.1593017578125f);
    return powf((0.8359375f + 18.8515625f * p) / (1.0f + 18.6875f * p), 78.84375f);
}

static ImU32 overlay_pq_byte(float normalized_luminance) {
    return (ImU32)lroundf(255.0f * overlay_pq(normalized_luminance));
}

static ImU32 overlay_hdr_rgb(ImU32 rgb, float white, float gamma) {
    float r = overlay_srgb_to_linear(((rgb >> IM_COL32_R_SHIFT) & 255u) / 255.0f);
    float g = overlay_srgb_to_linear(((rgb >> IM_COL32_G_SHIFT) & 255u) / 255.0f);
    float b = overlay_srgb_to_linear(((rgb >> IM_COL32_B_SHIFT) & 255u) / 255.0f);
    const float y = 0.2126f*r + 0.7152f*g + 0.0722f*b;
    if (y > 0.0f && y < 1.0f) {
        const float gain = powf(y, gamma - 1.0f);
        r *= gain;
        g *= gain;
        b *= gain;
    }
    return (overlay_pq_byte(white * (0.6274040f*r + 0.3292820f*g + 0.0433136f*b)) << IM_COL32_R_SHIFT) |
           (overlay_pq_byte(white * (0.0690970f*r + 0.9195400f*g + 0.0113612f*b)) << IM_COL32_G_SHIFT) |
           (overlay_pq_byte(white * (0.0163916f*r + 0.0880132f*g + 0.8955950f*b)) << IM_COL32_B_SHIFT);
}

static void overlay_encode_hdr(ImDrawData *draw_data) {
    const float white = g_settings.hdr_ui_nits / 10000.0f;
    const float gamma = g_settings.hdr_gamma_percent / 100.0f;
    for (ImDrawList *list : draw_data->CmdLists) {
        ImU32 previous = 0, encoded = 0;
        bool have_previous = false;
        for (ImDrawVert &vertex : list->VtxBuffer) {
            const ImU32 rgb = vertex.col & ~IM_COL32_A_MASK;
            if (!have_previous || rgb != previous) {
                // Artwork is already encoded in the atlas. Glyphs and solid UI use vertex color.
                encoded = rgb == overlay_sprite_rgb ? (IM_COL32_WHITE & ~IM_COL32_A_MASK)
                                                   : overlay_hdr_rgb(rgb, white, gamma);
                previous = rgb;
                have_previous = true;
            }
            vertex.col = encoded | (vertex.col & IM_COL32_A_MASK);
        }
    }
}

static float overlay_art_white, overlay_art_gamma;  // what the atlas artwork is encoded for (reset on rebuild)

static bool overlay_update_art_color(ImFontAtlas &atlas, bool hdr) {
    float &previous_white = overlay_art_white, &previous_gamma = overlay_art_gamma;
    if (!overlay_font) return false;
    const float white = hdr ? g_settings.hdr_ui_nits / 10000.0f : 0.f;
    const float gamma = hdr ? g_settings.hdr_gamma_percent / 100.0f : 0.f;
    if (white == previous_white && gamma == previous_gamma) return false;
    previous_white = white;
    previous_gamma = gamma;
    unsigned char *pixels;
    int width, height;
    atlas.GetTexDataAsRGBA32(&pixels, &width, &height);
    for (const OverlaySprite &sprite : overlay_art) {
        const ImFontAtlasCustomRect *rect = atlas.GetCustomRectByIndex(sprite.rect);
        for (int y = 0; y < sprite.height; ++y) {
            auto *dst = pixels + 4 * ((rect->Y + y) * width + rect->X);
            const auto *src = sprite.rgba.data() + 4 * y * sprite.width;
            for (int x = 0; x < sprite.width; ++x, dst += 4, src += 4) {
                if (hdr) {
                    const ImU32 color = overlay_hdr_rgb(IM_COL32(src[0], src[1], src[2], 0), white, gamma);
                    dst[0] = (color >> IM_COL32_R_SHIFT) & 255u;
                    dst[1] = (color >> IM_COL32_G_SHIFT) & 255u;
                    dst[2] = (color >> IM_COL32_B_SHIFT) & 255u;
                } else {
                    memcpy(dst, src, 3);
                }
            }
        }
    }
    return true;
}

extern "C" void menu_preload_skin(void) { overlay_preload_romfs(); }

// Options over a setting that changes the picture: after a short dwell the menu fades to a faint outline and the
// presentation (post.c present_composite) draws the scene sharp behind it; the row being adjusted stays readable.
static constexpr uint64_t OPTIONS_PREVIEW_DWELL_NS = 1000000000ull;  // (1 s: passing over a row does nothing)
static constexpr float OPTIONS_PREVIEW_FADE_S = .15f, OPTIONS_PREVIEW_MIN_ALPHA = .12f;
static std::atomic<bool> options_scene_preview;
static float options_preview_t;
static uint64_t options_preview_since;

extern "C" bool menu_options_scene_preview(void) { return options_scene_preview.load(std::memory_order_relaxed); }

static void options_preview_update(bool hot, uint64_t now, float dt) {
    if (!hot) options_preview_since = 0;
    else if (!options_preview_since) options_preview_since = now;
    const bool wanted = hot && now - options_preview_since >= OPTIONS_PREVIEW_DWELL_NS;
    const float step = dt / OPTIONS_PREVIEW_FADE_S;
    options_preview_t = wanted ? ImMin(1.f, options_preview_t + step) : ImMax(0.f, options_preview_t - step);
    options_scene_preview.store(options_preview_t > 0.f, std::memory_order_relaxed);
}

// Fade the Options window (and its child windows) outside the active row. Popups and tooltips stay opaque.
static void options_preview_fade(ImDrawData *draw_data, const ImRect &row) {
    const float fade = 1.f - (1.f - OPTIONS_PREVIEW_MIN_ALPHA) * options_preview_t;
    const char *owner = "##monado-options";
    const size_t owner_len = strlen(owner);
    for (ImDrawList *list : draw_data->CmdLists) {
        if (!list->_OwnerName || strncmp(list->_OwnerName, owner, owner_len)) continue;
        for (ImDrawVert &vertex : list->VtxBuffer) {
            if (vertex.pos.y >= row.Min.y && vertex.pos.y <= row.Max.y &&
                vertex.pos.x >= row.Min.x && vertex.pos.x <= row.Max.x) continue;
            const ImU32 alpha = (vertex.col >> IM_COL32_A_SHIFT) & 255u;
            vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (ImU32(alpha * fade + .5f) << IM_COL32_A_SHIFT);
        }
    }
}

extern "C" void menu_open_request(void) {  // [XCDE] the game's System menu row (runtime/hle/system_exit.c)
    if (open_ && !hud_debug_enabled) return;
    hud_debug_enabled = false;
    open_ = true;
    input_reset();  // (the confirm button held in the game's menu is released for the game)
}

// [XCDE] The overlay lays out on a 1280x720 logical canvas (overlay_layout.h) that DisplayFramebufferScale maps to the
// window. Glyphs are rasterized at the window's pixel size instead (FontGlobalScale brings them back to logical
// units), so text stays sharp at 1080p, 1440p and 4K rather than being a 720p atlas magnified.
static float overlay_font_scale;  // the pixel scale the current atlas was built for (0: none yet)

static float overlay_atlas_scale(float pixel_scale) {
    return ImMax(1.f, ceilf(pixel_scale * 4.f - .01f) / 4.f);  // (quarter steps: a window resize rebuilds rarely)
}

static void overlay_build_fonts(float font_h, float scale) {
    ImGuiIO &io = ImGui::GetIO();
    const float font_px = font_h * scale;
    io.Fonts->Clear();
    overlay_font = nullptr;
    perf_font_big = nullptr;
    {   // [XCDE] Prefer a fontconfig-resolved scalable font on Linux; retain known paths as fallbacks.
        // Check paths before loading: older ImGui versions may assert when a requested font is missing.
#ifdef _WIN32
        static const char *fonts[] = {"C:\\Windows\\Fonts\\segoeui.ttf"};
#else
        static bool fc_checked = false;
        static std::string fc_body;
        if (!fc_checked) {
            fc_checked = true;
            fc_body = fc_match_font("sans-serif:weight=regular");
        }
        static const char *fonts[] = {
            "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
            "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf", "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
            "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
            "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
            "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf"
        };
#endif
        ImFont *font = nullptr;
        const char *font_path = nullptr;
#ifndef _WIN32
        if (!fc_body.empty()) {
            font = io.Fonts->AddFontFromFileTTF(fc_body.c_str(), font_px, nullptr, io.Fonts->GetGlyphRangesDefault());
            if (font) font_path = fc_body.c_str();
        }
#endif
        if (!font) {
            for (const char *f : fonts) {
                SDL_PathInfo info;
                if (!SDL_GetPathInfo(f, &info)) continue;
                if ((font = io.Fonts->AddFontFromFileTTF(f, font_px, nullptr, io.Fonts->GetGlyphRangesDefault()))) {
                    font_path = f;
                    break;
                }
            }
        }
        if (font_path)
            perf_font_big = io.Fonts->AddFontFromFileTTF(font_path, font_px * 2.0f, nullptr,
                                                         io.Fonts->GetGlyphRangesDefault());  // (overlay FPS)
        else
            io.Fonts->AddFontDefault();
    }
    overlay_load_skin(*io.Fonts, font_px);
    io.FontGlobalScale = 1.f / scale;
    overlay_font_scale = scale;
}

static int subtitle_face(const char *caption) {
    // Character positions in the game's small portrait atlas.
    static constexpr struct { const char *name; int cell; } faces[] = {
        {"Shulk", 0}, {"Reyn", 1}, {"Fiora", 2}, {"Dunban", 3}, {"Sharla", 4},
        {"Riki", 5}, {"Melia", 6}, {"Dickson", 8}, {"Mumkhar", 9}, {"Alvis", 10},
        {"Kino", 12}, {"Nene", 13}
    };
    const char *separator = caption ? strstr(caption, ": ") : nullptr;
    if (!separator) return -1;
    const size_t length = separator - caption;
    for (const auto &speaker : faces)
        if (length == strlen(speaker.name) && !memcmp(caption, speaker.name, length))
            return speaker.cell;
    return -1;
}

extern "C" const uint8_t *menu_subtitle_card_pixels(const char *caption, unsigned *index) {
    const int face = subtitle_face(caption);
    if (face < 0 || overlay_preview_preloaded.empty()) return nullptr;
    const auto &card = overlay_preview_preloaded[SubtitleCards + face - OverlayArtCount];
    if (card.pixels.empty()) return nullptr;
    *index = unsigned(face);
    return card.pixels.data();
}

static void draw_voice_subtitles(const char *const *text, const float *opacity, int count, ImVec2 screen) {
    ImDrawList *draw = ImGui::GetForegroundDrawList();
    const float ui = ImMin(screen.x / 1280.f, screen.y / 720.f);
    const float left_edge = (screen.x - 1280.f * ui) * .5f;
    const float hud = vk_subtitle_hud_scale();
    const float top = (screen.y - 720.f * ui) * .5f;
    const float party_opacity = vk_subtitle_portrait_opacity();
    ImFont *font = overlay_font ? overlay_font : ImGui::GetFont();
    static const char *fallback[VOICE_SUBTITLE_PARTY_ROWS];
    const char *native_text[VOICE_SUBTITLE_PARTY_ROWS];
    for (unsigned row = 0; row < VOICE_SUBTITLE_PARTY_ROWS; ++row)
        native_text[row] = vk_subtitle_plate_caption(row);
    const auto native_end = std::end(native_text);

    // Reserve the speaker's row even before the guest emits the native pane.
    const char *reserved[VOICE_SUBTITLE_PARTY_ROWS] = {};
    for (int i = 0; i < count; ++i) {
        const int row = party_subtitle_speaker_slot(text[i]);
        if (row >= 0 && !reserved[row]) reserved[row] = text[i];
    }
    for (unsigned row = 0; row < VOICE_SUBTITLE_PARTY_ROWS; ++row) {
        const char *caption = fallback[row];
        if (native_text[row] || (reserved[row] && reserved[row] != caption) ||
            std::find(text, text + count, caption) == text + count ||
            std::find(std::begin(native_text), native_end, caption) != native_end ||
            (caption && party_subtitle_speaker_slot(caption) >= 0 && reserved[row] != caption))
            fallback[row] = nullptr;
        if (!native_text[row] && reserved[row] &&
            std::find(std::begin(native_text), native_end, reserved[row]) == native_end)
            fallback[row] = reserved[row];
    }
    for (int i = count - 1; i >= 0; --i) {
        if (party_subtitle_speaker_slot(text[i]) >= 0 ||
            std::find(std::begin(native_text), native_end, text[i]) != native_end ||
            std::find(std::begin(fallback), std::end(fallback), text[i]) != std::end(fallback))
            continue;
        for (unsigned row = 0; row < VOICE_SUBTITLE_PARTY_ROWS; ++row) {
            if (native_text[row] || fallback[row]) continue;
            fallback[row] = text[i];
            break;
        }
    }
    for (unsigned vertical_slot = 0; vertical_slot < VOICE_SUBTITLE_PARTY_ROWS; ++vertical_slot) {
        const char *caption = fallback[vertical_slot];
        if (!caption || native_text[vertical_slot]) continue;
        const float alpha = opacity[std::find(text, text + count, caption) - text];
        if (alpha <= 0.f) continue;
        const float left = left_edge + ImLerp(6.f, 224.f * hud, party_opacity) * ui;
        const float y = top + (96.f + 116.f * vertical_slot) * hud * ui;
        const int first_vertex = draw->VtxBuffer.Size;
        const int face = subtitle_face(caption);
        const bool combined = face >= 0 && overlay_art[SubtitleCards + face].width;
        if (combined) caption = strstr(caption, ": ") + 2;
        const float unit = ui * hud;
        const float width = 310.f * unit;
        const float height = 55.f * unit;
        char layout_text[2048];
        float px = 22.f * unit * party_subtitle_format(caption, layout_text, sizeof layout_text);
        ImVec2 size = font->CalcTextSizeA(px, FLT_MAX, 0.f, layout_text);
        const float text_width = (combined ? 260.f : 294.f) * unit;
        if (size.x > text_width) {
            px *= text_width / size.x;
            size = font->CalcTextSizeA(px, FLT_MAX, 0.f, layout_text);
        }
        if (overlay_art[PreviewToast].width) {
            // The authored 344x88 sprite has transparent margins surrounding its visible plate.
            const OverlayArt plate = combined ? OverlayArt(SubtitleCards + face) : PreviewToast;
            overlay_image(draw, plate, left - 18.f * unit, y - 16.f * unit,
                          344.f * unit, 88.f * unit);
        } else {
            draw->AddRectFilled(ImVec2(left, y), ImVec2(left + width, y + height), IM_COL32(55, 50, 47, 242), 2.f * unit);
        }
        const ImVec2 pos(left + 8.f * unit, y + (height - size.y) * .5f);
        const ImVec4 clip(left, y, left + width, y + height);
        draw->AddText(font, px, ImVec2(pos.x + unit, pos.y + unit), IM_COL32(37, 27, 21, 210),
                      layout_text, nullptr, 0.f, &clip);
        draw->AddText(font, px, pos, IM_COL32(255, 251, 247, 255), layout_text, nullptr, 0.f, &clip);
        for (int i = first_vertex; i < draw->VtxBuffer.Size; ++i) {
            ImU32 &color = draw->VtxBuffer[i].col;
            const ImU32 vertex_alpha = (color >> IM_COL32_A_SHIFT) & 255u;
            color = (color & ~IM_COL32_A_MASK) | (ImU32(vertex_alpha * alpha + .5f) << IM_COL32_A_SHIFT);
        }

    }
}

extern "C" void menu_render(void *cmd, uint32_t w, uint32_t h) {
    static ImGuiContext *ctx;
    static float font_h;
    static VkFormat backend_format;
    static uint64_t t_last;
    bool show_counter = g_settings.fps_overlay && !diag_deterministic();
    uint64_t now = SDL_GetTicksNS();
    bool show_toast = false;
    {
        std::lock_guard<std::mutex> g(toast_lock);
        show_toast = toast_until_ns && now < toast_until_ns;
    }
    if (!hint_done) {
        if (!hint_t0) hint_t0 = now;
        if (open_ || diag_deterministic() || now - hint_t0 >= HINT_NS) hint_done = true;
    }
    if (!open_) {
        hud_preview_open = false;
        options_body_window = nullptr;
        focus_tabs_requested = false;
        options_preview_t = 0.f;
        options_preview_since = 0;
        options_scene_preview.store(false, std::memory_order_relaxed);
        if (ctx) {
            for (int i = 0; i < IM_ARRAYSIZE(menu_directions); ++i) {
                dpad_down[i] = left_stick_down[i] = false;
                update_menu_direction(ctx->IO, i);
            }
            ctx->IO.AddKeyAnalogEvent(ImGuiKey_GamepadRStickUp, false, 0.f);
            ctx->IO.AddKeyAnalogEvent(ImGuiKey_GamepadRStickDown, false, 0.f);
        }
    }
    const char *voice_text[VOICE_SUBTITLE_ROWS];
    float voice_opacity[VOICE_SUBTITLE_ROWS];
    const int active_count = open_ ? 0 : voice_subtitles_active(voice_text, voice_opacity);
    int voice_count = 0;
    for (int i = 0; i < active_count; ++i) {
        // A missing plate draw on this frame can precede the native card or be part
        // of its exit. Keep the speaker on the native path through those gaps.
        if (party_subtitle_native_managed(voice_text[i])) continue;
        if (voice_opacity[i] < 1.f && party_subtitle_retired(voice_text[i])) continue;
        voice_text[voice_count] = voice_text[i];
        voice_opacity[voice_count++] = voice_opacity[i];
    }
    const bool show_voice = voice_count > 0;
    if (!open_ && !show_counter && hint_done && !show_toast && !show_voice) { perf_overlay_draw(false, 1, w, h, w, h); return; }  // (stops its GPU timing / sampling)
    if (!ctx) {
        ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(ctx);
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        font_h = 18.f;
        overlay_build_fonts(font_h, overlay_atlas_scale(overlay_pixel_scale(w, h)));
        // The launcher theme also supplies the unskinned fallback and performance overlay.
        monado_launcher_theme(font_h / 16.0f);
        ImGuiStyle &style = ImGui::GetStyle();
        style.WindowRounding = 12.0f * font_h / 16.0f;
        style.WindowBorderSize = 1.0f;
        GImGui->LockTooltipToHoverStart = true;
        style.HoverDelayShort = 0.8f;
        style.HoverDelayNormal = 0.8f;
        style.HoverFlagsForTooltipMouse |= ImGuiHoveredFlags_NoSharedDelay;
    }
    ImGui::SetCurrentContext(ctx);
    const float atlas_scale = overlay_atlas_scale(overlay_pixel_scale(w, h));
    const bool fonts_changed = atlas_scale != overlay_font_scale;
    if (fonts_changed) {  // (the window's pixel scale changed: rasterize the text again at its new size)
        overlay_build_fonts(font_h, atlas_scale);
        overlay_art_white = overlay_art_gamma = 0.f;  // (the rebuilt atlas holds SDR artwork)
    }
    const bool art_changed = overlay_update_art_color(*ImGui::GetIO().Fonts, g_vk.hdr_output);
    if (backend_format != g_vk.sc_format || !ImGui::GetIO().BackendRendererUserData || fonts_changed) {
        // (a full re-init waits for the GPU, so frames in flight never sample a destroyed font texture)
        vk_imgui_backend_shutdown();
        if (!vk_imgui_backend_init()) return;
        ImGui_ImplVulkan_CreateFontsTexture();
        backend_format = g_vk.sc_format;
    } else if (art_changed) {
        ImGui_ImplVulkan_CreateFontsTexture();
    }
    ImGuiIO &io = ImGui::GetIO();
    const float scale = overlay_pixel_scale(w, h);
    const ImVec2 logical((float)w / scale, (float)h / scale);
    io.DisplaySize = logical;
    io.DisplayFramebufferScale = ImVec2(scale, scale);
    io.DeltaTime = t_last ? (float)((now - t_last) / 1e9) : 1.0f / 60;
    if (io.DeltaTime <= 0) io.DeltaTime = 1.0f / 60;
    t_last = now;
    if (open_) feed(io, logical.x, logical.y);
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (overlay_back_requested) {
        overlay_back_requested = false;
        if (open_) overlay_controller_back();
    }
    if (open_) {
        const bool show_focus_outline = input_using_gamepad();
        if (!show_focus_outline) ImGui::PushStyleColor(ImGuiCol_NavCursor, 0u);
        if (overlay_font) {
            ImGui::PushFont(overlay_font);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, monado_rgb(0x51483E));
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, monado_rgb(0x65594C));
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, monado_rgb(0x74685A));
            ImGui::PushStyleColor(ImGuiCol_Button, monado_rgb(0x61564A));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, monado_rgb(0x74685A));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, monado_rgb(0x807463));
            ImGui::PushStyleColor(ImGuiCol_PopupBg, monado_rgb(0x39342F));
            ImGui::PushStyleColor(ImGuiCol_Header, monado_rgb(0x51483E));
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, monado_rgb(0x65594C));
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, monado_rgb(0x74685A));
            ImGui::PushStyleColor(ImGuiCol_Border, monado_rgb(0xAAA395));
        }
        if (hud_preview_open) hud_preview_render();
        else ui();
        const bool preview_hot = !hud_preview_open && overlay_font && overlay_preview_hot;
        options_preview_update(preview_hot, now, io.DeltaTime);
        if (options_preview_t > 0.f) {
            // A dark backing behind the row being adjusted keeps its text readable over the scene.
            const ImRect &r = overlay_preview_row;
            ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(r.Min.x - 8.f, r.Min.y - 6.f), ImVec2(r.Max.x + 8.f, r.Max.y + 6.f),
                                                          IM_COL32(28, 25, 22, int(200 * options_preview_t)), 6.f);
        }
        if (overlay_font) {
            ImGui::PopStyleColor(11);
            ImGui::PopFont();
        }
        if (!show_focus_outline) ImGui::PopStyleColor();
    }
    want_text_input = open_ && io.WantTextInput;
    // Hidden under the Options panels, except while a picture setting (or its own size / corner) is previewed.
    const bool counter_visible = show_counter && !hud_preview_open && (!open_ || options_preview_t > 0.f);
    perf_overlay_draw(counter_visible, font_h / 16.0f, logical.x, logical.y, w, h);  // [XCDE] GitHub #39: simple / detailed (perf_overlay.h)
    if (!hint_done && !open_ && !show_toast) launch_hint(font_h / 16.0f, now);
    if (show_toast) draw_toast(font_h / 16.0f, now);
    if (show_voice) draw_voice_subtitles(voice_text, voice_opacity, voice_count, logical);
    ImGui::Render();
    ImDrawData *draw_data = ImGui::GetDrawData();
    if (open_ && options_preview_t > 0.f) {
        const ImRect &r = overlay_preview_row;
        options_preview_fade(draw_data, ImRect(r.Min.x - 8.f, r.Min.y - 6.f, r.Max.x + 8.f, r.Max.y + 6.f));
    }
    if (g_vk.hdr_output) overlay_encode_hdr(draw_data);
    else if (overlay_font) {
        for (ImDrawList *list : draw_data->CmdLists)
            for (ImDrawVert &vertex : list->VtxBuffer)
                if ((vertex.col & ~IM_COL32_A_MASK) == overlay_sprite_rgb)
                    vertex.col |= IM_COL32_WHITE & ~IM_COL32_A_MASK;
    }
    ImGui_ImplVulkan_RenderDrawData(draw_data, (VkCommandBuffer)cmd);
}
