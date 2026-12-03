// Control remapping: tables runtime/hle/input.c reads on every input event (so a change applies at once), the
// capture used by the "click a binding, then press" UI, and their larecomp.ini lines. See runtime/input_bind.h.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../input_bind.h"
#include "../key_names.h"

_Static_assert(PADB_LTRIGGER == SDL_GAMEPAD_BUTTON_COUNT, "trigger pseudo-buttons follow SDL's buttons");

// Defaults: Nintendo layout by position (east = A, south = B, north = X, west = Y), triggers = ZL / ZR;
// [XCDE] keyboard + mouse as an MMO: WASD move, the mouse (right button held) or numpad 8/5/4/6 the camera, F / Enter
// = A (talk, use), Space / Backspace = B (jump, back), I = X (menu), M = Y (map), Esc = Plus, J = Minus, Q / E (Tab) =
// L / R (targets), C / V = ZL / ZR, arrows (R / G up / down) the d-pad, 1-8 the arts, T the talent art, Z / X the party
// member above / below, Left Shift / middle button the stick clicks.
#define DEF_PAD { \
    SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST, \
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, \
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PADB_LTRIGGER, PADB_RTRIGGER, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK, \
    SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN}
#define DEF_KEY { \
    SDL_SCANCODE_F, SDL_SCANCODE_SPACE, SDL_SCANCODE_I, SDL_SCANCODE_M, SDL_SCANCODE_LSHIFT, BIND_MOUSE_MIDDLE, \
    SDL_SCANCODE_Q, SDL_SCANCODE_E, SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_J, \
    SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN, \
    SDL_SCANCODE_W, SDL_SCANCODE_S, SDL_SCANCODE_A, SDL_SCANCODE_D, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_5, \
    SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_6, \
    SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_5, SDL_SCANCODE_6, SDL_SCANCODE_7, \
    SDL_SCANCODE_8, SDL_SCANCODE_T, SDL_SCANCODE_Z, SDL_SCANCODE_X}
#define DEF_KEY2 { \
    SDL_SCANCODE_RETURN, SDL_SCANCODE_BACKSPACE, 0, 0, 0, SDL_SCANCODE_KP_0, 0, SDL_SCANCODE_TAB, 0, 0, 0, 0, \
    0, SDL_SCANCODE_R, 0, SDL_SCANCODE_G}
static const int16_t k_def_pad[BIND_PAD_COUNT] = DEF_PAD, k_def_key[BIND_KEY_COUNT] = DEF_KEY, k_def_key2[BIND_KEY_COUNT] = DEF_KEY2;
int16_t g_bind_pad[BIND_PAD_COUNT] = DEF_PAD, g_bind_key[BIND_KEY_COUNT] = DEF_KEY, g_bind_key2[BIND_KEY_COUNT] = DEF_KEY2;
int g_mouse_look = 1, g_mouse_sens = 50;
bool g_mouse_invert;

static const char *const k_ini[BIND_KEY_COUNT] = {
    "a", "b", "x", "y", "lstick", "rstick", "l", "r", "zl", "zr", "plus", "minus", "left", "up", "right", "down",
    "ls_up", "ls_down", "ls_left", "ls_right", "rs_up", "rs_down", "rs_left", "rs_right",
    "art1", "art2", "art3", "art4", "art5", "art6", "art7", "art8", "talent", "party_up", "party_down",
};
static const char *const k_names[BIND_KEY_COUNT] = {
    "A", "B", "X", "Y", "Left stick press", "Right stick press", "L", "R", "ZL", "ZR", "Plus", "Minus",
    "D-pad Left", "D-pad Up", "D-pad Right", "D-pad Down", "Left stick Up", "Left stick Down", "Left stick Left",
    "Left stick Right", "Right stick Up", "Right stick Down", "Right stick Left", "Right stick Right",
    "Art 1", "Art 2", "Art 3", "Art 4", "Art 5", "Art 6", "Art 7", "Art 8", "Talent art", "Party member above",
    "Party member below",
};
// controller buttons by position (larecomp.ini)
static const char *const k_pad_ini[PADB_HOST_COUNT] = {
    "south", "east", "west", "north", "back", "guide", "start", "lstick", "rstick", "lshoulder", "rshoulder",
    "dpad_up", "dpad_down", "dpad_left", "dpad_right", "misc1", "rpaddle1", "lpaddle1", "rpaddle2", "lpaddle2",
    "touchpad", "misc2", "misc3", "misc4", "misc5", "misc6", "ltrigger", "rtrigger",
};

int bind_slot_from_name(const char *name) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) if (!strcmp(name, k_ini[i])) return i;
    return -1;
}
int bind_pad_from_name(const char *name) {
    for (int i = 0; i < PADB_HOST_COUNT; i++) if (!strcmp(name, k_pad_ini[i])) return i;
    return -1;
}

const char *bind_input_name(int slot) { return slot >= 0 && slot < BIND_KEY_COUNT ? k_names[slot] : "?"; }

// fam: 0 Nintendo (and pads SDL doesn't name), 1 Xbox, 2 PlayStation
const char *bind_pad_label(int host, int fam) {
    static const char *const nin[PADB_HOST_COUNT] = {
        "B", "A", "Y", "X", "Minus", "Home", "Plus", "Left stick press", "Right stick press", "L", "R",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Capture", "Right paddle 1", "Left paddle 1",
        "Right paddle 2", "Left paddle 2", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "ZL", "ZR",
    };
    static const char *const xb[PADB_HOST_COUNT] = {
        "A", "B", "X", "Y", "View", "Xbox", "Menu", "LS (press)", "RS (press)", "LB", "RB",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Share", "Paddle P1", "Paddle P3",
        "Paddle P2", "Paddle P4", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "LT", "RT",
    };
    static const char *const ps[PADB_HOST_COUNT] = {
        "Cross", "Circle", "Square", "Triangle", "Create", "PS", "Options", "L3", "R3", "L1", "R1",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Mute", "Right back button", "Left back button",
        "Right Fn", "Left Fn", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "L2", "R2",
    };
    if (host < 0 || host >= PADB_HOST_COUNT) return "(none)";
    return fam == 1 ? xb[host] : fam == 2 ? ps[host] : nin[host];
}

// mouse buttons / wheel (BIND_MOUSE_*): their names here and in xcde.ini
static const char *const k_mouse[BIND_MOUSE_END - BIND_MOUSE_BASE] = {
    "", "Mouse Left", "Mouse Middle", "Mouse Right", "Mouse X1", "Mouse X2", "Wheel Up", "Wheel Down",
};
static int key_from_name(const char *v) {
    for (int i = 1; i < BIND_MOUSE_END - BIND_MOUSE_BASE; i++) if (!strcmp(v, k_mouse[i])) return BIND_MOUSE_BASE + i;
    if (!strcmp(v, "none")) return 0;
    SDL_Scancode sc = SDL_GetScancodeFromName(v);
    if (sc != SDL_SCANCODE_UNKNOWN) return sc;
    const char *alias = xcde_key_alias(v);  // [XCDE] RecompLauncher's name for it (key_names.h)
    return alias ? key_from_name(alias) : -1;
}

const char *bind_key_label(int sc) {
    if (sc > BIND_MOUSE_BASE && sc < BIND_MOUSE_END) return k_mouse[sc - BIND_MOUSE_BASE];
    if (sc <= 0 || sc >= SDL_SCANCODE_COUNT) return "(none)";
    const char *n = SDL_GetScancodeName((SDL_Scancode)sc);
    return n && *n ? n : "(unnamed key)";
}

int bind_label_family(void) {
    extern int input_pad_family(void);  // runtime/hle/input.c (the game's open pad, or LARECOMP_PAD_TYPE)
    int f = input_pad_family();
    if (f) return f;
    int n = 0, t = 0;  // start screen: input.c hasn't opened a pad yet
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (ids && n > 0) t = SDL_GetGamepadTypeForID(ids[0]);
    SDL_free(ids);
    return t == SDL_GAMEPAD_TYPE_XBOX360 || t == SDL_GAMEPAD_TYPE_XBOXONE ? 1 :
           t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5 ? 2 : 0;
}

static void result(int kind, int dev, int slot, int other);

void bind_reset(int dev) {
    if (dev == BIND_DEV_PAD) memcpy(g_bind_pad, k_def_pad, sizeof g_bind_pad);
    else memcpy(g_bind_key, k_def_key, sizeof g_bind_key), memcpy(g_bind_key2, k_def_key2, sizeof g_bind_key2);
    LOG("[input] %s bindings reset to the defaults\n", dev == BIND_DEV_PAD ? "controller" : "keyboard");
    result(5, dev, -1, -1);
}

bool bind_is_default(int dev) {
    return dev == BIND_DEV_PAD ? !memcmp(g_bind_pad, k_def_pad, sizeof g_bind_pad)
                               : !memcmp(g_bind_key, k_def_key, sizeof g_bind_key) && !memcmp(g_bind_key2, k_def_key2, sizeof g_bind_key2);
}

bool bind_is_default_slot(int dev, int slot) {
    return dev == BIND_DEV_PAD ? g_bind_pad[slot] == k_def_pad[slot] : dev == BIND_DEV_KEY2 ? g_bind_key2[slot] == k_def_key2[slot]
                               : g_bind_key[slot] == k_def_key[slot];
}

int bind_prompt_host(int slot) { return slot >= 0 && slot < BIND_PAD_COUNT ? g_bind_pad[slot] : -1; }

// ------------------------------------------------------------------ capture
static _Atomic int cap_dev = -1, cap_slot = -1;
static _Atomic uint64_t cap_deadline;
static _Atomic int res_kind, res_dev, res_slot, res_other, res_serial;

static void result(int kind, int dev, int slot, int other) {
    res_kind = kind, res_dev = dev, res_slot = slot, res_other = other;
    res_serial++;
}

void bind_capture_begin(int dev, int slot) {
    if (slot < 0 || slot >= (dev == BIND_DEV_PAD ? BIND_PAD_COUNT : BIND_KEY_COUNT)) return;
    cap_deadline = SDL_GetTicks() + BIND_CAPTURE_MS;
    cap_slot = slot;
    cap_dev = dev;
}

void bind_capture_cancel(void) {
    if (cap_dev < 0) return;
    result(3, cap_dev, cap_slot, -1);
    cap_dev = -1;
}

bool bind_capture_active(int *dev, int *slot, int *ms_left) {
    int d = cap_dev;
    if (d >= 0 && SDL_GetTicks() >= cap_deadline) { result(4, d, cap_slot, -1); cap_dev = d = -1; }
    if (dev) *dev = d;
    if (slot) *slot = d >= 0 ? cap_slot : -1;
    if (ms_left) *ms_left = d >= 0 ? (int)(cap_deadline - SDL_GetTicks()) : 0;
    return d >= 0;
}

int bind_last_result(int *dev, int *slot, int *other, int *serial) {
    if (dev) *dev = res_dev;
    if (slot) *slot = res_slot;
    if (other) *other = res_other;
    if (serial) *serial = res_serial;
    return res_kind;
}

// Bind `host` to `slot`; an input already on `host` takes the slot's old binding (swap).
static void assign(int dev, int slot, int host) {
    int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : dev == BIND_DEV_KEY2 ? g_bind_key2 : g_bind_key;
    int n = dev == BIND_DEV_PAD ? BIND_PAD_COUNT : BIND_KEY_COUNT, other = -1;
    for (int i = 0; i < n; i++)
        if (i != slot && t[i] == host) { other = i; t[i] = t[slot]; }
    if (dev != BIND_DEV_PAD) {  // (the same key in the other column: it moves there)
        int16_t *o = dev == BIND_DEV_KEY2 ? g_bind_key : g_bind_key2;
        for (int i = 0; i < n; i++) if (o[i] == host) { if (i != slot) other = i; o[i] = t[slot]; }
    }
    t[slot] = (int16_t)host;
    LOG("[input] %s %s -> %s%s%s%s\n", dev == BIND_DEV_PAD ? "controller" : "keyboard", k_names[slot],
        dev == BIND_DEV_PAD ? k_pad_ini[host] : bind_key_label(host), other >= 0 ? " (swapped with " : "",
        other >= 0 ? k_names[other] : "", other >= 0 ? ")" : "");
    if (other >= 0) LOG("[input]   %s -> %s\n", k_names[other], dev == BIND_DEV_PAD ? k_pad_ini[t[other]] : bind_key_label(t[other]));
    result(other >= 0 ? 2 : 1, dev, slot, other);
}

bool bind_capture_event(const SDL_Event *e) {
    int dev = cap_dev;
    if (dev < 0) return false;
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (e->key.repeat) return true;
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { bind_capture_cancel(); return true; }
        // F1 (menu), F9 (frame dump), F11 (fullscreen) stay the overlay's; a controller capture ignores keys
        if (dev == BIND_DEV_PAD || e->key.scancode == SDL_SCANCODE_F1 || e->key.scancode == SDL_SCANCODE_F9 ||
            e->key.scancode == SDL_SCANCODE_F11 || e->key.scancode >= SDL_SCANCODE_COUNT) return true;
        cap_dev = -1;
        assign(dev, cap_slot, e->key.scancode);
        return true;
    case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT:
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_WHEEL:  // [XCDE] mouse buttons / wheel bind like keys
        if (dev == BIND_DEV_PAD) return true;
        if (e->type == SDL_EVENT_MOUSE_WHEEL && !e->wheel.y) return true;
        cap_dev = -1;
        assign(dev, cap_slot, e->type == SDL_EVENT_MOUSE_WHEEL ? (e->wheel.y > 0 ? BIND_WHEEL_UP : BIND_WHEEL_DOWN)
                                                                : BIND_MOUSE_BASE + (e->button.button < 6 ? e->button.button : 5));
        return true;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        // Home / Guide opens the menu; a keyboard capture ignores the controller (it times out, or Esc)
        if (dev != BIND_DEV_PAD || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE || e->gbutton.button >= SDL_GAMEPAD_BUTTON_COUNT) return true;
        cap_dev = -1;
        assign(dev, cap_slot, e->gbutton.button);
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (dev == BIND_DEV_PAD && e->gaxis.value > 16000 &&
            (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
            cap_dev = -1;
            assign(dev, cap_slot, e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? PADB_LTRIGGER : PADB_RTRIGGER);
        }
        return true;  // (sticks: no menu movement while waiting)
    default:
        return false;
    }
}

// ------------------------------------------------------------------ larecomp.ini
// [XCDE] bind_keys_<input> = both keys of one input on one line, joined by '|' ("F|Return", "I", or empty for
// none): the form RecompLauncher's key-bindings list reads and writes (recomplauncher.json). The two-line form
// (bind_key_ / bind_key2_) is still written for older Monado builds. When both are in the file, bind_keys_ wins
// wherever it is, since only an editor that knows nothing of the two-line form changes it alone. A bind_keys_ line
// with a name this build can't read, or more than two keys, is skipped and the two lines apply. Names: key_names.h.
static bool g_bind_joined[BIND_KEY_COUNT];
static bool bind_joined_load(int slot, const char *val) {
    int keys[2] = {0, 0}, n = 0;
    char buf[160];
    if (strlen(val) >= sizeof buf) return false;
    memcpy(buf, val, strlen(val) + 1);
    for (char *tok = buf, *next; tok; tok = next) {
        next = strchr(tok, '|');
        if (next) *next++ = 0;
        while (*tok == ' ' || *tok == '\t') tok++;
        for (char *e = tok + strlen(tok); e > tok && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        if (!*tok) continue;
        int sc = key_from_name(tok);
        if (sc < 0 || n >= 2) return false;
        if (sc) keys[n++] = sc;
    }
    g_bind_key[slot] = (int16_t)keys[0];
    g_bind_key2[slot] = (int16_t)keys[1];
    g_bind_joined[slot] = true;
    return true;
}

bool bind_settings_load(const char *key, const char *val) {
    if (!strcmp(key, "mouse_look")) { g_mouse_look = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val); return true; }
    if (!strcmp(key, "mouse_sens")) { g_mouse_sens = atoi(val) < 1 ? 1 : atoi(val) > 100 ? 100 : atoi(val); return true; }
    if (!strcmp(key, "mouse_invert")) { g_mouse_invert = atoi(val) != 0; return true; }
    if (!strcmp(key, "bind_layout")) return true;  // (the launcher's: which default layout the lines were written with)
    if (!strncmp(key, "bind_keys_", 10)) {
        int slot = bind_slot_from_name(key + 10);
        if (slot >= 0) bind_joined_load(slot, val);
        return true;
    }
    bool pad = !strncmp(key, "bind_pad_", 9), kb = !strncmp(key, "bind_key_", 9), kb2 = !strncmp(key, "bind_key2_", 10);
    if (!pad && !kb && !kb2) return false;
    const char *name = key + (kb2 ? 10 : 9);
    for (int i = 0; i < (pad ? BIND_PAD_COUNT : BIND_KEY_COUNT); i++) {
        if (strcmp(name, k_ini[i])) continue;
        if (pad) {
            for (int h = 0; h < PADB_HOST_COUNT; h++)
                if (!strcmp(val, k_pad_ini[h])) g_bind_pad[i] = (int16_t)h;
        } else if (!g_bind_joined[i]) {
            int sc = key_from_name(val);
            if (sc >= 0) (kb2 ? g_bind_key2 : g_bind_key)[i] = (int16_t)sc;
        }
    }
    return true;
}

void bind_settings_save(FILE *f) {
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT)
            fprintf(f, "bind_pad_%s = %s\n", k_ini[i], k_pad_ini[g_bind_pad[i]]);
    fprintf(f, "bind_layout = 2\n");
    for (int i = 0; i < BIND_KEY_COUNT; i++) {
        fprintf(f, "bind_key_%s = %s\n", k_ini[i], g_bind_key[i] ? bind_key_label(g_bind_key[i]) : "none");
        fprintf(f, "bind_key2_%s = %s\n", k_ini[i], g_bind_key2[i] ? bind_key_label(g_bind_key2[i]) : "none");
    }
    for (int i = 0; i < BIND_KEY_COUNT; i++) {  // (after the two-line form; always written, so it never goes stale)
        const char *a = g_bind_key[i] ? xcde_key_ini_safe(bind_key_label(g_bind_key[i])) : "";
        const char *b = g_bind_key2[i] ? xcde_key_ini_safe(bind_key_label(g_bind_key2[i])) : "";
        fprintf(f, "bind_keys_%s = %s%s%s\n", k_ini[i], a, *a && *b ? "|" : "", b);
    }
    fprintf(f, "mouse_look = %d\nmouse_sens = %d\nmouse_invert = %d\n", g_mouse_look, g_mouse_sens, g_mouse_invert);
}
