// Bounded MPF CPU scratch/patch storage with native map lifetime.
#include "../hle.h"
#include "foliage_distance.h"
#include "../kernel.h"
#include "../platform.h"
#include <stdatomic.h>
#include <float.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

// Slots are demand-paged and belong to the native MPF map lifetime.
_Static_assert(HEAP_BASE + HEAP_MAX <= GUEST_HI, "GPU heap backing exceeds guest reserve");
_Static_assert(GUEST_RESERVE_HI <= (1ull << 39), "foliage arena exceeds guest address width");
_Static_assert(XCDE_FOLIAGE_BITMAP_BYTES + XCDE_FOLIAGE_POOL_BYTES + XCDE_FOLIAGE_METADATA_BYTES + 0x3a20u <= FOLIAGE_ARENA_STRIDE,
               "foliage allocation exceeds its slot");
static uint64_t owners[FOLIAGE_ARENA_SLOTS];
static _Atomic uint64_t world_upload_owner;
static pthread_mutex_t arena_lock = PTHREAD_MUTEX_INITIALIZER;
RT_ON_RESET(foliage_arena_reset) {
    atomic_store(&world_upload_owner, 0);
    for (unsigned slot = 0; slot < FOLIAGE_ARENA_SLOTS; ++slot) {
        if (owners[slot])
            xcde_foliage_pool_free(FOLIAGE_ARENA_BASE + slot * FOLIAGE_ARENA_STRIDE);
    }
}

/* The slot is sized for 10x (XCDE_FOLIAGE_POOL_PARTS times the authored pool). Commit what the current scale needs up front, as before the
 * larger presets: 24x the authored pool up to Ultra, then in proportion to the covered area (scale^2 * 8/3, the
 * same headroom). Windows commits anything past that on first touch; a live preset increase grows into it. */
static void foliage_pool_commit(uint64_t base) {
    float scale = xcde_foliage_requested_scale();
    uint64_t parts = (uint64_t)ceilf(scale * scale * 8.f / 3.f);
    if (parts < 24) parts = 24;
    if (parts > XCDE_FOLIAGE_POOL_PARTS) parts = XCDE_FOLIAGE_POOL_PARTS;
    uint64_t pool = 0x380000ull * parts;
    uint64_t metadata = (uint64_t)XCDE_FOLIAGE_METADATA_BYTES * parts / XCDE_FOLIAGE_POOL_PARTS;
    plat_commit(base, XCDE_FOLIAGE_BITMAP_BYTES + pool);
    plat_commit(base + xcde_foliage_pool_layout(4), metadata);
    plat_commit(base + xcde_foliage_pool_layout(2), xcde_foliage_pool_layout(0) - xcde_foliage_pool_layout(2));
}

uint64_t xcde_foliage_pool_alloc(uint64_t owner) {
    if (!owner) FATAL("foliage allocation without an owner\n");
    pthread_mutex_lock(&arena_lock);
    unsigned slot;
    for (slot=0; slot<FOLIAGE_ARENA_SLOTS; ++slot) if (owners[slot]==owner) break;
    if (slot==FOLIAGE_ARENA_SLOTS)
        for (slot=0; slot<FOLIAGE_ARENA_SLOTS && owners[slot]; ++slot) {}
    if (slot==FOLIAGE_ARENA_SLOTS) {
        pthread_mutex_unlock(&arena_lock);
        FATAL("too many simultaneous foliage maps\n");
    }
    uint64_t base=FOLIAGE_ARENA_BASE + slot*FOLIAGE_ARENA_STRIDE;
    if (!owners[slot]) foliage_pool_commit(base);
    owners[slot] = owner;
    pthread_mutex_unlock(&arena_lock);
    if (getenv("XCDE_GRASS_TRACE"))
        LOG("[foliage-pool] owner=%llx base=%llx bytes=%u\n",(unsigned long long)owner,
            (unsigned long long)base,xcde_foliage_pool_layout(0));
    return base;
}

void xcde_foliage_pool_free(uint64_t address) {
    if (address<FOLIAGE_ARENA_BASE || (address-FOLIAGE_ARENA_BASE)%FOLIAGE_ARENA_STRIDE) return;
    uint64_t slot=(address-FOLIAGE_ARENA_BASE)/FOLIAGE_ARENA_STRIDE;
    if (slot>=FOLIAGE_ARENA_SLOTS) return;
    pthread_mutex_lock(&arena_lock);
    if (owners[slot]) {
        if (!plat_reset_guest(address,address+FOLIAGE_ARENA_STRIDE)) {
            pthread_mutex_unlock(&arena_lock);
            FATAL("could not release foliage storage\n");
        }
        owners[slot]=0;
    }
    pthread_mutex_unlock(&arena_lock);
}


// World instance uploads need GPU-visible addresses. Keep their two larger
// banks in the gap between the game heap and the renderer's snapshots.
bool xcde_world_upload_active(void) {
    return atomic_load(&world_upload_owner) != 0;
}

bool xcde_world_upload_init(uint64_t owner) {
    uint64_t heap = kernel_heap_size();
    uint64_t expected = 0;
    if (!heap || heap > XCDE_WORLD_UPLOAD_OFFSET ||
        !atomic_compare_exchange_strong(&world_upload_owner, &expected, owner)) {
        // The game keeps its own two 8 MiB banks in the heap: the presets past Ultra overflow them.
        LOG("[foliage-upload] reserved banks unavailable (heap %llu MiB, owner %s)\n",
            (unsigned long long)(heap >> 20), expected ? "busy" : "free");
        xcde_foliage_cap_scale(3.f, "the world instance banks are the game's 8 MiB ones");
        return false;
    }

    const uint64_t base = HEAP_BASE + XCDE_WORLD_UPLOAD_OFFSET;
    plat_commit(base, XCDE_WORLD_UPLOAD_BYTES);
    ST32(owner, XCDE_WORLD_UPLOAD_BANKS);
    ST32(owner + 4, XCDE_WORLD_UPLOAD_BANKS / 2);
    ST64(owner + 0x18, base);
    ST64(owner + 0x28, base); // This NVN runtime uses CPU addresses as GPU addresses.
    LOG("[foliage-upload] reserved %llu MiB at %llx\n",
        (unsigned long long)(XCDE_WORLD_UPLOAD_BYTES >> 20), (unsigned long long)base);
    return true;
}

bool xcde_world_upload_release(uint64_t owner) {
    if (!owner || !atomic_compare_exchange_strong(&world_upload_owner, &owner, 0))
        return false;
    ST64(owner + 0x18, 0);
    ST64(owner + 0x28, 0);
    return true;
}

// Runs at every bank flush (0x7000616b10). The native writers never compare the cursor with the bank size,
// so step the grass scale down while a bank is still below capacity; dense areas fill up gradually.
void xcde_foliage_trace_upload(uint64_t buffer) {
    static _Thread_local uint32_t high_water;
    static _Thread_local float previous_scale;
    static _Thread_local int enabled = -1;
    static _Atomic uint32_t settle;  // flushes to skip after a step: the next pass is still the old size
    uint32_t capacity = LD32(buffer + 4);
    if (capacity != (8u << 20) && capacity != XCDE_WORLD_UPLOAD_BANKS / 2) return;
    uint32_t used = LD32(buffer + 8);
    if (atomic_load_explicit(&settle, memory_order_relaxed))
        atomic_fetch_sub_explicit(&settle, 1, memory_order_relaxed);
    else if (used > XCDE_WORLD_UPLOAD_HIGH_WATER(capacity)) {
        char why[96];
        snprintf(why, sizeof why, "world instance bank %u of %u KiB used%s", used >> 10, capacity >> 10,
                 used > capacity ? " (overflow)" : "");
        if (xcde_foliage_step_down(why)) atomic_store_explicit(&settle, 120, memory_order_relaxed);
    }
    if (enabled < 0) enabled = getenv("XCDE_GRASS_TRACE") != NULL;
    if (!enabled) return;
    float scale = xcde_foliage_requested_scale();
    if (scale != previous_scale) {
        high_water = 0;
        previous_scale = scale;
    }
    if (used <= high_water || (used - high_water < 256 * 1024 && used <= capacity))
        return;
    high_water = used;
    LOG("[foliage-upload] %gx used=%u bank=%u offset=%u%s\n",
        (double)scale, used, capacity, LD32(buffer + 0x10),
        used > capacity ? " overflow" : "");
}

static _Atomic uint64_t foliage_cpu_ns[FOLIAGE_CPU_PHASES];
static _Atomic uint32_t foliage_cpu_calls[FOLIAGE_CPU_PHASES];

bool xcde_foliage_cpu_profile_enabled(void) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) enabled = getenv("XCDE_FOLIAGE_CPU_PROFILE") != NULL;
    return enabled;
}

uint64_t xcde_foliage_cpu_stamp(void) {
    return xcde_foliage_cpu_profile_enabled() ? plat_now_ns() : 0;
}

void xcde_foliage_cpu_elapsed(unsigned phase, uint64_t start) {
    if (!start) return;
    atomic_fetch_add_explicit(&foliage_cpu_ns[phase], plat_now_ns() - start, memory_order_relaxed);
    atomic_fetch_add_explicit(&foliage_cpu_calls[phase], 1, memory_order_relaxed);
}

void xcde_foliage_cpu_report(uint64_t frame) {
    static uint64_t previous_frame;
    if (!xcde_foliage_cpu_profile_enabled() || frame <= previous_frame) return;
    uint64_t frames = frame - previous_frame;
    previous_frame = frame;
    double ms[FOLIAGE_CPU_PHASES];
    unsigned calls[FOLIAGE_CPU_PHASES];
    for (unsigned i = 0; i < FOLIAGE_CPU_PHASES; ++i) {
        ms[i] = atomic_exchange_explicit(&foliage_cpu_ns[i], 0, memory_order_relaxed) / (1e6 * frames);
        calls[i] = atomic_exchange_explicit(&foliage_cpu_calls[i], 0, memory_order_relaxed);
    }
    if (calls[0] || calls[1] || calls[2] || calls[3])
        LOG("[foliage-cpu] requested=%gx frames=%llu ms/frame selection=%.3f packing=%.3f guest-draw=%.3f vk-draw=%.3f calls=%u/%u/%u/%u\n",
            (double)xcde_foliage_requested_scale(), (unsigned long long)frames,
            ms[0], ms[1], ms[2], ms[3], calls[0], calls[1], calls[2], calls[3]);
}

static _Atomic uint64_t foliage_presented_epoch;

void xcde_foliage_replay_presented(uint64_t frame) {
    atomic_store_explicit(&foliage_presented_epoch, frame, memory_order_relaxed);
}

#if defined(__x86_64__)
enum { CELL_OUTPUT_BUCKETS = 16, CELL_OUTPUT_BYTES = 56, CELL_WRITTEN_BYTES = 52 };
static const unsigned cell_exit_vectors[] = {0, 2, 3, 4, 5, 6, 7, 9, 11, 14, 15, 16};
static const unsigned cell_exit_stack[] = {0x80, 0x90, 0x98, 0xa0, 0xa8, 0xf0, 0xf8};
typedef struct {
    __uint128_t vectors[12];
    uint64_t stack[7];
    uint64_t x0, x21, fpsr;
    unsigned host_fp;
} CellExitState;

static CellExitState cell_capture_state(const Cpu *cpu) {
    CellExitState state = {.x0 = cpu->x[0], .x21 = cpu->x[21], .fpsr = cpu->fpsr};
#if defined(__x86_64__)
    state.host_fp = _mm_getcsr();
#endif
    for (unsigned i = 0; i < sizeof cell_exit_vectors / sizeof cell_exit_vectors[0]; ++i)
        state.vectors[i] = cpu->v[cell_exit_vectors[i]];
    for (unsigned i = 0; i < sizeof cell_exit_stack / sizeof cell_exit_stack[0]; ++i)
        state.stack[i] = LD64(cpu->sp + cell_exit_stack[i]);
    return state;
}

static unsigned cell_output_slot(uint64_t cell) {
    return ((cell >> 5) * 0x9e3779b97f4a7c15ull) >> (64 - 19);
}

// Reuse packed output for fully visible forward cells. Fades and misses use the native path.
enum { BULK_SLOTS = 1 << 17, BULK_WAYS = 4, BULK_ROWS = 1 << 20,
       BULK_MAX_CELL = 64, BULK_HEIGHT_RECORDS = 6, BULK_KEY_WORDS = 34 + 2 * BULK_HEIGHT_RECORDS };
typedef struct {
    uint64_t address, first;
    uint64_t key[BULK_KEY_WORDS];
    uint16_t count, occupied;
    unsigned written;
    float minimum[3], maximum[3];
    uint16_t forward[CELL_OUTPUT_BUCKETS];
    CellExitState exit;
} BulkCell;
enum { BULK_PASS_KEYS = 1024, BULK_LIVE_WORDS = 18 };
static const unsigned bulk_pass_offsets[] = {
    0x100, 0x38, 0x40, 0x50, 0x58, 0x60, 0x70, 0xb0, 0xc0,
    0x108, 0x110, 0x118, 0x120, 0xe8
};

enum { VERIFY_BLOCK_CELLS = 16, VERIFY_BLOCK_ROWS = 16 * BULK_MAX_CELL,
       VERIFY_BLOCK_SLOTS = 256, VERIFY_BLOCK_FULL_SLOTS = 8192, BLOCK_CACHE_BUDGET = 128 * 1024 * 1024 };

typedef struct {
    uint64_t address;
    uint32_t count, cutoff, fade;
} VerifyBlockCell;

static const unsigned block_scratch[] = {0x80, 0x90, 0x98, 0xa0, 0xa8, 0xf0, 0xf8};
enum { BLOCK_SCRATCH_WORDS = sizeof block_scratch / sizeof block_scratch[0] };

typedef struct {
    uint64_t x[32];
    __uint128_t v[32];
    uint64_t nzcv, fpcr, fpsr, pc;
    unsigned mxcsr;
} BlockRegisters;

typedef struct {
    BlockRegisters registers;
    uint64_t sp, binding, scene, fade_controls, depth_gate;
    uint64_t normal[2], heights[12], height_count;
    uint64_t scratch[BLOCK_SCRATCH_WORDS];
    uint64_t bases[CELL_OUTPUT_BUCKETS];
    uint64_t counters;
    uint16_t cursors[CELL_OUTPUT_BUCKETS], draw[CELL_OUTPUT_BUCKETS];
} BlockReplayKey;

typedef struct {
    VerifyBlockCell cells[VERIFY_BLOCK_CELLS];
    uint64_t input[32];
    CellExitState exit;
    BlockReplayKey replay_key;
    BlockRegisters replay_exit;
    uint64_t scratch[BLOCK_SCRATCH_WORDS];
    uint16_t forward[CELL_OUTPUT_BUCKETS];
    unsigned cell_count, source_rows, output_rows;
    unsigned last_bucket;
    uint16_t mapping[CELL_OUTPUT_BUCKETS];
    uint16_t draw_deltas[CELL_OUTPUT_BUCKETS];
    uint32_t cutoff_squared;
    bool replay_ready;
    bool bounds_ready;
    float minimum[3], maximum[3], distance_limits[2];
    unsigned char (*sources)[32];
    unsigned char (*packed)[CELL_WRITTEN_BYTES];
    size_t storage_capacity;
} VerifyBlock;

typedef struct {
    uint64_t address, used;
} VerifyBlockTag;

typedef struct {
    uint64_t view, frame, xy;
    uint32_t z;
    bool settled;
} BlockViewMotion;

enum { BLOCK_MOTION_VIEWS = 64, BLOCK_CAPTURES_PER_FRAME = 256 };

typedef struct VerifyBlockHistory {
    struct VerifyBlockHistory *next;
    VerifyBlock sample;
    unsigned char sample_sources[VERIFY_BLOCK_ROWS][32];
    unsigned char sample_packed[VERIFY_BLOCK_ROWS][CELL_WRITTEN_BYTES];
    uint16_t before[CELL_OUTPUT_BUCKETS], draw_before[CELL_OUTPUT_BUCKETS];
    uint16_t mapping[CELL_OUTPUT_BUCKETS];
    uint64_t draw_counters;
    unsigned mapped_buckets;
    unsigned slots, slot, ways;
    VerifyBlockTag *tags;
    uint64_t cache_clock, cache_tag_hits, cache_evictions;
    bool pending, relocates;
    uint64_t draws, samples, repeated, matched, state_matches, changed, reverse;
    uint64_t counter_checks, counter_errors;
    uint64_t moved, context_diff, vectors_diff, stack_diff, integer_diff, fp_diff;
    uint64_t replay_hits, replay_rows, replay_key_misses;
    uint64_t replay_reg_misses, replay_stack_misses, replay_dest_misses;
    uint64_t replay_base_misses, replay_cursor_misses, replay_count_misses;
    uint32_t replay_changed_x, replay_changed_v;
    const VerifyBlock *verify_candidate;
    uint64_t relocation_checks, relocation_errors, relocation_capture_rejects;
    BlockViewMotion motion[BLOCK_MOTION_VIEWS];
    uint64_t motion_fallbacks;
    bool check_motion_bounds, moving_candidate;
    uint64_t motion_bounds_checks, motion_bounds_errors, motion_bounds_hits, motion_bounds_rows;
    bool check_cursor_relocation, cursor_candidate;
    uint64_t cursor_checks, cursor_errors;
    uint64_t admission_frame, admission_fallbacks;
    unsigned admissions;
    size_t cache_bytes;
    uint64_t cache_alloc_failures;
    VerifyBlock saved[];
} VerifyBlockHistory;

static _Thread_local VerifyBlockHistory *block_verify;
static _Thread_local bool block_reserves_native_capture;
static _Thread_local bool block_cache_attempted;
static _Atomic(VerifyBlockHistory *) block_histories;
static _Atomic size_t block_cache_bytes;

enum BlockReplayMode { BLOCK_OFF, BLOCK_OBSERVE, BLOCK_STRICT, BLOCK_RELOCATE, BLOCK_SHADOW,
                       BLOCK_HYBRID, BLOCK_HYBRID_SHADOW, BLOCK_MOTION, BLOCK_MOTION_SHADOW,
                       BLOCK_MOTION_BOUNDS, BLOCK_MOTION_BOUNDS_SHADOW, BLOCK_CURSOR_SHADOW,
                       BLOCK_MOTION_LEAN, BLOCK_MOTION_LEAN_SHADOW,
                       BLOCK_MOTION_BUDGET, BLOCK_MOTION_BUDGET_SHADOW };

static bool block_can_admit(VerifyBlockHistory *history) {
    uint64_t frame = atomic_load_explicit(&foliage_presented_epoch, memory_order_relaxed);
    if (history->admission_frame != frame) {
        history->admission_frame = frame;
        history->admissions = 0;
    }
    return history->admissions < BLOCK_CAPTURES_PER_FRAME;
}

static bool foliage_view_inside(const float minimum[3], const float maximum[3],
                                const float camera[3], const float limits[2]) {
#pragma clang fp contract(off)
    unsigned mxcsr = _mm_getcsr();
    float nearest[3], furthest[3];
    for (unsigned j = 0; j < 3; ++j) {
        float a = minimum[j] - camera[j];
        float b = maximum[j] - camera[j];
        if (a < 0.f) a = -a;
        if (b < 0.f) b = -b;
        nearest[j] = minimum[j] <= camera[j] && camera[j] <= maximum[j] ? 0.f : a < b ? a : b;
        furthest[j] = a > b ? a : b;
    }
    float low = (nearest[0] * nearest[0] + nearest[2] * nearest[2]) + nearest[1] * nearest[1];
    float high = (furthest[0] * furthest[0] + furthest[2] * furthest[2]) + furthest[1] * furthest[1];
    bool inside = limits[0] < low && high < limits[1];
    _mm_setcsr(mxcsr);
    return inside;
}

static bool block_view_inside(const VerifyBlock *bounds, const VerifyBlock *view) {
    unsigned mxcsr = _mm_getcsr();
    float camera[3];
    uint32_t z = view->input[15];
    memcpy(camera, &view->input[14], 8);
    memcpy(camera + 2, &z, sizeof z);
    bool valid = true;
    for (unsigned axis = 0; axis < 3; ++axis)
        valid &= camera[axis] >= -1e12f && camera[axis] <= 1e12f;
    bool inside = valid && foliage_view_inside(bounds->minimum, bounds->maximum, camera, bounds->distance_limits);
    _mm_setcsr(mxcsr);
    return inside;
}

static bool block_capture_bounds(VerifyBlock *sample) {
    // Round-to-nearest makes the absolute rounded deltas monotonic on either side of the eye.
    unsigned mxcsr = _mm_getcsr();
    if ((mxcsr & _MM_ROUND_MASK) || (sample->replay_key.registers.fpcr & (3u << 22)))
        return false;
    for (unsigned axis = 0; axis < 3; ++axis) {
        sample->minimum[axis] = FLT_MAX;
        sample->maximum[axis] = -FLT_MAX;
    }
    for (unsigned row = 0; row < sample->source_rows; ++row) {
        float position[3];
        memcpy(position, sample->sources[row], sizeof position);
        for (unsigned axis = 0; axis < 3; ++axis) {
            float value = position[axis];
            if (!(value >= -1e12f && value <= 1e12f)) {
                _mm_setcsr(mxcsr);
                return false;
            }
            if (value < sample->minimum[axis]) sample->minimum[axis] = value;
            if (value > sample->maximum[axis]) sample->maximum[axis] = value;
        }
    }
    uint32_t lower = sample->replay_key.registers.v[11];
    memcpy(sample->distance_limits, &lower, sizeof lower);
    float upper = FLT_MAX;
    for (unsigned i = 0; i < sample->cell_count; ++i) {
        if (!sample->cells[i].count) continue;
        float cutoff;
        memcpy(&cutoff, &sample->cells[i].cutoff, sizeof cutoff);
        if (!(cutoff >= 0.f && cutoff <= 1e12f)) {
            _mm_setcsr(mxcsr);
            return false;
        }
        float squared = cutoff * cutoff;
        if (squared < upper) upper = squared;
    }
    sample->distance_limits[1] = upper;
    bool inside = sample->distance_limits[0] >= 0.f && block_view_inside(sample, sample);
    _mm_setcsr(mxcsr);
    return inside;
}

static bool block_view_settled(VerifyBlockHistory *history, uint64_t view, uint64_t xy, uint32_t z) {
    unsigned slot = ((view >> 5) * 0x9e3779b97f4a7c15ull) >> (64 - 6);
    BlockViewMotion *sample = &history->motion[slot];
    uint64_t frame = atomic_load_explicit(&foliage_presented_epoch, memory_order_relaxed);
    bool same = sample->view == view && sample->xy == xy && sample->z == z;
    if (!same || sample->frame != frame)
        *sample = (BlockViewMotion){.view = view, .frame = frame, .xy = xy, .z = z, .settled = same};
    return sample->settled;
}

static bool block_cache_reserve(size_t bytes) {
    size_t reserved = atomic_load_explicit(&block_cache_bytes, memory_order_relaxed);
    do {
        if (bytes > BLOCK_CACHE_BUDGET - reserved) return false;
    } while (!atomic_compare_exchange_weak_explicit(&block_cache_bytes, &reserved, reserved + bytes,
                 memory_order_relaxed, memory_order_relaxed));
    return true;
}

static VerifyBlockHistory *block_cache_create(unsigned slots, unsigned ways) {
    size_t tag_bytes = ways > 1 ? slots * sizeof(VerifyBlockTag) : 0;
    size_t bytes = sizeof(VerifyBlockHistory) + slots * sizeof(VerifyBlock) + tag_bytes;
    if (!block_cache_reserve(bytes)) return NULL;
    VerifyBlockHistory *history = calloc(1, bytes);
    if (!history) {
        atomic_fetch_sub_explicit(&block_cache_bytes, bytes, memory_order_relaxed);
        return NULL;
    }
    history->slots = slots;
    history->ways = ways;
    if (tag_bytes) history->tags = (VerifyBlockTag *)(history->saved + slots);
    history->next = atomic_load_explicit(&block_histories, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&block_histories, &history->next, history,
               memory_order_release, memory_order_relaxed)) {}
    return history;
}

RT_ON_RESET(foliage_block_cache_reset) {
    // Reset runs after the guest threads have stopped, including those that owned a cache.
    VerifyBlockHistory *history = atomic_exchange_explicit(&block_histories, NULL, memory_order_acquire);
    while (history) {
        VerifyBlockHistory *next = history->next;
        for (unsigned i = 0; i < history->slots; ++i) free(history->saved[i].sources);
        free(history);
        history = next;
    }
    block_verify = NULL;
    block_cache_attempted = false;
    block_reserves_native_capture = false;
    atomic_store_explicit(&block_cache_bytes, 0, memory_order_relaxed);
}

static void block_registers(const Cpu *cpu, BlockRegisters *state) {
    memcpy(state->x, cpu->x, sizeof state->x);
    state->x[11] = 0;
    memcpy(state->v, cpu->v, sizeof state->v);
    state->nzcv = cpu->nzcv;
    state->fpcr = cpu->fpcr;
    state->fpsr = cpu->fpsr;
    state->pc = cpu->pc;
    state->mxcsr = _mm_getcsr();
}

static bool block_replay_key(const Cpu *cpu, const VerifyBlockHistory *history, BlockReplayKey *key) {
    uint64_t sp = cpu->sp, view = cpu->x[22];
    uint64_t binding = LD64(view + 0x30);
    int64_t index = (int32_t)LD32(binding + 0x7270);
    uint64_t table = binding + index * 0x70 + 0x7190;
    key->height_count = LD64(table + 16 * BULK_HEIGHT_RECORDS);
    if (key->height_count > BULK_HEIGHT_RECORDS) return false;
    block_registers(cpu, &key->registers);
    key->sp = sp;
    key->binding = binding;
    key->scene = LD64(LD64(0x7000b93ea8ull));
    key->fade_controls = LD32(key->scene + 0x3840);
    key->depth_gate = LD32(LD64(sp + 0xe8) + 0x9b0);
    key->normal[0] = LD64(cpu->x[26]);
    key->normal[1] = LD32(cpu->x[26] + 8);
    for (unsigned i = 0; i < 2 * key->height_count; ++i)
        key->heights[i] = LD64(table + 8 * i);
    for (unsigned i = 0; i < BLOCK_SCRATCH_WORDS; ++i)
        key->scratch[i] = LD64(sp + block_scratch[i]);
    key->counters = history->draw_counters;
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        key->bases[i] = LD64(sp + 0x288 + 8 * i);
        key->cursors[i] = history->before[i];
        if (history->mapped_buckets & (1u << i)) key->draw[i] = history->draw_before[i];
    }
    return true;
}

static bool block_same_cells(const VerifyBlock *a, const VerifyBlock *b) {
    if (a->cell_count != b->cell_count || a->source_rows != b->source_rows) return false;
    for (unsigned i = 0; i < a->cell_count; ++i) {
        const VerifyBlockCell *c = &a->cells[i], *d = &b->cells[i];
        if (c->address != d->address || c->count != d->count || c->cutoff != d->cutoff || c->fade != d->fade)
            return false;
    }
    return true;
}

static bool block_live_sources_match(const VerifyBlock *current, const VerifyBlock *saved) {
    unsigned row = 0;
    for (unsigned i = 0; i < current->cell_count; ++i) {
        const VerifyBlockCell *cell = &current->cells[i];
        if (cell->count && memcmp(saved->sources[row], (const void *)(uintptr_t)(cell->address + 0x58),
                                  cell->count * sizeof saved->sources[0])) return false;
        row += cell->count;
    }
    return true;
}

static void block_store_capture(VerifyBlockHistory *history, VerifyBlock *saved, const VerifyBlock *sample) {
    size_t source_bytes = sample->source_rows * sizeof sample->sources[0];
    size_t output_bytes = sample->output_rows * sizeof sample->packed[0];
    size_t capacity = saved->storage_capacity;
    unsigned char *storage = (unsigned char *)saved->sources;
    if (source_bytes + output_bytes > capacity) {
        // Keep the old capture if its replacement cannot be allocated.
        size_t required = (source_bytes + output_bytes + 255) & ~(size_t)255;
        size_t growth = required - capacity;
        if (!block_cache_reserve(growth)) {
            ++history->cache_alloc_failures;
            return;
        }
        unsigned char *replacement = realloc(storage, required);
        if (!replacement) {
            atomic_fetch_sub_explicit(&block_cache_bytes, growth, memory_order_relaxed);
            ++history->cache_alloc_failures;
            return;
        }
        storage = replacement;
        history->cache_bytes += growth;
        capacity = required;
    }
    *saved = *sample;
    saved->storage_capacity = capacity;
    saved->sources = (void *)storage;
    saved->packed = storage ? (void *)(storage + source_bytes) : NULL;
    if (source_bytes) memcpy(saved->sources, sample->sources, source_bytes);
    if (output_bytes) memcpy(saved->packed, sample->packed, output_bytes);
    if (history->tags) {
        VerifyBlockTag *tag = &history->tags[history->slot];
        history->cache_evictions += tag->address && tag->address != sample->cells[0].address;
        tag->address = sample->cells[0].address;
        tag->used = ++history->cache_clock;
    }
}

static unsigned block_cache_slot(VerifyBlockHistory *history, uint64_t spread, uint64_t first) {
    unsigned shift = history->slots == VERIFY_BLOCK_SLOTS ? 48 : 51;
    unsigned base = ((spread >> shift) & (history->slots / history->ways - 1)) * history->ways;
    if (!history->tags) return base;
    unsigned oldest = base;
    for (unsigned slot = base; slot < base + history->ways; ++slot) {
        VerifyBlockTag *tag = &history->tags[slot];
        if (tag->address == first) {
            tag->used = ++history->cache_clock;
            ++history->cache_tag_hits;
            return slot;
        }
        if (tag->used < history->tags[oldest].used) oldest = slot;
    }
    return oldest;
}

static void block_capture_sources(VerifyBlock *sample) {
    unsigned row = 0;
    for (unsigned i = 0; i < sample->cell_count; ++i) {
        const VerifyBlockCell *cell = &sample->cells[i];
        if (cell->count) memcpy(sample->sources[row], (const void *)(uintptr_t)(cell->address + 0x58),
                                cell->count * sizeof sample->sources[0]);
        row += cell->count;
    }
}

static bool block_sources_fully_faded(const VerifyBlock *sample) {
    for (unsigned i = 0; i < sample->cell_count; ++i) {
        const VerifyBlockCell *cell = &sample->cells[i];
        if (cell->count && cell->fade != 0x3f800000u) return false;
        for (unsigned row = 0; row < cell->count; ++row)
            if (LD32(cell->address + 0x74 + 32u * row) != 0x3f800000u) return false;
    }
    return true;
}

static void block_normalize_registers(BlockRegisters *state) {
    state->x[12] = state->x[19] = 0;
    memset(state->v + 24, 0, 8 * sizeof state->v[0]);
}

static bool block_relocated_key(const BlockReplayKey *a, const BlockReplayKey *b, bool move_cursors) {
    const BlockRegisters *x = &a->registers, *y = &b->registers;
    return !memcmp(x->x, y->x, 10 * sizeof x->x[0]) &&
        (move_cursors || x->x[10] == y->x[10]) &&
        !memcmp(x->x + 13, y->x + 13, 6 * sizeof x->x[0]) &&
        !memcmp(x->x + 20, y->x + 20, 12 * sizeof x->x[0]) &&
        !memcmp(x->v, y->v, 24 * sizeof x->v[0]) &&
        x->nzcv == y->nzcv && x->fpcr == y->fpcr && x->fpsr == y->fpsr &&
        x->pc == y->pc && x->mxcsr == y->mxcsr &&
        a->sp == b->sp && a->binding == b->binding && a->scene == b->scene &&
        a->fade_controls == b->fade_controls && a->depth_gate == b->depth_gate &&
        !memcmp(a->normal, b->normal, sizeof a->normal) && a->height_count == b->height_count &&
        !memcmp(a->heights, b->heights, a->height_count * 2 * sizeof a->heights[0]) &&
        !memcmp(a->scratch, b->scratch, sizeof a->scratch) &&
        a->counters == b->counters && (move_cursors ||
            (!memcmp(a->cursors, b->cursors, sizeof a->cursors) && !memcmp(a->draw, b->draw, sizeof a->draw)));
}

static bool block_cursors_can_move(const VerifyBlockHistory *history, const VerifyBlock *saved) {
    if (memcmp(history->mapping, saved->mapping, sizeof saved->mapping)) return false;
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i)
        if (history->before[i] + saved->forward[i] > UINT16_MAX ||
                history->draw_before[i] + saved->draw_deltas[i] > UINT16_MAX) return false;
    return true;
}

static bool block_disjoint_buckets(const VerifyBlock *sample, const VerifyBlock *saved) {
    uint64_t first[CELL_OUTPUT_BUCKETS], last[CELL_OUTPUT_BUCKETS];
    unsigned ranges = 0;
    uint64_t high = 0;
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        if (!saved->forward[i]) continue;
        uint64_t base = sample->replay_key.bases[i];
        uint64_t begin = base + sample->replay_key.cursors[i] * CELL_OUTPUT_BYTES;
        uint64_t end = begin + saved->forward[i] * CELL_OUTPUT_BYTES;
        if (!base || begin < base || end < begin) return false;
        // The layout normally emits buckets in ascending address order.
        // Check all prior ranges if the current range starts below their high-water mark.
        if (begin < high) {
            for (unsigned j = 0; j < ranges; ++j)
                if (begin < last[j] && first[j] < end) return false;
        }
        first[ranges] = begin;
        last[ranges++] = end;
        if (end > high) high = end;
    }
    return true;
}

static void block_apply(Cpu *cpu, const VerifyBlockHistory *history, const VerifyBlock *saved, bool relocated) {
    uint64_t sp = cpu->sp, block = cpu->x[11];
    uint64_t x12 = cpu->x[12];
    unsigned row = 0, deltas[CELL_OUTPUT_BUCKETS] = {0};
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        unsigned begin = history->before[i], count = saved->forward[i];
        if (!count) continue;
        uint64_t base = history->sample.replay_key.bases[i];
        for (unsigned j = 0; j < count; ++j)
            memcpy((void *)(uintptr_t)(base + (begin + j) * CELL_OUTPUT_BYTES), saved->packed[row++], CELL_WRITTEN_BYTES);
        ST16(sp + 0x248 + 2 * i, begin + count);
        deltas[history->mapping[i]] += count;
    }
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i)
        if (deltas[i]) ST16(history->draw_counters + 2 * i, history->draw_before[i] + deltas[i]);
    const BlockRegisters *exit = &saved->replay_exit;
    memcpy(cpu->x, exit->x, sizeof exit->x);
    cpu->x[11] = block;
    memcpy(cpu->v, exit->v, (relocated ? 24 : 32) * sizeof cpu->v[0]);
    if (relocated) {
        cpu->x[12] = x12;
        cpu->x[19] = history->sample.replay_key.bases[saved->last_bucket];
    }
    cpu->nzcv = exit->nzcv;
    cpu->fpcr = exit->fpcr;
    cpu->fpsr = exit->fpsr;
    cpu->pc = exit->pc;
    _mm_setcsr(exit->mxcsr);
    ST64(sp, VERIFY_BLOCK_CELLS);
    ST64(sp + 8, VERIFY_BLOCK_CELLS - 1);
    ST64(sp + 0x10, block);
    ST32(sp + 0xd0, saved->cutoff_squared);
    for (unsigned i = 0; i < BLOCK_SCRATCH_WORDS; ++i)
        ST64(sp + block_scratch[i], saved->scratch[i]);
}

bool xcde_foliage_block_verify_begin(Cpu *cpu) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        const char *reuse = getenv("XCDE_FOLIAGE_BLOCK_REUSE");
        const char *mode = getenv("XCDE_FOLIAGE_BLOCK_VERIFY");
        enabled = (reuse && !strcmp(reuse, "0")) || (mode && !strcmp(mode, "0")) ? BLOCK_OFF :
                  !mode ? BLOCK_MOTION_BUDGET : !strcmp(mode, "replay") ? BLOCK_STRICT :
                  !strcmp(mode, "relocate") ? BLOCK_RELOCATE :
                  !strcmp(mode, "relocate-verify") ? BLOCK_SHADOW :
                  !strcmp(mode, "hybrid") ? BLOCK_HYBRID :
                  !strcmp(mode, "motion") ? BLOCK_MOTION :
                  !strcmp(mode, "motion-verify") ? BLOCK_MOTION_SHADOW :
                  !strcmp(mode, "motion-bounds") ? BLOCK_MOTION_BOUNDS :
                  !strcmp(mode, "motion-bounds-verify") ? BLOCK_MOTION_BOUNDS_SHADOW :
                  !strcmp(mode, "motion-cursors-verify") ? BLOCK_CURSOR_SHADOW :
                  !strcmp(mode, "motion-lean") ? BLOCK_MOTION_LEAN :
                  !strcmp(mode, "motion-lean-verify") ? BLOCK_MOTION_LEAN_SHADOW :
                  !strcmp(mode, "motion-budget") ? BLOCK_MOTION_BUDGET :
                  !strcmp(mode, "motion-budget-verify") ? BLOCK_MOTION_BUDGET_SHADOW :
                  !strcmp(mode, "hybrid-verify") ? BLOCK_HYBRID_SHADOW : BLOCK_OBSERVE;
    }
    if (!enabled) return false;
    block_reserves_native_capture = false;
    bool hybrid = enabled >= BLOCK_HYBRID;
    bool lean = enabled >= BLOCK_MOTION_LEAN;
    bool budgeted = enabled >= BLOCK_MOTION_BUDGET;
    if (hybrid) {
        float scale = xcde_foliage_requested_scale();
        if (scale < 3.f || scale > 10.f) return false;
    }
    if (!block_cache_attempted) {
        block_cache_attempted = true;
        const char *coverage = getenv("XCDE_FOLIAGE_BLOCK_COVERAGE");
        unsigned slots = !coverage || !strcmp(coverage, "all") ? VERIFY_BLOCK_FULL_SLOTS : VERIFY_BLOCK_SLOTS;
        const char *setting = getenv("XCDE_FOLIAGE_BLOCK_WAYS");
        unsigned ways = !setting || !strcmp(setting, "4") ? 4 : 1;
        block_verify = block_cache_create(slots, ways);
    }
    VerifyBlockHistory *history = block_verify;
    if (!history) return false;
    history->pending = false;
    history->relocates = enabled >= BLOCK_RELOCATE;
    history->verify_candidate = NULL;
    history->check_motion_bounds = enabled >= BLOCK_MOTION_BOUNDS;
    history->moving_candidate = false;
    history->check_cursor_relocation = enabled == BLOCK_CURSOR_SHADOW;
    history->cursor_candidate = false;
    uint64_t block = cpu->x[11], sp = cpu->sp;
    unsigned count = LD32(block);
    if (count != VERIFY_BLOCK_CELLS || LD32(sp + 0x30)) return false;
    uint64_t table = LD64(block + 8);
    uint64_t first = LD64(table), spread = (first >> 5) * 0x9e3779b97f4a7c15ull;
    if (history->slots == VERIFY_BLOCK_SLOTS && spread >> 56) return false;
    history->slot = block_cache_slot(history, spread, first);

    VerifyBlock *sample = &history->sample;
    VerifyBlock *saved = &history->saved[history->slot];
    uint64_t view = cpu->x[22];
    sample->input[14] = LD64(view + 0x50);
    sample->input[15] = LD32(view + 0x58);
    bool settled = enabled < BLOCK_MOTION || block_view_settled(history, view, sample->input[14], sample->input[15]);
    bool can_admit = !budgeted || block_can_admit(history);
    if (!can_admit && !saved->replay_ready) {
        ++history->admission_fallbacks;
        return false;
    }
    if (lean && !settled && (!saved->replay_ready ||
            ((saved->input[14] != sample->input[14] || saved->input[15] != sample->input[15]) &&
                (!saved->bounds_ready || !block_view_inside(saved, sample))))) {
        ++history->motion_fallbacks;
        return false;
    }
    sample->sources = history->sample_sources;
    sample->packed = history->sample_packed;
    sample->cell_count = count;
    sample->source_rows = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t address = LD64(table + 8 * i);
        unsigned rows = LD16(address);
        if (rows > BULK_MAX_CELL) return false;
        sample->cells[i] = (VerifyBlockCell){address, rows, LD32(address + 0x10), LD32(address + 0x20)};
        sample->source_rows += rows;
    }
    // These words describe observed context changes. They are not a reuse key.
    for (unsigned i = 0; i < sizeof bulk_pass_offsets / sizeof bulk_pass_offsets[0]; ++i)
        sample->input[i] = LD64(sp + bulk_pass_offsets[i]);
    sample->input[16] = LD64(sp + 0x48);
    sample->input[17] = cpu->fpsr;
    sample->input[18] = _mm_getcsr();
    sample->input[19] = LD32(sp + 0x1c);
    sample->input[20] = LD64(sp + 0x20);
    sample->input[21] = LD32(sp + 0x2c);
    sample->input[22] = LD32(sp + 0x7c);
    sample->input[23] = LD64(sp + 0x88);
    history->draw_counters = LD64(sample->input[16]);
    history->mapped_buckets = 0;
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        history->before[i] = LD16(sp + 0x248 + 2 * i);
        unsigned mapped = LD16(sp + 0x108 + 2 * i);
        history->mapping[i] = mapped;
        if (mapped >= CELL_OUTPUT_BUCKETS || (history->mapped_buckets & (1u << mapped))) continue;
        history->mapped_buckets |= 1u << mapped;
        history->draw_before[mapped] = LD16(history->draw_counters + 2 * mapped);
    }
    sample->replay_ready = false;
    sample->bounds_ready = false;
    if (enabled >= BLOCK_STRICT) {
        memset(&sample->replay_key, 0, sizeof sample->replay_key);
        sample->replay_ready = block_replay_key(cpu, history, &sample->replay_key);
        if (sample->replay_ready && saved->replay_ready && block_same_cells(sample, saved) &&
                (lean || block_live_sources_match(sample, saved))) {
            bool relocated = history->relocates;
            bool match = !memcmp(saved->input, sample->input, sizeof sample->input);
            bool moving = !match && history->check_motion_bounds && saved->bounds_ready &&
                !memcmp(saved->input, sample->input, 14 * sizeof sample->input[0]) &&
                !memcmp(saved->input + 16, sample->input + 16, sizeof sample->input - 16 * sizeof sample->input[0]);
            bool cursors = false;
            if ((match || moving) && relocated) {
                match = block_relocated_key(&saved->replay_key, &sample->replay_key, false);
                cursors = !match && history->check_cursor_relocation && saved->bounds_ready &&
                    block_relocated_key(&saved->replay_key, &sample->replay_key, true) &&
                    block_cursors_can_move(history, saved);
                match = (match || cursors) && (!(moving || cursors) || block_view_inside(saved, sample)) &&
                    block_disjoint_buckets(sample, saved);
            } else if (match) {
                match = !memcmp(&saved->replay_key, &sample->replay_key, sizeof sample->replay_key);
            }
            if (match && (!lean || block_live_sources_match(sample, saved))) {
                if (enabled == BLOCK_SHADOW || enabled == BLOCK_HYBRID_SHADOW ||
                        enabled == BLOCK_MOTION_SHADOW || enabled == BLOCK_MOTION_BOUNDS_SHADOW ||
                        enabled == BLOCK_CURSOR_SHADOW || enabled == BLOCK_MOTION_LEAN_SHADOW ||
                        enabled == BLOCK_MOTION_BUDGET_SHADOW) {
                    history->verify_candidate = saved;
                    history->moving_candidate = moving && !cursors;
                    history->cursor_candidate = cursors;
                    goto capture_native;
                }
                block_apply(cpu, history, saved, relocated);
                ++history->replay_hits;
                history->replay_rows += saved->output_rows;
                if (moving) {
                    ++history->motion_bounds_hits;
                    history->motion_bounds_rows += saved->output_rows;
                }
                return true;
            }
            ++history->replay_key_misses;
            if (lean) goto replay_missed;
            const BlockReplayKey *a = &saved->replay_key, *b = &sample->replay_key;
            history->replay_reg_misses += memcmp(&a->registers, &b->registers, sizeof a->registers) != 0;
            history->replay_stack_misses += memcmp(a->scratch, b->scratch, sizeof a->scratch) != 0;
            bool bases_changed = memcmp(a->bases, b->bases, sizeof a->bases) != 0;
            bool cursors_changed = memcmp(a->cursors, b->cursors, sizeof a->cursors) != 0;
            bool counts_changed = a->counters != b->counters || memcmp(a->draw, b->draw, sizeof a->draw);
            history->replay_dest_misses += bases_changed || cursors_changed || counts_changed;
            history->replay_base_misses += bases_changed;
            history->replay_cursor_misses += cursors_changed;
            history->replay_count_misses += counts_changed;
            for (unsigned i = 0; i < 32; ++i) {
                if (a->registers.x[i] != b->registers.x[i]) history->replay_changed_x |= 1u << i;
                if (a->registers.v[i] != b->registers.v[i]) history->replay_changed_v |= 1u << i;
            }
        }
    }
replay_missed:
    if (!settled) {
        ++history->motion_fallbacks;
        return false;
    }
    if (!can_admit) {
        ++history->admission_fallbacks;
        return false;
    }
    if (hybrid && (!sample->replay_ready || !sample->source_rows || !block_sources_fully_faded(sample)))
        return false;
    if (budgeted) ++history->admissions;
capture_native:
    block_capture_sources(sample);
    block_reserves_native_capture = hybrid;
    history->pending = true;
    return false;
}

void xcde_foliage_block_verify_end(Cpu *cpu) {
    VerifyBlockHistory *history = block_verify;
    if (!history || !history->pending) return;
    block_reserves_native_capture = false;
    history->pending = false;
    ++history->samples;
    const VerifyBlock *candidate = history->verify_candidate;
    // A proposed replay that reaches an early return here differs from native.
    history->relocation_checks += candidate != NULL;
    history->relocation_errors += candidate != NULL;
    history->motion_bounds_checks += history->moving_candidate;
    history->motion_bounds_errors += history->moving_candidate;
    history->cursor_checks += history->cursor_candidate;
    history->cursor_errors += history->cursor_candidate;
    uint64_t sp = cpu->sp;
    if (LD32(sp + 0x30)) {
        ++history->reverse;
        return;
    }
    VerifyBlock *sample = &history->sample;
    unsigned source_row = 0;
    for (unsigned i = 0; i < sample->cell_count; ++i) {
        const VerifyBlockCell *cell = &sample->cells[i];
        if (cell->count && memcmp(sample->sources[source_row], (const void *)(uintptr_t)(cell->address + 0x58),
                                  cell->count * sizeof sample->sources[0])) {
            ++history->changed;
            return;
        }
        source_row += cell->count;
    }
    sample->output_rows = 0;
    unsigned expected[CELL_OUTPUT_BUCKETS] = {0};
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        unsigned before = history->before[i], after = LD16(sp + 0x248 + 2 * i);
        if (after < before || sample->output_rows + after - before > VERIFY_BLOCK_ROWS) return;
        sample->forward[i] = after - before;
        if (after == before) continue;
        unsigned mapped = history->mapping[i];
        if (mapped >= CELL_OUTPUT_BUCKETS) return;
        expected[mapped] += after - before;
        uint64_t base = LD64(sp + 0x288 + 8 * i);
        for (unsigned row = before; row < after; ++row)
            memcpy(sample->packed[sample->output_rows++],
                   (const void *)(uintptr_t)(base + row * CELL_OUTPUT_BYTES), CELL_WRITTEN_BYTES);
    }
    history->counter_checks += sample->output_rows != 0;
    bool counters_match = true;
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        if ((history->mapped_buckets & (1u << i)) && LD16(history->draw_counters + 2 * i) !=
                (uint16_t)(history->draw_before[i] + expected[i])) counters_match = false;
    }
    if (!counters_match) {
        ++history->counter_errors;
        return;
    }
    sample->exit = cell_capture_state(cpu);
    sample->replay_ready &= sample->output_rows > 0 && sample->output_rows == sample->source_rows;
    if (sample->replay_ready) {
        block_registers(cpu, &sample->replay_exit);
        if (history->check_cursor_relocation) {
            memcpy(sample->mapping, history->mapping, sizeof sample->mapping);
            for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i)
                sample->draw_deltas[i] = expected[i];
        }
        sample->cutoff_squared = LD32(sp + 0xd0);
        for (unsigned i = 0; i < BLOCK_SCRATCH_WORDS; ++i)
            sample->scratch[i] = LD64(sp + block_scratch[i]);
        if (history->relocates) {
            for (unsigned i = sample->cell_count; i; --i) {
                const VerifyBlockCell *last = &sample->cells[i - 1];
                if (!last->count) continue;
                uint32_t address = last->address + 0x58 + (last->count - 1) * 32u;
                sample->last_bucket = ((address >> 8) + (address >> 16) + (address >> 24)) & 15u;
                break;
            }
            const BlockRegisters *in = &sample->replay_key.registers, *out = &sample->replay_exit;
            sample->replay_ready = out->x[19] == sample->replay_key.bases[sample->last_bucket] &&
                out->x[12] == in->x[12] && !memcmp(in->v + 24, out->v + 24, 8 * sizeof out->v[0]);
            history->relocation_capture_rejects += !sample->replay_ready;
        }
    }
    VerifyBlock *saved = &history->saved[history->slot];
    if (block_same_cells(saved, sample) && (!sample->source_rows ||
            !memcmp(saved->sources, sample->sources, sample->source_rows * sizeof sample->sources[0]))) {
        ++history->repeated;
        bool output_match = saved->output_rows == sample->output_rows &&
            !memcmp(saved->forward, sample->forward, sizeof sample->forward) &&
            (!sample->output_rows || !memcmp(saved->packed, sample->packed, sample->output_rows * CELL_WRITTEN_BYTES));
        history->matched += output_match;
        const CellExitState *a = &saved->exit, *b = &sample->exit;
        bool context_diff = memcmp(saved->input, sample->input, sizeof sample->input) != 0;
        bool vectors_diff = memcmp(a->vectors, b->vectors, sizeof a->vectors) != 0;
        bool stack_diff = memcmp(a->stack, b->stack, sizeof a->stack) != 0;
        bool integer_diff = a->x0 != b->x0 || a->x21 != b->x21;
        bool fp_diff = a->fpsr != b->fpsr || a->host_fp != b->host_fp;
        history->moved += saved->input[14] != sample->input[14] || saved->input[15] != sample->input[15];
        history->context_diff += context_diff;
        history->vectors_diff += vectors_diff;
        history->stack_diff += stack_diff;
        history->integer_diff += integer_diff;
        history->fp_diff += fp_diff;
        history->state_matches += output_match &&
            !(context_diff || vectors_diff || stack_diff || integer_diff || fp_diff);
        if (candidate == saved && sample->replay_ready && output_match) {
            BlockRegisters predicted, native;
            memcpy(&predicted, &saved->replay_exit, sizeof predicted);
            memcpy(&native, &sample->replay_exit, sizeof native);
            block_normalize_registers(&predicted);
            block_normalize_registers(&native);
            if (history->cursor_candidate) {
                // The last forward row leaves its incremented draw counter in W10.
                unsigned mapped = history->mapping[saved->last_bucket];
                predicted.x[10] = history->draw_before[mapped] + saved->draw_deltas[mapped];
            }
            if (!memcmp(&predicted, &native, sizeof native) &&
                    !memcmp(saved->scratch, sample->scratch, sizeof sample->scratch) &&
                    saved->cutoff_squared == sample->cutoff_squared && saved->last_bucket == sample->last_bucket) {
                --history->relocation_errors;
                history->motion_bounds_errors -= history->moving_candidate;
                history->cursor_errors -= history->cursor_candidate;
                if (history->moving_candidate || history->cursor_candidate) return;
            }
        }
    }
    if (history->check_motion_bounds && sample->replay_ready)
        sample->bounds_ready = block_capture_bounds(sample);
    block_store_capture(history, saved, sample);
}
typedef struct {
    uint64_t words[sizeof bulk_pass_offsets / sizeof bulk_pass_offsets[0]], id;
    uint32_t limit;
} BulkPassKey;

typedef struct {
    BulkCell *entries, pending;
    uint64_t *tags;
    unsigned pending_slot, slots, rows;
    unsigned char (*sources)[32], (*packed)[CELL_WRITTEN_BYTES];
    uint64_t next, hits, hit_rows, misses, height, unstable, captures, passes;
    uint16_t before[CELL_OUTPUT_BUCKETS];
    CellExitState incoming;
    bool collecting, checking, checking_changed_view;
    uint64_t changed_view_hits, changed_view_rows, changed_view_checks, changed_view_errors;
    uint64_t checked, errors, expired, different_key, different_source;
    uint64_t key_changes[BULK_KEY_WORDS];
    BulkPassKey pass_keys[BULK_PASS_KEYS], pass;
    uint64_t pass_sp, next_pass_key, pass_checks, pass_errors;
} BulkCache;
static _Thread_local BulkCache *bulk_cache;
static _Thread_local bool bulk_cache_attempted;

static int bulk_mode(void) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        const char *mode = getenv("XCDE_FOLIAGE_CELL_BULK");
        enabled = mode && !strcmp(mode, "verify") ? 2 : !mode || strcmp(mode, "0") != 0;
    }
    return enabled;
}

// Every packer thread owns one bulk cache, so the total is bounded here: RAM / 32 for all foliage CPU caches,
// less the block caches' share. A thread that can't get the full size halves it down to BULK_MIN_*; below that
// it keeps the native path. Caches are freed and their bytes returned when the thread exits.
enum { BULK_MIN_SLOTS = 1 << 13, BULK_MIN_ROWS = 1 << 16 };
static _Atomic size_t bulk_cache_bytes;
static size_t bulk_cache_budget;
static pthread_key_t bulk_cache_key;
static pthread_once_t bulk_cache_once = PTHREAD_ONCE_INIT;

static size_t bulk_cache_size(unsigned slots, unsigned rows) {
    return sizeof(BulkCache) + (size_t)slots * (sizeof(BulkCell) + sizeof(uint64_t)) +
           (size_t)rows * (32 + CELL_WRITTEN_BYTES);
}

static void bulk_cache_destroy(void *p) {
    BulkCache *cache = p;
    if (!cache) return;
    atomic_fetch_sub_explicit(&bulk_cache_bytes, bulk_cache_size(cache->slots, cache->rows), memory_order_relaxed);
    free(cache->packed);
    free(cache->sources);
    free(cache->tags);
    free(cache->entries);
    free(cache);
}

static void bulk_cache_setup(void) {
    pthread_key_create(&bulk_cache_key, bulk_cache_destroy);
    uint64_t total = 0, avail = 0, commit = 0;
    if (!plat_mem_status(&total, &avail, &commit) || !total) total = 8ull << 30;
    size_t budget = (size_t)(total / 32);
    budget = budget > BLOCK_CACHE_BUDGET + (64u << 20) ? budget - BLOCK_CACHE_BUDGET : 64u << 20;
    const char *mb = getenv("XCDE_FOLIAGE_CACHE_MB");
    if (mb && *mb) budget = (size_t)strtoull(mb, NULL, 10) << 20;
    bulk_cache_budget = budget;
}

static bool bulk_cache_reserve(size_t bytes) {
    size_t reserved = atomic_load_explicit(&bulk_cache_bytes, memory_order_relaxed);
    do {
        if (bytes > bulk_cache_budget || reserved > bulk_cache_budget - bytes) return false;
    } while (!atomic_compare_exchange_weak_explicit(&bulk_cache_bytes, &reserved, reserved + bytes,
                 memory_order_relaxed, memory_order_relaxed));
    return true;
}

static BulkCache *bulk_cache_create(void) {
    pthread_once(&bulk_cache_once, bulk_cache_setup);
    const char *setting = getenv("XCDE_FOLIAGE_CELL_CAPACITY");
    bool more_slots = setting && !strcmp(setting, "large");
    bool more_rows = more_slots || (setting && !strcmp(setting, "rows"));
    unsigned slots = BULK_SLOTS << more_slots, rows = BULK_ROWS << more_rows;
    while (!bulk_cache_reserve(bulk_cache_size(slots, rows))) {
        if (slots <= BULK_MIN_SLOTS || rows <= BULK_MIN_ROWS) {
            LOG("[foliage-bulk-capacity] budget %llu MiB in use: this thread keeps the native path\n",
                (unsigned long long)(bulk_cache_budget >> 20));
            return NULL;
        }
        slots >>= 1;
        rows >>= 1;
    }
    size_t bytes = bulk_cache_size(slots, rows);
    BulkCache *cache = calloc(1, sizeof *cache);
    if (cache) {
        cache->slots = slots;
        cache->rows = rows;
        cache->entries = calloc(slots, sizeof *cache->entries);
        cache->tags = calloc(slots, sizeof *cache->tags);
        cache->sources = calloc(rows, sizeof *cache->sources);
        cache->packed = calloc(rows, sizeof *cache->packed);
    }
    if (!cache || !cache->entries || !cache->tags || !cache->sources || !cache->packed) {
        if (cache) bulk_cache_destroy(cache);
        else atomic_fetch_sub_explicit(&bulk_cache_bytes, bytes, memory_order_relaxed);
        return NULL;
    }
    pthread_setspecific(bulk_cache_key, cache);
    LOG("[foliage-bulk-capacity] slots=%u rows=%u bytes=%llu total=%llu/%llu MiB\n", slots, rows,
        (unsigned long long)bytes,
        (unsigned long long)(atomic_load_explicit(&bulk_cache_bytes, memory_order_relaxed) >> 20),
        (unsigned long long)(bulk_cache_budget >> 20));
    return cache;
}

static void bulk_key(Cpu *cpu, uint64_t height_table, unsigned height_count, uint64_t key[BULK_KEY_WORDS]) {
    uint64_t sp = cpu->sp, view = cpu->x[22], cell = cpu->x[28];
    key[0] = view;
    key[1] = LD64(sp + 0x48);
    key[2] = LD64(view + 0x50);
    key[3] = LD32(view + 0x58);
    key[4] = LD32(cell + 0x20);
    key[5] = (uint32_t)cpu->v[0];
    key[6] = LD64(sp + 0x100);
    key[7] = LD64(sp + 0x38);
    key[8] = LD64(sp + 0x40);
    key[9] = LD64(sp + 0x50);
    key[10] = LD64(sp + 0x58);
    key[11] = LD64(sp + 0x60);
    key[12] = LD64(sp + 0x70);
    key[13] = LD64(sp + 0xb0);
    key[14] = LD64(sp + 0xc0);
    key[15] = LD64(cpu->x[26]);
    key[16] = LD32(cpu->x[26] + 8);
    key[17] = (uint32_t)cpu->v[9] | (uint64_t)(uint32_t)cpu->v[11] << 32;
    key[18] = (uint32_t)cpu->v[13] | (uint64_t)(uint32_t)cpu->v[14] << 32;
    key[19] = (uint32_t)cpu->v[15] | (uint64_t)_mm_getcsr() << 32;
    key[20] = cpu->fpcr;
    key[21] = cpu->fpsr;
    key[22] = LD64(sp + 0x108);
    key[23] = LD64(sp + 0x110);
    key[24] = LD64(sp + 0x118);
    key[25] = LD64(sp + 0x120);
    key[26] = LD64(view + 0x30);
    key[27] = LD64(sp + 0xe8);
    key[28] = LD32(key[27] + 0x9b0);
    key[29] = LD64(LD64(0x7000b93ea8ull));
    key[30] = 0; // A nonnegative step cannot lower a full fade inside the draw band.
    key[31] = LD32(sp + 0x7c);
    key[32] = 0; // The table address is transient. Its exact record contents are keyed below.
    key[33] = height_count;
    for (unsigned i = 0; i < 2 * height_count; ++i)
        key[34 + i] = LD64(height_table + 8 * i);
}

static bool bulk_shared_key_enabled(void) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        const char *mode = getenv("XCDE_FOLIAGE_CELL_SHARED_KEY");
        enabled = !mode || strcmp(mode, "0") != 0;
    }
    return enabled;
}

static void bulk_read_pass_key(uint64_t sp, BulkPassKey *pass) {
    for (unsigned i = 0; i < sizeof bulk_pass_offsets / sizeof bulk_pass_offsets[0]; ++i)
        pass->words[i] = LD64(sp + bulk_pass_offsets[i]);
    pass->limit = LD32(sp + 0x7c);
}

static bool bulk_same_pass_key(const BulkPassKey *a, const BulkPassKey *b) {
    return a->limit == b->limit && !memcmp(a->words, b->words, sizeof a->words);
}

// These stack inputs belong to the enclosing packer invocation. The
// native cell body writes separate scratch, cursor, and draw state.
static uint64_t bulk_pass_key(BulkCache *cache, uint64_t sp, bool verify) {
    if (cache->pass.id && cache->pass_sp == sp) {
        if (verify) {
            BulkPassKey actual;
            bulk_read_pass_key(sp, &actual);
            ++cache->pass_checks;
            if (!bulk_same_pass_key(&cache->pass, &actual)) {
                if (++cache->pass_errors <= 8)
                    LOG("[foliage-pass-key] native stack inputs changed during a packer invocation\n");
                return 0;
            }
        }
        return cache->pass.id;
    }

    bulk_read_pass_key(sp, &cache->pass);
    uint64_t hash = cache->pass.limit;
    for (unsigned i = 0; i < sizeof bulk_pass_offsets / sizeof bulk_pass_offsets[0]; ++i)
        hash = (hash ^ cache->pass.words[i]) * 0x9e3779b97f4a7c15ull;
    unsigned slot = (unsigned)((hash ^ (hash >> 32)) & (BULK_PASS_KEYS - 1));
    BulkPassKey *entry = &cache->pass_keys[slot];
    if (entry->id && bulk_same_pass_key(entry, &cache->pass)) {
        cache->pass.id = entry->id;
    } else {
        cache->pass.id = ++cache->next_pass_key;
        *entry = cache->pass;
    }
    cache->pass_sp = sp;
    return cache->pass.id;
}

static unsigned bulk_live_key(const Cpu *cpu, uint64_t table, unsigned count, uint64_t pass_id,
                              uint64_t key[BULK_KEY_WORDS]) {
    uint64_t sp = cpu->sp, view = cpu->x[22], orientation = cpu->x[26];
    key[0] = view;
    key[1] = LD64(sp + 0x48);
    key[2] = LD64(view + 0x50);
    key[3] = LD32(view + 0x58);
    key[4] = (uint32_t)cpu->v[0];
    key[5] = LD64(orientation);
    key[6] = LD32(orientation + 8);
    key[7] = (uint32_t)cpu->v[9] | (uint64_t)(uint32_t)cpu->v[11] << 32;
    key[8] = (uint32_t)cpu->v[13] | (uint64_t)(uint32_t)cpu->v[14] << 32;
    key[9] = (uint32_t)cpu->v[15] | (uint64_t)_mm_getcsr() << 32;
    key[10] = cpu->fpcr;
    key[11] = cpu->fpsr;
    key[12] = LD64(view + 0x30);
    key[13] = LD32(LD64(sp + 0xe8) + 0x9b0);
    key[14] = LD64(LD64(0x7000b93ea8ull));
    key[15] = pass_id;
    key[16] = count;
    key[17] = 0;
    for (unsigned i = 0; i < 2 * count; ++i)
        key[BULK_LIVE_WORDS + i] = LD64(table + 8 * i);
    return BULK_LIVE_WORDS + 2 * count;
}

static unsigned bulk_slot(const BulkCache *cache, uint64_t cell) {
    unsigned base = (cell_output_slot(cell) & (cache->slots / BULK_WAYS - 1)) * BULK_WAYS;
    for (unsigned i = base; i < base + BULK_WAYS; ++i)
        if (cache->tags[i] == cell) return i;
    unsigned oldest = base;
    for (unsigned i = base; i < base + BULK_WAYS; ++i) {
        if (!cache->tags[i]) return i;
        if (cache->entries[i].first < cache->entries[oldest].first) oldest = i;
    }
    return oldest;
}

static bool bulk_moving_enabled(void) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        const char *mode = getenv("XCDE_FOLIAGE_CELL_MOVING");
        enabled = !mode || strcmp(mode, "0") != 0;
    }
    return enabled;
}

static bool bulk_view_inside(const BulkCell *entry, const Cpu *cpu) {
    float camera[3], bounds[2];
    uint32_t raw_bounds[2] = {(uint32_t)cpu->v[11], (uint32_t)cpu->v[0]};
    memcpy(camera, (const void *)(uintptr_t)(cpu->x[22] + 0x50), sizeof camera);
    memcpy(bounds, raw_bounds, sizeof bounds);
    return foliage_view_inside(entry->minimum, entry->maximum, camera, bounds);
}

// If a native output equaled its input on capture, the comparison
// alone cannot tell whether the register was written. Only reuse that
// state when the current input would make either interpretation exact.
static bool bulk_exit_inputs_match(const BulkCell *entry, const Cpu *cpu) {
    for (unsigned i = 0; i < sizeof cell_exit_vectors / sizeof cell_exit_vectors[0]; ++i) {
        unsigned reg = cell_exit_vectors[i];
        if (!(entry->written & (1u << reg)) && entry->exit.vectors[i] != cpu->v[reg])
            return false;
    }
    return ((entry->written & (1u << 24)) || entry->exit.x0 == cpu->x[0]) &&
           ((entry->written & (1u << 25)) || entry->exit.x21 == cpu->x[21]);
}

static bool bulk_apply(Cpu *cpu, const BulkCell *entry, const BulkCache *cache) {
    uint16_t cursors[CELL_OUTPUT_BUCKETS], draw[CELL_OUTPUT_BUCKETS];
    uint64_t sp = cpu->sp, group = LD64(sp + 0x48), counts = LD64(group);
    unsigned mapped_buckets = 0;
    for (unsigned occupied = entry->occupied; occupied; occupied &= occupied - 1) {
        unsigned i = (unsigned)__builtin_ctz(occupied);
        unsigned n = entry->forward[i];
        unsigned mapped = LD16(sp + 0x108 + 2 * i);
        cursors[i] = LD16(sp + 0x248 + 2 * i);
        if (mapped >= CELL_OUTPUT_BUCKETS || cursors[i] + n > UINT16_MAX)
            return false;
        unsigned bit = 1u << mapped;
        if (!(mapped_buckets & bit)) draw[mapped] = LD16(counts + 2 * mapped);
        if (draw[mapped] + n > UINT16_MAX) return false;
        mapped_buckets |= bit;
        draw[mapped] += n;
    }

    unsigned from = entry->first & (cache->rows - 1);
    // Ascending bucket order matches the order of the packed cache rows.
    for (unsigned occupied = entry->occupied; occupied; occupied &= occupied - 1) {
        unsigned i = (unsigned)__builtin_ctz(occupied);
        unsigned n = entry->forward[i];
        uint64_t base = LD64(sp + 0x288 + 8 * i) + CELL_OUTPUT_BYTES * cursors[i];
        for (unsigned j = 0; j < n; ++j)
            memcpy((void *)(uintptr_t)(base + CELL_OUTPUT_BYTES * j), cache->packed[from++],
                   CELL_WRITTEN_BYTES);
        ST16(sp + 0x248 + 2 * i, cursors[i] + n);
    }
    for (; mapped_buckets; mapped_buckets &= mapped_buckets - 1) {
        unsigned i = (unsigned)__builtin_ctz(mapped_buckets);
        ST16(counts + 2 * i, draw[i]);
    }

    for (unsigned i = 0; i < sizeof cell_exit_vectors / sizeof cell_exit_vectors[0]; ++i) {
        unsigned reg = cell_exit_vectors[i];
        if (entry->written & (1u << reg)) cpu->v[reg] = entry->exit.vectors[i];
    }
    for (unsigned i = 0; i < sizeof cell_exit_stack / sizeof cell_exit_stack[0]; ++i)
        ST64(sp + cell_exit_stack[i], entry->exit.stack[i]);
    if (entry->written & (1u << 24)) cpu->x[0] = entry->exit.x0;
    if (entry->written & (1u << 25)) cpu->x[21] = entry->exit.x21;
    cpu->fpsr = entry->exit.fpsr;
    _mm_setcsr(entry->exit.host_fp);
    return true;
}

bool xcde_foliage_cell_bulk(Cpu *cpu) {
#pragma clang fp contract(off)
    int mode = bulk_mode();
    if (!mode || block_reserves_native_capture || (mode == 1 && xcde_foliage_requested_scale() < 3.f)) {
        if (bulk_cache) bulk_cache->collecting = bulk_cache->checking = bulk_cache->checking_changed_view = false;
        return false;
    }
    if (!bulk_cache_attempted) {
        bulk_cache_attempted = true;
        bulk_cache = bulk_cache_create();
    }
    BulkCache *cache = bulk_cache;
    if (!cache) return false;
    cache->collecting = cache->checking = cache->checking_changed_view = false;
    uint64_t cell = cpu->x[28], view = cpu->x[22];
    unsigned n = (uint16_t)cpu->x[24];
    if (!n || n > BULK_MAX_CELL || LD32(cell + 0x20) != 0x3f800000u) {
        ++cache->unstable;
        return false;
    }
    uint64_t binding = LD64(view + 0x30);
    int64_t index = (int32_t)LD32(binding + 0x7270);
    uint64_t table = binding + index * 0x70 + 0x7190;
    uint64_t height_count = LD64(table + 16 * BULK_HEIGHT_RECORDS);
    if (height_count > BULK_HEIGHT_RECORDS) {
        ++cache->height;
        return false;
    }
    unsigned slot = bulk_slot(cache, cell);
    BulkCell *entry = &cache->entries[slot];
    uint64_t key[BULK_KEY_WORDS];
    unsigned words;
    uint64_t scene;
    if (bulk_shared_key_enabled()) {
        uint64_t pass_id = bulk_pass_key(cache, cpu->sp, mode == 2);
        if (!pass_id) return false;
        words = bulk_live_key(cpu, table, height_count, pass_id, key);
        scene = key[14];
    } else {
        memset(key, 0, sizeof key);
        bulk_key(cpu, table, height_count, key);
        words = BULK_KEY_WORDS;
        scene = key[29];
    }
    uint32_t rate = LD32(scene + 0x3840), tick = (uint32_t)cpu->v[15];
    if ((rate && rate < 0x00800000u) || rate > 0x43000000u ||
        (tick && tick < 0x00800000u) || tick > 0x43000000u) {
        ++cache->unstable;
        return false;
    }
    const void *source = (const void *)(uintptr_t)(cell + 0x58);
    unsigned char *source_cache = (unsigned char *)cache->sources;
    bool changed_view = entry->key[2] != key[2] || entry->key[3] != key[3];
    bool hit = entry->address == cell && entry->count == n && cache->next - entry->first <= cache->rows &&
        entry->key[0] == key[0] && entry->key[1] == key[1] &&
        !memcmp(entry->key + 4, key + 4, (words - 4) * sizeof *key) &&
        !memcmp(source_cache + 32ull * (entry->first & (cache->rows - 1)), source, n * 32ull) &&
        (!changed_view || (bulk_moving_enabled() && bulk_view_inside(entry, cpu))) &&
        bulk_exit_inputs_match(entry, cpu);
    if (!hit && mode == 2 && entry->address == cell && entry->count == n) {
        if (cache->next - entry->first > cache->rows) ++cache->expired;
        else if (memcmp(entry->key, key, words * sizeof *key)) {
            ++cache->different_key;
            for (unsigned i = 0; i < words; ++i)
                cache->key_changes[i] += entry->key[i] != key[i];
        } else ++cache->different_source;
    }
    if (hit && mode == 1 && bulk_apply(cpu, entry, cache)) {
        ++cache->hits;
        cache->hit_rows += n;
        cache->changed_view_hits += changed_view;
        cache->changed_view_rows += changed_view ? n : 0;
        return true;
    }

    ++cache->misses;
    for (unsigned i = 0; i < n; ++i)
        if (LD32(cell + 0x58 + i * 32ull + 0x1c) != 0x3f800000u) return false;
    // Prove the native route is independent of the current nonnegative
    // fade step before allowing a future hit with a different tick rate.
    unsigned mxcsr = _mm_getcsr();
    float camera[3], bounds[2], minimum[3], maximum[3];
    uint32_t raw_bounds[2] = {(uint32_t)cpu->v[11], (uint32_t)cpu->v[0]};
    memcpy(camera, (const void *)(uintptr_t)(view + 0x50), sizeof camera);
    memcpy(bounds, raw_bounds, sizeof bounds);
    bool inside = true;
    for (unsigned i = 0; i < n; ++i) {
        float p[3];
        memcpy(p, (const void *)(uintptr_t)(cell + 0x58ull + i * 32ull), sizeof p);
        for (unsigned j = 0; j < 3; ++j) {
            if (!i || p[j] < minimum[j]) minimum[j] = p[j];
            if (!i || p[j] > maximum[j]) maximum[j] = p[j];
        }
        float dx = p[0] - camera[0], dy = p[1] - camera[1], dz = p[2] - camera[2];
        float squared = (dx * dx + dz * dz) + dy * dy;
        inside &= bounds[0] < squared && squared < bounds[1];
    }
    _mm_setcsr(mxcsr);
    if (!inside) return false;
    cache->pending_slot = slot;
    cache->pending.address = cell;
    cache->pending.count = n;
    memcpy(cache->pending.minimum, minimum, sizeof minimum);
    memcpy(cache->pending.maximum, maximum, sizeof maximum);
    memcpy(cache->pending.key, key, words * sizeof *key);
    cache->incoming = cell_capture_state(cpu);
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i)
        cache->before[i] = LD16(cpu->sp + 0x248 + 2 * i);
    cache->collecting = true;
    cache->checking = hit && mode == 2;
    cache->checking_changed_view = cache->checking && changed_view;
    return false;
}

void xcde_foliage_cell_bulk_record(Cpu *cpu) {
    BulkCache *cache = bulk_cache;
    if (!cache || !cache->collecting) return;
    cache->collecting = false;
    uint64_t sp = cpu->sp;
    BulkCell *pending = &cache->pending;
    unsigned n = pending->count, count = 0;
    pending->occupied = 0;
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        uint16_t after = LD16(sp + 0x248 + 2 * i);
        if (after < cache->before[i]) return;
        pending->forward[i] = after - cache->before[i];
        count += pending->forward[i];
        if (pending->forward[i]) pending->occupied |= 1u << i;
    }
    if (count != n) {
        if (cache->checking) {
            ++cache->checked;
            ++cache->errors;
            cache->changed_view_checks += cache->checking_changed_view;
            cache->changed_view_errors += cache->checking_changed_view;
        }
        return;
    }
    if (cache->checking) {
        const BulkCell *previous = &cache->entries[cache->pending_slot];
        unsigned from = previous->first & (cache->rows - 1);
        bool match = memcmp(previous->forward, pending->forward, sizeof pending->forward) == 0;
        bool records_match = match;
        for (unsigned i = 0; records_match && i < CELL_OUTPUT_BUCKETS; ++i) {
            if (!pending->forward[i]) continue;
            uint64_t base = LD64(sp + 0x288 + 8 * i) + CELL_OUTPUT_BYTES * cache->before[i];
            for (unsigned j = 0; j < pending->forward[i]; ++j)
                records_match &= !memcmp(cache->packed[from++], (const void *)(uintptr_t)(base + CELL_OUTPUT_BYTES * j),
                                 CELL_WRITTEN_BYTES);
        }
        unsigned vectors_diff = 0;
        CellExitState exit = cell_capture_state(cpu);
        for (unsigned i = 0; i < sizeof cell_exit_vectors / sizeof cell_exit_vectors[0]; ++i) {
            unsigned bit = 1u << cell_exit_vectors[i];
            __uint128_t predicted = previous->written & bit ? previous->exit.vectors[i] : cache->incoming.vectors[i];
            if (predicted != exit.vectors[i]) vectors_diff |= bit;
        }
        bool x0_match = (previous->written & (1u << 24) ? previous->exit.x0 : cache->incoming.x0) == exit.x0;
        bool x21_match = (previous->written & (1u << 25) ? previous->exit.x21 : cache->incoming.x21) == exit.x21;
        bool fp_match = previous->exit.fpsr == exit.fpsr && previous->exit.host_fp == exit.host_fp;
        bool stack_match = memcmp(previous->exit.stack, exit.stack, sizeof exit.stack) == 0;
        bool buckets_match = match;
        match = records_match && !vectors_diff && x0_match && x21_match && fp_match && stack_match;
        ++cache->checked;
        cache->changed_view_checks += cache->checking_changed_view;
        cache->changed_view_errors += cache->checking_changed_view && !match;
        if (!match && ++cache->errors <= 32)
            LOG("[foliage-cell-bulk] verification difference cell=%llx n=%u buckets=%u records=%u vectors=%08x x0=%u x21=%u fp=%u stack=%u oldfp=%x newfp=%x\n",
                (unsigned long long)pending->address, n, buckets_match, records_match, vectors_diff,
                x0_match, x21_match, fp_match, stack_match, previous->exit.host_fp, exit.host_fp);
        if (match) return;
    }
    uint64_t first = cache->next;
    unsigned at = first & (cache->rows - 1);
    if (n > cache->rows - at) {
        first += cache->rows - at;
        at = 0;
    }
    pending->first = first;
    unsigned char *source_cache = (unsigned char *)cache->sources;
    memcpy(source_cache + 32ull * at, (const void *)(uintptr_t)(pending->address + 0x58), n * 32ull);
    for (unsigned i = 0; i < CELL_OUTPUT_BUCKETS; ++i) {
        unsigned rows = pending->forward[i];
        if (!rows) continue;
        uint64_t base = LD64(sp + 0x288 + 8 * i) + CELL_OUTPUT_BYTES * cache->before[i];
        for (unsigned j = 0; j < rows; ++j)
            memcpy(cache->packed[at++], (const void *)(uintptr_t)(base + CELL_OUTPUT_BYTES * j),
                   CELL_WRITTEN_BYTES);
    }
    pending->exit = cell_capture_state(cpu);
    pending->written = 0;
    for (unsigned i = 0; i < sizeof cell_exit_vectors / sizeof cell_exit_vectors[0]; ++i)
        if (pending->exit.vectors[i] != cache->incoming.vectors[i])
            pending->written |= 1u << cell_exit_vectors[i];
    if (pending->exit.x0 != cache->incoming.x0) pending->written |= 1u << 24;
    if (pending->exit.x21 != cache->incoming.x21) pending->written |= 1u << 25;
    cache->entries[cache->pending_slot] = *pending;
    cache->tags[cache->pending_slot] = pending->address;
    cache->next = first + n;
    ++cache->captures;
}

void xcde_foliage_cell_bulk_end(Cpu *cpu) {
    (void)cpu;
    VerifyBlockHistory *history = block_verify;
    if (history && ++history->draws % 240 == 1 &&
            (xcde_foliage_cpu_profile_enabled() || getenv("XCDE_FOLIAGE_BLOCK_VERIFY"))) {
        LOG("[foliage-block-verify] passes=%llu samples=%llu repeated=%llu matched=%llu state=%llu changed=%llu reverse=%llu counter_checks=%llu counter_errors=%llu\n",
            (unsigned long long)history->draws, (unsigned long long)history->samples,
            (unsigned long long)history->repeated, (unsigned long long)history->matched,
            (unsigned long long)history->state_matches, (unsigned long long)history->changed,
            (unsigned long long)history->reverse, (unsigned long long)history->counter_checks,
            (unsigned long long)history->counter_errors);
        LOG("[foliage-block-context] moved=%llu context=%llu vectors=%llu stack=%llu integer=%llu fp=%llu replay_hits=%llu replay_rows=%llu key_misses=%llu\n",
            (unsigned long long)history->moved, (unsigned long long)history->context_diff,
            (unsigned long long)history->vectors_diff, (unsigned long long)history->stack_diff,
            (unsigned long long)history->integer_diff, (unsigned long long)history->fp_diff,
            (unsigned long long)history->replay_hits, (unsigned long long)history->replay_rows,
            (unsigned long long)history->replay_key_misses);
        if (history->replay_key_misses) {
            LOG("[foliage-block-replay-key] registers=%llu scratch=%llu destination=%llu bases=%llu cursors=%llu counters=%llu x=%08x v=%08x\n",
                (unsigned long long)history->replay_reg_misses, (unsigned long long)history->replay_stack_misses,
                (unsigned long long)history->replay_dest_misses, (unsigned long long)history->replay_base_misses,
                (unsigned long long)history->replay_cursor_misses, (unsigned long long)history->replay_count_misses,
                history->replay_changed_x, history->replay_changed_v);
        }
        if (history->relocates) {
            LOG("[foliage-block-relocate] checks=%llu errors=%llu rejected_captures=%llu\n",
                (unsigned long long)history->relocation_checks, (unsigned long long)history->relocation_errors,
                (unsigned long long)history->relocation_capture_rejects);
        }
        LOG("[foliage-block-storage] slots=%u metadata=%zu payload=%zu allocation_failures=%llu\n",
            history->slots, sizeof *history + history->slots *
                (sizeof *history->saved + (history->tags ? sizeof *history->tags : 0)), history->cache_bytes,
            (unsigned long long)history->cache_alloc_failures);
        if (history->tags) {
            LOG("[foliage-block-cache] ways=%u tag_hits=%llu evictions=%llu\n", history->ways,
                (unsigned long long)history->cache_tag_hits, (unsigned long long)history->cache_evictions);
        }
        if (history->motion_fallbacks)
            LOG("[foliage-block-motion] cell_fallbacks=%llu\n", (unsigned long long)history->motion_fallbacks);
        if (history->check_motion_bounds)
            LOG("[foliage-block-motion-bounds] checks=%llu errors=%llu hits=%llu rows=%llu\n",
                (unsigned long long)history->motion_bounds_checks, (unsigned long long)history->motion_bounds_errors,
                (unsigned long long)history->motion_bounds_hits, (unsigned long long)history->motion_bounds_rows);
        if (history->check_cursor_relocation)
            LOG("[foliage-block-cursor-shadow] checks=%llu errors=%llu\n",
                (unsigned long long)history->cursor_checks, (unsigned long long)history->cursor_errors);
        if (history->admission_fallbacks)
            LOG("[foliage-block-admission] cell_fallbacks=%llu\n",
                (unsigned long long)history->admission_fallbacks);
    }
    BulkCache *cache = bulk_cache;
    if (!cache) return;
    cache->pass.id = 0;
    if (++cache->passes % 240 != 1 || !getenv("XCDE_FOLIAGE_CELL_BULK")) return;
    if (bulk_shared_key_enabled())
        LOG("[foliage-pass-key] ids=%llu checks=%llu errors=%llu\n",
            (unsigned long long)cache->next_pass_key, (unsigned long long)cache->pass_checks,
            (unsigned long long)cache->pass_errors);
    LOG("[foliage-cell-bulk] passes=%llu hits=%llu rows=%llu misses=%llu captures=%llu height=%llu unstable=%llu checked=%llu errors=%llu\n",
        (unsigned long long)cache->passes, (unsigned long long)cache->hits,
        (unsigned long long)cache->hit_rows, (unsigned long long)cache->misses,
        (unsigned long long)cache->captures, (unsigned long long)cache->height,
        (unsigned long long)cache->unstable, (unsigned long long)cache->checked,
        (unsigned long long)cache->errors);
    LOG("[foliage-bulk-moving] hits=%llu rows=%llu checked=%llu errors=%llu\n",
        (unsigned long long)cache->changed_view_hits, (unsigned long long)cache->changed_view_rows,
        (unsigned long long)cache->changed_view_checks, (unsigned long long)cache->changed_view_errors);
    if (bulk_mode() == 2) {
        LOG("[foliage-bulk-key] expired=%llu changed=%llu source=%llu",
            (unsigned long long)cache->expired, (unsigned long long)cache->different_key,
            (unsigned long long)cache->different_source);
        for (unsigned i = 0; i < BULK_KEY_WORDS; ++i)
            if (cache->key_changes[i])
                LOG(" key%u=%llu", i, (unsigned long long)cache->key_changes[i]);
        LOG("\n");
    }
}
#endif
