// [XCDE] GitHub #375: customizable Left/Right D-pad bindings during field exploration.
//
// In vanilla XCDE, D-pad Up toggles Auto-Run and D-pad Down opens the Quest Log during exploration,
// while plain D-pad Left/Right are unused in the field (they are used in battle for the Arts palette,
// in menus for navigation, and with shoulder modifiers for camera/UI).
//
// This module detects clean rising edges of D-pad Left/Right (with no L/R/ZL/ZR modifiers held) and
// feeds the configured action into XCDE's own field shortcut pipeline (f_7000535f90):
//   - Native shortcuts (System=1, Main Menu=2, Area Map=3, Quest Log=4; GH-407) go straight through
//     field_ctrl + 0x52c, inheriting all 16+ native field guards (combat, cutscenes, active menus,
//     tutorials, climbing/swimming/falling, Area Maps story locks).
//   - Main Menu submenus (Change Time, Items, Change Equipment, Arts, Skill Trees, Affinity Chart,
//     Collectopaedia, Heart-to-Hearts, Achievements) ride the Main Menu (req=2) task pipeline so
//     XCDE's own guards, field-input lock (0x3d), time freeze (0.0f), and close-time unlock run
//     natively, while f_7000334940 redirects the single committed open to the requested submenu
//     (after checking each submenu's native story / Future Connected unlock guard).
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
#define FN_ROOT_TO_HUD_MGR   0x7000592c10ull  // (&root) -> hud_mgr (f_7000535f90 req4 guard)
#define FN_HUD_GET           0x7000542880ull  // (hud_mgr) -> hud (*(hud_mgr + 0x60))
#define FN_ROOT_TO_APP_SYS   0x70005931b0ull  // (&root) -> app_sys
#define FN_APP_UI_INPUT      0x700058ed30ull  // (app_sys) -> ui_input (*(app_sys + 0x40))
#define FN_MC_IS_VISIBLE     0x70001b4500ull  // (mc_ref) -> bool (MovieClip visible/active)
#define FN_FLAGS_LOCKED      0x70000e7ff0ull  // (flags, mask) -> bool
#define FN_MENU_AREA_LOCKED  0x70000eca70ull  // (menu_mgr) -> bool: req3 queue guard (f_7000539520)
#define FN_AREA_UNLOCKED     0x70000b4660ull  // (root) -> bool: req3 queue guard (f_7000539520)
#define FN_SEQ_GET_MGR       0x70002ef850ull  // (parent_seq) -> seq_mgr
#define FN_ALLOC             0x7000029660ull  // (size, alloc, align, tag, line) -> ptr
#define FN_SEQ_PUSH          0x70001cb7e0ull  // (seq_mgr, seq, flag)
#define MENU_ALLOC_TAG       0x70009bda22ull
#define GOT_NAVI_LISTENER_VT 0x7000b8d2c8ull  // GOT slot for Navi_mc input listener vtable (+0x10)

typedef struct {
    int action;
    uint64_t size;
    uint64_t ctor;
    uint64_t lock_fn;     // 0 = always unlocked; else (root) -> bit0=1 when locked/hidden
    bool main_game_only;  // true = hidden in Future Connected (flags + 0x150 bit 3)
    bool pass_zero_x2;    // true = ctor takes (obj, parent, 0)
} DpadSubmenuSpec;

// Verified against Main Menu dispatcher f_700036c390 and unlock builder f_70003674d0.
// GH-407: the Collectopaedia / Heart-to-Hearts entries were transposed in this table.
static const DpadSubmenuSpec k_submenu_specs[] = {
    {XCDE_DPAD_ACTION_CHANGE_TIME,     0x388ull,  0x70003c1610ull, 0,               false, false},
    {XCDE_DPAD_ACTION_ITEMS,           0x5108ull, 0x7000352f20ull, 0,               false, true},
    {XCDE_DPAD_ACTION_EQUIPMENT,       0x8a50ull, 0x70002f5e00ull, 0,               false, false},
    {XCDE_DPAD_ACTION_ARTS,            0xe78ull,  0x70002c0bb0ull, 0x70000cca20ull, false, false},
    {XCDE_DPAD_ACTION_SKILL_TREES,     0x2a98ull, 0x70003a75d0ull, 0x70000ba210ull, true,  false},
    {XCDE_DPAD_ACTION_AFFINITY_CHART,  0x140ull,  0x700035b370ull, 0x70000cc850ull, true,  false},
    {XCDE_DPAD_ACTION_COLLECTOPAEDIA,  0xb78ull,  0x70002edf40ull, 0x70000cc8e0ull, false, false},
    {XCDE_DPAD_ACTION_HEART_TO_HEARTS, 0x2ad0ull, 0x70002cb380ull, 0x70000cc970ull, false, false},
    {XCDE_DPAD_ACTION_ACHIEVEMENTS,    0x9e8ull,  0x70003829a0ull, 0x70000ccba0ull, true,  false},
};

static const DpadSubmenuSpec *find_submenu_spec(int action) {
    for (size_t i = 0; i < sizeof k_submenu_specs / sizeof k_submenu_specs[0]; i++)
        if (k_submenu_specs[i].action == action) return &k_submenu_specs[i];
    return NULL;
}

extern uint64_t renderer_present_count(void);
extern void party_switch_request_direct(int step);

static _Atomic int g_pending_action = XCDE_DPAD_ACTION_NONE;
static _Atomic uint64_t g_pending_frame = 0;

// Two-stage redirect state (main game thread only):
// - g_armed_redirect is set in f_7000535f90 entry when a redirected submenu injects req=2.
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

// [XCDE] GitHub #432: Pre-combat enemy targeting / Battle Palette open.
// Mirrors f_7000535f90's req=4 guard: while initiating combat, flags+0x152 bit 1 (in combat)
// is still 0, but hud+0x133e0 bit 0 is set and D-pad Left/Right selects the opening Art.
static bool combat_init_open(Cpu *c, uint64_t root) {
    if (!range_ok(root, 8) || !range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) return false;
    uint64_t scratch = (c->sp - 0x80) & ~15ull;
    ST64(scratch, root);
    uint64_t hud_mgr = call_guest5(c, FN_ROOT_TO_HUD_MGR, scratch, 0, 0, 0, 0);
    if (!range_ok(hud_mgr, 0x68)) return false;
    uint64_t hud = call_guest5(c, FN_HUD_GET, hud_mgr, 0, 0, 0, 0);
    if (!range_ok(hud, 0x133e4)) return false;
    return (LD8(hud + 0x133e0ull) & 1) != 0;
}

// [XCDE] GitHub #432: Field Quest Helper / Navigation tracker (Navi_mc, toggled with ZR).
// Navi_mc registers its input listener (navi + 0x68) on ui_input + 0x40 (priority 0) and
// consumes D-pad Left (0x207) / Right (0x208) whenever its Open_mc controller (navi + 0x218)
// is active and open (f_700034f1b0).
static bool quest_tracker_open(Cpu *c, uint64_t root) {
    if (!range_ok(root, 8) || !range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) return false;
    if (!range_ok(GOT_NAVI_LISTENER_VT, 8)) return false;
    uint64_t vt_sym = LD64(GOT_NAVI_LISTENER_VT);
    if (!vt_sym) return false;
    uint64_t navi_vt = vt_sym + 0x10ull;

    uint64_t scratch = (c->sp - 0x80) & ~15ull;
    ST64(scratch, root);
    uint64_t app_sys = call_guest5(c, FN_ROOT_TO_APP_SYS, scratch, 0, 0, 0, 0);
    if (!range_ok(app_sys, 0x48)) return false;
    uint64_t ui_input = call_guest5(c, FN_APP_UI_INPUT, app_sys, 0, 0, 0, 0);
    if (!range_ok(ui_input, 0x60)) return false;

    uint64_t list0 = ui_input + 0x40ull;
    uint64_t cur = LD64(list0 + 8ull);
    for (int steps = 0; steps < 64 && cur != list0; steps++) {
        if (cur < GUEST_LO + 8 || !range_ok(cur - 8ull, 0x20)) break;
        uint64_t listener = cur - 8ull;
        if (LD64(listener) == navi_vt) {
            uint64_t navi = LD64(listener + 0x18ull);
            if (!range_ok(navi, 0x220)) return false;
            uint64_t open_mc = LD64(navi + 0x218ull);
            if (!range_ok(open_mc, 0x20)) return false;
            bool active = (LD8(open_mc + 0x1bull) != 0) || (LD8(open_mc + 0x19ull) != 0);
            if (!active && LD64(open_mc + 8ull) != 0)
                active = (call_guest5(c, FN_MC_IS_VISIBLE, open_mc + 8ull, 0, 0, 0, 0) & 1) != 0;
            return active && LD8(open_mc + 0x18ull) != 0;
        }
        uint64_t next = LD64(cur + 8ull);
        if (next == cur) break;
        cur = next;
    }
    return false;
}

static bool submenu_unlocked(Cpu *c, uint64_t root, const DpadSubmenuSpec *spec) {
    if (!spec->lock_fn && !spec->main_game_only) return true;
    if (!range_ok(root, 8)) return false;
    if (spec->main_game_only) {
        if (!range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) return false;
        uint64_t scratch = (c->sp - 0x80) & ~15ull;
        ST64(scratch, root);
        uint64_t flags = call_guest5(c, FN_ROOT_TO_FLAGS, scratch, 0, 0, 0, 0);
        if (!range_ok(flags, 0x160)) return false;
        if (((LD64(flags + 0x150ull) >> 3) & 1) != 0) return false;  // Future Connected
    }
    if (spec->lock_fn && (call_guest5(c, spec->lock_fn, root, 0, 0, 0, 0) & 1) != 0)
        return false;
    return true;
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

    uint64_t root = call_guest5(c, FN_FIELD_ROOT, field_ctrl, 0, 0, 0, 0);
    if (!range_ok(root, 8)) return;
    if (combat_init_open(c, root) || quest_tracker_open(c, root)) return;  // [XCDE] GitHub #432

    switch (action) {
    case XCDE_DPAD_ACTION_SYSTEM_MENU:
        ST32(field_ctrl + 0x52cull, 1u);
        break;
    case XCDE_DPAD_ACTION_MAIN_MENU:
        ST32(field_ctrl + 0x52cull, 2u);
        break;
    case XCDE_DPAD_ACTION_QUEST_LOG:
        // req = 4: the validator applies the native Quest Log guards itself.
        ST32(field_ctrl + 0x52cull, 4u);
        break;
    case XCDE_DPAD_ACTION_AREA_MAPS: {
        // req = 3 is the current-area map (vanilla Y shortcut), not the Quest Log (GH-407).
        // Mirror f_7000539520's queue guards, which the validator does not re-check for req 3.
        if (!range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) break;
        uint64_t scratch = (c->sp - 0x80) & ~15ull;
        ST64(scratch, root);
        uint64_t menu_mgr = call_guest5(c, FN_ROOT_TO_MENU_MGR, scratch, 0, 0, 0, 0);
        if (!range_ok(menu_mgr, 8)) break;
        if ((call_guest5(c, FN_MENU_AREA_LOCKED, menu_mgr, 0, 0, 0, 0) & 1) != 0) break;
        if ((call_guest5(c, FN_AREA_UNLOCKED, root, 0, 0, 0, 0) & 1) == 0) break;
        ST32(field_ctrl + 0x52cull, 3u);
        break;
    }
    case XCDE_DPAD_ACTION_PARTY_PREV:
    case XCDE_DPAD_ACTION_PARTY_NEXT: {
        // Only switch during field exploration (not in combat, where D-pad Left/Right moves the Arts cursor).
        if (!range_ok(c->sp, 1) || c->sp < GUEST_LO + 0x100) break;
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
    default: {
        const DpadSubmenuSpec *spec = find_submenu_spec(action);
        if (!spec || !submenu_unlocked(c, root, spec)) break;
        g_armed_redirect = action;
        ST32(field_ctrl + 0x52cull, 2u);
        break;
    }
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

    const DpadSubmenuSpec *spec = find_submenu_spec(redirect);
    if (!spec) return false;

    uint64_t ctx = c->x[0];
    if (!range_ok(ctx, 0x10)) return false;
    uint64_t parent = LD64(ctx + 0);
    uint64_t handled_ptr = LD64(ctx + 8);
    if (!range_ok(parent, 0x20) || !range_ok(handled_ptr, 4)) return false;

    uint64_t seq_mgr = call_guest5(c, FN_SEQ_GET_MGR, parent, 0, 0, 0, 0);
    if (!range_ok(seq_mgr, 8)) return false;
    uint64_t alloc = LD64(seq_mgr);
    if (!range_ok(alloc, 8)) return false;

    uint64_t obj = call_guest5(c, FN_ALLOC, spec->size, alloc, 0x10ull, MENU_ALLOC_TAG, 0x3aull);
    if (!range_ok(obj, spec->size)) return false;

    call_guest5(c, spec->ctor, obj, parent, spec->pass_zero_x2 ? 0ull : 0ull, 0, 0);
    call_guest5(c, FN_SEQ_PUSH, seq_mgr, obj, 1ull, 0, 0);
    ST32(handled_ptr, 1u);
    return true;
}
