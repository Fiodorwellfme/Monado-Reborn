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
    XCDE_DPAD_ACTION_ITEMS = 4,
    XCDE_DPAD_ACTION_EQUIPMENT = 5,
    XCDE_DPAD_ACTION_ARTS = 6,
    XCDE_DPAD_ACTION_SKILL_TREES = 7,
    XCDE_DPAD_ACTION_AFFINITY_CHART = 8,
    XCDE_DPAD_ACTION_COLLECTOPAEDIA = 9,
    XCDE_DPAD_ACTION_HEART_TO_HEARTS = 10,
    XCDE_DPAD_ACTION_ACHIEVEMENTS = 11,
    XCDE_DPAD_ACTION_MAIN_MENU = 12,
    XCDE_DPAD_ACTION_SYSTEM_MENU = 13,
    XCDE_DPAD_ACTION_PARTY_PREV = 14,
    XCDE_DPAD_ACTION_PARTY_NEXT = 15,
    XCDE_DPAD_ACTION_COUNT = 16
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
        "items",
        "equipment",
        "arts",
        "skill_trees",
        "affinity_chart",
        "collectopaedia",
        "heart_to_hearts",
        "achievements",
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
    if (!strcmp(v, "items") || !strcmp(v, "inventory")) return XCDE_DPAD_ACTION_ITEMS;
    if (!strcmp(v, "equipment") || !strcmp(v, "change_equipment")) return XCDE_DPAD_ACTION_EQUIPMENT;
    if (!strcmp(v, "arts")) return XCDE_DPAD_ACTION_ARTS;
    if (!strcmp(v, "skill_trees") || !strcmp(v, "skills")) return XCDE_DPAD_ACTION_SKILL_TREES;
    if (!strcmp(v, "affinity_chart") || !strcmp(v, "affinity")) return XCDE_DPAD_ACTION_AFFINITY_CHART;
    if (!strcmp(v, "collectopaedia")) return XCDE_DPAD_ACTION_COLLECTOPAEDIA;
    if (!strcmp(v, "heart_to_hearts") || !strcmp(v, "quiet_moments")) return XCDE_DPAD_ACTION_HEART_TO_HEARTS;
    if (!strcmp(v, "achievements")) return XCDE_DPAD_ACTION_ACHIEVEMENTS;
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
        "Items",
        "Change Equipment",
        "Arts",
        "Skill Trees",
        "Affinity Chart",
        "Collectopaedia",
        "Heart-to-Hearts",
        "Achievements",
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
        "Objetos",
        "Cambiar equipo",
        "Artes",
        "Árboles de poderes",
        "Afinigrama",
        "Colecciopedia",
        "Conversaciones",
        "Logros",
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
