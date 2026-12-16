// Controller input: SDL keyboard/gamepad -> nn::hid Npad state.
//
// Both go through the player's bindings (runtime/hle/bindings.c, defaults there: keyboard WASD left stick, arrows
// d-pad, K/J/L/I = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter / Backspace = Plus / Minus, numpad 8/4/5/6 right stick;
// controller by position, Switch A = east).
#include "../diag/diag.h"
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../nvn/nvn.h"
#include "../nvn/renderer.h"
#include "../settings.h"
#include "../ui/i18n.h"  // [XCDE] HUD toasts in the player's UI language
#include "../input_bind.h"
#include "textswap.h"  // [XCDE] live text-language swap toggle

enum {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y, BTN_LSTICK, BTN_RSTICK, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
    BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN
};

_Static_assert(BTN_DOWN == BIND_DOWN && BTN_ZL == BIND_ZL, "bindings follow the button bits");

static _Atomic uint64_t key_buttons, pad_buttons;
static _Atomic bool delete_down;
static _Atomic int32_t key_lx, key_ly, key_rx, key_ry, pad_lx, pad_ly, pad_rx, pad_ry;
static uint8_t keys_down[SDL_SCANCODE_COUNT];
static SDL_Gamepad *pad;
static _Atomic SDL_JoystickID menu_back_held_device;
static _Atomic int64_t sampling;

// Host keys / buttons held by a test script (LARECOMP_HOST_INPUT, input_frame): they go through the bindings
static uint8_t test_keys[SDL_SCANCODE_COUNT];
static _Atomic uint32_t test_pad;
static _Atomic int32_t test_lx, test_ly;  // (a resting stick's drift: "lstick" in LARECOMP_HOST_INPUT)
static bool host_test;  // (then a real controller is left out: the player's own pad must not spoil the test)

// [XCDE] mouse buttons held (SDL_BUTTON_*), and the wheel: a notch is a short press (WHEEL_MS) of what it is bound to
static uint8_t mouse_down[8];
// Keep the desktop cursor out of the way while a gamepad is driving the game.
static bool cursor_hidden;
static void cursor_set_hidden(bool hidden) {
    if (cursor_hidden == hidden) return;
    cursor_hidden = hidden;
    if (hidden) SDL_HideCursor();
    else SDL_ShowCursor();
}
static _Atomic uint64_t wheel_until[2];  // (SDL ticks, ms: up, down)
#define WHEEL_MS 90
static int held_key(int sc) {
    if (sc > BIND_MOUSE_BASE && sc < BIND_MOUSE_END) {
        if (sc >= BIND_WHEEL_UP) return SDL_GetTicks() < wheel_until[sc - BIND_WHEEL_UP];
        return mouse_down[sc - BIND_MOUSE_BASE];
    }
    return sc > 0 && sc < SDL_SCANCODE_COUNT && (keys_down[sc] || test_keys[sc]);
}
static int held_slot(int i) { return held_key(g_bind_key[i]) || held_key(g_bind_key2[i]); }

// [XCDE] T266: the middle button's stick click, a pulse of RCLICK_MS from the press (SDL ticks, ms)
#define RCLICK_MS 100
static _Atomic uint64_t rclick_until;
// [XCDE] T267: the direct mouse camera (runtime/hle/party.c) can't turn the camera while the game itself drives the yaw
// (after the R3 camera reset it re-centres every frame until the right stick moves). Then the mouse goes through the
// right stick for CAM_FALLBACK_MS: the game sees stick input, leaves the reset, and the mouse turns it as before.
#define CAM_FALLBACK_MS 1500
static _Atomic uint64_t cam_fallback_until;
void input_mouse_fallback(void) { cam_fallback_until = SDL_GetTicks() + CAM_FALLBACK_MS; }
// [XCDE] T267: the wheel zooms the camera (ZL held + the right stick up / down - the game's own zoom) when nothing is
// bound to it. XCDE_WHEEL_ZOOM=0 turns it off, =-1 swaps the direction.
#define ZOOM_MS 110
static _Atomic uint64_t zoom_until;
static _Atomic int zoom_dir;
static int wheel_zoom_mode(void) {
    static int m = 99;
    if (m == 99) { const char *e = getenv("XCDE_WHEEL_ZOOM"); m = e ? atoi(e) : 1; }
    return m;
}
static bool wheel_is_bound(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key[i] == BIND_WHEEL_UP || g_bind_key[i] == BIND_WHEEL_DOWN ||
            g_bind_key2[i] == BIND_WHEEL_UP || g_bind_key2[i] == BIND_WHEEL_DOWN) return true;
    return false;
}
static uint64_t rclick_pulse(void) { return SDL_GetTicks() < rclick_until ? 1ull << BTN_RSTICK : 0; }

// [XCDE] keyboard / mouse actions, on their press: the arts palette (runtime/hle/party.c art macro) and the party switch
static void action_press(int i) {
    extern void party_art_request(int slot);
    extern void party_switch_request(int step);
    if (i >= BIND_ART1 && i <= BIND_ART4) party_art_request(i - BIND_ART1);           // the left arts: slots 0-3
    else if (i >= BIND_ART5 && i <= BIND_ART8) party_art_request(i - BIND_ART5 + 5);  // the right arts: 5-8
    else if (i == BIND_TALENT) party_art_request(4);
    else if (i == BIND_PARTY_UP) party_switch_request(-1);
    else if (i == BIND_PARTY_DOWN) party_switch_request(1);
}

// Through the bindings (runtime/hle/bindings.c: g_bind_key / g_bind_key2), read on every key event, so a rebind
// applies at once.
static void recompute_keyboard(void) {
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (held_slot(i)) b |= 1ull << i;
    // T264 / T266: the middle button's stick click is a short pulse (rclick_pulse), never held, and never together
    // with ZL (keyboard or controller): ZL + R3 left the guest camera locked behind the player (yaw re-centred
    // every frame, only the pitch free).
    static XcdeStickClick mid_click;
    int zl = g_bind_key[BIND_ZL], zl_alt = g_bind_key2[BIND_ZL];
    int click = g_bind_key[BIND_RSTICK], click_alt = g_bind_key2[BIND_RSTICK];
    bool middle_is_click = click == BIND_MOUSE_MIDDLE || click_alt == BIND_MOUSE_MIDDLE;
    bool zl_held = held_key(zl) || held_key(zl_alt) || (pad_buttons >> BTN_ZL & 1);
    int edge = xcde_stick_click_edge(&mid_click, middle_is_click && held_key(BIND_MOUSE_MIDDLE), zl_held);
    if (edge > 0) rclick_until = SDL_GetTicks() + RCLICK_MS;
    else if (edge < 0) rclick_until = 0;
    bool alternate = (click != BIND_MOUSE_MIDDLE && held_key(click)) ||
                     (click_alt != BIND_MOUSE_MIDDLE && held_key(click_alt));
    b &= ~(1ull << BTN_RSTICK);  // (the middle button comes through rclick_pulse; the other key as a held click)
    if (alternate) b |= 1ull << BTN_RSTICK;
    delete_down = held_key(SDL_SCANCODE_DELETE);
    key_buttons = b;
    key_lx = (held_slot(BIND_LS_RIGHT) - held_slot(BIND_LS_LEFT)) * 32767;
    key_ly = (held_slot(BIND_LS_UP) - held_slot(BIND_LS_DOWN)) * 32767;
    key_rx = (held_slot(BIND_RS_RIGHT) - held_slot(BIND_RS_LEFT)) * 32767;
    key_ry = (held_slot(BIND_RS_UP) - held_slot(BIND_RS_DOWN)) * 32767;
    static bool was[BIND_KEY_COUNT];
    for (int i = BIND_ART1; i < BIND_KEY_COUNT; i++) {
        bool h = held_slot(i);
        if (h && !was[i]) action_press(i);
        was[i] = h;
    }
}

// [XCDE] Mouse camera (xcde.ini mouse_look): 1 with the right button held, 2 always (as a PC action RPG: the cursor is
// captured while the game window has the focus and no overlay menu is open - F1 / Alt+Tab free it, moving the mouse
// over the game takes it again). The mouse's motion is the right stick - the pixels moved since the game's last frame,
// scaled by mouse_sens (50: full tilt at 20 px a frame). The cursor is hidden and held in place meanwhile (SDL
// relative mode).
static _Atomic int32_t mouse_dx, mouse_dy;  // (accumulated, 1/16 px)
static SDL_Window *mouse_win;
static bool mouse_looking;
static _Atomic bool using_gamepad;
static _Atomic bool input_seen;

bool input_using_gamepad(void) {
    return atomic_load_explicit(&using_gamepad, memory_order_relaxed);
}

// [XCDE] GitHub #387: PADB_LABEL_A..Y, a face button by the letter printed on it: SDL's label for the open pad (A or
// Cross, B or Circle, X or Square, Y or Triangle), by position (south = A, as an Xbox pad) when SDL knows none. The
// rule RecompLauncher names a pressed button by (src-tauri/src/pads.rs button_name), so its bind_pads_ "A" means the
// same button here. Kept per open pad (note_family), read from any thread.
static _Atomic int8_t face_label[4] = {0, 1, 2, 3};  // SDL face button (south, east, west, north) -> label index
static void note_face_labels(void) {
    for (int b = 0; b < 4; b++) {
        int l = b;
        if (pad) switch (SDL_GetGamepadButtonLabel(pad, (SDL_GamepadButton)b)) {
            case SDL_GAMEPAD_BUTTON_LABEL_A: case SDL_GAMEPAD_BUTTON_LABEL_CROSS: l = 0; break;
            case SDL_GAMEPAD_BUTTON_LABEL_B: case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: l = 1; break;
            case SDL_GAMEPAD_BUTTON_LABEL_X: case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: l = 2; break;
            case SDL_GAMEPAD_BUTTON_LABEL_Y: case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: l = 3; break;
            default: break;
        }
        face_label[b] = (int8_t)l;
    }
}
int input_face_label_button(int i) {
    for (int b = 0; b < 4; b++) if (face_label[b] == i) return b;
    return i;
}

// The event was consumed by the menu, but SDL still reports the physical button held.
void input_consume_menu_back(uint32_t device) {
    if (!pad || SDL_GetGamepadID(pad) != device) return;
    atomic_store(&menu_back_held_device, device);
    uint64_t mapped = 0;
    for (int i = 0; i < BIND_PAD_COUNT; ++i)
        if (bind_pad_physical(g_bind_pad[i]) == SDL_GAMEPAD_BUTTON_EAST) mapped |= 1ull << i;
    atomic_fetch_and(&pad_buttons, ~mapped);
}

void input_cursor_event(const SDL_Event *e) {
    const SDL_JoystickID held = atomic_load(&menu_back_held_device);
    if (held && ((e->type == SDL_EVENT_GAMEPAD_BUTTON_UP &&
                  e->gbutton.which == held && e->gbutton.button == SDL_GAMEPAD_BUTTON_EAST) ||
                 (e->type == SDL_EVENT_GAMEPAD_REMOVED && e->gdevice.which == held)))
        atomic_store(&menu_back_held_device, 0);

    switch (e->type) {
    case SDL_EVENT_MOUSE_MOTION:
        if (!e->motion.xrel && !e->motion.yrel) return;
        // Ignore tiny accidental mouse sensor jitter while actively using a gamepad so prompts do not flicker.
        if (atomic_load_explicit(&using_gamepad, memory_order_relaxed) &&
            fabsf(e->motion.xrel) + fabsf(e->motion.yrel) < 4.0f) return;
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!e->wheel.x && !e->wheel.y) return;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_KEY_DOWN:
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (abs(e->gaxis.value) <= 8000) return;
        // Fall through: a deliberate stick movement also switches to gamepad.
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        atomic_store_explicit(&input_seen, true, memory_order_relaxed);
        atomic_store_explicit(&using_gamepad, true, memory_order_relaxed);
        cursor_set_hidden(true);
        return;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        cursor_set_hidden(false);
        return;
    default:
        return;
    }
    atomic_store_explicit(&input_seen, true, memory_order_relaxed);
    atomic_store_explicit(&using_gamepad, false, memory_order_relaxed);
    cursor_set_hidden(mouse_looking);
}
static void mouse_look_set(bool on) {
    if (on == mouse_looking) return;
    mouse_looking = on;
    if (mouse_win) SDL_SetWindowRelativeMouseMode(mouse_win, on);
    mouse_dx = mouse_dy = 0;
}
// The game's camera turns at a speed set by the right stick through a dead zone and a curve (measured, colony9 field,
// yaw per frame at a held stick: nothing up to ~15 %, then 19 % -> 4 % of the top speed, 25 % -> 7 %, 50 % -> 30 %,
// 75 % -> 63 %, 100 % -> 100 %; no inertia - it stops the frame the stick is let go). So the mouse is turned into the
// turn it asks for (pixels -> a fraction of the top speed, linear) and then into the stick value giving exactly that
// (the curve inverted), the dead zone skipped. Beyond the top speed the rest carries over to the next frames: a flick
// turns the camera by as much as the mouse moved, as in a PC game's mouse camera.
static const float k_curve_v[] = {0.15f, 0.1875f, 0.25f, 0.375f, 0.5f, 0.625f, 0.75f, 0.875f, 1.0f};
static const float k_curve_t[] = {0.0f, 0.0387f, 0.0733f, 0.1725f, 0.2966f, 0.4567f, 0.632f, 0.798f, 1.0f};
static float curve_inverse(float t) {  // turn (0..1 of the top speed) -> stick deflection (0..1)
    if (t <= 0) return 0;
    for (int i = 1; i < 9; i++)
        if (t <= k_curve_t[i]) return k_curve_v[i - 1] + (k_curve_v[i] - k_curve_v[i - 1]) * (t - k_curve_t[i - 1]) / (k_curve_t[i] - k_curve_t[i - 1]);
    return 1;
}
// The mouse's motion since the last call (pixels; 1/16 px units in), while the mouse camera is on. Tests:
// XCDE_MOUSE_TEST=<frame>:<dx px>,... adds a motion at that presented frame (the camera then counts as on).
static int mouse_test_n = -1;
static uint64_t mouse_test_f[16];
static int mouse_test_dx[16];
static bool mouse_take(uint64_t frame, float *dx, float *dy) {
    if (mouse_test_n < 0) {
        mouse_test_n = 0;
        for (const char *p = getenv("XCDE_MOUSE_TEST"); p && *p && mouse_test_n < 16;) {
            char *q;
            mouse_test_f[mouse_test_n] = strtoull(p, &q, 10);
            if (*q != ':') break;
            mouse_test_dx[mouse_test_n++] = (int)strtol(q + 1, &q, 10);
            p = *q == ',' ? q + 1 : q;
        }
    }
    int32_t x = atomic_exchange(&mouse_dx, 0), y = atomic_exchange(&mouse_dy, 0);
    for (int i = 0; i < mouse_test_n; i++) if (mouse_test_f[i] == frame) x += mouse_test_dx[i] * 16, mouse_test_f[i] = 0;
    *dx = x / 16.0f, *dy = y / 16.0f;
    return mouse_looking || mouse_test_n > 0;
}
// [XCDE] T236: the direct mouse camera (runtime/hle/party.c): the game's thread, in the field / battle with the player
// in control - the pixels it took. Elsewhere (menus, cutscenes) the mouse goes through the right stick (mouse_stick).
bool input_mouse_on(void) {
    if (mouse_test_n < 0) { float x, y; mouse_take(~0ull, &x, &y); atomic_fetch_add(&mouse_dx, (int32_t)(x * 16)), atomic_fetch_add(&mouse_dy, (int32_t)(y * 16)); }
    return g_mouse_look && (mouse_looking || mouse_test_n > 0) && SDL_GetTicks() >= cam_fallback_until &&
           SDL_GetTicks() >= rclick_until + CAM_FALLBACK_MS;  // (T267: not just after a camera reset)
}
bool input_mouse_take(uint64_t frame, float *dx, float *dy) {
    if (!g_mouse_look) return false;
    return mouse_take(frame, dx, dy);
}
// this game frame's camera from the mouse (the same values for every pad read of a frame)
static void mouse_stick(int32_t *rx, int32_t *ry) {
    extern uint64_t renderer_present_count(void);
    extern bool party_camera_direct(uint64_t frame);
    static uint64_t frame = ~0ull;
    static int32_t sx, sy;
    static float ax, ay;  // the turn asked for and not given yet (fractions of a frame's top speed)
    uint64_t f = renderer_present_count();
    if (party_camera_direct(f)) { sx = sy = 0, ax = ay = 0, frame = f; return; }  // (the mouse moved the camera itself)
    if (f != frame) {
        frame = f;
        float fdx, fdy;
        bool on = mouse_take(f, &fdx, &fdy);
        int32_t dx = (int32_t)(fdx * 16), dy = (int32_t)(fdy * 16);
        if (!on) ax = ay = 0;
        // mouse_sens 50: the top speed at 27 px a frame (~0.0025 rad a pixel)
        float k = (float)g_mouse_sens / 50 / (27 * 16);
        ax += dx * k, ay += -dy * k * (g_mouse_invert ? -1 : 1);
        float t = sqrtf(ax * ax + ay * ay);
        if (t > 10) ax *= 10 / t, ay *= 10 / t, t = 10;  // (at most ~10 frames' worth waiting)
        sx = sy = 0;
        if (t > 1e-6f) {
            float use = t < 1 ? t : 1, v = curve_inverse(use) * 32767 / t;  // (the stick along the asked direction)
            sx = (int32_t)lroundf(ax * v), sy = (int32_t)lroundf(ay * v);
            ax -= ax * use / t, ay -= ay * use / t;
        }
    }
    *rx += sx, *ry += sy;
}

// [XCDE] party mod: L2 is a modifier only while it is undecided. L2 + L1 / R1 within LT_DECIDE_MS is a party switch
// (L2, L1, R1 hidden from the game until L2 is let go); a lone tap reaches the game as a short press; a lone hold of
// LT_DECIDE_MS or more reaches the game as a hold (its camera menu: "Move Camera" needs L2 held - GitHub #70) and L1 /
// R1 then reach the game as usual until L2 is let go.
#define LT_DECIDE_MS 300
static _Atomic bool g_lt_combo;                 // (party mod) a switch was made while L2 was held
static _Atomic uint64_t lt_bits;                // the buttons L2 drives
static _Atomic uint64_t lt_down_at;             // (SDL ticks, ms) when the held L2 went down; 0: not held
static _Atomic uint64_t lt_pulse_until;         // (SDL ticks, ms) a lone tap's short press
static bool lt_passthrough(void) {              // a lone L2 held long enough: it belongs to the game
    uint64_t t = lt_down_at;
    return t && !g_lt_combo && SDL_GetTicks() - t >= LT_DECIDE_MS;
}
static uint64_t lt_pulse(void) { return SDL_GetTicks() < lt_pulse_until || lt_passthrough() ? lt_bits : 0; }

// Controller buttons (and the triggers as buttons) -> Switch buttons through g_bind_pad; the sticks stay the sticks.
static void stick_deadzone(int32_t *x, int32_t *y);  // (below)
static void recompute_pad(void) {
    uint32_t host = test_pad;
    if (pad && !host_test) {
        const bool block_back = atomic_load(&menu_back_held_device) == SDL_GetGamepadID(pad);
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if ((!block_back || i != SDL_GAMEPAD_BUTTON_EAST) &&
                SDL_GetGamepadButton(pad, (SDL_GamepadButton)i)) host |= 1u << i;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    }
    {   // [XCDE] party mod (L2 + L1 / R1, as Xenoblade 3; see LT_DECIDE_MS above). L2 itself always goes to the game
        // through lt_pulse(): as a short press after a lone tap, as a hold once a lone hold is decided.
        extern bool g_party_switch;
        static bool lt_was;
        bool lt = host >> PADB_LTRIGGER & 1;
        if (g_party_switch && !host_test) {
            uint64_t now = SDL_GetTicks();
            if (lt && !lt_was) {
                uint64_t pb = 0;
                for (int i = 0; i < BIND_PAD_COUNT; i++) if (g_bind_pad[i] == PADB_LTRIGGER) pb |= 1ull << i;
                lt_bits = pb;
                g_lt_combo = false;
                lt_down_at = now ? now : 1;
            }
            if (lt) {
                host &= ~(1u << PADB_LTRIGGER);
                if (!lt_passthrough()) host &= ~((1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) | (1u << SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER));
            }
            if (lt_was && !lt) {
                if (!g_lt_combo && now - lt_down_at < LT_DECIDE_MS) lt_pulse_until = now + 80;  // a lone tap
                lt_down_at = 0;
                g_lt_combo = false;
            }
        } else lt_down_at = 0;
        lt_was = lt;
    }
    // Keep the game’s Plus menu closed while the overlay shortcut is held.
    const uint32_t options_chord = (1u << SDL_GAMEPAD_BUTTON_START) | (1u << SDL_GAMEPAD_BUTTON_BACK);
    if (g_settings.menu_pad_combo && (host & options_chord) == options_chord)
        host &= ~options_chord;
    // Likewise L3 + R3, the HUD Scaling shortcut (runtime/ui/menu_vk.cpp menu_handle_event).
    const uint32_t hud_chord = (1u << SDL_GAMEPAD_BUTTON_LEFT_STICK) | (1u << SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    if ((host & hud_chord) == hud_chord) host &= ~hud_chord;
    for (int f = 0; f < 4; f++)  // [XCDE] GitHub #387: the face buttons by their letter too (PADB_LABEL_*)
        if (host >> f & 1) host |= 1u << (PADB_LABEL_A + face_label[f]);
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT && (host >> g_bind_pad[i] & 1)) b |= 1ull << i;
    pad_buttons = b;
    if (!pad || host_test) { pad_lx = test_lx, pad_ly = test_ly, pad_rx = pad_ry = 0; return; }
    int32_t lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), ly = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    int32_t rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), ry = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
    stick_deadzone(&lx, &ly);
    stick_deadzone(&rx, &ry);
    pad_lx = lx, pad_ly = ly, pad_rx = rx, pad_ry = ry;
}

// [XCDE] xcde.ini stick_deadzone: a worn stick that drifts reads as centred. Radial, and the travel past the dead zone
// is stretched back to the full range (no jump at its edge, the full tilt still reaches the maximum). 0: raw, as before.
static void stick_deadzone(int32_t *x, int32_t *y) {
    if (g_settings.stick_deadzone <= 0) return;
    float dz = g_settings.stick_deadzone * 327.67f, m = sqrtf((float)*x * *x + (float)*y * *y);
    if (m <= dz) { *x = *y = 0; return; }
    float k = m >= 32767.0f ? 32767.0f / m : (m - dz) * 32767.0f / ((32767.0f - dz) * m);
    *x = (int32_t)lrintf(*x * k);
    *y = (int32_t)lrintf(*y * k);
}

// Forget held keys (the menu took focus); the gamepad is re-read on its next event.
void input_reset(void) {
    memset(keys_down, 0, sizeof keys_down);
    memset(mouse_down, 0, sizeof mouse_down);
    mouse_look_set(false);
    rclick_until = 0;
    recompute_keyboard();
}

volatile int g_gpuprof_request;  // F12: GPU-profile the next frame ("[gpuprof]" in the log)
volatile int g_debug_frame_request;  // F9: dump the next frame's passes (build/pass_*.png) + draw log
volatile int g_hdr_raw_frame_request; // F9: one-shot HDR source/output .bin capture (when XCDE_DUMP_HDR_RAW=1)

// Events a test pushes (LARECOMP_HOST_INPUT type: / sdlkey: / sdlpad:) carry this device id: they go the whole way, menu first.
#define TEST_DEVICE 0x7E57u
static bool test_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: return e->key.which == TEST_DEVICE;
    case SDL_EVENT_TEXT_INPUT: return e->text.windowID == TEST_DEVICE;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: return e->gbutton.which == TEST_DEVICE;
    default: return false;
    }
}

// Scripted test runs ignore the user's own input (a key or stick touched while a test drives Link spoils it):
// LARECOMP_NO_USER_INPUT=1, on by default whenever LARECOMP_INPUT / LARECOMP_DOORJUMP_TEST / LARECOMP_PLACE is set
// (or LARECOMP_HOST_INPUT / LARECOMP_BIND_TEST; LARECOMP_NO_USER_INPUT=0 lets it through again).
bool input_user_blocked(const SDL_Event *e) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        on = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_DOORJUMP_TEST") || getenv("LARECOMP_PLACE") ||
                                 getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (on) LOG("[input] scripted run: keyboard, mouse and controllers ignored\n");
    }
    if (!on) return false;
    if (test_event(e)) return false;  // (LARECOMP_HOST_INPUT type: / sdlkey: / sdlpad: - the test's own presses)
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_JOYSTICK_ADDED: case SDL_EVENT_JOYSTICK_AXIS_MOTION:
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN: case SDL_EVENT_JOYSTICK_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

// Controller family for the button prompts (runtime/nvn/texpatch.c): 0 Nintendo / other / none, 1 Xbox, 2 PlayStation.
// LARECOMP_PAD_TYPE=xbox|playstation|nintendo pretends one is attached (tests).
static _Atomic int pad_family;
static void note_family(void) {
    int f = 0;
    if (pad) switch (SDL_GetGamepadType(pad)) {
        case SDL_GAMEPAD_TYPE_XBOX360: case SDL_GAMEPAD_TYPE_XBOXONE: f = 1; break;
        case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5: f = 2; break;
        default: break;
    }
    if (f != pad_family) LOG("[input] button prompts: %s controller\n", f == 1 ? "Xbox" : f == 2 ? "PlayStation" : "Nintendo / other");
    pad_family = f;
    note_face_labels();
}
int input_pad_family(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("LARECOMP_PAD_TYPE");
        env = !e ? -1 : !strcmp(e, "xbox") ? 1 : !strcmp(e, "playstation") || !strcmp(e, "ps") ? 2 : 0;
    }
    if (env >= 0) return env;
    int f = pad_family;
    if (!f && !pad) {
        const char *rp = getenv("RECOMPLAUNCHER_PAD");
        if (rp) f = !strcmp(rp, "xbox") ? 1 : !strcmp(rp, "playstation") ? 2 : 0;
    }
    return f;
}

// [XCDE][RUMBLE] GitHub: controller vibration. nn::hid's vibration path reaches the hid service
// (runtime/services/hid_set.c, cmds 201+), which hands the VibrationValue amplitudes here; the thread
// that owns the SDL gamepad (renderer's event loop, device.c ui_run every <= 16 ms) applies them. The
// HLE'd InitializeVibrationDevice / GetVibrationDeviceHandles / GetVibrationDeviceInfo stay above.
static _Atomic uint32_t rumble_low, rumble_high;  // SDL frequencies, 0..65535
static _Atomic uint64_t rumble_t_low, rumble_t_high;  // last offer per band: a band the sender stops
                                                      // updating must stop rattling (GitHub #24 feedback)
static _Atomic uint32_t rumble_seq;
void input_rumble_offer(float low, float high) {
    low = fmaxf(0.0f, fminf(low, 1.0f));
    high = fmaxf(0.0f, fminf(high, 1.0f));
    atomic_store(&rumble_low, (uint32_t)(low * 65535.0f + 0.5f));
    atomic_store(&rumble_high, (uint32_t)(high * 65535.0f + 0.5f));
    uint64_t now = SDL_GetTicksNS();
    atomic_store(&rumble_t_low, now);
    atomic_store(&rumble_t_high, now);
    atomic_fetch_add(&rumble_seq, 1);
}
void input_rumble_offer_channel(int right, float amplitude) {
    amplitude = fmaxf(0.0f, fminf(amplitude, 1.0f));
    atomic_store(right ? &rumble_high : &rumble_low, (uint32_t)(amplitude * 65535.0f + 0.5f));
    atomic_store(right ? &rumble_t_high : &rumble_t_low, SDL_GetTicksNS());
    atomic_fetch_add(&rumble_seq, 1);
}
void input_rumble_apply(void) {
    static uint32_t seen;
    uint32_t s = atomic_load(&rumble_seq);
    if (s == seen || !g_settings.input_rumble || !pad) return;
    seen = s;
    uint32_t l = atomic_load(&rumble_low), h = atomic_load(&rumble_high);
    // [XCDE] GitHub #24 feedback ("se queda el mando vibrando infinitamente"): the game drives one handle
    // and keeps spamming its zero keep-alive, so a band whose sender stopped re-sending kept its last
    // amplitude and was re-armed forever. A band not offered for 100 ms is stale: treat it as off.
    uint64_t now = SDL_GetTicksNS();
    if (now - atomic_load(&rumble_t_low) > 100000000ull) l = 0;
    if (now - atomic_load(&rumble_t_high) > 100000000ull) h = 0;
    // The game re-sends its vibration value about every frame while a shake runs, so a short envelope
    // keeps the pad alive and cannot leave it buzzing when a sender stops without a zero packet.
    if (l || h) SDL_RumbleGamepad(pad, (Uint16)l, (Uint16)h, 200);
}

void input_handle_event(const SDL_Event *e) {
    static bool scanned;  // pads present at startup: their ADDED event may have gone to the start screen's loop
    if (!scanned) {
        scanned = true;
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        if (n > 0 && !pad) {
            pad = SDL_OpenGamepad(ids[0]);
            LOG("[input] gamepad: %s\n", SDL_GetGamepadName(pad));
            note_family();
            if (pad && !atomic_load_explicit(&input_seen, memory_order_relaxed))
                atomic_store_explicit(&using_gamepad, true, memory_order_relaxed);
        }
        SDL_free(ids);
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F9 && !e->key.repeat) {
            g_debug_frame_request = 1;
            g_hdr_raw_frame_request = 1;
        }
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F12 && !e->key.repeat) g_gpuprof_request = 1;
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // [HUNT] modo caceria de shaders (exec.c): F5 parar, F6 / F7 anterior / siguiente (Shift: 10), F8 guardar
            extern volatile int g_hunt_step, g_hunt_save, g_hunt_reset;
            int hs = (e->key.mod & SDL_KMOD_SHIFT) ? 10 : 1;
            if (e->key.scancode == SDL_SCANCODE_F7) g_hunt_step += hs;
            else if (e->key.scancode == SDL_SCANCODE_F6) g_hunt_step -= hs;
            else if (e->key.scancode == SDL_SCANCODE_F8) g_hunt_save = 1;
            else if (e->key.scancode == SDL_SCANCODE_F5) g_hunt_reset = 1;
        }
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F10 && !e->key.repeat) {  // [XCDE] T224 recorder
            extern void vk_rec_toggle(void);
            vk_rec_toggle();
        }
        if (e->type == SDL_EVENT_KEY_DOWN && g_settings.hotkey_party != XCDE_KEY_NONE &&
            (int)e->key.scancode == g_settings.hotkey_party && !e->key.repeat) {  // [XCDE] party mod
            extern void party_switch_request(int step);
            party_switch_request(1);
        }
        if (e->type == SDL_EVENT_KEY_DOWN && g_settings.hotkey_screenshot != XCDE_KEY_NONE &&
            (int)e->key.scancode == g_settings.hotkey_screenshot && !e->key.repeat) {  // [XCDE] user screenshot hotkey
            extern void vk_request_user_screenshot(void);
            vk_request_user_screenshot();
        }
        if (e->type == SDL_EVENT_KEY_DOWN && g_settings.hotkey_hud != XCDE_KEY_NONE &&
            (int)e->key.scancode == g_settings.hotkey_hud && !e->key.repeat) {  // [XCDE] HUD visibility toggle
            extern void menu_toast(const char *msg);
            g_settings.hide_hud = !g_settings.hide_hud;
            char msg[96];
            const char *k = xcde_ui_text(g_settings.ui_lang, xcde_hotkey_label(g_settings.hotkey_hud, XCDE_KEY_F4));
            snprintf(msg, sizeof msg, g_settings.hide_hud
                ? (xcde_ui_text(g_settings.ui_lang, "HUD hidden (%s to restore)"))
                : (xcde_ui_text(g_settings.ui_lang, "HUD visible")), k);
            menu_toast(msg);
        }
        if (e->type == SDL_EVENT_KEY_DOWN && textswap_is_active() && g_settings.hotkey_textswap != XCDE_KEY_NONE &&
            (int)e->key.scancode == g_settings.hotkey_textswap && !e->key.repeat) {  // [XCDE] live text-language swap
            extern void menu_toast(const char *msg);  // (ui/menu.h; local extern, as in device.c)
            const bool swapped = textswap_toggle();
            if (g_settings.textswap_notify) {  // [XCDE] swap toast is opt-out (textswap_notify = 0)
                char msg[128];
                const char *name = swapped ? textswap_target_name() : settings_language_name();
                snprintf(msg, sizeof msg, xcde_ui_text(g_settings.ui_lang,
                    swapped ? "Text language swapped to %s" : "Text language restored (%s)"), name);
                menu_toast(msg);
            }
        }
        if (e->key.scancode < SDL_SCANCODE_COUNT) keys_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        recompute_keyboard();
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:  // [XCDE] mouse: buttons bind like keys
        mouse_win = SDL_GetWindowFromID(e->button.windowID);
        if (e->button.button < 8) mouse_down[e->button.button] = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (e->button.button == SDL_BUTTON_RIGHT && g_mouse_look == 1) mouse_look_set(e->type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        if (g_mouse_look == 2 && !mouse_looking) mouse_look_set(true);
        recompute_keyboard();
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (e->wheel.y) {
            int up = (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y) > 0;
            wheel_until[!up] = SDL_GetTicks() + WHEEL_MS;
            for (int i = BIND_ART1; i < BIND_KEY_COUNT; i++)  // (actions: one per notch)
                if (g_bind_key[i] == (up ? BIND_WHEEL_UP : BIND_WHEEL_DOWN) || g_bind_key2[i] == (up ? BIND_WHEEL_UP : BIND_WHEEL_DOWN)) action_press(i);
            if (wheel_zoom_mode() && !wheel_is_bound()) {
                zoom_dir = (up ? 1 : -1) * (wheel_zoom_mode() < 0 ? -1 : 1);
                zoom_until = SDL_GetTicks() + ZOOM_MS;
            }
            recompute_keyboard();
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (mouse_looking) mouse_dx += (int32_t)(e->motion.xrel * 16), mouse_dy += (int32_t)(e->motion.yrel * 16);
        else if (g_mouse_look == 2) {  // (always: taken back once the mouse moves over the focused game window)
            mouse_win = SDL_GetWindowFromID(e->motion.windowID);
            if (mouse_win && (SDL_GetWindowFlags(mouse_win) & SDL_WINDOW_INPUT_FOCUS)) mouse_look_set(true);
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        memset(mouse_down, 0, sizeof mouse_down);
        mouse_look_set(false);
        recompute_keyboard();
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!pad) { pad = SDL_OpenGamepad(e->gdevice.which); LOG("[input] gamepad: %s\n", SDL_GetGamepadName(pad)); note_family(); }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (pad && SDL_GetGamepadID(pad) == e->gdevice.which) {
            SDL_CloseGamepad(pad);
            pad = NULL;
            note_family();
            atomic_store_explicit(&using_gamepad, false, memory_order_relaxed);
        }
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        recompute_pad();
        // [XCDE] party mod, as Xenoblade 3: hold L2 and press L1 / R1 = the member above / below. (recompute_pad hides L1 /
        // R1 from the game while L2 is held, so the target doesn't change too.)
        // Not once a lone L2 hold went to the game (lt_passthrough): then L1 / R1 are the game's.
        if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && pad &&
            (e->gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) &&
            SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000 && !lt_passthrough()) {
            extern void party_switch_request(int step);
            party_switch_request(e->gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER ? -1 : 1);
            g_lt_combo = true;
        }
        break;
    }
}

// Scripted input for testing: LARECOMP_INPUT="frame:BUTTON:frames,..." (BUTTON = A,B,X,Y,L,R,ZL,ZR,PLUS,
// MINUS,LEFT,UP,RIGHT,DOWN, or STICK_UP/DOWN/LEFT/RIGHT, RSTICK_UP/DOWN/LEFT/RIGHT, STICK_<degrees>: full tilt at
// that angle, 0 = right, 90 = up).
static _Atomic uint64_t script_buttons;
static _Atomic int32_t script_lx, script_ly, script_rx, script_ry;

// Tests of the bindings, through them like a real player:
// LARECOMP_HOST_INPUT="frame:key:<SDL key name>:frames,frame:pad:<button>:frames,..." holds a host key / controller
//   button (names as in larecomp.ini's bind_* lines: "Z", "Keypad 0", "south", "ltrigger"...);
//   "frame:lstick:<x>/<y>:frames" holds the controller's left stick there (raw SDL units, y up: a drifting stick).
// "frame:type:<text>" types <text> as real key events (down, text, up per character), through the overlay menu / name
//   entry first like a player's typing; "{Escape}" (any SDL key name) presses that key. No ',' or ':' in <text>.
// "frame:sdlpad:<button>:frames" / "frame:sdlkey:<key>:frames" hold a controller button / key as real events (down
//   at frame, up `frames` later): they reach menus and the on-screen keyboard first, as a player's would.
// "frame:shot:<name>" saves the window (game + menus) to build/<name>.png.
// LARECOMP_BIND_TEST="frame:pad|key:<input>:<host>,..." starts a rebind capture of <input> (bind_* name: a, zl,
//   ls_up...) at that frame (the Controls tab shows it waiting) and presses <host> 90 frames later ("esc" cancels,
//   "wait" lets it time out); "frame:reset:pad|key" resets to the defaults.
static void push_key(SDL_Scancode sc, SDL_Keymod mod, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.which = TEST_DEVICE, e.key.scancode = sc, e.key.mod = mod, e.key.down = down;
    e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
    SDL_PushEvent(&e);
}
static void test_push(uint64_t frame, unsigned long start, unsigned long len, const char *dev, const char *arg) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    if (!strcmp(dev, "sdlkey")) {
        if (frame == start || frame == start + len) push_key(SDL_GetScancodeFromName(arg), SDL_KMOD_NONE, frame == start);
        return;
    }
    if (!strcmp(dev, "sdlpad")) {
        int b = bind_pad_from_name(arg);
        if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || (frame != start && frame != start + len)) return;
        e.type = frame == start ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
        e.gbutton.which = TEST_DEVICE, e.gbutton.button = (Uint8)b, e.gbutton.down = frame == start;
        SDL_PushEvent(&e);
        return;
    }
    if (frame != start) return;
    LOG("[input] test: typing \"%s\"\n", arg);
    static char ascii[128][2];  // (a text event keeps a pointer to its text: these live on)
    for (const char *p = arg; *p; p++) {
        if (*p == '{' && strchr(p, '}')) {  // a named key
            char nm[32];
            size_t n = (size_t)(strchr(p, '}') - p - 1);
            snprintf(nm, sizeof nm, "%.*s", (int)(n < sizeof nm ? n : sizeof nm - 1), p + 1);
            SDL_Scancode sc = SDL_GetScancodeFromName(nm);
            push_key(sc, SDL_KMOD_NONE, true), push_key(sc, SDL_KMOD_NONE, false);
            p += n + 1;
            continue;
        }
        SDL_Keymod mod = SDL_KMOD_NONE;
        SDL_Scancode sc = SDL_GetScancodeFromKey((SDL_Keycode)tolower((unsigned char)*p), &mod);
        if (isupper((unsigned char)*p)) mod |= SDL_KMOD_LSHIFT;
        push_key(sc, mod, true);
        int c = *p & 0x7f;
        ascii[c][0] = (char)c;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_TEXT_INPUT, e.text.windowID = TEST_DEVICE, e.text.text = ascii[c];
        SDL_PushEvent(&e);
        push_key(sc, mod, false);
    }
}

static void host_test_frame(uint64_t frame) {
    static const char *hspec, *bspec;
    static int init;
    if (!init) { init = 1; hspec = getenv("LARECOMP_HOST_INPUT"); bspec = getenv("LARECOMP_BIND_TEST"); host_test = hspec; }
    char buf[2048];
    if (hspec) {
        uint8_t keys[SDL_SCANCODE_COUNT] = {0};
        uint32_t padm = 0;
        int32_t sx = 0, sy = 0;
        snprintf(buf, sizeof buf, "%s", hspec);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0, len = 10;
            char dev[8] = "", name[400] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%399[^:]:%lu", &start, dev, name, &len) < 3) continue;
            if (!strcmp(dev, "type") || !strcmp(dev, "sdlpad") || !strcmp(dev, "sdlkey") || !strcmp(dev, "shot")) {
                test_push(frame, start, len, dev, name);
                continue;
            }
            if (frame < start || frame >= start + len) continue;
            if (!strcmp(dev, "key")) { SDL_Scancode sc = SDL_GetScancodeFromName(name); if (sc) keys[sc] = 1; }
            else if (!strcmp(dev, "lstick")) sscanf(name, "%d/%d", &sx, &sy);
            else { int h = bind_pad_from_name(name); if (h >= 0) padm |= 1u << h; }
        }
        bool kch = memcmp(keys, test_keys, sizeof keys) != 0, pch = padm != test_pad || sx != test_lx || sy != test_ly;
        memcpy(test_keys, keys, sizeof keys);
        test_pad = padm;
        test_lx = sx, test_ly = sy;
        if (kch) recompute_keyboard();
        if (pch) recompute_pad();
    }
    if (bspec) {
        snprintf(buf, sizeof buf, "%s", bspec);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0;
            char dev[8] = "", in[16] = "", host[40] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%15[a-z_]:%39[^:]", &start, dev, in, host) < 3) continue;
            if (!strcmp(dev, "reset")) { if (frame == start) bind_reset(!strcmp(in, "key") ? BIND_DEV_KEY : BIND_DEV_PAD); continue; }
            int d = !strcmp(dev, "key") ? BIND_DEV_KEY : BIND_DEV_PAD;
            if (frame == start) {
                LOG("[input] test: capture %s %s\n", dev, in);
                bind_capture_begin(d, bind_slot_from_name(in));
            }
            if (frame == start + 90 && strcmp(host, "wait")) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                if (!strcmp(host, "esc") || d == BIND_DEV_KEY) {
                    e.type = SDL_EVENT_KEY_DOWN;
                    e.key.scancode = !strcmp(host, "esc") ? SDL_SCANCODE_ESCAPE : SDL_GetScancodeFromName(host);
                } else {
                    int h = bind_pad_from_name(host);
                    if (h >= PADB_LTRIGGER) {
                        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
                        e.gaxis.axis = h == PADB_LTRIGGER ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                        e.gaxis.value = 32767;
                    } else {
                        e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                        e.gbutton.button = (Uint8)h;
                    }
                }
                bind_capture_event(&e);
            }
        }
    }
}

static uint64_t g_pad_obj;
volatile int g_inject_plus;  // frames to hold Plus for the game (movie.c: A/B skip the opening on rando seeds)
RT_ON_RESET(input_reboot_reset) { g_pad_obj = 0; g_inject_plus = 0; }  // (reboot: the controller object was guest memory)
void input_frame(uint64_t frame) {
    if (g_pad_obj && getenv("LARECOMP_DUMP_PAD") && frame % 600 == 0) {
        const uint8_t *m = (const uint8_t *)(uintptr_t)(g_pad_obj - 0x98);
        LOG("[pad] mgr %llx 4e0=%u 4e4=%u 4e8=%u 548=%#x 54c..=%02x %02x %02x 56c=%02x\n", g_pad_obj - 0x98,
            *(uint32_t *)(m + 0x4e0), *(uint32_t *)(m + 0x4e4), *(uint32_t *)(m + 0x4e8), *(uint32_t *)(m + 0x548),
            m[0x54c], m[0x54d], m[0x54e], m[0x56c]);
        for (int i = 0; i < 9; i++) {
            const uint8_t *o = m + 0x98 + 0x48 * i;
            uint64_t player = *(uint64_t *)(m + 0x10 * i);
            LOG("[pad]  ctl%d id %#x style %#x btn %#x conn %d %d | player %llx [8]=%u\n", i, *(uint32_t *)(o + 8),
                *(uint32_t *)(o + 0xc), *(uint32_t *)(o + 0x14), o[0x44], o[0x45], player,
                player ? *(uint32_t *)(uintptr_t)(player + 8) : 0);
        }
    }
    extern void watch_arm(void);
    watch_arm();
    host_test_frame(frame);
    const char *spec = getenv("LARECOMP_INPUT");
    if (!spec) return;
    static const char *const names[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS",
                                        "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    uint64_t b = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    static char buf[16384];  // (long scripted sessions: the perf walk is ~4 KB)
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        unsigned long start = 0, len = 10;
        char name[32] = "";
        if (sscanf(tok, "%lu:%31[A-Z_0-9]:%lu", &start, name, &len) < 2) continue;
        if (frame < start || frame >= start + len) continue;
        if (!strcmp(name, "STICK_UP")) ly = 32767;
        else if (!strcmp(name, "STICK_DOWN")) ly = -32767;
        else if (!strcmp(name, "STICK_LEFT")) lx = -32767;
        else if (!strcmp(name, "STICK_RIGHT")) lx = 32767;
        else if (!strcmp(name, "RSTICK_UP")) ry = 32767;
        else if (!strcmp(name, "RSTICK_DOWN")) ry = -32767;
        else if (!strcmp(name, "RSTICK_LEFT")) rx = -32767;
        else if (!strcmp(name, "RSTICK_RIGHT")) rx = 32767;
        else if (!strncmp(name, "STICK_", 6) && name[6] >= '0' && name[6] <= '9') {
            double r = atoi(name + 6) * 3.14159265358979 / 180;
            lx = (int32_t)lround(cos(r) * 32767), ly = (int32_t)lround(sin(r) * 32767);
        }
        for (int i = 0; i < 16; i++) if (!strcmp(name, names[i])) b |= 1ull << i;
    }
    script_buttons = b;
    script_lx = lx;
    script_ly = ly;
    script_rx = rx;
    script_ry = ry;
}

// Buttons held right now (keyboard, gamepad, test script), independent of whether the game polls (movies).
// [XCDE] the Switch buttons a wheel notch is pressing right now (it has no release event)
static uint64_t wheel_buttons(void) {
    uint64_t b = 0, now = SDL_GetTicks();
    if (now >= wheel_until[0] && now >= wheel_until[1]) return 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        for (int w = 0; w < 2; w++)
            if (now < wheel_until[w] && (g_bind_key[i] == BIND_WHEEL_UP + w || g_bind_key2[i] == BIND_WHEEL_UP + w)) b |= 1ull << i;
    return b;
}

// Del is local to the save list. A normal keyboard binding for Y must
// never delete a save when the footer asks for the Delete key.
bool input_save_delete_down(void) {
    return delete_down || ((pad_buttons | script_buttons) & (1ull << BIND_Y));
}

// Use the configured D-pad and horizontal left-stick bindings, including
// keyboard and scripted input. A diagonal vertical move takes priority.
int input_save_history_direction(void) {
    uint64_t buttons = key_buttons | pad_buttons | script_buttons;
    int x = key_lx + pad_lx + script_lx, y = key_ly + pad_ly + script_ly;
    if ((buttons & ((1ull << BIND_UP) | (1ull << BIND_DOWN))) || abs(y) > 16000) return 0;
    bool left = (buttons & (1ull << BIND_LEFT)) || x < -16000;
    bool right = (buttons & (1ull << BIND_RIGHT)) || x > 16000;
    return right - left;
}

uint64_t input_buttons_now(void) { return (key_buttons | pad_buttons | lt_pulse() | wheel_buttons() | rclick_pulse()) | script_buttons; }

static int32_t clamp_axis(int32_t v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : v; }

// NpadFullKeyState / NpadHandheldState / NpadJoy*State share this layout (0x28 bytes):
// {int64 sampling, u64 buttons, AnalogStick L {x,y}, AnalogStick R {x,y}, u32 attributes}
static void fill_state(Cpu *c) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[1];
    memset(s, 0, 0x28);
    *(int64_t *)s = ++sampling;
    static int nlog;
    if (nlog < 6 && (sampling % 600) == 1) { nlog++; LOG("[input] GetNpadState id %#x lr %llx\n", id, c->x[30]); }
    if (id != 0) return;  // docked: only player 1 (FullKey); Handheld stays disconnected
    {   // [XCDE] party mod (runtime/hle/party.c): a requested switch of the controlled character, on the game's thread
        extern void party_game_tick(Cpu *c, uint64_t frame);
        extern uint64_t renderer_present_count(void);
        party_game_tick(c, renderer_present_count());
    }
    extern uint64_t g_watch_lo, g_watch_hi;
    if (id == 0 && !g_pad_obj) g_pad_obj = c->x[1] - 8;
    if (id == 0 && !g_watch_lo && getenv("LARECOMP_WATCH_PAD")) {
        unsigned lo = 0x98 + 0x10, hi = 0x98 + 0x48;  // offsets from the controller manager
        sscanf(getenv("LARECOMP_WATCH_PAD"), "%x,%x", &lo, &hi);
        g_watch_lo = c->x[1] - 8 - 0x98 + lo;
        g_watch_hi = c->x[1] - 8 - 0x98 + hi;
        LOG("[input] watching controller object %llx\n", c->x[1] - 8);
    }
    uint64_t b = key_buttons | pad_buttons | lt_pulse() | wheel_buttons() | rclick_pulse() | script_buttons;
    {   // injected Plus: held for ~10 presented frames (the game polls several times per frame)
        extern uint64_t renderer_present_count(void);
        static uint64_t until;
        if (g_inject_plus > 0) { until = renderer_present_count() + 10; g_inject_plus = 0; }
        if (renderer_present_count() < until) b |= 1ull << BTN_PLUS;
    }
    int32_t lx = clamp_axis(key_lx + pad_lx + script_lx), ly = clamp_axis(key_ly + pad_ly + script_ly);
    int32_t mrx = 0, mry = 0;
    mouse_stick(&mrx, &mry);  // [XCDE] mouse camera
    if (SDL_GetTicks() < zoom_until) b |= 1ull << BTN_ZL, mry += zoom_dir * 32767;  // [XCDE] T267: wheel zoom
    int32_t rx = clamp_axis(key_rx + pad_rx + mrx + script_rx), ry = clamp_axis(key_ry + pad_ry + mry + script_ry);
    // stick directions also appear as buttons (bits 16-23)
    if (lx < -16000) b |= 1ull << 16;
    if (ly > 16000) b |= 1ull << 17;
    if (lx > 16000) b |= 1ull << 18;
    if (ly < -16000) b |= 1ull << 19;
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    { extern uint64_t renderer_present_count(void); diag_input(renderer_present_count(), &b, &lx, &ly, &rx, &ry); }  // [XCDE] T029
    {   // [XCDE] GitHub #375: customizable Left/Right D-pad bindings during exploration (before battle art macros)
        extern void xcde_dpad_shortcut_edge(uint64_t buttons, uint64_t frame);
        extern uint64_t renderer_present_count(void);
        xcde_dpad_shortcut_edge(b, renderer_present_count());
    }
    if (getenv("XCDE_MOUSE_TEST")) rx = clamp_axis(rx + mrx), ry = clamp_axis(ry + mry);  // (tests: the mouse on top of a replay)
    {   // (tests: XCDE_RX_RAW=<frame>:<value>:<frames>,... - the right stick's x set to <value>, unclamped)
        static int n = -1;
        static uint64_t f0[8], nf[8];
        static int32_t val[8];
        if (n < 0) {
            n = 0;
            for (const char *p = getenv("XCDE_RX_RAW"); p && *p && n < 8;) {
                char *q;
                f0[n] = strtoull(p, &q, 10);
                val[n] = (int32_t)strtol(q + 1, &q, 10);
                nf[n++] = strtoull(q + 1, &q, 10);
                p = *q == ',' ? q + 1 : q;
            }
        }
        extern uint64_t renderer_present_count(void);
        uint64_t fr = renderer_present_count();
        for (int i = 0; i < n; i++) if (fr >= f0[i] && fr < f0[i] + nf[i]) rx = val[i];
    }
    extern uint64_t party_macro_buttons(void);  // [XCDE] arts hotkeys (runtime/hle/party.c): its d-pad / A presses (after a replay too)
    b |= party_macro_buttons();
    *(uint64_t *)(s + 8) = b;
    static uint64_t last_b;
    if (b != last_b && getenv("LARECOMP_INPUT")) LOG("[input] id %#x buttons %#llx (sampling %lld, lr %llx)\n", id, (unsigned long long)b, (long long)sampling, c->x[30]);
    last_b = b;
    *(int32_t *)(s + 16) = lx;
    *(int32_t *)(s + 20) = ly;
    *(int32_t *)(s + 24) = rx;
    *(int32_t *)(s + 28) = ry;
    *(uint32_t *)(s + 32) = 1;  // IsConnected
}

HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_state_fullkey) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_state_dual) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_state_left) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_state_handheld) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_state_right) { fill_state(c); }

// FullKey for player 1 only (we report docked mode, where Handheld is unavailable)
HLE_FUNC("_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    static int nlog;
    if (nlog++ < 4) LOG("[input] GetNpadStyleSet id %#x\n", id);
    c->x[0] = id == 0 ? 1 : 0;  // docked: no handheld controller
}

// BindNpadStyleSetUpdateEvent(id, SystemEventType*, clear mode): signaled once so the game sees a
// controller connected.
#include "../kernel.h"
HLE_FUNC("_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS_2os15SystemEventTypeENS3_14EventClearModeE", hid_bind_style_event) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    uint64_t clear_mode = c->x[2];
    c->x[0] = c->x[1];
    c->x[1] = r;
    c->x[2] = 0;
    c->x[3] = clear_mode;
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
    LOG("[input] style set update event bound\n");
}

// Vibration devices: accepted but inert (the SDK's vibration node graph stays recompiled).
// [XCDE][RUMBLE] GitHub: now instrumented — whether the game even starts the vibration pipeline.
HLE_FUNC("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", hid_init_vibration) {
    static int nlog;
    if (nlog++ < 4) LOG("[vib] InitializeVibrationDevice handle %#x\n", *(uint32_t *)(uintptr_t)c->x[0]);
    c->x[0] = RES_OK;  // Result: SDK's own wrapper caches it; garbage broke the internal vibration state machine
}
HLE_FUNC("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_vibration_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int n = (int)c->x[1] < 2 ? (int)c->x[1] : 2;
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2];
    static int nlog;
    if (nlog++ < 4) LOG("[vib] GetVibrationDeviceHandles n=%d id=%#x styles=%#x\n", n, id, (uint32_t)c->x[3]);
    for (int i = 0; i < n; i++) out[i] = (id & 0xFF) << 8 | (uint32_t)i | 0x03000000u;  // type, player, position
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", hid_vibration_info) {
    uint32_t *info = (uint32_t *)(uintptr_t)c->x[0];
    uint32_t h = *(uint32_t *)(uintptr_t)c->x[1];
    static int nlog;
    if (nlog++ < 4) LOG("[vib] GetVibrationDeviceInfo handle %#x\n", h);
    info[0] = 1;        // VibrationDeviceType_LinearResonantActuator
    info[1] = h & 1;    // position: left / right
    c->x[0] = RES_OK;   // Result
}

