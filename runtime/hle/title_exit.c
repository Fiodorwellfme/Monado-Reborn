// [XCDE] (ported from Monado II, MIT; LINUX-033) authored adaptation of the title UI's existing spare row and
// native confirmation. No layout, font, texture, localized game text or lifted
// implementation is embedded here. The selected game's checked patches supply
// these ABI anchors; all original menu actions remain owned by the guest.
#include "../hle.h"
#include "host_exit.h"
#include "title_exit.h"
#include "title_exit_model.h"
#include "desktop_exit_caption.h"
#include <stdatomic.h>

void menu_open_request(void);  // runtime/ui/menu_vk.cpp (headless: runtime/host/stubs.c)
static _Atomic bool title_options_sound;  // the next rejected-selection sound is the Monado Options row's confirm

enum {
    TITLE_UI = 0x90, TITLE_UI_POINTER = 0x110, TITLE_ROWS = 0x44,
    TITLE_SELECTED = 0x7c, TITLE_DIALOG = 0x200,
};

typedef struct {
    char label[32], title[32], body[96];
    int32_t no;
    char options_label[32];
} TitleExitStrings;

static pthread_mutex_t title_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t title_ui, pending_sequence;
static TitleExitStrings *title_strings;
static TitleExitMenu title_menu;
static uint64_t title_text_nodes[TITLE_VISIBLE_ROWS];
static uint64_t title_action6_span[2];
static bool title_action6_cached;

static bool guest_range(uint64_t address, uint64_t size) {
    return address >= GUEST_LO && address < GUEST_HI && size <= GUEST_HI - address;
}

static bool title_owner(uint64_t ui, uint64_t *sequence) {
    if (!guest_range(ui, 0x80) || (ui & 7) || ui < GUEST_LO + TITLE_UI) return false;
    uint64_t owner = ui - TITLE_UI;
    if (!guest_range(owner, 0x280) || LD64(owner + TITLE_UI_POINTER) != ui) return false;
    *sequence = owner;
    return true;
}

static TitleExitStrings *strings(void) {
    pthread_mutex_lock(&title_lock);
    if (!title_strings) {
        title_strings = hle_alloc(sizeof *title_strings);
        memcpy(title_strings->label, "Exit to desktop", sizeof "Exit to desktop");
        memcpy(title_strings->title, "Exit game?", sizeof "Exit game?");
        memcpy(title_strings->body, "Exit to desktop? Unsaved progress will be lost.",
               sizeof "Exit to desktop? Unsaved progress will be lost.");
        title_strings->no = 1;
        memcpy(title_strings->options_label, "Monado Options", sizeof "Monado Options");
    }
    TitleExitStrings *result = title_strings;
    pthread_mutex_unlock(&title_lock);
    return result;
}

// Same guest-thread calling convention as the existing authored party helpers:
// no nested call may leak its CPU/FP/TLS/register/stack state into a hook site.
static uint64_t call4(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
    Cpu saved = *c;
    if (!guest_range(c->sp, 1) || c->sp < GUEST_LO + 0x400)
        FATAL("[title-exit] invalid guest helper stack\n");
    c->x[0] = x0;
    c->x[1] = x1;
    c->x[2] = x2;
    c->x[3] = x3;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, function);
    uint64_t result = c->x[0];
    *c = saved;
    return result;
}

static void call(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1) {
    (void)call4(c, function, x0, x1, 0, 0);
}

static void call_span(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1, uint64_t *out0, uint64_t *out1) {
    Cpu saved = *c;
    if (!guest_range(c->sp, 1) || c->sp < GUEST_LO + 0x400)
        FATAL("[title-exit] invalid guest helper stack\n");
    c->x[0] = x0;
    c->x[1] = x1;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, function);
    *out0 = c->x[0];
    *out1 = c->x[1];
    *c = saved;
}

static void title_apply_slot_label(Cpu *c, uint64_t ui, unsigned slot, int32_t action) {
    uint64_t text_node = title_text_nodes[slot];
    if (!guest_range(text_node, 0x60)) return;
    if (action == TITLE_MONADO_OPTIONS_ACTION) {
        call(c, 0x700057c210ull, text_node, (uintptr_t)strings()->options_label);
        return;
    }
    if (action == TITLE_EXIT_ACTION) {
        call(c, 0x700057c210ull, text_node, (uintptr_t)strings()->label);
        return;
    }
    if (action < 0 || action > 6) {
        call(c, 0x700057c210ull, text_node, 0x70009a8d71ull);
        return;
    }
    uint64_t span0 = 0, span1 = 0;
    if (action == 6 && title_action6_cached) {
        span0 = title_action6_span[0];
        span1 = title_action6_span[1];
    } else {
        static const uint32_t msg_ids[7] = {4, 3, 10, 9, 2, 5, 6};
        uint64_t lang_ptr = LD64(0x7000b8b798ull);
        if (!guest_range(lang_ptr, 2)) return;
        int32_t lang = (int32_t)(int16_t)LD16(lang_ptr);
        uint64_t mgr = call4(c, 0x70000ae8e0ull, LD64(ui), 0, 0, 0);
        uint64_t table = call4(c, 0x700006b270ull, mgr, 0x70, 0, 0);
        uint64_t idx = call4(c, 0x70000624b0ull, table, 0x70009ab7eaull, msg_ids[action], (uint32_t)lang);
        call_span(c, 0x7000062620ull, table, (uint32_t)idx, &span0, &span1);
    }
    uint64_t scratch = (c->sp - 0x40) & ~15ull;
    ST64(scratch, span0);
    ST64(scratch + 8, span1);
    call(c, 0x700057c160ull, text_node, scratch);
}

static void title_sync_visible(Cpu *c, uint64_t ui, const TitleExitMenu *menu,
                               const TitleExitRow visible[TITLE_VISIBLE_ROWS]) {
    memcpy((void *)(uintptr_t)(ui + TITLE_ROWS), visible, sizeof(TitleExitRow) * TITLE_VISIBLE_ROWS);
    unsigned limit = menu->pinned_bottom ? (TITLE_VISIBLE_ROWS - 1) : TITLE_VISIBLE_ROWS;
    for (unsigned slot = 0; slot < limit; ++slot)
        title_apply_slot_label(c, ui, slot, visible[slot].action);
}

static void title_apply_cursor(Cpu *c, uint64_t ui, int32_t physical_slot) {
    ST32(ui + TITLE_SELECTED, (uint32_t)physical_slot);
    uint64_t root = LD64(ui + 8);
    call4(c, 0x700057b200ull, root, LD32(ui + 0x3c), 1, 0);
    call4(c, 0x700057b200ull, root, LD32(ui + 0x40), 1, 0);
    uint64_t anim = call4(c, 0x700057b530ull, root, LD32(ui + 0x14), 0, 0);
    uint64_t scratch = (c->sp - 0x80) & ~15ull;
    ST8(scratch, 0);
    ST32(scratch + 0x10, 0);
    uint64_t name = call4(c, 0x70000c2ae0ull, scratch, 0x70009b1bf6ull, (uint32_t)(physical_slot + 1), 0);
    ST64(scratch + 0x40, anim);
    call4(c, 0x700057ef50ull, scratch + 0x40, name, 0, 0);
}

bool xcde_title_exit_configure(uint64_t ui) {
    uint64_t sequence;
    if (!title_owner(ui, &sequence)) {
        LOG("[title-exit] title owner mismatch; original menu preserved\n");
        return false;
    }
    TitleExitRow before[TITLE_VISIBLE_ROWS], updated[TITLE_VISIBLE_ROWS];
    TitleExitMenu menu;
    memcpy(before, (const void *)(uintptr_t)(ui + TITLE_ROWS), sizeof before);
    if (!xcde_title_exit_build_menu(before, &menu, updated)) {
        LOG("[title-exit] invalid title rows; original menu preserved\n");
        pthread_mutex_lock(&title_lock);
        uint64_t old_pending = title_ui == ui ? pending_sequence : 0;
        if (title_ui == ui) {
            title_ui = pending_sequence = 0;
            memset(&title_menu, 0, sizeof title_menu);
            memset(title_text_nodes, 0, sizeof title_text_nodes);
            title_action6_cached = false;
        }
        pthread_mutex_unlock(&title_lock);
        if (old_pending) xcde_exit_caption_end(old_pending + TITLE_DIALOG + 0x10);
        return false;
    }
    int32_t selected = (int32_t)LD32(ui + TITLE_SELECTED), next = -1;
    if (selected >= 0 && selected < TITLE_VISIBLE_ROWS && before[selected].action >= 0) {
        (void)xcde_title_exit_focus_action(&menu, before[selected].action, updated);
        for (int i = 0; i < TITLE_VISIBLE_ROWS; ++i)
            if (updated[i].action == before[selected].action) next = i;
    }
    memcpy((void *)(uintptr_t)(ui + TITLE_ROWS), updated, sizeof updated);
    ST32(ui + TITLE_SELECTED, (uint32_t)next);
    pthread_mutex_lock(&title_lock);
    uint64_t old_pending = pending_sequence;
    title_ui = ui;
    title_menu = menu;
    memset(title_text_nodes, 0, sizeof title_text_nodes);
    title_action6_cached = false;
    pending_sequence = 0;
    pthread_mutex_unlock(&title_lock);
    if (old_pending) xcde_exit_caption_end(old_pending + TITLE_DIALOG + 0x10);
    if (menu.scrolled)
        LOG("[title-exit] title rows configured (Monado Options, Exit; virtual scroll %u rows across 7 slots)\n",
            menu.count);
    else
        LOG("[title-exit] spare title rows configured (Monado Options, Exit); existing actions preserved\n");
    return true;
}

// The authored action stored in this title row (TITLE_EXIT_ACTION / TITLE_MONADO_OPTIONS_ACTION), or -1.
static int32_t authored_row(uint64_t ui, uint64_t row) {
    uint64_t sequence;
    if (!title_owner(ui, &sequence) || row < ui + TITLE_ROWS || row >= ui + TITLE_ROWS + 7 * 8
            || (row - ui - TITLE_ROWS) % 8) return -1;
    pthread_mutex_lock(&title_lock);
    bool known = title_ui == ui;
    pthread_mutex_unlock(&title_lock);
    const int32_t action = (int32_t)LD32(row);
    return known && (action == TITLE_EXIT_ACTION || action == TITLE_MONADO_OPTIONS_ACTION) ? action : -1;
}

bool xcde_title_exit_row_is_exit(uint64_t ui, uint64_t row) { return authored_row(ui, row) == TITLE_EXIT_ACTION; }

bool xcde_title_exit_row_is_authored(uint64_t ui, uint64_t row) { return authored_row(ui, row) >= 0; }

bool xcde_title_exit_label(Cpu *c) {
    uint64_t ui = c->x[19], row = c->x[25];
    pthread_mutex_lock(&title_lock);
    bool known = title_ui == ui;
    pthread_mutex_unlock(&title_lock);
    if (known && row >= ui + TITLE_ROWS && row < ui + TITLE_ROWS + TITLE_VISIBLE_ROWS * 8 &&
            (row - ui - TITLE_ROWS) % 8 == 0 && guest_range(c->x[28], 0x60)) {
        unsigned slot = (unsigned)((row - ui - TITLE_ROWS) / 8);
        title_text_nodes[slot] = c->x[28];
        if ((int32_t)LD32(row) == 6 && guest_range(c->x[1], 16)) {
            title_action6_span[0] = LD64(c->x[1]);
            title_action6_span[1] = LD64(c->x[1] + 8);
            title_action6_cached = true;
        }
    }
    const int32_t action = authored_row(ui, row);
    if (action < 0) return false;
    if (c->x[0] != c->x[28] || !guest_range(c->x[28], 0x60))
        FATAL("[title-exit] invalid title text node\n");
    call(c, 0x700057c210ull, c->x[28],
         (uintptr_t)(action == TITLE_MONADO_OPTIONS_ACTION ? strings()->options_label : strings()->label));
    return true;
}

void xcde_title_exit_select(Cpu *c) {
    uint64_t ui = c->x[0];
    int32_t desired = (int32_t)c->x[1];
    pthread_mutex_lock(&title_lock);
    bool active = title_ui == ui && title_menu.scrolled;
    TitleExitMenu menu = title_menu;
    pthread_mutex_unlock(&title_lock);
    if (!active) return;
    TitleExitRow visible[TITLE_VISIBLE_ROWS];
    if (!xcde_title_exit_focus_action(&menu, desired, visible)) return;
    pthread_mutex_lock(&title_lock);
    if (title_ui == ui) title_menu = menu;
    pthread_mutex_unlock(&title_lock);
    title_sync_visible(c, ui, &menu, visible);
}

bool xcde_title_exit_move(Cpu *c) {
    uint64_t ui = c->x[0];
    int32_t delta = (int32_t)c->x[1];
    pthread_mutex_lock(&title_lock);
    bool active = title_ui == ui && title_menu.scrolled;
    TitleExitMenu menu = title_menu;
    pthread_mutex_unlock(&title_lock);
    if (!active) return false;
    int32_t cur = (int32_t)LD32(ui + TITLE_SELECTED);
    bool scroll_changed = false;
    TitleExitRow visible[TITLE_VISIBLE_ROWS];
    int32_t next = xcde_title_exit_step(&menu, cur, delta, visible, &scroll_changed);
    if (next < 0) return false;
    if (scroll_changed) {
        pthread_mutex_lock(&title_lock);
        if (title_ui == ui) title_menu = menu;
        pthread_mutex_unlock(&title_lock);
        title_sync_visible(c, ui, &menu, visible);
    }
    title_apply_cursor(c, ui, next);
    return true;
}

bool xcde_title_options_take_sound(void) { return atomic_exchange(&title_options_sound, false); }

uint32_t xcde_title_exit_action(uint64_t sequence, uint32_t action) {
    if (action == TITLE_MONADO_OPTIONS_ACTION) {
        uint64_t ui = sequence + TITLE_UI, owner;
        int32_t selected = (int32_t)LD32(ui + TITLE_SELECTED);
        if (!title_owner(ui, &owner) || owner != sequence || selected < 0 || selected >= 7 ||
                authored_row(ui, ui + TITLE_ROWS + selected * 8) != TITLE_MONADO_OPTIONS_ACTION)
            FATAL("[title-exit] Monado Options action has no matching selected row\n");
        // The patch (patches.py _title_confirm_action) sends UINT32_MAX down the native "nothing to do" path, so the
        // title menu stays as it is under the overlay; that path's reject sound becomes the confirm sound.
        atomic_store(&title_options_sound, true);
        LOG("[title-exit] Monado Options row: opening the overlay\n");
        menu_open_request();
        return UINT32_MAX;
    }
    if (action != TITLE_EXIT_ACTION) return action;
    uint64_t ui = sequence + TITLE_UI, owner;
    if (!title_owner(ui, &owner) || owner != sequence)
        FATAL("[title-exit] exit action has no matching title owner\n");
    int32_t selected = (int32_t)LD32(ui + TITLE_SELECTED);
    if (selected < 0 || selected >= 7 || !xcde_title_exit_row_is_exit(ui, ui + TITLE_ROWS + selected * 8))
        FATAL("[title-exit] exit action has no matching selected row\n");
    pthread_mutex_lock(&title_lock);
    pending_sequence = sequence;
    pthread_mutex_unlock(&title_lock);
    // Only the temporary action register uses the original confirmation route.
    // Its native reply is always completed as Cancel, never a story-mode switch.
    return 6;
}

bool xcde_title_exit_pending(uint64_t sequence) {
    pthread_mutex_lock(&title_lock);
    bool pending = sequence && pending_sequence == sequence && title_ui == sequence + TITLE_UI;
    pthread_mutex_unlock(&title_lock);
    return pending;
}

void xcde_title_exit_dialog(Cpu *c) {
    uint64_t sequence = c->x[19], descriptor = c->x[1];
    if (!xcde_title_exit_pending(sequence)) return;
    if (c->x[0] != sequence + TITLE_DIALOG || descriptor != c->sp + 0x20
            || !guest_range(descriptor, 0x80) || LD64(descriptor + 0x68) != 2
            || LD32(descriptor + 0x74) != 1)
        FATAL("[title-exit] confirmation descriptor differs from its checked layout\n");
    TitleExitStrings *text = strings();
    call(c, 0x7000591d90ull, descriptor + 8, 0);
    call(c, 0x7000591c10ull, descriptor + 8, (uintptr_t)text->title);
    call(c, 0x7000591d90ull, descriptor + 0x28, 0);
    call(c, 0x7000591c10ull, descriptor + 0x28, (uintptr_t)text->body);
    xcde_exit_caption_begin(sequence + TITLE_DIALOG + 0x10);
    // Choice references, count, style, default Cancel, callbacks and ownership
    // remain exactly as constructed by the original native dialog.
}

bool xcde_title_exit_reply(Cpu *c) {
    uint64_t callback = c->x[0], reply = c->x[1];
    if (!guest_range(callback, 0x18) || !guest_range(reply, 4)) return false;
    uint64_t sequence = LD64(callback + 0x10);
    if (!xcde_title_exit_pending(sequence)) return false;
    // The native delegate has a clone operation: its address may differ from
    // the title object's inline delegate. Match the checked type and owners.
    if (LD64(callback) != 0x7000b56608ull || LD64(callback + 8) != sequence + TITLE_DIALOG)
        FATAL("[title-exit] confirmation callback owner mismatch\n");
    bool confirmed = (int32_t)LD32(reply) == 0;
    pthread_mutex_lock(&title_lock);
    pending_sequence = 0;
    pthread_mutex_unlock(&title_lock);
    xcde_exit_caption_end(sequence + TITLE_DIALOG + 0x10);
    // Re-enter the original callback with our own No value after clearing the
    // pending hook. Do not mutate the UI-owned reply or copy its implementation.
    call(c, 0x70003c5ef0ull, callback, (uintptr_t)&strings()->no);
    if (confirmed) {
        LOG("[title-exit] exit confirmed; requesting ordinary guest cleanup\n");
        am_request_host_exit(plat_now_ns());
    } else LOG("[title-exit] exit cancelled; original title controller retained\n");
    return true;
}

void xcde_title_exit_check_dispatch(uint64_t sequence, uint32_t action) {
    (void)sequence;
    if (action == TITLE_EXIT_ACTION || action == TITLE_MONADO_OPTIONS_ACTION)
        FATAL("[title-exit] authored title action escaped native confirmation\n");
}

RT_ON_RESET(title_exit_reset) {
    pthread_mutex_lock(&title_lock);
    uint64_t old_pending = pending_sequence;
    title_ui = pending_sequence = 0;
    title_strings = NULL;
    memset(&title_menu, 0, sizeof title_menu);
    memset(title_text_nodes, 0, sizeof title_text_nodes);
    title_action6_cached = false;
    pthread_mutex_unlock(&title_lock);
    if (old_pending) xcde_exit_caption_end(old_pending + TITLE_DIALOG + 0x10);
}
