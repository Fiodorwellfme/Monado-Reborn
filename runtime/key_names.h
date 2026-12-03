// [XCDE] Key names in bind_keys_<input> lines (runtime/hle/bindings.c, tools/launcher/launcher.cpp): the one-line form
// RecompLauncher's key-bindings list reads and writes (recomplauncher.json). The launcher writes a pressed key under
// its own name ("Shift", "Numpad 4", "Semicolon": the browser's KeyboardEvent.code for the rest), Monado under SDL's
// ("Left Shift", "Keypad 4", ";"). Both are read; a line is written with the names both can read back: RecompLauncher's
// INI reader ends a value at ';' or '#' and unquotes one that starts and ends with a quote, and '|' joins the keys,
// so a name holding one of those goes by its alias.
#pragma once
#include <string.h>

static const char *const xcde_key_aliases[][2] = {
    {"Shift", "Left Shift"}, {"Ctrl", "Left Ctrl"}, {"Alt", "Left Alt"}, {"Page Up", "PageUp"},
    {"Page Down", "PageDown"}, {"Caps Lock", "CapsLock"}, {"ContextMenu", "Menu"}, {"Mouse 4", "Mouse X1"},
    {"Mouse 5", "Mouse X2"}, {"Minus", "-"}, {"Equal", "="}, {"BracketLeft", "["}, {"BracketRight", "]"},
    {"Backslash", "\\"}, {"Semicolon", ";"}, {"Quote", "'"}, {"Backquote", "`"}, {"Comma", ","}, {"Period", "."},
    {"Slash", "/"}, {"Hash", "#"}, {"Numpad 0", "Keypad 0"}, {"Numpad 1", "Keypad 1"}, {"Numpad 2", "Keypad 2"},
    {"Numpad 3", "Keypad 3"}, {"Numpad 4", "Keypad 4"}, {"Numpad 5", "Keypad 5"}, {"Numpad 6", "Keypad 6"},
    {"Numpad 7", "Keypad 7"}, {"Numpad 8", "Keypad 8"}, {"Numpad 9", "Keypad 9"}, {"NumpadAdd", "Keypad +"},
    {"NumpadSubtract", "Keypad -"}, {"NumpadMultiply", "Keypad *"}, {"NumpadDivide", "Keypad /"},
    {"NumpadDecimal", "Keypad ."}, {"NumpadEqual", "Keypad ="}, {"Keypad Hash", "Keypad #"},
    {"Keypad Bar", "Keypad |"}, {"Keypad Double Bar", "Keypad ||"},
};
enum { XCDE_KEY_ALIAS_COUNT = sizeof xcde_key_aliases / sizeof xcde_key_aliases[0] };

static inline int xcde_key_name_eq(const char *a, const char *b) {  // (ASCII, case-insensitive)
    for (; *a && *b; a++, b++) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a, y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;
        if (x != y) return 0;
    }
    return !*a && !*b;
}
// RecompLauncher's name -> Monado's (SDL's), or NULL when it isn't one of the aliases.
static inline const char *xcde_key_alias(const char *name) {
    for (int i = 0; i < XCDE_KEY_ALIAS_COUNT; i++)
        if (xcde_key_name_eq(name, xcde_key_aliases[i][0])) return xcde_key_aliases[i][1];
    return NULL;
}
// The name to write in a bind_keys_ line: Monado's, unless it holds ';', '#', '|' or a quote.
static inline const char *xcde_key_ini_safe(const char *name) {
    if (!strpbrk(name, ";#|'\"")) return name;
    for (int i = 0; i < XCDE_KEY_ALIAS_COUNT; i++)
        if (!strcmp(name, xcde_key_aliases[i][1])) return xcde_key_aliases[i][0];
    return name;
}
