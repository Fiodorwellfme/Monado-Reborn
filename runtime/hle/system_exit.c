// [XCDE] (ported from Monado II, MIT; LINUX-033) authored System-menu extension using the selected game's
// existing row widgets, font, ListCursor navigation and confirmation. Both Monado Options (logical item 6,
// runtime/ui/menu_vk.cpp menu_open_request) and Exit to desktop (logical item 7) are ALWAYS present: when the
// layout resource has rect_bar_08_mc all 8 rows show at once; otherwise (standard 7-row XCDE layout, or even 6)
// the native ListCursor scrolls the available physical rows across all 8 items. Native six widgets are constructed
// normally in a separate, extended guest allocation: the original inline storage ends immediately before its
// owner's live fields. No game implementation, layout, text table, image or font is included here.
#include "../hle.h"
#include "host_exit.h"
#include "system_exit.h"
#include "desktop_exit_caption.h"
#include <math.h>
#include <stdatomic.h>

void menu_open_request(void);  // runtime/ui/menu_vk.cpp (headless: runtime/host/stubs.c)

// Rows are 0x90 bytes from ui + 0x30; each one's +0x80 points back at it and +0x88 holds its layout id.
// Logical order: 0..4 = native 0..4 (Save, Load, Expert Mode, Tutorials, Options),
// 5 = Monado Options, 6 = native 5 (Title Screen), 7 = Exit to desktop.
enum { ROW_BYTES = 0x90, ROW_BASE = 0x30, ROW_SELF = 0x80, ROW_NODE_ID = 0x88,
       FIRST_EXTRA = 6, UI_BYTES = ROW_BASE + 8 * ROW_BYTES, UI_OWNER_POINTER = 0x400,
       SYSTEM_OPTIONS_LOGICAL = 5, SYSTEM_TITLE_LOGICAL = 6, SYSTEM_EXIT_LOGICAL = 7 };
_Static_assert(ROW_BASE + FIRST_EXTRA * ROW_BYTES == 0x390, "checked seventh-row layout");

static int system_native_index(int logical) {
    if (logical >= 0 && logical < SYSTEM_OPTIONS_LOGICAL) return logical;
    if (logical == SYSTEM_TITLE_LOGICAL) return 5;
    return -1;
}

static uint64_t row_at(uint64_t ui, int index) { return ui + ROW_BASE + (uint64_t)index * ROW_BYTES; }

typedef struct SystemExitBinding {
    struct SystemExitBinding *next;
    uint64_t ui, sequence, child, dialog_context;
    uint64_t clone_res, clone_root, clone_group;  // independent layout clone for 8th physical row (Exit)
    bool live, pending, constructing, extra, options, scrolled, native_labels_valid, in_native_help;
    int exit_index, options_index;  // logical row indices of the authored rows (5 = Monado Options, 7 = Exit)
    int visible, synced_top;        // physical row count (6..8) and currently rendered scroll_top
    uint64_t label_nodes[8];        // text node per physical row widget
    uint64_t native_labels[6][2];   // cached localized {ptr, len} spans for native items 0..5
} SystemExitBinding;

typedef struct {
    char row[32], title[32], body[96], help[96];
    char node[32], text_node[64], help_node[32];
    char options_row[32], options_help[96], node8[32];
} SystemExitStrings;

static _Atomic bool options_confirm_sound;  // the next rejected-selection sound is the Options row's confirm

static pthread_mutex_t system_lock = PTHREAD_MUTEX_INITIALIZER;
static SystemExitBinding *bindings;
static SystemExitStrings *text;

bool xcde_system_menu_active(void) {
    pthread_mutex_lock(&system_lock);
    bool active = false;
    for (SystemExitBinding *b = bindings; b && !active; b = b->next)
        active = b->live;
    pthread_mutex_unlock(&system_lock);
    return active;
}

static bool range(uint64_t address, uint64_t bytes) {
    return address >= GUEST_LO && address < GUEST_HI && bytes <= GUEST_HI - address;
}

static SystemExitStrings *strings(void) {
    pthread_mutex_lock(&system_lock);
    if (!text) {
        text = hle_alloc(sizeof *text);
        strcpy(text->row, "Exit to desktop");
        strcpy(text->title, "Exit game?");
        strcpy(text->body, "Exit to desktop? Unsaved progress will be lost.");
        strcpy(text->help, "Exit to desktop. Unsaved progress will be lost.");
        strcpy(text->node, "rect_bar_07_mc");
        strcpy(text->text_node, "common_window_menu_mc/rect_text_mc");
        strcpy(text->help_node, "rect_tect_Main00_mc");
        strcpy(text->options_row, "Monado Options");
        strcpy(text->options_help, "Open the Monado Options overlay: graphics, audio, HUD, controls and cheats.");
        strcpy(text->node8, "rect_bar_08_mc");
    }
    SystemExitStrings *result = text;
    pthread_mutex_unlock(&system_lock);
    return result;
}

static SystemExitBinding *find_ui(uint64_t ui) {
    SystemExitBinding *found = NULL;
    pthread_mutex_lock(&system_lock);
    for (SystemExitBinding *b = bindings; b; b = b->next)
        if (b->live && b->ui == ui) { found = b; break; }
    pthread_mutex_unlock(&system_lock);
    if (found && (!range(ui, UI_BYTES) || !range(found->sequence, 0x410)
            || LD64(found->sequence + UI_OWNER_POINTER) != ui))
        FATAL("[system-exit] native System UI owner mismatch\n");
    return found;
}

static SystemExitBinding *find_sequence(uint64_t sequence) {
    if (!range(sequence, 0x410)) return NULL;
    SystemExitBinding *b = find_ui(LD64(sequence + UI_OWNER_POINTER));
    return b && b->sequence == sequence ? b : NULL;
}

static SystemExitBinding *find_child(uint64_t child) {
    SystemExitBinding *found = NULL;
    pthread_mutex_lock(&system_lock);
    for (SystemExitBinding *b = bindings; b; b = b->next)
        if (b->live && b->extra && b->pending && b->child == child) { found = b; break; }
    pthread_mutex_unlock(&system_lock);
    if (found && (!range(child, 0xa8) || LD64(child + 8) != found->sequence
            || find_sequence(found->sequence) != found))
        FATAL("[system-exit] native confirmation owner mismatch\n");
    return found;
}

static uint64_t call(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1,
                     uint64_t x2, uint64_t x3, uint64_t x4) {
    Cpu saved = *c;
    if (!range(c->sp, 1) || c->sp < GUEST_LO + 0x400)
        FATAL("[system-exit] invalid guest helper stack\n");
    c->x[0] = x0; c->x[1] = x1; c->x[2] = x2; c->x[3] = x3; c->x[4] = x4;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, function);
    uint64_t result = c->x[0];
    *c = saved;
    return result;
}

static void call_span(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1, uint64_t *out0, uint64_t *out1) {
    Cpu saved = *c;
    if (!range(c->sp, 1) || c->sp < GUEST_LO + 0x400)
        FATAL("[system-exit] invalid guest helper stack\n");
    c->x[0] = x0; c->x[1] = x1;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, function);
    *out0 = c->x[0];
    *out1 = c->x[1];
    *c = saved;
}

static uint64_t call_x8(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1, uint64_t x8,
                        const float *scalars, uint32_t *float_out) {
    Cpu saved = *c;
    if (!range(c->sp, 1) || c->sp < GUEST_LO + 0x800)
        FATAL("[system-exit] invalid guest helper stack\n");
    c->x[0] = x0; c->x[1] = x1; c->x[8] = x8;
    if (scalars) {
        c->v[0] = c->v[1] = 0;
        memcpy(&c->v[0], &scalars[0], 4);
        memcpy(&c->v[1], &scalars[1], 4);
    }
    c->sp = (c->sp - 0x800) & ~15ull;
    guest_call(c, function);
    uint64_t result = c->x[0];
    if (float_out) memcpy(float_out, &c->v[0], 4);
    *c = saved;
    return result;
}

static void system_clone_release(Cpu *c, SystemExitBinding *b) {
    uint64_t res = b->clone_res, root = b->clone_root;
    b->clone_res = b->clone_root = b->clone_group = 0;
    if (range(root, 0x98)) {
        uint64_t lower = LD64(root + 0x38);
        if (range(lower, 0x280)) call(c, 0x700074ea30ull, lower, 0, 0, 0, 0);
    }
    if (!range(res, 0x20)) return;
    uint32_t refs = LD32(res + 0x18);
    if (!refs || refs > 0x100000u) return;
    ST32(res + 0x18, refs - 1);
    if (refs == 1) {
        uint64_t vtable = LD64(res);
        if (range(vtable, 0x10) && range(LD64(vtable + 8), 4))
            call(c, LD64(vtable + 8), res, 0, 0, 0, 0);
    }
}

static void system_clone_sync(Cpu *c, const SystemExitBinding *b) {
    if (!b->clone_root || !b->clone_group) return;
    uint64_t orig = LD64(b->ui + 8), clone = b->clone_root;
    if (!range(orig, 0x98) || !range(clone, 0x98)) return;
    uint64_t count = LD64(clone + 0x70);
    if (!count || count > 256 || LD64(orig + 0x70) != count) return;
    uint64_t cnodes = LD64(clone + 0x68), onodes = LD64(orig + 0x68);
    if (!range(cnodes, count * 32) || !range(onodes, count * 32)) return;
    uint64_t scratch = (c->sp - 0x40) & ~15ull;
    // Mirror ancestor timelines from the original System layout so the 8th row enters/exits in lockstep.
    uint32_t id1 = LD32(b->ui + 0x14);
    if (id1 < count) {
        int at = (int)id1;
        for (uint64_t depth = 0; depth < count && at >= 0 && (uint64_t)at < count; ++depth) {
            uint64_t dst = LD64(cnodes + (uint64_t)at * 32);
            uint64_t src = LD64(onodes + (uint64_t)at * 32);
            if (range(dst, 0x288) && range(src, 0x288) && range(LD64(src + 0x280), 0x24)) {
                ST64(scratch, src);
                uint32_t idx = (uint32_t)call(c, 0x70007499d0ull, scratch, 0, 0, 0, 0);
                uint32_t time_bits = 0;
                call_x8(c, 0x7000749a10ull, scratch, 0, 0, NULL, &time_bits);
                // Lag the clone by two 30fps frames: the cloned rect_bar_07 otherwise inherits Monado
                // Options' entry timing and fades in before Title Screen, instead of last like Exit.
                float lagged;
                memcpy(&lagged, &time_bits, 4);
                lagged -= 2.0f / 30.0f;
                if (lagged < 0.f) lagged = 0.f;
                memcpy(&time_bits, &lagged, 4);
                if (idx != UINT32_MAX) {
                    ST64(scratch, dst);
                    call(c, 0x7000749c00ull, scratch, idx, 0, 0, 0);
                    float vals[2] = {0, 0};
                    memcpy(&vals[0], &time_bits, 4);
                    call_x8(c, 0x7000749a50ull, scratch, 0, 0, vals, NULL);
                }
            }
            at = (int32_t)LD32(cnodes + (uint64_t)at * 32 + 0x14);
        }
        // Compute exact 1-row Y spacing from native rows 5 and 6 in the original rows container.
        float dy = 56.f;
        uint64_t orig_group = LD64(onodes + (uint64_t)id1 * 32);
        int32_t n5 = (int32_t)LD32(row_at(b->ui, 5) + ROW_NODE_ID);
        int32_t n6 = (int32_t)LD32(row_at(b->ui, 6) + ROW_NODE_ID);
        if (range(orig_group, 0x2d0) && n5 >= 0 && n6 >= 0 && n5 < 64 && n6 < 64) {
            uint64_t anim = LD64(orig_group + 0x2c8);
            if (range(anim, 0x38)) {
                uint64_t frames = LD64(anim + 0x30);
                uint64_t need = (uint64_t)(n5 > n6 ? n5 : n6) * 0x6c + 0x6c;
                if (range(frames, need)) {
                    float y5 = 0.f, y6 = 0.f;
                    memcpy(&y5, (const void *)(uintptr_t)(frames + (uint64_t)n5 * 0x6c + 4), 4);
                    memcpy(&y6, (const void *)(uintptr_t)(frames + (uint64_t)n6 * 0x6c + 4), 4);
                    float measured = (y6 - y5) * 1280.f;
                    if (isfinite(measured) && fabsf(measured) > 10.f && fabsf(measured) < 200.f)
                        dy = measured;
                }
            }
        }
        const float shift[2] = {0.f, dy};
        call_x8(c, 0x700074e6a0ull, b->clone_group, 0, 0, shift, NULL);
    }
}

// Create an independent clone of the System layout, hide everything except rect_bar_07_mc,
// and attach it as the 8th physical row widget (shifted 1 row below rect_bar_07_mc).
static bool system_add_cloned_row8(Cpu *c, SystemExitBinding *b, uint64_t context,
                                   const char *label_text, uint64_t enabled) {
    uint64_t ui = b->ui, orig_root = LD64(ui + 8);
    if (!range(b->sequence + 0x60, 8) || !LD64(b->sequence + 0x60)) return false;
    uint64_t scratch = (c->sp - 0x80) & ~15ull;
    ST64(scratch, 0);
    call_x8(c, 0x70002ef9b0ull, b->sequence, b->sequence + 0x60, scratch, NULL, NULL);
    uint64_t clone_res = LD64(scratch);
    if (!range(clone_res, 0x20)) return false;
    uint64_t clone_root = call(c, 0x7000579860ull, clone_res, 0, 0, 0, 0);
    if (!range(clone_root, 0x98) || clone_root == orig_root) {
        b->clone_res = clone_res;
        system_clone_release(c, b);
        return false;
    }
    uint32_t id1 = LD32(ui + 0x14);
    uint64_t count = LD64(clone_root + 0x70), n_parts = LD64(clone_root + 0x80);
    uint64_t nodes = LD64(clone_root + 0x68), parts = LD64(clone_root + 0x78);
    if (!count || count > 256 || id1 >= count || n_parts > 1024
            || !range(nodes, count * 32) || (n_parts && !range(parts, n_parts * 16))) {
        b->clone_res = clone_res; b->clone_root = clone_root;
        system_clone_release(c, b);
        return false;
    }
    // Look up rect_bar_07_mc inside the cloned layout.
    ST64(scratch, UINT64_MAX);
    if (!(call(c, 0x700057a8a0ull, clone_root, scratch, id1, (uintptr_t)strings()->node, 0) & 1)) {
        b->clone_res = clone_res; b->clone_root = clone_root;
        system_clone_release(c, b);
        return false;
    }
    uint64_t node7 = call(c, 0x700057a800ull, clone_root, scratch, 0, 0, 0);
    if (!range(node7, 0x48)) {
        b->clone_res = clone_res; b->clone_root = clone_root;
        system_clone_release(c, b);
        return false;
    }
    uint64_t vtable = LD64(node7);
    uint64_t row_root = call(c, 0x7000579860ull, node7, 0, 0, 0, 0);
    uint64_t label = range(row_root, 0x20)
        ? call(c, 0x700057a770ull, row_root, (uintptr_t)strings()->text_node, 0, 0, 0) : 0;
    if (!range(vtable, 0x28) || !range(LD64(vtable + 0x20), 4) || !range(label, 0x60)) {
        b->clone_res = clone_res; b->clone_root = clone_root;
        system_clone_release(c, b);
        return false;
    }
    // Prune the clone: keep only id1's ancestor chain and rect_bar_07_mc itself.
    bool keep[256] = {0};
    int at = (int)id1;
    for (uint64_t depth = 0; depth < count && at >= 0 && (uint64_t)at < count; ++depth) {
        keep[at] = true;
        at = (int32_t)LD32(nodes + (uint64_t)at * 32 + 0x14);
    }
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t n = LD64(nodes + i * 32);
        if (range(n, 0x280)) call(c, 0x700074ea30ull, n, (i == 0 || keep[i]) ? 1 : 0, 0, 0, 0);
    }
    uint64_t node7_scene = LD64(node7 + 0x38);
    for (uint64_t i = 0; i < n_parts; ++i) {
        uint64_t p = LD64(parts + i * 16);
        if (!range(p, 0x48)) continue;
        uint64_t ps = LD64(p + 0x38);
        if (range(ps, 0x280)) call(c, 0x700074ea30ull, ps, (p == node7 || ps == node7_scene) ? 1 : 0, 0, 0, 0);
    }
    // Attach clone_node7 as the 8th physical widget at row_at(ui, 7).
    const uint64_t row = row_at(ui, FIRST_EXTRA + 1);
    ST64(scratch + 0x10, node7);
    call(c, 0x7000261640ull, row, scratch + 0x10, context, 153, 0);
    ST64(row + ROW_SELF, row);
    ST32(row + ROW_NODE_ID, UINT32_MAX);  // never touch original_root's rect_bar_07_mc on focus
    call(c, LD64(vtable + 0x20), node7, 1, 0, 0, 0);
    call(c, 0x7000261c10ull, row, 0, 0, 0, 0);
    call(c, 0x7000261c70ull, row, 0, 0, 0, 0);
    call(c, 0x70002619b0ull, row, 0, 0, 0, 0);
    call(c, 0x7000261ac0ull, row, enabled, 0, 0, 0);
    call(c, 0x700057c210ull, label, (uintptr_t)label_text, 0, 0, 0);
    b->clone_res = clone_res;
    b->clone_root = clone_root;
    b->clone_group = LD64(nodes + (uint64_t)id1 * 32);
    return true;
}

static uint64_t system_widget_label_node(Cpu *c, uint64_t ui, int index) {
    uint64_t node = LD64(row_at(ui, index) + 0x10);
    if (!range(node, 0x20)) return 0;
    uint64_t row_root = call(c, 0x7000579860ull, node, 0, 0, 0, 0);
    if (!range(row_root, 0x20)) return 0;
    uint64_t label = call(c, 0x700057a770ull, row_root, (uintptr_t)strings()->text_node, 0, 0, 0);
    return range(label, 0x60) ? label : 0;
}

static void system_cache_native_labels(Cpu *c, SystemExitBinding *b, uint64_t context) {
    b->native_labels_valid = false;
    uint64_t lang_ptr = LD64(0x7000b83890ull);
    if (!range(lang_ptr, 2)) return;
    int32_t lang = (int32_t)(int16_t)LD16(lang_ptr);
    uint64_t mgr = call(c, 0x70000ae8e0ull, context, 0, 0, 0, 0);
    uint64_t table = call(c, 0x700006b270ull, mgr, 0x43, 0, 0, 0);
    for (unsigned i = 0; i < 6; ++i) {
        uint32_t msg_id = LD32(0x70009d6408ull + (uint64_t)i * 4);
        uint64_t idx = call(c, 0x70000624b0ull, table, 0x70009ab7eaull, msg_id, (uint32_t)lang, 0);
        call_span(c, 0x7000062620ull, table, (uint32_t)idx, &b->native_labels[i][0], &b->native_labels[i][1]);
    }
    b->native_labels_valid = true;
}

static uint64_t system_item_enabled(const SystemExitBinding *b, int item) {
    uint32_t mask = LD32(b->sequence + 0x50);
    if (item == b->options_index) return 1;
    if (item == b->exit_index) return (mask >> 5) & 1;
    int native = system_native_index(item);
    return native >= 0 ? ((mask >> (unsigned)native) & 1) : 0;
}

static void system_sync_window(Cpu *c, SystemExitBinding *b, int scroll_top) {
    SystemExitStrings *s = strings();
    uint64_t scratch = (c->sp - 0x40) & ~15ull;
    for (int v = 0; v < b->visible; ++v) {
        int item = scroll_top + v;
        int native = system_native_index(item);
        uint64_t row = row_at(b->ui, v);
        uint64_t label = b->label_nodes[v];
        if (range(label, 0x60)) {
            if (native >= 0 && b->native_labels_valid) {
                ST64(scratch, b->native_labels[native][0]);
                ST64(scratch + 8, b->native_labels[native][1]);
                call(c, 0x700057c160ull, label, scratch, 0, 0, 0);
            } else if (item == b->options_index) {
                call(c, 0x700057c210ull, label, (uintptr_t)s->options_row, 0, 0, 0);
            } else if (item == b->exit_index) {
                call(c, 0x700057c210ull, label, (uintptr_t)s->row, 0, 0, 0);
            }
        }
        uint64_t badge = 0;
        if (native >= 0) {
            uint32_t flag = LD32(0x7000ba4b28ull + (uint64_t)native * 4);
            badge = call(c, 0x70001bb410ull, LD64(b->ui), flag, 0, 0, 0) & 1;
        }
        call(c, 0x7000261c10ull, row, badge, 0, 0, 0);
        call(c, 0x7000261ac0ull, row, system_item_enabled(b, item), 0, 0, 0);
    }
    b->synced_top = scroll_top;
}

// Attach the resource's unused row node `node_name` as native row `index`. Preflights every node before creating
// an owning widget or making it visible; false leaves the row (and the layout) untouched.
// Lookups only (no widget, no visibility change): the node, its id in scratch + 4, and its label node.
static bool system_row_node(Cpu *c, uint64_t ui, uint64_t scratch, const char *node_name,
                            uint64_t *node, uint64_t *label) {
    uint64_t root = LD64(ui + 8);
    ST64(scratch, UINT64_MAX);
    if (!(call(c, 0x700057a8a0ull, root, scratch, LD32(ui + 0x14), (uintptr_t)node_name, 0) & 1))
        return false;
    *node = call(c, 0x700057a800ull, root, scratch, 0, 0, 0);
    if (!range(*node, 0x20) || (int32_t)LD32(scratch + 4) < 0)
        return false;
    uint64_t vtable = LD64(*node);
    if (!range(vtable, 0x28) || !range(LD64(vtable + 0x20), 4)) return false;
    uint64_t row_root = call(c, 0x7000579860ull, *node, 0, 0, 0, 0);
    if (!range(row_root, 0x20)) return false;
    *label = call(c, 0x700057a770ull, row_root, (uintptr_t)strings()->text_node, 0, 0, 0);
    return range(*label, 0x60);
}

static bool system_row_available(Cpu *c, uint64_t ui, const char *node_name) {
    uint64_t node, label;
    return system_row_node(c, ui, c->sp - 0x80, node_name, &node, &label);
}

static bool system_add_row(Cpu *c, uint64_t ui, uint64_t context, int index, const char *node_name,
                           const char *label_text, uint64_t enabled) {
    const uint64_t row = row_at(ui, index), scratch = c->sp - 0x80;
    uint64_t node, label;
    if (!system_row_node(c, ui, scratch, node_name, &node, &label)) return false;
    const uint64_t vtable = LD64(node);
    ST64(scratch + 0x10, node);
    call(c, 0x7000261640ull, row, scratch + 0x10, context, 153, 0);
    ST64(row + ROW_SELF, row);
    ST32(row + ROW_NODE_ID, LD32(scratch + 4));
    // Original construction hides unused resource rows. Make this native node
    // visible again, then use the same widget state setters as the first six.
    call(c, LD64(vtable + 0x20), node, 1, 0, 0, 0);
    call(c, 0x7000261c10ull, row, 0, 0, 0, 0);
    call(c, 0x7000261c70ull, row, 0, 0, 0, 0);
    call(c, 0x70002619b0ull, row, 0, 0, 0, 0);
    call(c, 0x7000261ac0ull, row, enabled, 0, 0, 0);
    call(c, 0x700057c210ull, label, (uintptr_t)label_text, 0, 0, 0);
    return true;
}

void xcde_system_exit_construct(Cpu *c) {
    uint64_t sequence = c->x[19], context = c->x[1], resource = c->x[2];
    if (!range(sequence, 0x410) || c->x[0] != sequence + 0x70
            || c->x[21] != c->x[0] || LD64(sequence + UI_OWNER_POINTER))
        FATAL("[system-exit] native System constructor layout mismatch\n");
    SystemExitBinding *b = NULL;
    pthread_mutex_lock(&system_lock);
    for (b = bindings; b && (b->live || b->constructing); b = b->next) {}
    if (!b) {
        b = calloc(1, sizeof *b);
        if (!b) FATAL("[system-exit] allocating owner record failed\n");
        b->ui = (uintptr_t)hle_alloc(UI_BYTES);
        b->next = bindings;
        bindings = b;
    }
    b->sequence = sequence;
    b->constructing = true;
    b->clone_res = b->clone_root = b->clone_group = 0;
    b->extra = b->options = b->scrolled = b->native_labels_valid = b->in_native_help = false;
    b->visible = FIRST_EXTRA;
    b->synced_top = 0;
    b->pending = false;
    b->child = b->dialog_context = 0;
    memset(b->label_nodes, 0, sizeof b->label_nodes);
    memset(b->native_labels, 0, sizeof b->native_labels);
    uint64_t ui = b->ui;
    pthread_mutex_unlock(&system_lock);
    memset((void *)(uintptr_t)ui, 0, UI_BYTES);
    // Re-enter the complete original constructor. No original widget bytes,
    // ownership or reference counts are copied to the extended allocation.
    call(c, 0x7000293c00ull, ui, context, resource, 0, 0);
    if (!range(LD64(ui + 8), 0x20) || LD32(ui + 0x1c) != 6 || LD32(ui + 0x20) != 6)
        FATAL("[system-exit] native six-row System layout changed\n");
    for (unsigned i = 0; i < 6; ++i)
        if (LD64(ui + 0xb0 + i * 0x90) != ui + 0x30 + i * 0x90
                || (int32_t)LD32(ui + 0xb8 + i * 0x90) < 0)
            FATAL("[system-exit] original System row is missing\n");
    SystemExitStrings *s = strings();
    const uint64_t exit_enabled = (LD32(sequence + 0x50) >> 5) & 1;
    // Both Monado Options (logical 5, above Title Screen) and Exit to desktop (logical 7) are ALWAYS present.
    // Prefer 8 simultaneous physical rows (native rect_bar_08_mc or an independent cloned 8th row); fall back
    // to ListCursor scrolling if cloning is unavailable.
    b->options = true;
    b->options_index = SYSTEM_OPTIONS_LOGICAL;
    b->extra = true;
    b->exit_index = SYSTEM_EXIT_LOGICAL;
    int visible = FIRST_EXTRA;
    if (system_row_available(c, ui, s->node) &&
        system_add_row(c, ui, context, FIRST_EXTRA, s->node, s->row, exit_enabled)) {
        visible = FIRST_EXTRA + 1;
        if (system_row_available(c, ui, s->node8) &&
            system_add_row(c, ui, context, FIRST_EXTRA + 1, s->node8, s->row, exit_enabled)) {
            visible = FIRST_EXTRA + 2;
        } else if (system_add_cloned_row8(c, b, context, s->row, exit_enabled)) {
            visible = FIRST_EXTRA + 2;
        }
    }
    b->visible = visible;
    b->scrolled = visible < 8;
    for (int i = 0; i < visible; ++i)
        b->label_nodes[i] = system_widget_label_node(c, ui, i);
    system_cache_native_labels(c, b, context);
    ST32(ui + 0x1c, 8u);
    ST32(ui + 0x20, (uint32_t)visible);
    system_sync_window(c, b, 0);
    system_clone_sync(c, b);
    pthread_mutex_lock(&system_lock);
    b->live = true;
    b->constructing = false;
    pthread_mutex_unlock(&system_lock);
    // The parent stores this register in its existing owning pointer. Its
    // destructor/cleanup/resume paths all use that pointer, not inline storage.
    c->x[21] = ui;
    if (!b->scrolled && b->clone_res)
        LOG("[system-exit] all 8 System rows configured (Monado Options above Title Screen, cloned 8th Exit row)\n");
    else if (!b->scrolled)
        LOG("[system-exit] all 8 native System rows configured (Monado Options above Title Screen, Exit last)\n");
    else
        LOG("[system-exit] Monado Options and Exit System rows configured (scrolling 8 items across %d rows)\n", visible);
}

void xcde_system_exit_destroy(Cpu *c) {
    SystemExitBinding *b = find_ui(c->x[0]);
    if (!b) return;
    uint64_t context = b->dialog_context;
    for (int i = b->visible - 1; i >= FIRST_EXTRA; --i)
        call(c, 0x7000261830ull, row_at(b->ui, i), 0, 0, 0, 0);
    ST64(row_at(b->ui, FIRST_EXTRA) + ROW_SELF, 0);
    ST64(row_at(b->ui, FIRST_EXTRA + 1) + ROW_SELF, 0);
    system_clone_release(c, b);
    pthread_mutex_lock(&system_lock);
    b->live = b->pending = b->extra = b->options = b->scrolled = b->native_labels_valid = false;
    b->visible = FIRST_EXTRA;
    b->synced_top = 0;
    b->child = b->dialog_context = 0;
    pthread_mutex_unlock(&system_lock);
    if (context) xcde_exit_caption_end(context);
}

// After the native System sequence plays its open/close timeline on the original
// containers (resume 7000294280 / suspend 7000294330, patched in patches.py), mirror
// that timeline onto the cloned Exit row immediately: while a child sequence (Load,
// Save, ...) is on top the parent System update does not run, so the per-frame
// clone_sync in xcde_system_exit_update would otherwise never see the close, and
// the cloned row would stay on screen behind the child's panel.
void xcde_system_exit_lifecycle_sync(Cpu *c) {
    SystemExitBinding *b = find_sequence(c->x[19]);
    if (b) system_clone_sync(c, b);
}

void xcde_system_exit_after_move(Cpu *c) {
    SystemExitBinding *b = find_sequence(c->x[19]);
    if (!b || !b->scrolled) return;
    int top = (int)LD32(b->ui + 0x2c);
    if (top != b->synced_top) {
        system_sync_window(c, b, top);
        call(c, 0x7000294070ull, b->ui, 0, 0, 0, 0);
    }
}

void xcde_system_exit_update(Cpu *c) {
    SystemExitBinding *b = find_ui(c->x[0]);
    if (!b) return;
    int top = (int)LD32(b->ui + 0x2c);
    if (top != b->synced_top) {
        system_sync_window(c, b, top);
        call(c, 0x7000294070ull, b->ui, 0, 0, 0, 0);
    } else {
        for (int v = 0; v < b->visible; ++v)
            call(c, 0x7000261ac0ull, row_at(b->ui, v), system_item_enabled(b, top + v), 0, 0, 0);
    }
    for (int i = FIRST_EXTRA; i < b->visible; ++i)
        call(c, 0x70002619a0ull, row_at(b->ui, i), c->x[1], 0, 0, 0);
    system_clone_sync(c, b);
}

// The authored row selected in this System UI (its native index), or -1 for a native row.
static int authored_selection(const SystemExitBinding *b) {
    if (!b) return -1;
    const int selected = (int)LD32(b->ui + 0x28);
    if (b->extra && selected == b->exit_index) return selected;
    if (b->options && selected == b->options_index) return selected;
    return -1;
}

static bool options_selected(const SystemExitBinding *b) {
    return b && b->options && authored_selection(b) == b->options_index;
}

bool xcde_system_exit_help(Cpu *c) {
    SystemExitBinding *b = find_ui(c->x[0]);
    if (!b || b->in_native_help) return false;
    const int selected = authored_selection(b);
    if (selected < 0) {
        const int logical = (int)LD32(b->ui + 0x28);
        const int scroll_top = (int)LD32(b->ui + 0x2c);
        const int native = system_native_index(logical);
        if (native >= 0 && logical - scroll_top != native) {
            // Native f_7000294070 indexes the help table with (selected - scroll_top); temporarily
            // map (selected, scroll_top) to (native, 0) for the exact localized native help lookup.
            b->in_native_help = true;
            ST32(b->ui + 0x28, (uint32_t)native);
            ST32(b->ui + 0x2c, 0u);
            call(c, 0x7000294070ull, b->ui, 0, 0, 0, 0);
            ST32(b->ui + 0x28, (uint32_t)logical);
            ST32(b->ui + 0x2c, (uint32_t)scroll_top);
            b->in_native_help = false;
            return true;
        }
        return false;
    }
    uint64_t help = call(c, 0x700057a830ull, LD64(b->ui + 8), LD32(b->ui + 0x18),
                         (uintptr_t)strings()->help_node, 0, 0);
    if (!range(help, 0x60)) FATAL("[system-exit] System help node is missing\n");
    call(c, 0x700057c210ull, help,
         (uintptr_t)(selected == b->options_index && b->options ? strings()->options_help : strings()->help),
         0, 0, 0);
    return true;
}

bool xcde_system_exit_selected(Cpu *c) {
    SystemExitBinding *b = find_ui(c->x[0]);
    if (!b) return false;
    const int selected = (int)LD32(b->ui + 0x28);
    if (selected < 0 || selected >= 8) return false;
    c->x[0] = (uint64_t)selected;
    return true;
}

bool xcde_system_options_take_sound(void) { return atomic_exchange(&options_confirm_sound, false); }

uint32_t xcde_system_exit_action(uint64_t sequence, uint32_t action) {
    SystemExitBinding *b = find_sequence(sequence);
    if (b && b->options && (int)action == b->options_index) {
        if (!options_selected(b))
            FATAL("[system-exit] Options action has no matching selected owner\n");
        // -1 takes the native "nothing to do" path: the System menu stays open under the overlay. That path's
        // reject sound is swapped for the confirm sound (patches.py, xcde_system_options_take_sound).
        atomic_store(&options_confirm_sound, true);
        LOG("[system-exit] Monado Options row: opening the overlay\n");
        menu_open_request();
        return UINT32_MAX;
    }
    if (!b || !b->extra || (int)action != b->exit_index) {
        if (b && !b->child) {
            pthread_mutex_lock(&system_lock);
            b->pending = false;
            pthread_mutex_unlock(&system_lock);
        }
        int native = system_native_index((int)action);
        return native >= 0 ? (uint32_t)native : action;
    }
    if ((int)LD32(b->ui + 0x28) != b->exit_index)
        FATAL("[system-exit] Exit action has no matching selected owner\n");
    pthread_mutex_lock(&system_lock);
    b->pending = true;
    pthread_mutex_unlock(&system_lock);
    return 5; // Temporary register only: reuse Title Screen's confirmation.
}

void xcde_system_exit_child(Cpu *c) {
    SystemExitBinding *b = find_sequence(c->x[19]);
    if (!b || !b->pending) return;
    uint64_t child = c->x[22];
    if (!range(child, 0xa8) || LD64(child + 8) != b->sequence)
        FATAL("[system-exit] native confirmation child is not bound to System\n");
    pthread_mutex_lock(&system_lock);
    b->child = child;
    pthread_mutex_unlock(&system_lock);
}

void xcde_system_exit_dialog(Cpu *c) {
    SystemExitBinding *b = find_child(c->x[19]);
    if (!b) return;
    uint64_t descriptor = c->x[2], dialog = c->x[0];
    if (c->x[1] != b->child || dialog != c->x[22] || !range(dialog, 0x1a0)
            || descriptor != c->sp + 0x18 || !range(descriptor, 0xc8)
            || LD64(descriptor + 0x60) != 2 || LD32(descriptor + 0x6c) != 1)
        FATAL("[system-exit] native confirmation descriptor changed\n");
    SystemExitStrings *s = strings();
    call(c, 0x7000591d90ull, descriptor, 0, 0, 0, 0);
    call(c, 0x7000591c10ull, descriptor, (uintptr_t)s->title, 0, 0, 0);
    call(c, 0x7000591d90ull, descriptor + 0x20, 0, 0, 0, 0);
    call(c, 0x7000591c10ull, descriptor + 0x20, (uintptr_t)s->body, 0, 0, 0);
    pthread_mutex_lock(&system_lock);
    b->dialog_context = dialog + 0x100;
    pthread_mutex_unlock(&system_lock);
    xcde_exit_caption_begin(dialog + 0x100);
}

bool xcde_system_exit_reply(Cpu *c) {
    uint64_t callback = c->x[0];
    if (!range(callback, 0x10)) return false;
    SystemExitBinding *b = find_child(LD64(callback + 8));
    if (!b) return false;
    if (LD64(callback) != 0x7000b55c08ull || !b->dialog_context)
        FATAL("[system-exit] native confirmation callback changed\n");
    bool confirmed = (uint32_t)c->x[1] == 0;
    uint64_t context = b->dialog_context;
    pthread_mutex_lock(&system_lock);
    b->pending = false;
    b->child = b->dialog_context = 0;
    pthread_mutex_unlock(&system_lock);
    xcde_exit_caption_end(context);
    // Let the original callback finish as Cancel, so its child never takes
    // the original title-screen transition. Incoming native choice is intact.
    call(c, 0x70003b6350ull, callback, 1, 0, 0, 0);
    if (confirmed) {
        LOG("[system-exit] exit confirmed; requesting ordinary guest cleanup\n");
        am_request_host_exit(plat_now_ns());
    } else LOG("[system-exit] exit cancelled; original System menu retained\n");
    return true;
}

RT_ON_RESET(system_exit_reset) {
    pthread_mutex_lock(&system_lock);
    while (bindings) {
        SystemExitBinding *next = bindings->next;
        free(bindings);
        bindings = next;
    }
    text = NULL;
    pthread_mutex_unlock(&system_lock);
}
