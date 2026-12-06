// [XCDE] GitHub #375: customizable Left/Right D-pad bindings during field exploration.
//
// In vanilla XCDE, D-pad Up toggles Auto-Run and D-pad Down opens the Quest Log during exploration,
// while plain D-pad Left/Right are unused in the field (they are used in battle for the Arts palette,
// in menus for navigation, and with shoulder modifiers for camera/UI).
//
// This module detects clean rising edges of D-pad Left/Right (with no L/R/ZL/ZR modifiers held) and
// feeds the configured action into XCDE's own field shortcut pipeline (f_7000535f90):
//   - Native shortcuts (System=1, Main Menu=2, Quest Log=3, Area Maps=4) go straight through
//     field_ctrl + 0x52c, inheriting all 16+ native field guards (combat, cutscenes, active menus,
//     tutorials, climbing/swimming/falling, Area Maps story locks).
//   - Change Time (f_70003c1610, size 0x388) rides the Main Menu (req=2) task pipeline so XCDE's own
//     guards, field-input lock (0x3d), time freeze (0.0f), and close-time unlock run natively, while
//     f_7000334940 redirects the single committed open from Main Menu to Change Time.
//   - Character switching (Previous/Next) checks that the field is active and not in combat before
//     requesting an XC3-style leader swap (runtime/hle/party.c), so battle Arts navigation is untouched.
#include "dpad_shortcuts.h"
#include "../hle.h"
#include "../settings.h"
#include <stdatomic.h>

enum {
    DPAD_BIT_L = 6,
    DPAD_BIT_R = 7,
    DPAD_BIT_ZL = 8,
    DPAD_BIT_ZR = 9,
    DPAD_BIT_LEFT = 12,
    DPAD_BIT_RIGHT = 14,
};

#define DPAD_MODIFIER_MASK ((1ull << DPAD_BIT_L) | (1ull << DPAD_BIT_R) | (1ull << DPAD_BIT_ZL) | (1ull << DPAD_BIT_ZR))
#define DPAD_PENDING_TTL_FRAMES 4u

// Guest routines (XCDE 2.0.0 main)
#define FN_FIELD_ROOT        0x7000549f20ull  // (field_ctrl) -> root
#define FN_ROOT_TO_FLAGS     0x7000592a30ull  // (&root) -> flags
#define FN_ROOT_TO_MENU_MGR  0x7000592a90ull  // (&root) -> menu_mgr
#define FN_FLAGS_LOCKED      0x70000e7ff0ull  // (flags, mask) -> bool
#define FN_MENU_QUEST_LOCKED 0x70000eca70ull  // (menu_mgr) -> bool
#define FN_QUEST_UNLOCKED    0x70000b4660ull  // (root) -> bool
#define FN_SEQ_GET_MGR       0x70002ef850ull  // (parent_seq) -> seq_mgr
#define FN_ALLOC             0x7000029660ull  // (size, alloc, align, tag, line) -> ptr
#define FN_CHANGE_TIME_CTOR  0x70003c1610ull  // (this, parent_seq)
#define FN_SEQ_PUSH          0x70001cb7e0ull  // (seq_mgr, seq, flag)
#define CHANGE_TIME_SIZE     0x388ull
#define MENU_ALLOC_TAG       0x70009bda22ull

extern uint64_t renderer_present_count(void);
extern void party_switch_request_direct(int step);

static _Atomic int g_pending_action = XCDE_DPAD_ACTION_NONE;
static _Atomic uint64_t g_pending_frame = 0;

// Two-stage redirect state (main game thread only):
// - g_armed_redirect is set in f_7000535f90 entry when Change Time injects req=2.
// - If f_7000535f90 passes all native guards and reaches f_7000539b60, g_armed_redirect is
//   promoted to g_active_redirect (which f_7000334940 consumes once).
// - If any native guard rejects, L_7000536240 clears g_armed_redirect so a later X press
//   still opens Main Menu normally.
static int g_armed_redirect = XCDE_DPAD_ACTION_NONE;
static int g_active_redirect = XCDE_DPAD_ACTION_NONE;

static bool range_ok(uint64_t address, uint64_t bytes) {
    return address >= GUEST_LO && address < GUEST_HI && bytes <= GUEST_HI - address;
}

static uint64_t call_guest5(Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1,
                            uint64_t x2, uint64_t x3, uint64_t x4) {
    Cpu saved = *c;
    if (!range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x400) return 0;
    c->x[0] = x0;
    c->x[1] = x1;
    c->x[2] = x2;
    c->x[3] = x3;
    c->x[4] = x4;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}

void xcde_dpad_shortcut_edge(uint64_t buttons, uint64_t frame) {
    static uint64_t prev_lr = 0;
    uint64_t cur_lr = buttons & ((1ull << DPAD_BIT_LEFT) | (1ull << DPAD_BIT_RIGHT));
    uint64_t rising = cur_lr & ~prev_lr;
    prev_lr = cur_lr;

    if (!rising || (buttons & DPAD_MODIFIER_MASK)) return;

    int action = XCDE_DPAD_ACTION_NONE;
    if (rising & (1ull << DPAD_BIT_LEFT))
        action = xcde_dpad_action_valid(g_settings.dpad_left_action);
    else if (rising & (1ull << DPAD_BIT_RIGHT))
        action = xcde_dpad_action_valid(g_settings.dpad_right_action);

    if (action == XCDE_DPAD_ACTION_NONE) return;
    atomic_store_explicit(&g_pending_frame, frame, memory_order_relaxed);
    atomic_store_explicit(&g_pending_action, action, memory_order_release);
}

void xcde_dpad_field_tick(Cpu *c) {
    int action = atomic_exchange_explicit(&g_pending_action, XCDE_DPAD_ACTION_NONE, memory_order_acq_rel);
    if (action == XCDE_DPAD_ACTION_NONE) return;

    uint64_t now = renderer_present_count();
    uint64_t pressed_at = atomic_load_explicit(&g_pending_frame, memory_order_relaxed);
    if (now > pressed_at && (now - pressed_at) > DPAD_PENDING_TTL_FRAMES) return;

    uint64_t field_ctrl = c->x[0];
    if (!range_ok(field_ctrl, 0x530)) return;
    if (LD32(field_ctrl + 0x52cull) != 0) return;  // a native menu shortcut is already pending this frame

    switch (action) {
    case XCDE_DPAD_ACTION_SYSTEM_MENU:
        ST32(field_ctrl + 0x52cull, 1u);
        break;
    case XCDE_DPAD_ACTION_MAIN_MENU:
        ST32(field_ctrl + 0x52cull, 2u);
        break;
    case XCDE_DPAD_ACTION_QUEST_LOG: {
        // Mirror f_7000539520's native Quest Log unlock checks before queueing req = 3.
        uint64_t root = call_guest5(c, FN_FIELD_ROOT, field_ctrl, 0, 0, 0, 0);
        if (!range_ok(root, 8) || !range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) break;
        uint64_t scratch = (c->sp - 0x80) & ~15ull;
        ST64(scratch, root);
        uint64_t menu_mgr = call_guest5(c, FN_ROOT_TO_MENU_MGR, scratch, 0, 0, 0, 0);
        if (!range_ok(menu_mgr, 8)) break;
        if ((call_guest5(c, FN_MENU_QUEST_LOCKED, menu_mgr, 0, 0, 0, 0) & 1) != 0) break;
        if ((call_guest5(c, FN_QUEST_UNLOCKED, root, 0, 0, 0, 0) & 1) == 0) break;
        ST32(field_ctrl + 0x52cull, 3u);
        break;
    }
    case XCDE_DPAD_ACTION_AREA_MAPS:
        ST32(field_ctrl + 0x52cull, 4u);
        break;
    case XCDE_DPAD_ACTION_CHANGE_TIME:
        g_armed_redirect = XCDE_DPAD_ACTION_CHANGE_TIME;
        ST32(field_ctrl + 0x52cull, 2u);
        break;
    case XCDE_DPAD_ACTION_PARTY_PREV:
    case XCDE_DPAD_ACTION_PARTY_NEXT: {
        // Only switch during field exploration (not in combat, where D-pad Left/Right moves the Arts cursor).
        uint64_t root = call_guest5(c, FN_FIELD_ROOT, field_ctrl, 0, 0, 0, 0);
        if (!range_ok(root, 8) || !range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) break;
        uint64_t scratch = (c->sp - 0x80) & ~15ull;
        ST64(scratch, root);
        uint64_t flags = call_guest5(c, FN_ROOT_TO_FLAGS, scratch, 0, 0, 0, 0);
        if (!range_ok(flags, 0x160)) break;
        if (((LD8(flags + 0x152ull) >> 1) & 1) != 0) break;  // in combat
        if ((LD8(flags + 0x154ull) & 1) == 0) break;          // field inactive
        if ((call_guest5(c, FN_FLAGS_LOCKED, flags, 1ull, 0, 0, 0) & 1) != 0) break;
        party_switch_request_direct(action == XCDE_DPAD_ACTION_PARTY_PREV ? -1 : 1);
        break;
    }
    default:
        break;
    }
}

void xcde_dpad_field_commit(void) {
    if (g_armed_redirect != XCDE_DPAD_ACTION_NONE) {
        g_active_redirect = g_armed_redirect;
        g_armed_redirect = XCDE_DPAD_ACTION_NONE;
    }
}

void xcde_dpad_field_clear(void) {
    g_armed_redirect = XCDE_DPAD_ACTION_NONE;
}

bool xcde_dpad_redirect_main_menu(Cpu *c) {
    int redirect = g_active_redirect;
    if (redirect == XCDE_DPAD_ACTION_NONE) return false;
    g_active_redirect = XCDE_DPAD_ACTION_NONE;

    if (redirect != XCDE_DPAD_ACTION_CHANGE_TIME) return false;

    uint64_t ctx = c->x[0];
    if (!range_ok(ctx, 0x10)) return false;
    uint64_t parent = LD64(ctx + 0);
    uint64_t handled_ptr = LD64(ctx + 8);
    if (!range_ok(parent, 0x20) || !range_ok(handled_ptr, 4)) return false;

    uint64_t seq_mgr = call_guest5(c, FN_SEQ_GET_MGR, parent, 0, 0, 0, 0);
    if (!range_ok(seq_mgr, 8)) return false;
    uint64_t alloc = LD64(seq_mgr);
    if (!range_ok(alloc, 8)) return false;

    uint64_t obj = call_guest5(c, FN_ALLOC, CHANGE_TIME_SIZE, alloc, 0x10ull, MENU_ALLOC_TAG, 0x3aull);
    if (!range_ok(obj, CHANGE_TIME_SIZE)) return false;

    call_guest5(c, FN_CHANGE_TIME_CTOR, obj, parent, 0, 0, 0);
    call_guest5(c, FN_SEQ_PUSH, seq_mgr, obj, 1ull, 0, 0);
    ST32(handled_ptr, 1u);
    return true;
}
