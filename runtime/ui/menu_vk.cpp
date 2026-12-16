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
#include "i18n.h"  // [XCDE] embedded UI catalog (translations/ui/strings.tsv)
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
#include "../hle/textswap.h"  // [XCDE] live text-language swap
float vk_subtitle_portrait_opacity(void);
int xcde_save_history_row(void);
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
// [XCDE] GH-406: set by the limiter thread when a background suspension ends (framepace.c bg_pause_wait);
// consumed on the render thread by the next tick, so the overlay meters re-anchor at the resume instead of
// counting the suspended wall-time as one giant frame (a spike on every unpause, especially under 2 s).
static std::atomic<bool> perf_reset_pending{false};
extern "C" void menu_fps_suspend_resumed(void) { perf_reset_pending.store(true); }
extern "C" void menu_fps_tick(uint64_t now_ns) {
    if (perf_reset_pending.exchange(false)) { xcde_fps_meter_reset(&fps_meter, now_ns); perf_frame_reset(now_ns); }
    xcde_fps_tick(&fps_meter, now_ns);
    perf_frame_tick(now_ns);
}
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

// [XCDE] the menu's language follows the launcher's (xcde.ini launcher_lang): T() takes the English msgid.
static const char *T(const char *en) { return xcde_ui_text(g_settings.ui_lang, en); }
struct TList { const char *p[8]; };
static TList TL(const char *const *a, int n) { TList t{}; for (int i = 0; i < n && i < 8; i++) t.p[i] = T(a[i]); return t; }

static const char *const k_res_ui[] = {"Match the window (recommended)", "1x - 720p (like Switch)", "1.5x - 1080p",
                                       "2x - 1440p", "3x - 2160p", "75 % of the window", "50 % of the window",
                                       "Dynamic (follows FPS target)"};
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

static void hotkey_combo(const char *label, int *scancode, int fallback, bool allow_none, int lang) {
    const char *cur = xcde_ui_text(lang, xcde_hotkey_label(*scancode, fallback));
    if (overlay_field_combo(label, cur)) {
        for (int i = allow_none ? 0 : 1; i < XCDE_HOTKEY_COUNT; i++) {
            const char *txt = i == 0 ? (T("None")) : xcde_hotkey_choices[i].label;
            bool sel = (*scancode == xcde_hotkey_choices[i].scancode);
            const int *const all[] = {&g_settings.hotkey_menu, &g_settings.hotkey_party, &g_settings.hotkey_screenshot,
                                      &g_settings.hotkey_hud_config, &g_settings.hotkey_hud, &g_settings.hotkey_textswap};
            ImGui::BeginDisabled(xcde_hotkey_taken(xcde_hotkey_choices[i].scancode, scancode, all, 6));
            if (ImGui::Selectable(txt, sel)) *scancode = xcde_hotkey_choices[i].scancode;
            ImGui::EndDisabled();
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
}

// [XCDE] GitHub #387: remapping in the Controls tab. Each row: the Switch input on the left, its controller button or
// its two keys on the right; clicking one waits for the next press (runtime/hle/bindings.c capture: device.c hands it
// the press before this menu sees it; Escape cancels, a button already in use swaps, Delete clears a key).
static const char *const k_bind_names[BIND_KEY_COUNT][1] = {
    {"A (talk, use, confirm)"},
    {"B (jump, back)"},
    {"X (main menu)"},
    {"Y (map)"},
    {"Left stick press"},
    {"Right stick press (camera reset)"},
    {"L (previous target)"},
    {"R (next target)"},
    {"ZL (camera)"},
    {"ZR (battle commands)"},
    {"Plus (system menu)"},
    {"Minus"},
    {"D-pad left"},
    {"D-pad up"},
    {"D-pad right"},
    {"D-pad down"},
    {"Move forward"},
    {"Move back"},
    {"Move left"},
    {"Move right"},
    {"Camera up"},
    {"Camera down"},
    {"Camera left"},
    {"Camera right"},
    {"Art 1"},
    {"Art 2"},
    {"Art 3"},
    {"Art 4"},
    {"Art 5"},
    {"Art 6"},
    {"Art 7"},
    {"Art 8"},
    {"Talent art"},
    {"Party member above"},
    {"Party member below"},
};
static void bind_row(int slot, bool pad, int lang) {
    int cap_dev = -1, cap_slot = -1, ms_left = 0;
    bind_capture_active(&cap_dev, &cap_slot, &ms_left);
    const char *label = xcde_ui_text_ctx(lang, k_bind_names[slot][0], "bind");
    const float available = ImGui::GetContentRegionAvail().x;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float field_width = available * .53f;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(0, ImMax(spacing, available - field_width - ImGui::GetItemRectSize().x));
    ImGui::PushID(slot);
    const int devs[2] = {pad ? BIND_DEV_PAD : BIND_DEV_KEY, BIND_DEV_KEY2};
    const int n = pad ? 1 : 2;
    const float w = n == 1 ? field_width : (field_width - spacing) * .5f;
    for (int c = 0; c < n; c++) {
        const int dev = devs[c];
        char text[96];
        if (cap_dev == dev && cap_slot == slot) {
            snprintf(text, sizeof text, T("Press... (%d s)"), ms_left / 1000 + 1);
        } else if (pad) {
            snprintf(text, sizeof text, "%s", bind_pad_label(g_bind_pad[slot], bind_label_family()));
        } else {
            const int sc = dev == BIND_DEV_KEY2 ? g_bind_key2[slot] : g_bind_key[slot];
            snprintf(text, sizeof text, "%s", sc ? bind_key_label(sc) : T("(none)"));
        }
        char id[112];
        snprintf(id, sizeof id, "%s###bind%d", text, dev);  // (### : the id stays while the text changes)
        if (c) ImGui::SameLine();
        if (overlay_button(id, ImVec2(w, 0))) bind_capture_begin(dev, slot);
    }
    ImGui::PopID();
}

static void performance_overlay_controls(Settings *settings, int lang) {
    const char *modes_en[] = {"Off", "Simple", "Detailed"};
    const char *modes_tr[3];
    xcde_ui_tr_array(lang, modes_en, 3, modes_tr);
    overlay_preview_zone = true;  // (the overlay shows over the faded menu while these are adjusted)
    int mode = !settings->fps_overlay ? 0 : settings->fps_overlay_style == FPS_OVERLAY_SIMPLE ? 1 : 2;
    if (overlay_choices(T("Performance overlay"), &mode, modes_tr, 3)) {
        settings->fps_overlay = mode != 0;
        if (mode) settings->fps_overlay_style = mode == 1 ? FPS_OVERLAY_SIMPLE : FPS_OVERLAY_DETAILED;
    }
    ImGui::SetItemTooltip("%s", T("Simple: FPS and frame time. Detailed: frame-time graph, 1% / 0.1% lows, GPU time and waits, GPU / CPU load, memory and render resolution."));
    if (mode) {  // [XCDE] GitHub #147: size and corner, live
        int sc = perf_overlay_scale_percent(settings->fps_overlay_scale);
        if (overlay_slider(T("Overlay size"), &sc, PERF_OVERLAY_SCALE_MIN, PERF_OVERLAY_SCALE_MAX, "%d%%", 0))
            settings->fps_overlay_scale = perf_overlay_scale_percent(sc);
        const char *pos_en[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        const char *pos_tr[PERF_POS_COUNT];
        xcde_ui_tr_array(lang, pos_en, PERF_POS_COUNT, pos_tr);
        int pos = perf_overlay_pos_valid(settings->fps_overlay_pos);
        if (overlay_choices(T("Overlay position"), &pos, pos_tr, PERF_POS_COUNT))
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
static bool mods_section(int lang) {  // true: a setting changed
    if (!menu_mods_scanned) menu_mods_scan();
    if (menu_conflicts_dirty) menu_mods_scan_conflicts();
    bool changed = false;
    ImGui::TextWrapped("%s", T("Mods in mods/(name)/romfs/... (the Ryujinx / yuzu layout). They load from top to bottom: when two mods change the same file, the lower one wins. Changes apply when the game starts again."));
    ImGui::TextWrapped("%s", T("BDAT patches (mods/(name)/bdat/(file).json) change single table values instead of whole .bdat files, so several of them combine."));
    if (overlay_button(T("Refresh list"))) menu_mods_scan();
    ImGui::SetItemTooltip("%s", T("Looks for mod folders added or removed since the game started."));
    if (!menu_mod_conflicts.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), T("%zu file conflict(s)"),
                           menu_mod_conflicts.size());
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(T("Files more than one enabled mod changes (the lowest mod wins):"));
            for (size_t i = 0; i < menu_mod_conflicts.size() && i < 12; i++) {
                const XcdeModConflict &c = menu_mod_conflicts[i];
                ImGui::BulletText("%s -> %s", c.file.c_str(), c.mods.back().c_str());
            }
            if (menu_mod_conflicts.size() > 12) ImGui::TextDisabled("... (+%zu)", menu_mod_conflicts.size() - 12);
            ImGui::EndTooltip();
        }
    }
    ImGui::SeparatorText(T("Installed mods"));
    if (menu_mods.empty()) ImGui::TextDisabled("%s", T("No mods installed."));
    const char *up = T("Up"), *down = T("Down");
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
        if (!b) ImGui::TextDisabled("%s", T("(new: restart to load)"));
        else if (b->on) {
            ImGui::TextDisabled(T("(loaded: %d replaced, %d added)"),
                                b->replaced, b->added);
            if (b->bdat_cells) {  // [XCDE] BDAT patches (runtime/services/bdat_patch.h)
                ImGui::SameLine();
                ImGui::TextDisabled(T("(%d BDAT values)"), b->bdat_cells);
            }
        }
        else ImGui::TextDisabled("%s", T("(not loaded)"));
        int nconf = 0, lost = 0;
        if (m.on) xcde_mod_conflict_counts(menu_mod_conflicts, m.name, &nconf, &lost);
        if (nconf > 0) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), T("[%d conflict%s]"),
                               nconf, nconf == 1 ? "" : "s");
            ImGui::SetItemTooltip(T("%d of these files are replaced by a mod lower in the list; this mod wins the other %d."),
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
        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s", T("Restart the game to apply the mod changes."));
    {   // (a confirm, as Exit: press again within 2 s)
        static Uint32 asked_at;
        static bool sure;
        static bool failed;
        if (overlay_button(T("Restart game"))) {
            if (sure) { settings_save(); plat_restart(); failed = true; sure = false; }
            else { asked_at = SDL_GetTicks(); sure = true; failed = false; }
        }
        ImGui::SetItemTooltip("%s", T("Saves the settings and starts the game again (back to the title screen). Progress since your last in-game save is lost."));
        if (sure && SDL_GetTicks() - asked_at > 2000) sure = false;
        if (sure) { ImGui::SameLine(); ImGui::TextDisabled(T("Sure? press again.")); }
        else if (failed) { ImGui::SameLine(); ImGui::TextDisabled(T("Could not restart: start the game again yourself.")); }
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
    const char *sections[] = {T("Graphics"), T("Audio"), "HUD", T("Controls"), T("Cheats"), T("Quality of life"), "Mods",
                              T("Advanced")};  // [XCDE] index 5 = Quality of life (no-advantage features, always present)
    if (!g_settings.cheats_enabled && section == 4) section = 3;  // [XCDE] master switch off: there is no Cheats tab to stay on
    const ImGuiWindowFlags fixed = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
    if (!skinned) ImGui::SetNextWindowBgAlpha(0.92f);
    const char *window = skinned ? "##monado-options" : T("Options  (F1 / Esc to go back to the game)");
    if (skinned) ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::Begin(window, nullptr, fixed | (skinned ? ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground : 0));
    if (skinned) ImGui::PopStyleVar();
    const bool focus_tabs = focus_tabs_requested || (skinned && ImGui::IsWindowAppearing());
    focus_tabs_requested = false;
    if (focus_tabs) ImGui::NavMoveRequestCancel();
    const char *save_settings = T("Save settings");
    const char *exit = T("Exit the game");
    ImGuiContext &nav = *GImGui;
    const bool footer_focused = nav.NavWindow == ImGui::GetCurrentWindow() &&
        (nav.NavId == ImGui::GetID(save_settings) || nav.NavId == ImGui::GetID(exit)) &&
        nav.NavCursorVisible && nav.NavInputSource == ImGuiInputSource_Gamepad;
    const float footer_height = skinned ? 88.f : ImGui::GetFrameHeightWithSpacing() * 2;
    const float footer_gap = ImGui::GetStyle().ItemSpacing.y;
    const float body_reserve = footer_height + footer_gap;
    if (skinned) {
        overlay_title(g_settings.ui_lang == XCDE_UI_ES ? OptionsTitleShadowEs : OptionsTitleShadow);
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const bool sidebar = avail.x >= 33 * ImGui::GetFontSize();
        if (sidebar) {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetWindowPos().x, start.y));
            // (size the rail as on a 16:9 canvas: on ultrawide the logical width grows past 1280 and the
            // tab art, whose height follows its width, would balloon; the body panel takes the extra width)
            const float rail_basis = avail.x - ImMax(0.f, ImGui::GetIO().DisplaySize.x - 1280.f);
            const ImVec2 size(rail_basis * .32f + start.x - ImGui::GetCursorScreenPos().x,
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
                if (i == 4 && !g_settings.cheats_enabled) continue;  // [XCDE] master switch off: no Cheats tab in the F1 menu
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
                    if (i == 4 && !g_settings.cheats_enabled) continue;  // [XCDE] master switch off: no Cheats tab in the F1 menu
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
        if (i == 4 && !g_settings.cheats_enabled) return false;  // [XCDE] master switch off: no Cheats tab (unskinned tab bar either)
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
            const int lang = g_settings.ui_lang;
            ImGui::SeparatorText(T("Display"));
            if (overlay_checkbox(T("Fullscreen"), &g_settings.fullscreen)) want_window = true;
            {
                const char *fs_modes[] = {T("Borderless (desktop)"),
                                          T("Exclusive fullscreen")};
                int fm = g_settings.fullscreen_mode == FULLSCREEN_EXCLUSIVE ? 1 : 0;
                if (overlay_choices(T("Fullscreen mode"), &fm, fs_modes, 2)) {
                    g_settings.fullscreen_mode = fm ? FULLSCREEN_EXCLUSIVE : FULLSCREEN_BORDERLESS;
                    if (g_settings.fullscreen) want_window = true;
                }
                ImGui::SetItemTooltip("%s", T("Borderless: instant Alt+Tab, uses desktop mode.\nExclusive: dedicated display mode (switches live when fullscreen)."));
            }
            {   // [XCDE] Monitor / display picker
                int ndisp = 0;
                SDL_DisplayID *disps = SDL_GetDisplays(&ndisp);
                char dpreview[128];
                if (g_settings.display_index < 0 || !disps || g_settings.display_index >= ndisp) {
                    snprintf(dpreview, sizeof dpreview, "%s", T("Automatic (current display)"));
                } else {
                    const char *dn = SDL_GetDisplayName(disps[g_settings.display_index]);
                    snprintf(dpreview, sizeof dpreview, "%d: %s", g_settings.display_index + 1, dn ? dn : "Display");
                }
                if (overlay_field_combo(T("Display / Monitor"), dpreview)) {
                    if (ImGui::Selectable(T("Automatic (current display)"), g_settings.display_index < 0))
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
                else snprintf(current, sizeof current, T("Custom (%dx%d)"), g_window_w, g_window_h);
                if (overlay_field_combo(T("Window size"), current)) {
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
                ImGui::SetItemTooltip("%s", T("The game window's size when it is not fullscreen (also saved for the next start).\nIn fullscreen it applies when you leave it."));
            }
            const char *aspects[] = {T("Automatic"),
                                     T("Original 16:9")};
            overlay_preview_zone = true;
            overlay_choices(T("Aspect ratio"), &g_settings.aspect, aspects, 2);
            overlay_preview_zone = false;
            if (overlay_checkbox(T("V-Sync (at 30 / 60 FPS)"), &g_settings.vsync)) vk_request_swapchain_recreate();
            if (monado_quality_controls(&g_settings, lang, performance_overlay_controls)) {
                if (g_settings.upscaler_auto) g_settings.upscaler = g_upscaler_auto_choice;
                xcde_graphics_publish(&g_settings.graphics);
                xcde_foliage_set_preset(g_settings.grass_lod);
            }
            quality_before = g_settings;
            overlay_preview_zone = true;  // (HDR through Effects: every control here changes the picture)
            ImGui::SeparatorText("HDR");
            overlay_checkbox(T("Enable HDR"), &g_settings.hdr_enabled);
            if (g_settings.hdr_enabled) {
                if (!g_vk.hdr_output)
                    ImGui::TextDisabled("%s", T("Current output is SDR"));
                const char *tone_mappers[] = {"Neutwo", "PsychoV35"};
                overlay_choices(T("HDR tone mapper"),
                             &g_settings.hdr_tonemapper, tone_mappers, IM_ARRAYSIZE(tone_mappers));
                float gamma = g_settings.hdr_gamma_percent / 100.0f;
                if (overlay_slider(T("HDR gamma"), &gamma, 0.50f, 2.00f,
                                       "%.2f", ImGuiSliderFlags_AlwaysClamp))
                    g_settings.hdr_gamma_percent = (int)lroundf(gamma * 100.0f);
                ImGui::SetItemTooltip("%s", T("Above 1.00 darkens HDR scene and UI midtones. Black and reference whites are preserved."));
                overlay_slider(T("HDR saturation"),
                                 &g_settings.hdr_saturation_percent, 0, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp);
                if (overlay_slider(T("Maximum brightness"),
                                     &g_settings.hdr_peak_nits, 400, 4000, "%d nits", 0)) {
                    if (g_settings.hdr_peak_nits < g_settings.hdr_paper_white_nits)
                        g_settings.hdr_peak_nits = g_settings.hdr_paper_white_nits;
                }
                ImGui::SetItemTooltip("%s", T("HDR display peak used by the experimental scene tone map. Takes effect live; click Save settings to keep it."));
                overlay_slider(T("Paper white brightness"),
                                 &g_settings.hdr_paper_white_nits, 80, 500, "%d nits", 0);
                if (g_settings.hdr_paper_white_nits > g_settings.hdr_peak_nits)
                    g_settings.hdr_paper_white_nits = g_settings.hdr_peak_nits;
                ImGui::SetItemTooltip("%s", T("Diffuse white level for the experimental scene tone map. Takes effect live; click Save settings to keep it."));
                overlay_checkbox(T("Visions use Paper White brightness"),
                                &g_settings.hdr_visions_paper_white);
                overlay_slider(T("UI brightness"),
                                 &g_settings.hdr_ui_nits, 80, 500, "%d nits", ImGuiSliderFlags_AlwaysClamp);
            }
            ImGui::SeparatorText(T("Resolution and scaling"));
            int ri = 0;
            for (int i = 0; i < 8; i++) if (k_res_mode[i] == g_settings.res_mode) ri = i;
            if (overlay_choices(T("Internal resolution"), &ri, TL(k_res_ui, 8).p, 8)) g_settings.res_mode = k_res_mode[ri];
            if ((g_settings.res_mode >= 1 && g_settings.res_mode <= 8) || g_settings.res_mode == RES_1_5)
                // [XCDE] GitHub #22: an Nx internal resolution keeps the window's shape only horizontally: in a wider-than-
                // 16:9 window (16:10, 21:9, 32:9) the fixed line count must stretch to fill it, and the image goes soft.
                ImGui::TextWrapped(T("An Nx resolution keeps the Switch's line count: in windows wider or taller than 16:9 it is stretched. \"Same as the window\" stays sharp."));
            static const char *ups[] = {"Bilinear (soft)", "AMD FSR 1.0 (sharp)", "AMD FSR 3.1 (temporal, any GPU)", "NVIDIA DLSS (temporal, RTX GPU)",
                                        "AMD FSR 4 Lite (temporal, native)"};
            static const int upv[] = {UPSCALE_BILINEAR, UPSCALE_FSR1, UPSCALE_FSR3, UPSCALE_DLSS, UPSCALE_FSR4_LITE};
            const int nups = 5;  // [XCDE] T-FSR4-LITE: the native component (Linux and Windows)
            int ui_ = 0;
            for (int i = 0; i < nups; i++) if (upv[i] == g_settings.upscaler) ui_ = i;
            char auto_preview[96];  // [XCDE] runtime/upscaler_policy.h: what Automatic picked on this GPU
            snprintf(auto_preview, sizeof auto_preview, T("Automatic (%s)"),
                     xcde_upscaler_name(g_upscaler_auto_choice));
            const char *preview = g_settings.upscaler_auto ? auto_preview : T(ups[ui_]);
            if (overlay_field_combo(T("Upscaling / anti-aliasing"), preview)) {
                if (ImGui::Selectable(T("Automatic (restart)"), g_settings.upscaler_auto)) {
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
                if (overlay_slider(T("Sharpening (RCAS)"), &sharp, 0.0f, 1.0f, "%.2f", 0))
                    g_settings.upscale_sharpness = sharp;
                ImGui::SetItemTooltip("%s", T("0 = off, 1 = maximum. Applies at once."));
                if (g_settings.upscale_sharpness >= 0.0f) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton(T("Default"))) g_settings.upscale_sharpness = -1.0f;
                }
            }
            if (g_settings.upscaler == UPSCALE_FSR3 || g_settings.upscaler == UPSCALE_DLSS || g_settings.upscaler == UPSCALE_FSR4_LITE || (g_settings.upscaler_auto && g_upscaler_auto_choice != UPSCALE_FSR1)) {
                static const char *uq[] = {"Native (anti-aliasing only)", "Quality (67 %)", "Balanced (59 %)", "Performance (50 %)",
                                           "Ultra performance (33 %)"};
                overlay_choices(T("Upscaling quality"), &g_settings.upscale_quality, TL(uq, 5).p, 5);
                ImGui::SetItemTooltip("%s", T("With FSR 3.1 or FSR 4, a fixed scale sets the output resolution. Quality sets the render percentage."));
#ifndef __linux__  // [XCDE] no frame generation on Linux (temporal_fg.inc tmp_frame_gen_wanted)
                ImGui::BeginDisabled(g_settings.upscaler != UPSCALE_FSR3);
                overlay_checkbox(T("Frame generation (FSR 3; the first time it is enabled: after a restart)"), &g_settings.frame_gen);
                ImGui::EndDisabled();
#endif
            }
            // [XCDE] One place per option, grouped as in the launcher: anti-aliasing, shadows, detail, effects, indicators.
            ImGui::SeparatorText(T("Antialiasing"));
            {
                static const char *aa_en[] = {"Off", "SMAA", "SSAA 1.5x (2.25x pixels)", "SSAA 2x (4x pixels)"};
                const char *aa_items[AA_COUNT];
                xcde_ui_tr_array(lang, aa_en, AA_COUNT, aa_items);
                int aa = xcde_aa_valid(g_settings.antialias);
                if (overlay_choices(T("Anti-aliasing"), &aa, aa_items, AA_COUNT))
                    g_settings.antialias = aa;
                ImGui::SetItemTooltip("%s", T("SMAA: lightweight edge smoothing.\nSSAA 1.5x / 2x: renders above display resolution and downsamples with Lanczos-2\n(sharpest image, no temporal blur, high GPU cost; overrides FSR 3 / FSR 4 / DLSS)."));
            }
            overlay_checkbox(T("The game's anti-aliasing and motion blur (after a restart)"), &g_settings.game_blur);
            {   // [XCDE] live (runtime/hle/graphics.c xcde_game_taa_off); a temporal upscaler replaces it
                bool by_upscaler = tmp_jitter_active();
                bool taa = !g_settings.taa_off && !by_upscaler;
                ImGui::BeginDisabled(by_upscaler);
                if (overlay_checkbox(T("The game's temporal anti-aliasing (TAA)"), &taa)) g_settings.taa_off = !taa;
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
                    ImGui::SetTooltip("%s", by_upscaler
                        ? (T("Off while FSR 3 / FSR 4 / DLSS is selected: the upscaler does the anti-aliasing."))
                        : (T("Applies at once. Smooths edges and small highlights; a little softer image.")));
            }
            ImGui::SeparatorText(T("Shadows"));
            if (monado_gfx_group(&g_settings.graphics, gfx_ui_shadows, lang)) xcde_graphics_publish(&g_settings.graphics);  // (live; the ones marked "restart" apply at the next start)
            ImGui::SeparatorText(T("Detail"));
            {   // [XCDE] grass draw distance: applied on the next foliage pass, no restart
                const char *labels[GRASS_PRESET_COUNT];
                xcde_ui_tr_array_ctx(lang, "grass", grass_lod_labels, GRASS_PRESET_COUNT, labels);
                float grass_scale = xcde_foliage_requested_scale();
                int grass_choice = grass_lod_from_scale(grass_scale);
                char custom_grass[48];
                snprintf(custom_grass, sizeof custom_grass, T("Custom (%.2fx)"), grass_scale);
                if (overlay_field_combo(T("Grass distance"),
                                      grass_choice < 0 ? custom_grass : labels[grass_choice])) {
                    for (int i = 0; i < GRASS_PRESET_COUNT; ++i) {
                        if (grass_lod_retired(i)) continue;
                        if (ImGui::Selectable(labels[i], i == grass_choice)) { g_settings.grass_lod = i; xcde_foliage_set_preset(i); }
                        if (i == grass_choice) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SetItemTooltip("%s", T("Scales grass, flowers, and other foliage while playing. Higher settings increase rendering cost.\nAbove 4x the CPU work grows with the covered area (10x: 100 times Original): very CPU heavy."));
            }
            if (overlay_slider<int>(T("Environment Draw Distance"),
                               &g_settings.environment_draw_distance, XCDE_DRAW_DISTANCE_MIN_PERCENT,
                               XCDE_DRAW_DISTANCE_MAX_PERCENT, "%d%%", ImGuiSliderFlags_AlwaysClamp))
                xcde_set_prop_lod_percent(g_settings.environment_draw_distance);
            ImGui::SetItemTooltip("%s", T("Scales visibility and LOD transitions for environment props while playing."));
            if (monado_gfx_group(&g_settings.graphics, gfx_ui_detail, lang)) xcde_graphics_publish(&g_settings.graphics);
            ImGui::SeparatorText(T("Effects"));
            bool dof = !g_settings.dof_off;
            if (overlay_checkbox(T("Depth of field"), &dof)) g_settings.dof_off = !dof;
            if (monado_gfx_group(&g_settings.graphics, gfx_ui_effects, lang)) xcde_graphics_publish(&g_settings.graphics);
            ImGui::TextDisabled("%s", T("Original keeps the game's (and mods') own values."));
            overlay_preview_zone = false;
            if (overlay_button(T("Restore graphics"))) {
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
            const int lang = g_settings.ui_lang;
            int vol = (int)lroundf(g_settings.volume * 100);
            if (overlay_slider(T("Volume"), &vol, 0, 200, "%d %%", 0)) g_settings.volume = vol / 100.0f;
            {   // [XCDE] Audio output device picker (live hot-swap)
                int ndev = 0;
                SDL_AudioDeviceID *devs = SDL_GetAudioPlaybackDevices(&ndev);
                const char *cur = g_settings.audio_device[0] ? g_settings.audio_device : (T("System default"));
                if (overlay_field_combo(T("Audio device"), cur)) {
                    if (ImGui::Selectable(T("System default"), !g_settings.audio_device[0])) {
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
            static const char *audio_modes[] = {"Auto (5.1 if supported)", "Stereo (2.0)", "Surround 5.1"};
            int am = audio_out_valid(g_settings.audio_channels);
            if (overlay_choices(T("Audio output"), &am, TL(audio_modes, AUDIO_OUT_COUNT).p, AUDIO_OUT_COUNT)) {
                g_settings.audio_channels = audio_out_valid(am);
                audio_notify_device_change();
            }
            ImGui::SetItemTooltip("%s", T("Auto uses 5.1 LPCM surround on 5.1/7.1 devices and Stereo otherwise.\nThe Switch game mixes up to 5.1 (SDL maps 5.1 onto 7.1 devices). Applies live."));
            overlay_checkbox(T("Mute audio when unfocused"), &g_settings.mute_unfocused);
            overlay_checkbox(T("Video sound (after a restart)"), &g_settings.movie_audio);
            if (overlay_checkbox(T("Battle/Overworld subtitles"), &g_settings.battle_overworld_subtitles))
                voice_subtitles_set_enabled(g_settings.battle_overworld_subtitles);
            overlay_checkbox(T("Enable text language swap"), &g_settings.textswap);
            ImGui::SetItemTooltip("%s", T("Takes effect after a restart."));
            ImGui::BeginDisabled(!g_settings.textswap);
            { int l2 = g_settings.language2; if (overlay_choices(T("Second language"), &l2, g_language_names, N_LANGUAGES)) g_settings.language2 = l2; }
            ImGui::EndDisabled();
            overlay_checkbox(T("Show text swap notification"), &g_settings.textswap_notify);
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(2)) {
            const int lang = g_settings.ui_lang;
            ImGui::SeparatorText(T("HUD scaling"));
            {   // [XCDE] GitHub #121: HUD size, live (runtime/ui_scale.h)
                int hs = ui_scale_percent(g_settings.ui_scale);
                overlay_preview_zone = true;
                if (overlay_slider(T("HUD size"), &hs, UI_SCALE_MIN, 100, "%d%%", 0))
                    g_settings.ui_scale = ui_scale_percent(hs);
                overlay_preview_zone = false;
                ImGui::SetItemTooltip("%s", T("Shrinks the field and battle HUD towards its corners (minimap, party, arts palette, hints).\nMenus keep the game's own size. Applies at once."));
                if (overlay_button(T("Configure HUD scaling")))
                    hud_preview_begin();
                overlay_preview_zone = true;
                overlay_checkbox(T("Hide HUD"), &g_settings.hide_hud);
                overlay_preview_zone = false;
            }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(3)) {
            const int lang = g_settings.ui_lang;
            ImGui::TextWrapped("%s", T("Everything here applies live. Remap: select a button or key below, then press the new one (a button already in use swaps)."));
            ImGui::SeparatorText(T("Gamepad & Camera"));
            {
                const char *pr_en[] = {"Auto (dynamic)", "Switch", "Xbox", "PlayStation", "Keyboard"};
                const char *pr_tr[5];
                xcde_ui_tr_array(lang, pr_en, 5, pr_tr);
                overlay_choices(T("Button icons"), &g_settings.prompts, pr_tr, 5);
            }
            overlay_checkbox(T("Gamepad vibration"), &g_settings.input_rumble);
            overlay_checkbox(T("XC3-style party switch (L2 + L1/R1 or hotkey)"), &g_party_switch);
            overlay_slider(T("Stick deadzone (%)"), &g_settings.stick_deadzone, 0, 30, "%d", 0);
            ImGui::SeparatorText(T("Exploration D-pad Shortcuts"));
            {
                const char *dp_labels[XCDE_DPAD_ACTION_COUNT];
                for (int i = 0; i < XCDE_DPAD_ACTION_COUNT; i++) dp_labels[i] = xcde_ui_text(lang, xcde_dpad_action_label(i));
                g_settings.dpad_left_action = xcde_dpad_action_valid(g_settings.dpad_left_action);
                g_settings.dpad_right_action = xcde_dpad_action_valid(g_settings.dpad_right_action);
                overlay_choices(T("D-pad Left (exploration)"), &g_settings.dpad_left_action, dp_labels, XCDE_DPAD_ACTION_COUNT);
                ImGui::SetItemTooltip("%s", T("Action triggered by pressing D-pad Left during normal field exploration.\nBattle Arts navigation, menus, and L/R/ZL/ZR combos stay unchanged."));
                overlay_choices(T("D-pad Right (exploration)"), &g_settings.dpad_right_action, dp_labels, XCDE_DPAD_ACTION_COUNT);
                ImGui::SetItemTooltip("%s", T("Action triggered by pressing D-pad Right during normal field exploration.\nBattle Arts navigation, menus, and L/R/ZL/ZR combos stay unchanged."));
            }
            {
                const char *ml_en[] = {"Off", "Hold right mouse button", "Always"};
                const char *ml_tr[3];
                xcde_ui_tr_array_ctx(lang, "mouse", ml_en, 3, ml_tr);
                overlay_choices(T("Mouse camera"), &g_mouse_look, ml_tr, 3);
            }
            ImGui::BeginDisabled(!g_mouse_look);
            overlay_slider(T("Mouse sensitivity"), &g_mouse_sens, 1, 100, "%d", 0);
            overlay_checkbox(T("Invert mouse Y-axis"), &g_mouse_invert);
            ImGui::EndDisabled();
            ImGui::SeparatorText(T("Hotkeys"));
            hotkey_combo(T("Overlay menu key"), &g_settings.hotkey_menu, XCDE_KEY_F1, false, lang);
            overlay_checkbox(T("Open overlay with Start + Select"), &g_settings.menu_pad_combo);
            hotkey_combo(T("Party switch key"), &g_settings.hotkey_party, XCDE_KEY_F2, true, lang);
            hotkey_combo(T("Screenshot key"), &g_settings.hotkey_screenshot, XCDE_KEY_F12, true, lang);
            hotkey_combo(T("HUD Scaling menu key"), &g_settings.hotkey_hud_config, XCDE_KEY_F3, true, lang);
            hotkey_combo(T("Hide HUD"), &g_settings.hotkey_hud, XCDE_KEY_F4, true, lang);
            hotkey_combo(T("Text swap key"), &g_settings.hotkey_textswap, XCDE_KEY_F6, true, lang);
            ImGui::SeparatorText(T("Controller buttons"));
            {   // [XCDE] GitHub #387
                const int layout = bind_pad_face_layout();
                int shown = layout < 0 ? 2 : layout;
                const char *fl_en[] = {"By position (Switch)", "By the letters on the pad", "Custom"};
                const char *fl_tr[3];
                xcde_ui_tr_array(lang, fl_en, 3, fl_tr);
                if (overlay_choices(T("Face buttons"), &shown, fl_tr, layout < 0 ? 3 : 2) && shown < 2)
                    bind_pad_set_face_layout(shown);
                ImGui::SetItemTooltip("%s", T("By position: A is the right face button and B the bottom one, as on a Switch controller, whatever is printed on them.\nBy the letters: A is the button marked A (or Cross). Pick it if A and B (and X and Y) feel swapped,\nfor example on an 8BitDo or GuliKit controller in XInput mode."));
            }
            for (int i = 0; i < BIND_PAD_COUNT; i++) bind_row(i, true, lang);
            if (overlay_button(T("Reset controller buttons"))) bind_reset(BIND_DEV_PAD);
            ImGui::SeparatorText(T("Keyboard & mouse"));
            ImGui::TextDisabled("%s", T("Two keys or mouse buttons per input. Escape cancels, Delete clears the key."));
            for (int i = 0; i < BIND_KEY_COUNT; i++) bind_row(i, false, lang);
            if (overlay_button(T("Reset keyboard"))) bind_reset(BIND_DEV_KEY);
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(4)) {
            const int lang = g_settings.ui_lang;
            ImGui::SeparatorText(T("Exploration"));
            static const char *rs_ui[] = {"Normal (x1)", "Fast (x1.5)", "Very fast (x2)"};
            static const float rs_val[] = {1.0f, 1.5f, 2.0f};
            int rsi = g_settings.run_speed >= 1.75f ? 2 : g_settings.run_speed >= 1.25f ? 1 : 0;
            if (overlay_choices(T("Run speed"), &rsi, TL(rs_ui, 3).p, 3)) g_settings.run_speed = rs_val[rsi];
            ImGui::SetItemTooltip("%s", T("Multiplies the controlled character's movement speed (in battle too). The game still resolves the ground and collisions."));
            int csi = g_settings.climb_speed >= 1.75f ? 2 : g_settings.climb_speed >= 1.25f ? 1 : 0;  // [XCDE] GH-402
            if (overlay_choices(T("Climbing speed"), &csi, TL(rs_ui, 3).p, 3)) g_settings.climb_speed = rs_val[csi];
            ImGui::SetItemTooltip("%s", T("Multiplies ladder-climbing speed. The run speed multiplier does not affect climbing; the game still resolves the climb and collisions."));
            ImGui::BeginDisabled(g_settings.run_speed <= 1.0f);
            overlay_checkbox(T("Default speed during combat"), &g_settings.run_speed_combat_default);
            ImGui::SetItemTooltip("%s", T("Uses the game's normal (x1) movement speed during combat while keeping the run speed multiplier in the field."));
            ImGui::EndDisabled();
            bool cheats_changed = monado_cheat_exploration(&g_settings, lang);
            cheats_changed |= monado_cheat_controls(&g_settings, lang, overlay_slider<int>);
            if (cheats_changed) xcde_cheats_publish(&g_settings);
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(5)) {
            const int lang = g_settings.ui_lang;
            ImGui::SeparatorText(T("Save"));
            bool timed = g_settings.monado_autosave, deletion = g_settings.manual_save_delete;
            int minutes = g_settings.monado_autosave_minutes;
            if (overlay_checkbox(T("Monado autosave"), &timed))
                __atomic_store_n(&g_settings.monado_autosave, timed, __ATOMIC_RELAXED);
            if (timed && overlay_slider(T("Autosave interval"), &minutes, 1, 60, "%d min", ImGuiSliderFlags_AlwaysClamp))
                __atomic_store_n(&g_settings.monado_autosave_minutes, minutes, __ATOMIC_RELAXED);
            int count = g_settings.monado_autosave_count;
            if (timed && overlay_slider(T("Autosaves to keep"), &count, 1, int(MONADO_AUTOSAVE_MAX), "%d", ImGuiSliderFlags_AlwaysClamp))
                __atomic_store_n(&g_settings.monado_autosave_count, count, __ATOMIC_RELAXED);
            if (overlay_checkbox(T("Allow manual save deletion"), &deletion))
                __atomic_store_n(&g_settings.manual_save_delete, deletion, __ATOMIC_RELAXED);
            ImGui::SeparatorText(T("Exploration"));
            if (monado_qol_controls(&g_settings, lang)) xcde_cheats_publish(&g_settings);  // [XCDE] Quality of life: own toggles, not gated by the cheats master switch
            // [XCDE] GH-379: Overflow Inventory Stash viewer & management
            const size_t stash_total = xcde_overflow_stash_total_count();
            if (g_settings.overflow_inventory_stash || stash_total > 0) {
                ImGui::SeparatorText(T("Overflow Inventory Stash"));
                size_t by_type[10];
                xcde_overflow_stash_counts(by_type);
                ImGui::TextWrapped(T("Stashed: %zu total (Weapons %zu, Head %zu, Torso %zu, Arm %zu, Leg %zu, Foot %zu, Crystals %zu, Gems %zu)"),
                    stash_total, by_type[2], by_type[4], by_type[5], by_type[6],
                    by_type[7], by_type[8], by_type[9], by_type[3]);
                if (ImGui::Button(T("Refill bag now")))
                    xcde_overflow_stash_request_refill();
                static int stash_filter = 0;
                const char *filter_names_en[] = {"All", "Weapons", "Head", "Torso", "Arm", "Leg", "Foot", "Crystals", "Gems"};
                const char *filter_names_tr[9];
                xcde_ui_tr_array(lang, filter_names_en, 9, filter_names_tr);
                const uint16_t filter_types[] = {0, 2, 4, 5, 6, 7, 8, 9, 3};
                ImGui::SameLine();
                ImGui::SetNextItemWidth(140.f);
                ImGui::Combo("##stash_filter", &stash_filter, filter_names_tr, 9);
                if (stash_total > 0) {
                    ImGui::SameLine();
                    if (ImGui::Button(T("Clear filtered")))
                        (void)xcde_overflow_stash_clear_category(filter_types[stash_filter]);
                    static XcdeStashItem stash_view[256];
                    const size_t shown = xcde_overflow_stash_snapshot(stash_view, 256, filter_types[stash_filter]);
                    if (ImGui::BeginTable("##overflow_stash_tbl", 4,
                                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                          ImVec2(0.f, 180.f))) {
                        ImGui::TableSetupColumn(T("Category"), ImGuiTableColumnFlags_WidthFixed, 90.f);
                        ImGui::TableSetupColumn(T("Item ID"), ImGuiTableColumnFlags_WidthFixed, 90.f);
                        ImGui::TableSetupColumn(T("Info"), ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableSetupColumn(T("Actions"), ImGuiTableColumnFlags_WidthFixed, 150.f);
                        ImGui::TableHeadersRow();
                        for (size_t i = 0; i < shown; ++i) {
                            const XcdeStashItem &it = stash_view[i];
                            ImGui::PushID((int)it.seq);
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            int cat_idx = 0;
                            for (int k = 1; k < 9; ++k) if (filter_types[k] == it.item_type) { cat_idx = k; break; }
                            ImGui::TextUnformatted(xcde_ui_text(lang, filter_names_en[cat_idx]));
                            ImGui::TableNextColumn();
                            ImGui::Text("#%u (0x%04X)", (unsigned)it.item_id, (unsigned)it.item_id);
                            ImGui::TableNextColumn();
                            if (it.item_type == 3 || it.item_type == 9)
                                ImGui::Text(T("Rank %u"), (unsigned)it.raw[0x16]);
                            else
                                ImGui::Text(T("Slots %u"), (unsigned)it.raw[0x15]);
                            ImGui::TableNextColumn();
                            if (ImGui::SmallButton(T("To Bag")))
                                xcde_overflow_stash_request_withdraw(it.seq);
                            ImGui::SameLine();
                            if (ImGui::SmallButton(T("Discard")))
                                (void)xcde_overflow_stash_discard(it.seq);
                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }
                    if (shown == 256)
                        ImGui::TextDisabled(T("Showing first 256 matching stashed items."));
                }
            }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(6)) {
            if (mods_section(g_settings.ui_lang)) { saved_note = false; dirty = true; }
            if (!skinned) ImGui::EndTabItem();
        }
        if (show_section(7)) {
            const int lang = g_settings.ui_lang;
            overlay_checkbox(T("Skip launcher on startup"), &g_settings.skip_launcher);
            ImGui::SetItemTooltip("%s", T("Starts the game directly on launch instead of opening the launcher.\nUntick and click Save settings to show the launcher again on the next launch."));
            {   // [XCDE] Background FPS cap when unfocused; GH-406 adds Paused (suspends the game entirely)
                const char *bg_en[] = {"Off (uncapped)", "15 FPS", "30 FPS", "Paused"};
                const char *bg_tr[BG_FPS_CHOICE_COUNT];
                xcde_ui_tr_array(lang, bg_en, BG_FPS_CHOICE_COUNT, bg_tr);
                int bi = xcde_bg_fps_index(g_settings.bg_fps);
                if (overlay_choices(T("Background FPS limit"), &bi, bg_tr, BG_FPS_CHOICE_COUNT))
                    g_settings.bg_fps = xcde_bg_fps_from_index(bi);
                ImGui::SetItemTooltip("%s", T("While the window is unfocused, cap the frame rate -- or pause the game entirely (simulation, rendering and audio stop) until it regains focus, to save CPU/GPU."));
            }
            {   // [XCDE] Cutscenes FPS mode (parity with launcher)
                const char *cut_en[] = {"Same as game", "Steady 30 FPS (like Switch)", "30 FPS + Frame Gen (restart)"};
                const char *cut_tr[3];
                xcde_ui_tr_array(lang, cut_en, 3, cut_tr);
                int cm = g_settings.cutscene_mode < 0 || g_settings.cutscene_mode > 2 ? 0 : g_settings.cutscene_mode;
#ifdef __linux__  // [XCDE] no frame generation on Linux: 30fg runs as plain 30, so list (and show) it as that
                const int ncut = 2;
                if (cm == 2) cm = 1;
#else
                const int ncut = 3;
#endif
                if (overlay_choices(T("Cutscene speed"), &cm, cut_tr, ncut)) g_settings.cutscene_mode = cm;
            }
            overlay_checkbox(T("Show FPS in the title bar"), &g_settings.show_fps);
            ImGui::SeparatorText(T("Active Vulkan adapter"));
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
            ImGui::Text("%s: %.0f MiB", T("Reported local memory"), (double)local / (1024.0 * 1024.0));
            ImGui::Text("%s: %.0f MiB", T("Shared / non-local memory"), (double)shared / (1024.0 * 1024.0));
            if (g_vk.vma) {
                static VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
                static uint64_t budget_at; uint64_t now=SDL_GetTicksNS();
                if (!budget_at || now-budget_at>=500000000ull) { vmaGetHeapBudgets(g_vk.vma, budgets); budget_at=now; }
                ImGui::SeparatorText(T("Memory budget (VMA / driver)"));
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
                        ImGui::Text(T("Heap %u: budget unavailable | Monado: %.0f MiB"), i, ours_mb);
                    }
                }
            }
            if (g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                ImGui::TextWrapped(T("Integrated GPU: system memory is shared; the Vulkan heap size is not dedicated VRAM."));
            ImGui::SeparatorText(T("Selection and compatibility (after a restart)"));
            xcde_gpu_picker(T("Graphics adapter"), g_settings.gpu_uuid,
                            sizeof g_settings.gpu_uuid, &g_settings.gpu_index, g_vk_adapters, g_vk_adapter_count, g_settings.ui_lang);
            const XcdeGpuInfo *selected_gpu = xcde_gpu_preference(g_vk_adapters, g_vk_adapter_count, g_settings.gpu_uuid, g_settings.gpu_index);
            xcde_vulkan_picker(selected_gpu, g_vk.loader_api_version, &g_settings.vulkan_api, g_settings.ui_lang);
            ImGui::Text(T("Active route: Vulkan %u.%u"),
                        VK_API_VERSION_MAJOR(g_vk.api_version), VK_API_VERSION_MINOR(g_vk.api_version));
            ImGui::TextWrapped("DLSS: %s", dlss_status());
            static const char *profiles[] = {"Automatic (recommended)", "Compatibility (disables optional fast paths)"};
            int profile = g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY ? 1 : 0;
            if (overlay_choices(T("Graphics profile"), &profile, TL(profiles, 2).p, 2))
                g_settings.gpu_profile = profile ? GPU_PROFILE_COMPATIBILITY : GPU_PROFILE_AUTO;
            static const char *gpl_modes[] = {"Driver default", "Disabled", "Enabled when supported"};
            int gpl = g_settings.gpu_gpl == GPU_GPL_OFF ? 1 : g_settings.gpu_gpl == GPU_GPL_ON ? 2 : 0;
            if (overlay_choices(T("Pipeline libraries"), &gpl, TL(gpl_modes, 3).p, 3))
                g_settings.gpu_gpl = gpl == 1 ? GPU_GPL_OFF : gpl == 2 ? GPU_GPL_ON : GPU_GPL_AUTO;
            // [XCDE] Occlusion culling override (oq_enabled in exec.c): automatic = on, overridable here.
            static const char *occl_modes[] = {"Automatic (on)", "Off", "On"};
            int occl = g_settings.occlusion == OCCL_OFF ? 1 : g_settings.occlusion == OCCL_ON ? 2 : 0;
            if (overlay_choices(T("Occlusion culling (after a restart)"), &occl, TL(occl_modes, 3).p, 3))
                g_settings.occlusion = occl == 1 ? OCCL_OFF : occl == 2 ? OCCL_ON : OCCL_AUTO;
            overlay_checkbox(T("Vulkan memory budget"), &g_settings.gpu_memory_budget);
            ImGui::TextDisabled(T("These changes require restarting the game."));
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
    static int bind_serial_seen = -1;  // [XCDE] GitHub #387: a binding changed (the capture runs on the event thread)
    int bind_serial = 0;
    const int bind_kind = bind_last_result(nullptr, nullptr, nullptr, &bind_serial);
    const bool bind_changed = bind_serial_seen >= 0 && bind_serial != bind_serial_seen && bind_kind != 3 && bind_kind != 4;
    bind_serial_seen = bind_serial;
    if (memcmp(&opening,&g_settings,sizeof g_settings)!=0 || open_party!=g_party_switch || open_w!=g_window_w ||
        open_h!=g_window_h || open_ml!=g_mouse_look || open_ms!=g_mouse_sens || open_mi!=g_mouse_invert || bind_changed) {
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
        if (sure) { ImGui::SameLine(); ImGui::TextDisabled(T("Sure? press again.")); }
    }
    if (saved_note) { ImGui::SameLine(); ImGui::TextDisabled(T("Saved to xcde.ini")); }
    else if (dirty) { ImGui::SameLine(); ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s", T("Unsaved changes (click Save settings)")); }
    if (skinned) {
        const char *back = T("Back");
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
    const char *mk = xcde_ui_text(g_settings.ui_lang, xcde_hotkey_label(g_settings.hotkey_menu, XCDE_KEY_F1));
    if (g_settings.menu_pad_combo)
        ImGui::Text(T("Press %s (or Start + Select) to open the settings overlay"), mk);
    else
        ImGui::Text(T("Press %s to open the settings overlay"), mk);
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
        // [XCDE] Glyph coverage by UI language (as in the launcher): Latin-extended primary; CJK fallbacks are
        // always merged (full coverage for the active CJK language, just the selector-endonym glyphs otherwise).
        static const ImWchar ranges_latin[] = {0x0020, 0x00FF, 0x0100, 0x024F, 0x0400, 0x052F, 0x1E00, 0x1EFF, 0x2000, 0x206F, 0x20A0, 0x20BF, 0};
        ImFontConfig cfg;
        cfg.GlyphRanges = ranges_latin;
#ifdef _WIN32
        static const char *fonts[] = {"C:\\Windows\\Fonts\\segoeui.ttf"};
        static const char *ja_fonts[] = {"C:\\Windows\\Fonts\\YuGothR.ttc", "C:\\Windows\\Fonts\\YuGothM.ttc", "C:\\Windows\\Fonts\\msgothic.ttc"};
        static const char *zh_fonts[] = {"C:\\Windows\\Fonts\\msjh.ttc", "C:\\Windows\\Fonts\\mingliu.ttc", "C:\\Windows\\Fonts\\simsun.ttc"};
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
        static const char *ja_fonts[] = {"/usr/share/fonts/truetype/takao/TakaoPGothic.ttf", "/usr/share/fonts/truetype/takao/TakaoGothic.ttf",
                                         "/usr/share/fonts/truetype/ipaexfont-gothic/ipaexg.ttf", "/usr/share/fonts/truetype/fonts-japanese-gothic.ttf",
                                         "/usr/share/fonts/truetype/vlgothic/VL-Gothic-Regular.ttf", "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                                         "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc"};
        static const char *zh_fonts[] = {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
                                         "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
                                         "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", "/usr/share/fonts/truetype/arphic/uming.ttc"};
#endif
        ImFont *font = nullptr;
        const char *font_path = nullptr;
#ifndef _WIN32
        if (!fc_body.empty()) {
            font = io.Fonts->AddFontFromFileTTF(fc_body.c_str(), font_px, &cfg);
            if (font) font_path = fc_body.c_str();
        }
#endif
        if (!font) {
            for (const char *f : fonts) {
                SDL_PathInfo info;
                if (!SDL_GetPathInfo(f, &info)) continue;
                if ((font = io.Fonts->AddFontFromFileTTF(f, font_px, &cfg))) {
                    font_path = f;
                    break;
                }
            }
        }
        static ImWchar ranges_endonym[129] = {};  // (selector endonyms: also merged for non-CJK UI, as in the launcher; static: the atlas keeps the pointer until it builds)
        (void)xcde_ui_endonym_glyph_ranges(ranges_endonym, (int)(sizeof ranges_endonym / sizeof *ranges_endonym));
        static ImWchar ranges_zh_buf[8192] = {};
        const ImWchar *ranges_zh = xcde_ui_glyph_ranges_for_locale(XCDE_UI_ZH_TW, ranges_zh_buf, (int)(sizeof ranges_zh_buf / sizeof *ranges_zh_buf))
            ? ranges_zh_buf : io.Fonts->GetGlyphRangesChineseSimplifiedCommon();  // (catalog characters, as in the launcher)
        static ImWchar ranges_cn_buf[8192] = {};
        const ImWchar *ranges_cn = xcde_ui_glyph_ranges_for_locale(XCDE_UI_ZH_CN, ranges_cn_buf, (int)(sizeof ranges_cn_buf / sizeof *ranges_cn_buf))
            ? ranges_cn_buf : io.Fonts->GetGlyphRangesChineseSimplifiedCommon();
        auto merge_cjk = [&](const char *const *files, size_t n, const ImWchar *ranges, const char *fc_lang) {
            ImFontConfig m;
            m.MergeMode = true;
            m.GlyphRanges = ranges;
            bool merged = false;
            for (size_t i = 0; i < n; i++) {
                SDL_PathInfo info;
                if (SDL_GetPathInfo(files[i], &info) && xcde_ui_font_is_truetype(files[i]) && io.Fonts->AddFontFromFileTTF(files[i], font_px, &m)) { merged = true; break; }
            }
#ifndef _WIN32
            if (!merged) {
                static bool fc_ja_checked = false, fc_tw_checked = false, fc_cn_checked = false;
                static std::string fc_ja, fc_tw, fc_cn;
                std::string &fc = !strcmp(fc_lang, "ja") ? fc_ja : !strcmp(fc_lang, "zh-CN") ? fc_cn : fc_tw;
                bool &fc_checked = !strcmp(fc_lang, "ja") ? fc_ja_checked : !strcmp(fc_lang, "zh-CN") ? fc_cn_checked : fc_tw_checked;
                if (!fc_checked) { fc_checked = true; fc = fc_match_font((std::string("sans-serif:lang=") + fc_lang).c_str()); }
                if (!fc.empty() && xcde_ui_font_is_truetype(fc.c_str())) io.Fonts->AddFontFromFileTTF(fc.c_str(), font_px, &m);
            }
#endif
        };
        if (font) {  // (merge now, while the overlay font is the last one added)
            merge_cjk(ja_fonts, sizeof ja_fonts / sizeof *ja_fonts,
                      g_settings.ui_lang == XCDE_UI_JA ? io.Fonts->GetGlyphRangesJapanese() : ranges_endonym, "ja");
            merge_cjk(zh_fonts, sizeof zh_fonts / sizeof *zh_fonts,
                      g_settings.ui_lang == XCDE_UI_ZH_TW ? ranges_zh : ranges_endonym, "zh-TW");
            merge_cjk(zh_fonts, sizeof zh_fonts / sizeof *zh_fonts,
                      g_settings.ui_lang == XCDE_UI_ZH_CN ? ranges_cn : ranges_endonym, "zh-CN");
        }
        if (font_path)
            perf_font_big = io.Fonts->AddFontFromFileTTF(font_path, font_px * 2.0f, nullptr,
                                                         io.Fonts->GetGlyphRangesDefault());  // (overlay FPS)
        else
            io.Fonts->AddFontDefault();
        // The skinned menu renders through overlay_font (the game font's glyphs as custom rects, seeded with only
        // U+FFFD), so the merges above into the primary font never reached it: codepoints outside the game font
        // (Cyrillic UI text, CJK) showed as '?'. Merge the same fallbacks into the skin faces too (the callback
        // runs while each face is the atlas's last font); custom-rect game glyphs still win overlaps at build.
        static ImWchar ranges_ja_buf[8192] = {};
        const ImWchar *ranges_ja = xcde_ui_glyph_ranges_for_locale(XCDE_UI_JA, ranges_ja_buf, (int)(sizeof ranges_ja_buf / sizeof *ranges_ja_buf))
            ? ranges_ja_buf : io.Fonts->GetGlyphRangesJapanese();  // (catalog characters for the skin face, as for Chinese)
        auto merge_skin_fallbacks = [&]() {
            if (font_path) {
                // The game font's caps/x-height fill its em far more than Segoe/Noto's (~0.89/0.74 vs ~0.69/0.53),
                // so at the same pixel size merged Cyrillic renders ~25% smaller and slightly above the Latin
                // baseline. Scale the merged font to the game font's metrics and drop it onto that baseline.
                ImFontConfig m;
                m.MergeMode = true;
                m.GlyphRanges = ranges_latin;
                m.GlyphOffset.y = font_px * 0.1f;
                io.Fonts->AddFontFromFileTTF(font_path, font_px * 1.35f, &m);
            }
            merge_cjk(ja_fonts, sizeof ja_fonts / sizeof *ja_fonts,
                      g_settings.ui_lang == XCDE_UI_JA ? ranges_ja : ranges_endonym, "ja");
            merge_cjk(zh_fonts, sizeof zh_fonts / sizeof *zh_fonts,
                      g_settings.ui_lang == XCDE_UI_ZH_TW ? ranges_zh : ranges_endonym, "zh-TW");
            merge_cjk(zh_fonts, sizeof zh_fonts / sizeof *zh_fonts,
                      g_settings.ui_lang == XCDE_UI_ZH_CN ? ranges_cn : ranges_endonym, "zh-CN");
        };
        overlay_load_skin(*io.Fonts, font_px, merge_skin_fallbacks);
    }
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

static void draw_save_history_arrows(ImVec2 logical, int row, uint64_t now) {
    const OverlaySprite &sprite = overlay_art[SaveHistoryArrow];
    if (!sprite.width || !sprite.height) return;
    // common_cursor_arrow's sel_loop spans frames 16..31 at 24 Hz, moving
    // ten pixels outward and back. Mirror the same texture on the left.
    // Sample between keys on every present. The last and first keys both
    // sit at rest, so hold the inner position across the loop boundary.
    const float frame = float(fmod(double(now) * 24.0 / 1e9, 16.0));
    const float travel = frame <= 8.f ? frame / 8.f : fmaxf(0.f, (15.f - frame) / 7.f);
    const float gap = 14.f + 10.f * travel;
    const float cx = logical.x * .5f - 3.f;
    const float cy = logical.y * .5f - 208.5f + row * 142.f;
    const float x = 446.f + gap;
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    draw->AddImage(ImGui::GetIO().Fonts->TexID, ImVec2(cx - x - 48, cy - 16), ImVec2(cx - x, cy + 16),
                   ImVec2(sprite.max.x, sprite.min.y), ImVec2(sprite.min.x, sprite.max.y),
                   IM_COL32_A_MASK | overlay_sprite_rgb);
    overlay_image(draw, SaveHistoryArrow, cx + x, cy - 16, 48, 32);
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
    const int history_row = open_ ? -1 : xcde_save_history_row();
    if (!open_ && !show_counter && hint_done && !show_toast && !show_voice && history_row < 0) { perf_overlay_draw(false, 1, w, h, w, h); return; }  // (stops its GPU timing / sampling)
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
    if (history_row >= 0) draw_save_history_arrows(logical, history_row, now);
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
