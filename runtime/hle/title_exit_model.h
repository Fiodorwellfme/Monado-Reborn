// [XCDE] (ported from Monado II, MIT; LINUX-033) authored title-menu row transform and virtual scroll model,
// independent of guest memory.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int32_t action;
    uint8_t enabled;
    uint8_t pad[3];
} TitleExitRow;

enum {
    TITLE_EXIT_ACTION = 7,
    TITLE_MONADO_OPTIONS_ACTION = 8,
    TITLE_VISIBLE_ROWS = 7,
    TITLE_MAX_LOGICAL_ROWS = 9,
};

typedef struct {
    TitleExitRow rows[TITLE_MAX_LOGICAL_ROWS];
    unsigned count;        // total logical rows (always includes Monado Options and Exit)
    unsigned window;       // scrolling window size (6 when bottom mode row is pinned to slot 6, else 7)
    unsigned upper_count;  // rows participating in the scrolling window
    unsigned scroll_top;   // first logical index currently displayed in physical slot 0
    bool pinned_bottom;    // true when count > 7 and the last row is action 6 (keeps its divider slot 6)
    bool scrolled;         // true when count > 7
} TitleExitMenu;

static inline void xcde_title_exit_fill_visible(const TitleExitMenu *menu, TitleExitRow visible[TITLE_VISIBLE_ROWS]) {
    const TitleExitRow blank = {-1, 0, {0, 0, 0}};
    for (unsigned i = 0; i < TITLE_VISIBLE_ROWS; ++i) visible[i] = blank;
    if (!menu || menu->count == 0) return;
    if (!menu->scrolled) {
        unsigned next = TITLE_VISIBLE_ROWS - menu->count;
        for (unsigned i = 0; i < menu->count; ++i) visible[next++] = menu->rows[i];
        return;
    }
    for (unsigned i = 0; i < menu->window && menu->scroll_top + i < menu->upper_count; ++i)
        visible[i] = menu->rows[menu->scroll_top + i];
    if (menu->pinned_bottom)
        visible[TITLE_VISIBLE_ROWS - 1] = menu->rows[menu->count - 1];
}

// Called once on freshly constructed rows. Unknown/duplicate actions or missing Options are rejected without
// changing any output byte. Both Monado Options (8) and Exit (7) are ALWAYS inserted right after Options (4);
// when the total exceeds 7 physical slots, the menu scrolls smoothly while keeping action 6 pinned to slot 6.
static inline bool xcde_title_exit_build_menu(const TitleExitRow input[TITLE_VISIBLE_ROWS],
                                              TitleExitMenu *menu,
                                              TitleExitRow visible[TITLE_VISIBLE_ROWS]) {
    if (!input || !menu || !visible) return false;
    TitleExitRow existing[TITLE_VISIBLE_ROWS];
    unsigned count = 0, seen = 0;
    for (unsigned i = 0; i < TITLE_VISIBLE_ROWS; ++i) {
        int32_t action = input[i].action;
        if (action == -1) continue;
        if (action < 0 || action > 6 || count == TITLE_VISIBLE_ROWS || (seen & (1u << action))) return false;
        seen |= 1u << action;
        existing[count++] = input[i];
    }
    if (!(seen & (1u << 4))) return false;

    const TitleExitRow blank = {-1, 0, {0, 0, 0}};
    const TitleExitRow exit_row = {TITLE_EXIT_ACTION, 1, {0, 0, 0}};
    const TitleExitRow options_row = {TITLE_MONADO_OPTIONS_ACTION, 1, {0, 0, 0}};
    for (unsigned i = 0; i < TITLE_MAX_LOGICAL_ROWS; ++i) menu->rows[i] = blank;
    unsigned out = 0;
    for (unsigned i = 0; i < count; ++i) {
        menu->rows[out++] = existing[i];
        if (existing[i].action == 4) {
            menu->rows[out++] = options_row;
            menu->rows[out++] = exit_row;
        }
    }
    menu->count = out;
    menu->scrolled = out > TITLE_VISIBLE_ROWS;
    menu->pinned_bottom = menu->scrolled && menu->rows[out - 1].action == 6;
    menu->window = menu->pinned_bottom ? (TITLE_VISIBLE_ROWS - 1) : TITLE_VISIBLE_ROWS;
    menu->upper_count = menu->pinned_bottom ? (out - 1) : out;
    menu->scroll_top = 0;
    xcde_title_exit_fill_visible(menu, visible);
    return true;
}

// Ensures `action` is present in the visible 7-row window. Returns true if scroll_top changed.
static inline bool xcde_title_exit_focus_action(TitleExitMenu *menu, int32_t action,
                                                TitleExitRow visible[TITLE_VISIBLE_ROWS]) {
    if (!menu || !visible || !menu->scrolled) return false;
    unsigned idx = menu->count;
    for (unsigned i = 0; i < menu->count; ++i)
        if (menu->rows[i].action == action) { idx = i; break; }
    if (idx == menu->count) return false;
    if (menu->pinned_bottom && idx == menu->count - 1) return false;
    unsigned top = menu->scroll_top;
    if (idx < top) top = idx;
    else if (idx >= top + menu->window) top = idx - menu->window + 1;
    if (top == menu->scroll_top) return false;
    menu->scroll_top = top;
    xcde_title_exit_fill_visible(menu, visible);
    return true;
}

// Steps the title menu selection by `delta` (>0 down, <0 up, 0 keep) with wrap-around across all logical rows.
// Returns the new physical slot index (0..6) and sets *scroll_changed if the visible window shifted.
static inline int32_t xcde_title_exit_step(TitleExitMenu *menu, int32_t current_physical, int32_t delta,
                                           TitleExitRow visible[TITLE_VISIBLE_ROWS], bool *scroll_changed) {
    if (scroll_changed) *scroll_changed = false;
    if (!menu || !visible || menu->count == 0) return -1;
    int32_t logical;
    if (current_physical < 0 || current_physical >= TITLE_VISIBLE_ROWS) {
        logical = delta < 0 ? (int32_t)menu->count - 1 : 0;
    } else {
        if (!menu->scrolled) {
            unsigned first = TITLE_VISIBLE_ROWS - menu->count;
            logical = current_physical - (int32_t)first;
        } else if (menu->pinned_bottom && current_physical == TITLE_VISIBLE_ROWS - 1) {
            logical = (int32_t)menu->count - 1;
        } else {
            logical = (int32_t)menu->scroll_top + current_physical;
        }
        if (logical < 0) logical = 0;
        if ((unsigned)logical >= menu->count) logical = (int32_t)menu->count - 1;
        if (delta > 0) logical = (logical + 1) % (int32_t)menu->count;
        else if (delta < 0) logical = (logical + (int32_t)menu->count - 1) % (int32_t)menu->count;
    }
    if (!menu->scrolled) {
        return (int32_t)(TITLE_VISIBLE_ROWS - menu->count) + logical;
    }
    if (menu->pinned_bottom && (unsigned)logical == menu->count - 1) {
        return TITLE_VISIBLE_ROWS - 1;
    }
    unsigned top = menu->scroll_top;
    if ((unsigned)logical < top) top = (unsigned)logical;
    else if ((unsigned)logical >= top + menu->window) top = (unsigned)logical - menu->window + 1;
    if (top != menu->scroll_top) {
        menu->scroll_top = top;
        xcde_title_exit_fill_visible(menu, visible);
        if (scroll_changed) *scroll_changed = true;
    }
    return logical - (int32_t)top;
}
