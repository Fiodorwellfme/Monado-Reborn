// [XCDE] (ported from Monado II, MIT; LINUX-035) extend the native logical records while retaining its four
// physical cards, sorting, async file jobs and save transactions. This contains
// authored layout adaptation only; no game implementation or assets.
#include "../hle.h"
#include "../settings.h"
#include "expanded_saves.h"
#include "quickstep_save.h"
#include "../ui/menu.h"
#include "../input_bind.h"

extern bool xcde_delete_manual_save(unsigned story, unsigned file);

enum { UI_STATE = 0x90, UI_VISIBLE = 0x88, UI_MODE = 0x8c,
       UI_TOTAL = 0x9c, UI_SELECTED = 0xa8, SEQUENCE_UI = 0x130 };

// [XCDE] LINUX-036: bounded cold-read acceleration, never a filesystem cache.
typedef struct {
    uint64_t started, extra;
    uint32_t batches, busy, callback, stalled, budget, limit;
} SaveScanStats;

typedef struct SaveBinding {
    struct SaveBinding *next;
    uint64_t state;
    uint32_t story;
    bool live, initializing;
    uint64_t generation, pump_ui;
    bool initial_scan, pumping, summary_logged;
    AutosaveHistory history;
    SaveScanStats scan;
} SaveBinding;

static pthread_mutex_t save_lock = PTHREAD_MUTEX_INITIALIZER;
static SaveBinding *bindings;
static int32_t remembered[2] = {-1, -1};
static struct {
    uint64_t state, sequence, failed_until;
    unsigned row, mode, story, file;
    bool held, enabled;
    enum { DELETE_IDLE, DELETE_OPENING, DELETE_WAITING, DELETE_ACCEPTED } phase;
} deletion;
// Only the active Load list accepts horizontal input. The history is
// snapshotted for the lifetime of each menu, just like its other records.
static struct {
    uint64_t state;
    int direction;
    bool refreshing, enabled;
} browse;
// The render thread only needs the visible card index, never a guest pointer.
static int history_card = -1;
int xcde_save_history_row(void) {
    return __atomic_load_n(&history_card, __ATOMIC_RELAXED);
}
static uint64_t binding_generation; // LINUX-036: never reset; rejects stale reuse.

_Static_assert(XCDE_SAVE_RECORD_BASE + XCDE_SAVE_RECORD_COUNT * XCDE_SAVE_RECORD_STRIDE
               == XCDE_SAVE_RECORD_END, "save record end");
_Static_assert(XCDE_SAVE_RECORD_END < XCDE_SAVE_COUNT_OFFSET, "save metadata arena");
_Static_assert(XCDE_SAVE_THUMB_STRIDE * XCDE_SAVE_RECORD_COUNT == XCDE_SAVE_THUMB_BYTES,
               "save thumbnail extent");
_Static_assert(XCDE_SAVE_THUMB_BASE + XCDE_SAVE_THUMB_BYTES == XCDE_SAVE_STATE_BYTES,
               "save allocation extent");

static bool range(uint64_t address, uint64_t bytes) {
    return address >= GUEST_LO && address < GUEST_HI && bytes <= GUEST_HI - address;
}

// The second autosave stays loadable even after its timer is disabled.
unsigned xcde_save_manual_count(void) {
    return g_settings.save_slots_99 ? XCDE_SAVE_MANUAL_COUNT : 3;
}

AutosaveHistory xcde_save_history(unsigned story) {
    int limit = __atomic_load_n(&g_settings.monado_autosave_count, __ATOMIC_RELAXED);
    return xcde_autosave_history(story, limit);
}

static unsigned record_count(void) { return xcde_save_manual_count() + 2; }

static uint64_t native_call(Cpu *c, uint64_t function, uint64_t x0, uint64_t x1) {
    Cpu saved = *c;
    uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr();
    if ((c->sp & 15) || c->sp < GUEST_LO + 0x400 || !range(c->sp - 0x400, 0x400))
        FATAL("[expanded-saves] invalid native helper stack\n");
    c->x[0] = x0;
    c->x[1] = x1;
    c->sp -= 0x400;
    // Never hold save_lock here: guest callbacks can yield or re-enter hooks.
    guest_call(c, function);
    uint64_t result = c->x[0];
    *c = saved;
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);
    return result;
}

// The guest queues one automatic transaction at a time (manager bit 6).
// Attribute both writes to its exact job, even if F1 is changed mid-save.
// Load completion can run on a different guest thread. Publish the new
// context and let the manager reset its clock even if the pointer is reused.
static uint64_t play_context, clock_generation, seen_generation;
static uint64_t last_tick, elapsed, retry_at, timed_job;
static uint16_t timed_file;
static _Thread_local uint64_t requesting;

void xcde_save_timer_reset(void) {
    xcde_save_playing(0);
}

void xcde_save_playing(uint64_t context) {
    __atomic_store_n(&play_context, context, __ATOMIC_RELAXED);
    __atomic_add_fetch(&clock_generation, 1, __ATOMIC_RELEASE);
}

void xcde_save_tick(Cpu *c) {
    uint64_t manager = c->x[19];
    uint64_t generation = __atomic_load_n(&clock_generation, __ATOMIC_ACQUIRE);
    uint64_t context = __atomic_load_n(&play_context, __ATOMIC_RELAXED);
    if (seen_generation != generation) {
        seen_generation = generation;
        last_tick = elapsed = retry_at = 0;
    }
    if (!context || !__atomic_load_n(&g_settings.monado_autosave, __ATOMIC_RELAXED)
            || LD64(LD64(manager + 8) + 8) != context) {
        last_tick = elapsed = 0;
        return;
    }
    uint64_t now = plat_now_ns();
    // Do not catch up time spent suspended or away from the field update.
    if (menu_is_open()) { last_tick = 0; return; }
    if (last_tick && now - last_tick < 1000000000ull) elapsed += now - last_tick;
    last_tick = now;
    int minutes = __atomic_load_n(&g_settings.monado_autosave_minutes, __ATOMIC_RELAXED);
    if (elapsed < (uint64_t)minutes * 60000000000ull || now < retry_at
            || requesting || (LD32(manager + 0x60c) & 0x40)) return;
    retry_at = now + 1000000000ull;
    if (!(native_call(c, 0x70005373e0ull, manager, 0) & 1)) return;

    // Pin one destination across both native writes, even if the player
    // changes the limit while the save is being committed.
    // The manager owns a holder. Its +8 field references the playing context,
    // as in the native eligibility check at 0x70005373f0.
    uint32_t story = xcde_expanded_saves_story(c, LD64(manager + 8) + 8);
    timed_file = xcde_save_history(story).next;
    if (!timed_file) return;
    // Request kind zero. Ignore the game's event cooldown for this independent
    // timer. The guest still checks its save restrictions before each stage.
    uint64_t request = c->sp - 0x20;
    ST64(request, 0);
    ST64(request + 8, 1ull << 32);
    requesting = manager;
    native_call(c, 0x70005352f0ull, manager, request);
    requesting = 0;
}

void xcde_save_queued(Cpu *c) {
    uint64_t job = c->x[20] + 0x20;
    if (requesting && requesting == c->x[19]) timed_job = job;
    else if (timed_job == job) timed_job = 0;
}

void xcde_save_target(Cpu *c) {
    if (timed_job && c->x[19] == timed_job) c->x[2] = timed_file;
}

bool xcde_save_timed_done(Cpu *c) {
    if (!timed_job || c->x[19] != timed_job) return false;
    timed_job = elapsed = 0;
    LOG("[save] Monado autosave committed (file %02ua)\n", timed_file);
    return true;
}

void xcde_save_aborted(Cpu *c) {
    if (timed_job && c->x[19] == timed_job) {
        timed_job = 0;
        retry_at = plat_now_ns() + 5000000000ull;
        LOG("[save] Monado autosave deferred\n");
    }
}

uint32_t xcde_expanded_saves_story(Cpu *c, uint64_t reference) {
    if (!range(reference, 8) || !range(LD64(reference), 8))
        FATAL("[expanded-saves] invalid native story context\n");
    uint64_t view = native_call(c, 0x7000592a30ull, reference, 0);
    if (!range(view, 0x151)) FATAL("[expanded-saves] invalid native story view\n");
    return (LD8(view + 0x150) >> 3) & 1u;
}

static AutosaveHistory menu_history(uint64_t state) {
    AutosaveHistory result = {0};
    pthread_mutex_lock(&save_lock);
    for (SaveBinding *b = bindings; b; b = b->next)
        if (b->live && b->state == state) { result = b->history; break; }
    pthread_mutex_unlock(&save_lock);
    return result;
}

static bool find_state(uint64_t state, uint32_t *story) {
    bool found = false;
    pthread_mutex_lock(&save_lock);
    for (SaveBinding *b = bindings; b; b = b->next)
        if (b->live && b->state == state) { *story = b->story; found = true; break; }
    pthread_mutex_unlock(&save_lock);
    return found;
}

static uint64_t checked_ui(uint64_t ui, uint32_t *story) {
    if (!range(ui, 0xb0) || (ui & 7))
        FATAL("[expanded-saves] invalid native save UI\n");
    uint64_t state = LD64(ui + UI_STATE);
    if (!find_state(state, story) || !range(state, XCDE_SAVE_STATE_BYTES)
            || LD64(ui) != LD64(state) || LD32(ui + UI_VISIBLE) != XCDE_SAVE_VISIBLE_COUNT
            || LD32(ui + UI_TOTAL) != record_count() || LD32(ui + UI_MODE) > 1
            || LD32(state + XCDE_SAVE_COUNT_OFFSET) != record_count())
        FATAL("[expanded-saves] native save UI ownership/layout mismatch\n");
    return state;
}

void xcde_expanded_saves_initialize(Cpu *c) {
    uint64_t state = c->x[20];
    if ((state & 15) || !range(state, XCDE_SAVE_STATE_BYTES)
            || c->x[0] != state + XCDE_SAVE_RECORD_BASE
            || LD32(state + XCDE_SAVE_COUNT_OFFSET) != XCDE_SAVE_RECORD_COUNT)
        FATAL("[expanded-saves] native save allocation/layout mismatch\n");
    // This checked site runs once after a fresh native constructor/reset, before
    // any asynchronous metadata load. No borrowed or loaded string can alias.
    for (uint32_t i = 0; i < XCDE_SAVE_NATIVE_RECORD_COUNT; ++i) {
        uint64_t record = state + XCDE_SAVE_RECORD_BASE + i * XCDE_SAVE_RECORD_STRIDE;
        if (LD64(record + 0x18) || LD32(record + 0x3c) || LD32(record + 0x40) != 1
                || LD16(record + 0x44) != (i ? i - 1 : 0)
                || LD8(record + 0x46) != (i == 0) || LD8(record + 0x47)
                || LD8(record + 0x48) || LD8(record + 0x49) != 1 || LD8(record + 0x4a))
            FATAL("[expanded-saves] native empty-record template changed\n");
    }
    ST32(state + XCDE_SAVE_COUNT_OFFSET, record_count());
    pthread_mutex_lock(&save_lock);
    SaveBinding *b;
    for (b = bindings; b; b = b->next) {
        if ((b->live || b->initializing) && b->state == state) {
            pthread_mutex_unlock(&save_lock);
            FATAL("[expanded-saves] duplicate live native save state\n");
        }
    }
    for (b = bindings; b && (b->live || b->initializing); b = b->next) {}
    if (!b) {
        b = calloc(1, sizeof *b);
        if (!b) FATAL("[expanded-saves] allocating state ownership failed\n");
        b->next = bindings;
        bindings = b;
    }
    b->state = state;
    b->initializing = true;
    b->generation = ++binding_generation;
    b->pump_ui = 0;
    b->pumping = false;
    b->initial_scan = true;
    b->summary_logged = false;
    memset(&b->scan, 0, sizeof b->scan);
    b->scan.started = plat_now_ns();
    pthread_mutex_unlock(&save_lock);
    uint32_t story = xcde_expanded_saves_story(c, state);
    AutosaveHistory history = xcde_save_history(story);
    // Reserve ownership before the native lookup or any extended-record write.
    // A duplicate/reentrant initialization must never overwrite live metadata.
    pthread_mutex_lock(&save_lock);
    if (!b->initializing || b->state != state) {
        pthread_mutex_unlock(&save_lock);
        FATAL("[expanded-saves] native save initialization lost ownership\n");
    }
    const void *empty = (const void *)(uintptr_t)(state + XCDE_SAVE_RECORD_BASE + XCDE_SAVE_RECORD_STRIDE);
    for (uint32_t i = XCDE_SAVE_NATIVE_RECORD_COUNT; i < record_count(); ++i) {
        uint64_t record = state + XCDE_SAVE_RECORD_BASE + i * XCDE_SAVE_RECORD_STRIDE;
        memcpy((void *)(uintptr_t)record, empty, XCDE_SAVE_RECORD_STRIDE);
        // The native sort orders automatic records first, then file ID.
        bool timed = i == record_count() - 1;
        unsigned newest = history.count ? history.ids[0] : 1;
        ST16(record + 0x44, timed ? newest : i - 1);
        ST8(record + 0x46, timed);
    }
    b->history = history;
    b->story = story;
    b->initializing = false;
    b->live = true;
    pthread_mutex_unlock(&save_lock);
    // Native reset's old thumbnail base also served as sort end. The relocated
    // thumbnail arena is no longer adjacent to records; supply the true end.
    c->x[1] = state + XCDE_SAVE_RECORD_BASE + record_count() * XCDE_SAVE_RECORD_STRIDE;
}

void xcde_expanded_saves_forget(uint64_t state) {
    if (browse.state == state) {
        memset(&browse, 0, sizeof browse);
        __atomic_store_n(&history_card, -1, __ATOMIC_RELAXED);
    }
    if (deletion.state == state) memset(&deletion, 0, sizeof deletion);
    // LINUX-036: collect one bounded summary without retaining a guest pointer.
    SaveScanStats scan = {0};
    uint32_t story = 0;
    bool report = false;
    pthread_mutex_lock(&save_lock);
    for (SaveBinding *b = bindings; b; b = b->next)
        if ((b->live || b->initializing) && b->state == state) {
            if (b->live && !b->summary_logged) {
                scan = b->scan; story = b->story; report = true;
            }
            b->live = b->initializing = false; b->state = 0; break;
        }
    pthread_mutex_unlock(&save_lock);
    if (report) {
        uint64_t now = plat_now_ns();
        LOG("[expanded-saves] initial scan story=%u elapsed_us=%llu extra=%llu batches=%u busy=%u callback=%u stalled=%u budget=%u limit=%u stop=closed\n",
            story, (unsigned long long)(now >= scan.started ? (now - scan.started) / 1000 : 0),
            (unsigned long long)scan.extra, scan.batches, scan.busy, scan.callback,
            scan.stalled, scan.budget, scan.limit);
    }
}

// [XCDE] LINUX-036: exact metadata progress, not a hash or a guessed completed
// counter. Task callback completion is separately guarded before each call.
typedef struct {
    uint64_t context, ui_state, jobs[2];
    uint32_t ui_flags, visible, mode, total, model_visible, count, flags;
    uint32_t pending, phase, direction[2], task_flags[2];
    uint32_t records[XCDE_SAVE_RECORD_COUNT][4];
} SaveScanProgress;

enum { SCAN_UNKNOWN, SCAN_READY, SCAN_COMPLETE, SCAN_UNSAFE, SCAN_PAUSED };
enum { STOP_BUSY, STOP_CALLBACK, STOP_STALLED, STOP_BUDGET, STOP_LIMIT, STOP_EXTRA };

static SaveBinding *scan_binding(uint64_t state, uint64_t generation) {
    for (SaveBinding *b = bindings; b; b = b->next)
        if (b->live && b->state == state && b->generation == generation) return b;
    return NULL; // Caller owns save_lock; no host pointer survives guest_call.
}

static bool scan_current(uint64_t state, uint64_t generation, uint64_t ui) {
    pthread_mutex_lock(&save_lock);
    SaveBinding *b = scan_binding(state, generation);
    bool current = b && b->pumping && b->initial_scan && b->pump_ui == ui;
    pthread_mutex_unlock(&save_lock);
    return current;
}

static int scan_progress(uint64_t ui, uint64_t state, SaveScanProgress *p) {
    memset(p, 0, sizeof *p);
    p->context = LD64(ui);
    p->ui_state = LD64(ui + UI_STATE);
    if (p->ui_state != state || p->context != LD64(state)) return SCAN_UNKNOWN;
    p->ui_flags = LD32(ui + 0x98);
    p->visible = LD32(ui + UI_VISIBLE);
    p->mode = LD32(ui + UI_MODE);
    p->total = LD32(ui + UI_TOTAL);
    p->model_visible = LD32(ui + 0xa0);
    p->count = LD32(state + XCDE_SAVE_COUNT_OFFSET);
    p->flags = LD32(state + XCDE_SAVE_FLAGS_OFFSET);
    // The model is bound only AFTER the cold scan, in native f283730. During
    // initialization these two model counts are zero, not the final counts.
    if (p->visible != 4 || p->mode > 1 || p->count != record_count() || p->total || p->model_visible
            || !(p->ui_flags & 1)) return SCAN_UNSAFE;
    p->pending = LD32(state + 0x1541e0);
    p->phase = LD32(state + 0x1541e4);
    unsigned remaining = 0;
    for (unsigned i = 0; i < record_count(); ++i) {
        uint64_t record = state + XCDE_SAVE_RECORD_BASE + i * XCDE_SAVE_RECORD_STRIDE;
        for (unsigned f = 0; f < 4; ++f) p->records[i][f] = LD32(record + 0x3c + f * 4);
        uint32_t request = p->records[i][1], identity = p->records[i][2];
        unsigned id = identity & 0xffffffu;
        if (request != 1 && request != 4) return SCAN_UNSAFE;
        if (i == 1) {
            if (id <= 0x10000u || id > 0x10000u + MONADO_AUTOSAVE_MAX) return SCAN_UNSAFE;
        } else if (id != (i ? i - 2 : 0x10000u)) return SCAN_UNSAFE;
        remaining += request == 1;
    }
    if (!remaining) return SCAN_COMPLETE;
    // Initial constructors also permit bit3; the NG+ path sets bit6 before
    // reading. Capture/completion/cancel bits and unknown future flags fall back.
    if ((p->flags & 7) != (p->mode ? 3u : 5u) || (p->flags & ~0x4fu)) return SCAN_UNSAFE;
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t task = state + (i ? 0x1540a0 : 0x10);
        p->jobs[i] = LD64(task + 0x118);
        p->direction[i] = LD32(task + 0x10);
        p->task_flags[i] = LD32(task + 0x13c);
        // Native constructor uses0; metadata/thumbnail reads use2. WRITE is1,
        // and an undocumented direction must never gain extra native cadence.
        if (p->direction[i] != 0 && p->direction[i] != 2) return SCAN_UNSAFE;
    }
    // Known native thumbnail reads keep their original one-update cadence.
    // They can pause cold metadata work without permanently disabling it.
    if (p->phase == 3 || p->phase == 4) return SCAN_PAUSED;
    uint16_t file = p->pending & 0xffffu;
    uint8_t alternate = (p->pending >> 16) & 0xffu;
    if (!p->phase) {
        if (file != 0x7fff || alternate) return SCAN_UNSAFE;
    } else {
        if (p->phase > 2 || alternate > 1 || (alternate ? file > MONADO_AUTOSAVE_MAX : file >= xcde_save_manual_count()))
            return SCAN_UNSAFE;
        unsigned index = alternate ? (file != 0) : file + 2;
        if (p->records[index][1] != 1) return SCAN_UNSAFE;
    }
    return SCAN_READY;
}

static void scan_count(uint64_t state, uint64_t generation, unsigned event) {
    pthread_mutex_lock(&save_lock);
    SaveBinding *b = scan_binding(state, generation);
    if (b) switch (event) {
        case STOP_BUSY: ++b->scan.busy; break;
        case STOP_CALLBACK: ++b->scan.callback; break;
        case STOP_STALLED: ++b->scan.stalled; break;
        case STOP_BUDGET: ++b->scan.budget; break;
        case STOP_LIMIT: ++b->scan.limit; break;
        case STOP_EXTRA: ++b->scan.extra; break;
    }
    pthread_mutex_unlock(&save_lock);
}

static void scan_finish(uint64_t state, uint64_t generation, int status) {
    SaveScanStats scan = {0};
    uint32_t story = 0;
    bool report = false;
    pthread_mutex_lock(&save_lock);
    SaveBinding *b = scan_binding(state, generation);
    if (b) {
        b->pumping = false;
        if (status == SCAN_UNKNOWN) b->pump_ui = 0;
        if (status == SCAN_COMPLETE || status == SCAN_UNSAFE) {
            b->initial_scan = false; // Never re-enable after Save/write/thumbnail phases.
            if (!b->summary_logged) {
                b->summary_logged = true; scan = b->scan; story = b->story; report = true;
            }
        }
    }
    pthread_mutex_unlock(&save_lock);
    if (report) {
        uint64_t now = plat_now_ns();
        LOG("[expanded-saves] initial scan story=%u elapsed_us=%llu extra=%llu batches=%u busy=%u callback=%u stalled=%u budget=%u limit=%u stop=%s\n",
            story, (unsigned long long)(now >= scan.started ? (now - scan.started) / 1000 : 0),
            (unsigned long long)scan.extra, scan.batches, scan.busy, scan.callback,
            scan.stalled, scan.budget, scan.limit, status == SCAN_COMPLETE ? "complete" : "ineligible");
    }
}

static void scan_pump(Cpu *c, uint64_t ui, uint64_t state) {
    if ((ui & 7) || !range(ui, 0xb0) || (state & 15) || !range(state, XCDE_SAVE_STATE_BYTES)) return;
    uint64_t generation = 0;
    pthread_mutex_lock(&save_lock);
    for (SaveBinding *b = bindings; b; b = b->next) {
        if (!b->live || b->state != state || !b->initial_scan || b->pumping
                || (b->pump_ui && b->pump_ui != ui)) continue;
        b->pump_ui = ui; b->pumping = true; generation = b->generation; ++b->scan.batches;
        break;
    }
    pthread_mutex_unlock(&save_lock);
    if (!generation) return;
    uint64_t start = plat_now_ns();
    int status = SCAN_UNKNOWN;
    for (unsigned step = 0; step < XCDE_SAVE_SCAN_MAX_EXTRA; ++step) {
        if (!scan_current(state, generation, ui)) break;
        SaveScanProgress before, after;
        status = scan_progress(ui, state, &before);
        if (status != SCAN_READY) break;
        uint64_t now = plat_now_ns();
        if (now < start || now - start >= XCDE_SAVE_SCAN_BUDGET_NS) {
            scan_count(state, generation, STOP_BUDGET); break;
        }
        bool wait = false;
        for (unsigned i = 0; i < 2; ++i) {
            uint64_t task = state + (i ? 0x1540a0 : 0x10);
            uint32_t busy = native_call(c, 0x70000863f0ull, task, 0);
            if (!scan_current(state, generation, ui)) { wait = true; break; }
            if (busy) { scan_count(state, generation, STOP_BUSY); wait = true; break; }
            // f86990 clears busy BEFORE finishing validation/copy callbacks.
            // Its64-bit job identity is cleared only at callback exit.
            if (LD64(task + 0x118)) {
                scan_count(state, generation, STOP_CALLBACK); wait = true; break;
            }
        }
        if (wait || !scan_current(state, generation, ui)) break;
        status = scan_progress(ui, state, &before); // Poll callbacks may have changed ownership/work.
        if (status != SCAN_READY) break;
        now = plat_now_ns();
        if (now < start || now - start >= XCDE_SAVE_SCAN_BUDGET_NS) {
            scan_count(state, generation, STOP_BUDGET); break;
        }
        (void)native_call(c, 0x70002823a0ull, state, 0);
        if (!scan_current(state, generation, ui)) break;
        scan_count(state, generation, STOP_EXTRA);
        status = scan_progress(ui, state, &after);
        if (status != SCAN_READY) break;
        if (!memcmp(&before, &after, sizeof before)) {
            scan_count(state, generation, STOP_STALLED); break;
        }
        if (step + 1 == XCDE_SAVE_SCAN_MAX_EXTRA) scan_count(state, generation, STOP_LIMIT);
    }
    scan_finish(state, generation, status);
}

void xcde_expanded_saves_pump(Cpu *c, uint64_t ui, uint64_t state) {
    // LINUX-036: preserve even the original call's volatile results and FP state;
    // only native memory effects of approved extra metadata reads are retained.
    Cpu saved = *c;
    uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr();
    scan_pump(c, ui, state);
    *c = saved;
    rt_set_fpcr(fpcr); rt_set_fpsr(fpsr);
}

void xcde_expanded_saves_remember(uint32_t story, uint16_t file_id, bool autosave) {
    if (story > 1 || (autosave ? file_id > MONADO_AUTOSAVE_MAX : file_id >= xcde_save_manual_count()))
        FATAL("[expanded-saves] invalid remembered save identity\n");
    pthread_mutex_lock(&save_lock);
    remembered[story] = autosave ? -1 : (int32_t)file_id + 2;
    pthread_mutex_unlock(&save_lock);
}

void xcde_expanded_saves_capture(Cpu *c) {
    uint32_t story;
    uint64_t ui = c->x[0], state = checked_ui(ui, &story);
    int32_t selected = (int32_t)LD32(ui + UI_SELECTED);
    if (selected < 0 || (unsigned)selected >= record_count())
        FATAL("[expanded-saves] selected save index is out of bounds\n");
    uint64_t record = state + XCDE_SAVE_RECORD_BASE + selected * XCDE_SAVE_RECORD_STRIDE;
    uint16_t file_id = LD16(record + 0x44);
    uint8_t alternate = LD8(record + 0x46);
    bool autosave = alternate != 0;
    if (alternate > 1 || (autosave ? selected != (file_id != 0) : selected != (int32_t)file_id + 2)
            || (autosave && LD32(ui + UI_MODE) == 0))
        FATAL("[expanded-saves] native selected save identity mismatch\n");
    if (LD32(ui + UI_MODE) == 1) quickstep_save_intent(story, file_id, autosave);
    xcde_expanded_saves_remember(story, file_id, autosave);
}

void xcde_expanded_saves_legacy_set(Cpu *c) {
    uint32_t story;
    uint64_t state = c->x[19];
    uint32_t slot = (uint32_t)c->x[1];
    if (!find_state(state, &story) || !range(state, XCDE_SAVE_STATE_BYTES)
            || c->x[0] != LD64(state) || slot < 1 || slot > xcde_save_manual_count())
        FATAL("[expanded-saves] invalid native remembered-slot write\n");
    // The vanilla field has only four bits. Keep original IDs exactly, and use
    // its documented zero/default for extended IDs rather than touching flags.
    (void)native_call(c, 0x7000081980ull, c->x[0], slot <= 3 ? slot : 0);
}

void xcde_expanded_saves_default(Cpu *c) {
    uint64_t sequence = c->x[19];
    if (!range(sequence, 0x138)) FATAL("[expanded-saves] invalid save sequence\n");
    uint32_t story;
    uint64_t ui = LD64(sequence + SEQUENCE_UI), state = checked_ui(ui, &story);
    if (c->x[0] != LD64(state) || LD32(ui + UI_MODE) != 0)
        FATAL("[expanded-saves] native remembered-slot getter context mismatch\n");
    uint32_t legacy = (uint32_t)native_call(c, 0x70000819d0ull, c->x[0], 0);
    if (legacy > 3) FATAL("[expanded-saves] invalid legacy remembered-slot value\n");
    pthread_mutex_lock(&save_lock);
    int32_t selected = remembered[story];
    pthread_mutex_unlock(&save_lock);
    c->x[0] = selected >= 0 ? (uint32_t)selected : legacy ? legacy + 1 : 0;
}

static uint64_t call3(Cpu *c, uint64_t fn, uint64_t a, uint64_t b, uint64_t d) {
    uint64_t old = c->x[2];
    c->x[2] = d;
    uint64_t result = native_call(c, fn, a, b);
    c->x[2] = old;
    return result;
}

// Use the card's own text widgets. The four physical cards are rebound
// as the player scrolls, so both full and empty labels follow the file ID.
static uint64_t card_node(Cpu *c, uint64_t layout, unsigned card, const char *path) {
    uint64_t scratch = c->sp - 0x80;
    snprintf((char *)(uintptr_t)scratch, 96, "%s", path);
    return call3(c, 0x700057a830ull, layout, card, scratch);
}

static uint64_t card_text(Cpu *c, uint64_t layout, unsigned card, const char *path, const char *label) {
    uint64_t node = card_node(c, layout, card, path);
    if (!range(node, 8) || !range(LD64(node), 0x18)
            || native_call(c, LD64(LD64(node) + 0x10), node, 0) != 3) return 0;
    uint64_t scratch = c->sp - 0x80;
    snprintf((char *)(uintptr_t)scratch, 96, "%s", label);
    native_call(c, 0x700057c210ull, node, scratch);
    return node;
}

void xcde_save_card(Cpu *c) {
    // At 283abc the caller's saved x20 is the visible card loop index.
    uint64_t ui = c->x[19], layout = LD64(ui + 8), state = LD64(ui + UI_STATE);
    unsigned visible = LD32(c->sp + 0x170);
    if (visible >= XCDE_SAVE_VISIBLE_COUNT) return;
    unsigned row = LD32(ui + 0xac) + visible;
    if (row >= record_count()) return;
    uint64_t record = state + XCDE_SAVE_RECORD_BASE + row * XCDE_SAVE_RECORD_STRIDE;
    unsigned card = LD32(ui + 0x78 + visible * 4);
    unsigned file = LD16(record + 0x44);
    bool automatic = LD8(record + 0x46);
    bool full = LD32(record + 0x3c) & 1;
    char label[80];
    if (automatic && file) {
        AutosaveHistory history = menu_history(state);
        snprintf(label, sizeof label, "Monado autosave");
        if (history.count > 1 && LD32(ui + UI_MODE) == 1)
            for (unsigned i = 0; i < history.count; ++i)
                if (history.ids[i] == file)
                    snprintf(label, sizeof label, "Monado autosave %u/%u", i + 1, history.count);
    } else if (automatic) snprintf(label, sizeof label, "Game autosave");
    else snprintf(label, sizeof label, "Manual Save %u", file + 1);
    if (!full) {
        char empty[96];
        snprintf(empty, sizeof empty, "%s  -  %s", label,
                 automatic || LD32(ui + UI_MODE) ? "No data" : "New save");
        card_text(c, layout, card, "SubBase_mc/rect_text20_mc", empty);
        card_text(c, layout, card, "SubBase_mc/rect_text21_mc", empty);
        return;
    }

    // The guest normally hides this badge on manual rows.
    if (!automatic) {
        uint64_t scratch = c->sp - 0x80;
        strcpy((char *)(uintptr_t)scratch, "MainBase_mc/Autosave_mc");
        uint64_t clip = call3(c, 0x700057b4d0ull, layout, card, scratch);
        if (!clip) return;
        ST64(scratch, clip);
        native_call(c, 0x700057ef50ull, scratch, 0x70009b169cull); // on
    }
    uint64_t node = card_text(c, layout, card, "MainBase_mc/Autosave_mc/rect_text09_mc", label);
    if (!node) return;
    // The text box fits long labels to its width from the top edge. Center
    // the reduced line and reset the offset when the card is rebound.
    uint64_t scene = LD64(node + 0x38);
    if (!range(scene, 0x2da)) return;
    unsigned width = LD16(scene + 0x1a8), measured = LD16(scene + 0x2d6);
    float dy = 2.f; // badge font leaves two local units of extra space below the glyphs
    if (width && measured > width)
        dy += LD16(scene + 0x1aa) * .5f * (1.f - (float)width / measured);
    __uint128_t v0 = c->v[0], v1 = c->v[1];
    c->v[0] = c->v[1] = 0;
    memcpy(&c->v[1], &dy, sizeof dy);
    native_call(c, 0x700074e6a0ull, scene, 0);
    c->v[0] = v0;
    c->v[1] = v1;
}

// Native operation guides 70 and 71 belong to Save and Load. The guest
// positions each item immediately left of the previous item's measured text.
enum { GUIDE_SAVE = 70, GUIDE_CURRENT = 0x1a0, GUIDE_PENDING = 0x1b0,
       GUIDE_ITEMS = 0x18, GUIDE_STRIDE = 0x18, GUIDE_COUNT = 0xd8,
       DELETE_NORMAL = 1, DELETE_FAILED, SWITCH_AUTOSAVE, DELETE_KEYBOARD = 4 };
static struct {
    uint64_t owner, frame;
    unsigned shown;
} footer;

static unsigned save_prompt(unsigned guide) {
    if (browse.enabled && guide == GUIDE_SAVE + 1) return SWITCH_AUTOSAVE;
    if (!deletion.enabled || guide != GUIDE_SAVE + deletion.mode) return 0;
    bool keyboard = g_settings.prompts == PROMPTS_KEYBOARD ||
                    (g_settings.prompts == PROMPTS_AUTO && !input_using_gamepad());
    unsigned action = deletion.failed_until ? DELETE_FAILED : DELETE_NORMAL;
    return action | (keyboard ? DELETE_KEYBOARD : 0);
}

void xcde_save_footer_tick(Cpu *c) {
    uint64_t owner = c->x[19];
    unsigned guide = LD16(owner + GUIDE_CURRENT);
    if (guide < GUIDE_SAVE || guide > GUIDE_SAVE + 1 || LD16(owner + GUIDE_PENDING) != guide
            || LD8(owner + 0x73)) return; // the game is still changing guides
    unsigned desired = save_prompt(guide);
    if (desired != (footer.owner == owner ? footer.shown : 0))
        native_call(c, 0x70002660e0ull, owner, 0);
}

void xcde_save_footer_items(Cpu *c) {
    uint64_t owner = c->x[19];
    unsigned guide = LD16(owner + GUIDE_PENDING);
    if (footer.owner == owner) memset(&footer, 0, sizeof footer);
    unsigned prompt = save_prompt(guide);
    if (!prompt || LD64(c->sp + GUIDE_COUNT) != 1) return;
    // The local array holds eight descriptors. Borrow the first item's
    // valid message reference for the second until its text node is bound.
    uint64_t first = c->sp + GUIDE_ITEMS, second = first + GUIDE_STRIDE;
    memcpy((void *)(uintptr_t)second, (const void *)(uintptr_t)first, GUIDE_STRIDE);
    ST32(second + 0x10, prompt == SWITCH_AUTOSAVE ? 27 : 5); // D-pad left/right or Y
    ST64(c->sp + GUIDE_COUNT, 2);
    footer.owner = owner;
    footer.frame = c->sp;
    footer.shown = prompt;
}

static bool extra_item(Cpu *c) {
    // At both sites x19 points one past the item being populated.
    return footer.frame == c->sp && footer.owner == LD64(c->sp + 0x10)
        && c->x[19] == c->sp + GUIDE_ITEMS + 2 * GUIDE_STRIDE;
}

void xcde_save_footer_icon(Cpu *c) {
    if (extra_item(c) && (footer.shown & DELETE_KEYBOARD))
        c->x[28] = XCDE_KEYCAP_DELETE;
}

void xcde_save_footer_label(Cpu *c) {
    if (!extra_item(c)) return;
    footer.frame = 0;
    if (!c->x[0]) { footer.shown = 0; return; }
    unsigned action = footer.shown & ~DELETE_KEYBOARD;
    const char *label = action == SWITCH_AUTOSAVE ? "Switch autosave" :
                        action == DELETE_FAILED ? "Delete failed" : "Delete";
    uint64_t scratch = c->sp - 0x80;
    strcpy((char *)(uintptr_t)scratch, label);
    native_call(c, 0x700057c210ull, c->x[0], scratch);
}

// Save and Load both own the same message endpoint. Use the game's
// overwrite dialog builder, retaining its native title, choices and controls.
enum { SAVE_DIALOG = 0x158, SAVE_DIALOG_RESULT = 0x70 };

void xcde_save_delete_dialog(Cpu *c) {
    if (deletion.phase != DELETE_OPENING || c->x[20] != deletion.sequence) return;
    uint64_t descriptor = c->x[1];
    if (c->x[0] != deletion.sequence + SAVE_DIALOG || descriptor != c->sp + 0x10
            || !range(descriptor, 0x80) || LD64(descriptor + 0x68) != 2
            || LD32(descriptor + 0x74) != 1)
        FATAL("[expanded-saves] unexpected overwrite dialog layout\n");

    uint64_t message = c->sp - 0x80;
    snprintf((char *)(uintptr_t)message, 96, "Delete Manual Save %u?", deletion.file + 1);
    native_call(c, 0x7000591d90ull, descriptor + 0x28, 0);
    native_call(c, 0x7000591c10ull, descriptor + 0x28, message);
    ST8(descriptor + 0x70, 1); // Start on No. Back also returns No.
    deletion.phase = DELETE_WAITING;
}

void xcde_save_delete_reply(Cpu *c) {
    uint64_t callback = c->x[0];
    if (deletion.phase != DELETE_WAITING || LD64(callback + 0x10) != deletion.sequence) return;
    uint64_t dialog = LD64(callback + 8);
    if (LD64(callback) != 0x7000b54678ull || dialog != deletion.sequence + SAVE_DIALOG)
        FATAL("[expanded-saves] unexpected overwrite dialog owner\n");

    // This callback has copied the answer and is about to choose its next
    // state. Always take the native Cancel path back to the list. Only a
    // positive answer authorizes deletion once the list regains control.
    deletion.phase = (uint32_t)c->x[10] == 0 ? DELETE_ACCEPTED : DELETE_IDLE;
    ST32(dialog + SAVE_DIALOG_RESULT, 1);
    c->x[10] = 1;
}

// The reader completes metadata before it queues a thumbnail. The native
// image widget then swaps textures asynchronously, even after the file read
// is done. Keep the existing labels until that same widget displays the image.
static bool history_card_ready(Cpu *c, uint64_t ui, uint64_t record) {
    if (LD32(record + 0x40) != 4) return false;
    if ((LD32(record + 0x3c) & 3) != 1) return true; // no thumbnail for empty or damaged saves
    if (!LD8(record + 0x48)) return false; // also set for the missing-image fallback

    unsigned top = LD32(ui + 0xac);
    if (top > 1) return true; // off screen
    unsigned card = LD32(ui + 0x78 + (1 - top) * 4);
    uint64_t image = card_node(c, LD64(ui + 8), card, "MainBase_mc/thumbnail_mc/rect_img_Thumbnail_mc");
    if (!range(image, 0x60)) return true;
    if (LD8(record + 0x49)) return false; // 0x283220 has not submitted the image yet
    uint64_t swap = LD64(image + 0x58);
    // Dynamic texture controller. Its update at 0x5802f0 clears pending
    // when it binds the new texture, independently of the presentation rate.
    return !range(swap, 0x29) || LD64(swap) != 0x7000b66f58ull || !LD8(swap + 0x28);
}

// Retarget just the timed row. The same native async reader that opens
// the list decodes the new metadata, then fetches its matching thumbnail.
static void browse_history(Cpu *c, uint64_t ui, uint64_t state, uint64_t sequence,
                           bool selected, bool ready, unsigned commands) {
    if (browse.state != state) {
        memset(&browse, 0, sizeof browse);
        browse.state = state;
    }
    int direction = input_save_history_direction();
    bool pressed = direction && direction != browse.direction;
    browse.direction = direction;
    browse.enabled = false;
    if (!selected && !browse.refreshing) return;
    uint64_t record = state + XCDE_SAVE_RECORD_BASE + XCDE_SAVE_RECORD_STRIDE;
    if (browse.refreshing) {
        if (!history_card_ready(c, ui, record)) {
            browse.enabled = selected && !(commands & 7) && !menu_is_open();
            // Confirm and scrolling can rebind the card mid-read. Allow Back.
            if (selected) ST32(sequence + 0x260, commands & ~0x19u);
            return;
        }
        browse.refreshing = false;
        native_call(c, 0x7000283810ull, ui, 0);
    }
    if (!selected || (commands & 7) || menu_is_open()) return;
    AutosaveHistory history = menu_history(state);
    if (history.count < 2) return;
    browse.enabled = true;
    if (!pressed || !ready || (commands & 31)) return;
    unsigned file = LD16(record + 0x44);
    if (!LD8(record + 0x46) || !file) return;
    for (unsigned i = 0; i < history.count; ++i) {
        if (history.ids[i] != file) continue;
        unsigned next = (i + history.count + direction) % history.count;
        ST16(record + 0x44, history.ids[next]);
        ST32(record + 0x3c, 0); // clear presence until the native read succeeds
        ST32(record + 0x40, 1); // request metadata
        ST16(record + 0x48, 0); // wait for the reader to mark the thumbnail ready and dirty
        ST8(record + 0x4a, 0);
        browse.refreshing = true;
        break;
    }
}

void xcde_save_menu_input(Cpu *c) {
    uint64_t sequence = c->x[0], ui = LD64(sequence + SEQUENCE_UI);
    if (!range(ui, 0xb0)) return;
    uint64_t state = LD64(ui + UI_STATE);
    uint32_t story;
    unsigned row = LD32(ui + UI_SELECTED);
    if (!find_state(state, &story) || row >= record_count() || LD32(ui + UI_TOTAL) != record_count()) return;
    uint64_t record = state + XCDE_SAVE_RECORD_BASE + row * XCDE_SAVE_RECORD_STRIDE;
    unsigned file = LD16(record + 0x44), mode = LD32(ui + UI_MODE);
    bool down = input_save_delete_down();
    unsigned commands = LD32(sequence + 0x260);
    bool allowed = __atomic_load_n(&g_settings.manual_save_delete, __ATOMIC_RELAXED)
        && !menu_is_open() && !LD8(record + 0x46) && file < xcde_save_manual_count()
        && row == file + 2 && (LD32(record + 0x3c) & 1) && LD32(record + 0x40) == 4;
    bool same = sequence == deletion.sequence && state == deletion.state && mode == deletion.mode
        && story == deletion.story && row == deletion.row && file == deletion.file;
    bool ready = LD16(state + 0x1541e0) == 0x7fff && !(LD32(state + XCDE_SAVE_FLAGS_OFFSET) & 1);
    uint64_t now = plat_now_ns();
    bool on_history = mode == 1 && row == 1;
    browse_history(c, ui, state, sequence, on_history, ready, commands);
    unsigned top = LD32(ui + 0xac);
    bool arrows = on_history && top <= row && !(commands & 7) && (browse.enabled || browse.refreshing);
    __atomic_store_n(&history_card, arrows ? (int)(row - top) : -1, __ATOMIC_RELAXED);
    if (!same || !allowed || (commands & 31) || now >= deletion.failed_until)
        deletion.failed_until = 0;

    if (deletion.phase == DELETE_ACCEPTED) {
        deletion.phase = DELETE_IDLE;
        if (allowed && same) {
            if (!ready || !xcde_delete_manual_save(story, file)) {
                deletion.failed_until = now + 4000000000ull;
            } else {
                // Invalidate only the selected metadata and thumbnail. The
                // native presence bit controls both Load and overwrite prompts.
                ST32(record + 0x3c, 0);
                ST16(record + 0x48, 0x100);
                memset((void *)(uintptr_t)(state + XCDE_SAVE_THUMB_BASE + file * XCDE_SAVE_THUMB_STRIDE),
                       0, XCDE_SAVE_THUMB_STRIDE);
                allowed = false;
                native_call(c, 0x7000283810ull, ui, 0);
            }
        }
    }

    bool open = allowed && same && ready && deletion.phase == DELETE_IDLE && deletion.enabled
        && !(commands & 31) && down && !deletion.held && footer.shown;
    deletion.sequence = sequence;
    deletion.state = state;
    deletion.mode = mode;
    deletion.story = story;
    deletion.file = file;
    deletion.row = row;
    deletion.enabled = allowed && !(commands & 7) && !open;
    deletion.held = down;
    if (open) {
        deletion.failed_until = 0;
        deletion.phase = DELETE_OPENING;
        native_call(c, 0x7000397f90ull, sequence, 0);
    }
}

RT_ON_RESET(expanded_saves_reset) {
    xcde_save_timer_reset();
    timed_job = requesting = 0;
    memset(&footer, 0, sizeof footer);
    __atomic_store_n(&history_card, -1, __ATOMIC_RELAXED);
    memset(&browse, 0, sizeof browse);
    memset(&deletion, 0, sizeof deletion);
    pthread_mutex_lock(&save_lock);
    while (bindings) {
        SaveBinding *next = bindings->next;
        free(bindings);
        bindings = next;
    }
    remembered[0] = remembered[1] = -1;
    pthread_mutex_unlock(&save_lock);
}
