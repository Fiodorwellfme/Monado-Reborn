// [XCDE] GitHub #375: customizable Left/Right D-pad actions during field exploration.
// Shared between runtime/settings.h, settings_ini.c, hle/dpad_shortcuts.c, ui/menu_vk.cpp, and tools/launcher.
#pragma once
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    XCDE_DPAD_ACTION_NONE = 0,
    XCDE_DPAD_ACTION_CHANGE_TIME = 1,
    XCDE_DPAD_ACTION_AREA_MAPS = 2,
    XCDE_DPAD_ACTION_QUEST_LOG = 3,
    XCDE_DPAD_ACTION_MAIN_MENU = 4,
    XCDE_DPAD_ACTION_SYSTEM_MENU = 5,
    XCDE_DPAD_ACTION_PARTY_PREV = 6,
    XCDE_DPAD_ACTION_PARTY_NEXT = 7,
    XCDE_DPAD_ACTION_COUNT = 8
} XcdeDpadAction;

static inline int xcde_dpad_action_valid(int a) {
    return a >= XCDE_DPAD_ACTION_NONE && a < XCDE_DPAD_ACTION_COUNT ? a : XCDE_DPAD_ACTION_NONE;
}

static inline const char *xcde_dpad_action_ini_name(int a) {
    static const char *const names[XCDE_DPAD_ACTION_COUNT] = {
        "none",
        "change_time",
        "area_maps",
        "quest_log",
        "main_menu",
        "system_menu",
        "party_prev",
        "party_next",
    };
    return names[xcde_dpad_action_valid(a)];
}

static inline int xcde_dpad_action_parse(const char *v) {
    if (!v || !*v) return XCDE_DPAD_ACTION_NONE;
    if (!strcmp(v, "change_time") || !strcmp(v, "time")) return XCDE_DPAD_ACTION_CHANGE_TIME;
    if (!strcmp(v, "area_maps") || !strcmp(v, "map")) return XCDE_DPAD_ACTION_AREA_MAPS;
    if (!strcmp(v, "quest_log") || !strcmp(v, "quests")) return XCDE_DPAD_ACTION_QUEST_LOG;
    if (!strcmp(v, "main_menu") || !strcmp(v, "menu")) return XCDE_DPAD_ACTION_MAIN_MENU;
    if (!strcmp(v, "system_menu") || !strcmp(v, "system")) return XCDE_DPAD_ACTION_SYSTEM_MENU;
    if (!strcmp(v, "party_prev")) return XCDE_DPAD_ACTION_PARTY_PREV;
    if (!strcmp(v, "party_next")) return XCDE_DPAD_ACTION_PARTY_NEXT;
    return XCDE_DPAD_ACTION_NONE;
}

static inline const char *xcde_dpad_action_label(int a, bool english) {
    static const char *const en[XCDE_DPAD_ACTION_COUNT] = {
        "None (default)",
        "Change Time",
        "Area Maps",
        "Quest Log",
        "Main Menu",
        "System Menu",
        "Switch character (previous)",
        "Switch character (next)",
    };
    static const char *const es[XCDE_DPAD_ACTION_COUNT] = {
        "Ninguna (por defecto)",
        "Cambiar hora",
        "Mapas de zona",
        "Registro de misiones",
        "Menú principal",
        "Menú de sistema",
        "Cambiar personaje (anterior)",
        "Cambiar personaje (siguiente)",
    };
    int idx = xcde_dpad_action_valid(a);
    return english ? en[idx] : es[idx];
}

static inline bool xcde_dpad_action_is_party_switch(int a) {
    return a == XCDE_DPAD_ACTION_PARTY_PREV || a == XCDE_DPAD_ACTION_PARTY_NEXT;
}

#ifdef __cplusplus
}
#endif
