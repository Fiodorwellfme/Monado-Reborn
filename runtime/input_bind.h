// Control remapping (runtime/hle/bindings.c): which controller button / key drives each Switch input. Edited from
// the in-game menu's Controls tab and the start screen (runtime/ui/controls_ui.mm), saved in larecomp.ini.
// Menus (the overlay, the start screen) never use these: they keep the fixed default layout, so no binding can lock
// the player out.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union SDL_Event SDL_Event;

// Last deliberate input device for menu prompts and cursor switching.
bool input_using_gamepad(void);
bool input_save_delete_down(void);
int input_save_history_direction(void);
// Spare cell in the plain, 8 by 4 button atlas. Keep the shared Y binding intact.
enum { XCDE_KEYCAP_DELETE = 31 };
void input_consume_menu_back(uint32_t device);

// Switch inputs, in nn::hid button-bit order (runtime/hle/input.c BTN_*), then the keyboard's stick directions.
enum {
    BIND_A, BIND_B, BIND_X, BIND_Y, BIND_LSTICK, BIND_RSTICK, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS, BIND_MINUS,
    BIND_LEFT, BIND_UP, BIND_RIGHT, BIND_DOWN,
    BIND_PAD_COUNT,                                      // controller: the 16 buttons (its sticks stay the sticks)
    BIND_LS_UP = BIND_PAD_COUNT, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT,
    BIND_RS_UP, BIND_RS_DOWN, BIND_RS_LEFT, BIND_RS_RIGHT,
    // [XCDE] keyboard / mouse actions: the arts palette's slots (runtime/hle/party.c art macro: 1-4 the left arts, 5-8
    // the right ones, talent the middle), the party switch (the member above / below)
    BIND_ART1, BIND_ART2, BIND_ART3, BIND_ART4, BIND_ART5, BIND_ART6, BIND_ART7, BIND_ART8, BIND_TALENT,
    BIND_PARTY_UP, BIND_PARTY_DOWN,
    BIND_KEY_COUNT                                       // keyboard: buttons + both sticks + actions
};
enum { BIND_DEV_PAD, BIND_DEV_KEY, BIND_DEV_KEY2 };  // (KEY2: each keyboard input's second key)
// [XCDE] Mouse buttons and the wheel bind like keys: values from BIND_MOUSE_BASE (above every SDL_Scancode)
enum {
    BIND_MOUSE_BASE = 0x400,
    BIND_MOUSE_LEFT = BIND_MOUSE_BASE + 1, BIND_MOUSE_MIDDLE, BIND_MOUSE_RIGHT, BIND_MOUSE_X1, BIND_MOUSE_X2,  // (SDL_BUTTON_*)
    BIND_WHEEL_UP, BIND_WHEEL_DOWN,
    BIND_MOUSE_END
};
// T264: releasing ZL must not re-trigger a suppressed middle-button click.
static inline bool xcde_mouse_stick_click(bool *suppressed, bool middle, bool keyboard_zl, bool alternate) {
    *suppressed = middle && (*suppressed || keyboard_zl);
    return alternate || (middle && !*suppressed);
}
// T266: the middle button is a stick click (R3 = the game's camera reset) - sent as a short PULSE on the press, not
// held. Held, the game kept re-centring the yaw for as long as the button was down (camera stuck behind the player,
// only up / down free). With ZL held the click is dropped for the whole press, and a press already begun is cut.
typedef struct { bool suppressed, was_ok; } XcdeStickClick;
// -> 1: start a pulse (a fresh, allowed press), -1: cancel the running one, 0: nothing
static inline int xcde_stick_click_edge(XcdeStickClick *s, bool middle, bool zl_held) {
    s->suppressed = middle && (s->suppressed || zl_held);
    bool ok = middle && !s->suppressed;
    int r = ok && !s->was_ok ? 1 : !ok && s->was_ok ? -1 : 0;
    s->was_ok = ok;
    return r;
}
// Mouse camera: the mouse moves the camera (the right stick) with the right button held (xcde.ini mouse_look = 1) or
// always (2: the cursor captured); 0 off. mouse_sens = 1..100, mouse_invert = 0 / 1.
extern int g_mouse_look, g_mouse_sens;
extern bool g_mouse_invert;
// Controller binding values: an SDL_GamepadButton, or the analog triggers as buttons, or ([XCDE] GitHub #387) a face
// button by the letter printed on it (runtime/hle/input.c: SDL's label for the open pad, A or Cross, B or Circle...)
enum {
    PADB_LTRIGGER = 26 /* SDL_GAMEPAD_BUTTON_COUNT */, PADB_RTRIGGER,
    PADB_LABEL_A, PADB_LABEL_B, PADB_LABEL_X, PADB_LABEL_Y,
    PADB_HOST_COUNT
};
// The SDL face button (south / east / west / north) that carries label PADB_LABEL_A + i on the open pad
int input_face_label_button(int i);
// host -> the SDL button (or trigger) it is on the open pad: a PADB_LABEL_* resolved, the rest as they are
int bind_pad_physical(int host);

extern int16_t g_bind_pad[BIND_PAD_COUNT];  // PADB value per Switch button
extern int16_t g_bind_key[BIND_KEY_COUNT];  // SDL_Scancode (or BIND_MOUSE_*) per input (0 = none)
extern int16_t g_bind_key2[BIND_KEY_COUNT]; // its second key

const char *bind_input_name(int slot);         // "A", "D-pad Up", "Left stick Up"
const char *bind_pad_label(int host, int fam); // controller button in the pad family's own words (fam: input_pad_family)
const char *bind_key_label(int scancode);
int bind_label_family(void);                   // the connected controller's family (also on the start screen)
void bind_reset(int dev);
// [XCDE] GitHub #387: the controller's A / B / X / Y together: 0 the Switch layout by position (the defaults), 1 by the
// letters printed on the pad (PADB_LABEL_*). bind_pad_face_layout: the one the bindings now match, or -1 (custom).
void bind_pad_set_face_layout(int layout);
int bind_pad_face_layout(void);
bool bind_is_default(int dev);
bool bind_is_default_slot(int dev, int slot);

// "Click a binding, then press": begun from the UI; the next press (any thread's SDL event) is taken. Escape cancels,
// as does BIND_CAPTURE_MS without a press. On a conflict the two inputs swap.
#define BIND_CAPTURE_MS 5000
void bind_capture_begin(int dev, int slot);
void bind_capture_cancel(void);
// capturing: dev / slot (else -1), ms left
bool bind_capture_active(int *dev, int *slot, int *ms_left);
// Main thread, before anything else sees the event: true = consumed by a capture
bool bind_capture_event(const SDL_Event *e);
// Last change for the UI: 0 none, 1 set, 2 swapped (with *other), 3 cancelled, 4 timed out, 5 reset; *serial bumps
int bind_last_result(int *dev, int *slot, int *other, int *serial);

// larecomp.ini: bind_pad_<input> / bind_key_<input> / bind_key2_<input>, and bind_keys_<input> (both keys on one line,
// for RecompLauncher; it wins over the two-line form: bindings.c) and bind_pads_<input> (the controller button by
// RecompLauncher's name; it wins over bind_pad_)
bool bind_settings_load(const char *key, const char *val);
void bind_settings_save(FILE *f);

// bind_* names (larecomp.ini): Switch input "a", "zl", "ls_up"... -> slot; controller button "south"... -> PADB value
int bind_slot_from_name(const char *name);
int bind_pad_from_name(const char *name);

// Button prompts (runtime/nvn/texpatch.c): the controller button now driving Switch input `slot` (BIND_A..), a
// PADB_LABEL_* already resolved to the SDL button it is on
int bind_prompt_host(int slot);

#ifdef __cplusplus
}
#endif
