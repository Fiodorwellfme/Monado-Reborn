#include "foliage_distance.h"
#include "../grass_lod.h"
#include "../rt.h"
#include <stdatomic.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif
#include <stdio.h>
#include <stdlib.h>

/* The render-thread UI publishes a request; only the serial guest foliage pass
 * commits it. A whole pass uses one scale, including selection and materials. */
static _Atomic float requested_scale = XCDE_FOLIAGE_DEFAULT_SCALE;
static float active_scale = XCDE_FOLIAGE_DEFAULT_SCALE;
static float active_detail_scale = XCDE_FOLIAGE_DEFAULT_SCALE;
static bool refresh_pass;
static bool flower_trace;

float xcde_foliage_requested_scale(void) {
    return atomic_load_explicit(&requested_scale, memory_order_relaxed);
}

void xcde_foliage_set_preset(int preset) {
    atomic_store_explicit(&requested_scale, grass_lod_scale(preset), memory_order_relaxed);
}

void xcde_foliage_configure(int preset) {
    flower_trace = getenv("XCDE_FLOWER_TRACE") != NULL;
    float scale = grass_lod_scale(preset);
    const char *e = getenv("XCDE_GRASS_DISTANCE");
    if (e) {
        char *end;
        float requested = strtof(e, &end);
        if (end != e && !*end && isfinite(requested)) {
            if (requested > XCDE_FOLIAGE_MAX_SCALE)
                rt_logf("[foliage] XCDE_GRASS_DISTANCE=%g clamped to %g\n",
                        requested, XCDE_FOLIAGE_MAX_SCALE);
            scale = requested < XCDE_FOLIAGE_MIN_SCALE ? XCDE_FOLIAGE_MIN_SCALE : requested > XCDE_FOLIAGE_MAX_SCALE
                ? XCDE_FOLIAGE_MAX_SCALE : requested;
        }
    }
    atomic_store_explicit(&requested_scale, scale, memory_order_relaxed);
}

void xcde_foliage_begin(void) {
    float next = xcde_foliage_requested_scale();
    float detail = grass_lod_shading_scale(next);
    refresh_pass = next != active_scale || detail != active_detail_scale;
    if (refresh_pass && getenv("XCDE_GRASS_TRACE"))
        rt_logf("[foliage-live] %g -> %g; refreshing selection and materials\n", active_scale, next);
    active_scale = next;
    active_detail_scale = detail;
}

// A small value cache shares the authored-radius work across placement
// groups and frames. Position, frustum, distance and fade stay live.
static struct { uint32_t bits; float scaled; } placement_radii[64];
static float cached_placement_scale;

uint32_t xcde_foliage_placement_radius(uint32_t value_bits, uint32_t authored_bits, unsigned stage) {
    if (stage == 1) authored_bits = value_bits;
    float radius;
    memcpy(&radius, &authored_bits, sizeof radius);
    if (!(radius > 0.f && radius <= XCDE_FOLIAGE_AUTHORED_MAX_RADIUS))
        return value_bits;

    if (cached_placement_scale != active_scale) {
        memset(placement_radii, 0, sizeof placement_radii);
        cached_placement_scale = active_scale;
    }
    unsigned slot = ((authored_bits >> 16) ^ (authored_bits >> 21) ^ authored_bits) & 63;
    if (placement_radii[slot].bits != authored_bits) {
        placement_radii[slot].bits = authored_bits;
        placement_radii[slot].scaled = radius * active_scale;
    }
    float scaled = placement_radii[slot].scaled;
    if (flower_trace) {
        static float logged_scale;
        static unsigned logged_count[2];
        if (logged_scale != active_scale) {
            logged_scale = active_scale;
            logged_count[0] = logged_count[1] = 0;
        }
        if (logged_count[stage] < 8) {
            ++logged_count[stage];
            rt_logf("[foliage-placement] stage=%u radius %g -> %g at %gx\n",
                    stage, radius, scaled, active_scale);
        }
    }
    if (scaled == radius) return value_bits;
    float value;
    memcpy(&value, &value_bits, sizeof value);
    value = stage == 1 ? scaled : value + (scaled - radius);
    memcpy(&value_bits, &value, sizeof value_bits);
    return value_bits;
}

// This is the native five-plane sphere test specialized for the foliage
// call sites. Preserve its accumulation order and ordered comparisons.
#pragma STDC FP_CONTRACT OFF
bool xcde_foliage_sphere_visible(uint64_t plane_address, uint64_t position_address, uint32_t radius_bits) {
    float position[3], radius;
    memcpy(position, (const void *)(uintptr_t)position_address, sizeof position);
    memcpy(&radius, &radius_bits, sizeof radius);
    const uint8_t *planes = (const uint8_t *)(uintptr_t)plane_address;
    for (unsigned i = 0; i < 5; ++i) {
        float normal[3], bias;
        memcpy(normal, planes + 0x10 + 0x20 * i, sizeof normal);
        memcpy(&bias, planes + 0x20 + 0x20 * i, sizeof bias);
        float distance = ((position[0] * normal[0] + position[2] * normal[2]) +
                          position[1] * normal[1]) + bias;
        if (i == 4) return distance <= radius;
        if (distance > radius) return false;
    }
    return false;
}

#if defined(__x86_64__)
// Cache only the rotation components at the checked packer call sites.
// Preserve the full guest vector result and both floating-point status words.
void xcde_foliage_static_rotation(Cpu *cpu, void (*guest_math)(Cpu *), unsigned component) {
    typedef struct {
        __uint128_t input, output;
        uint64_t fpcr, fpsr_before, fpsr_after;
        unsigned mxcsr_before, mxcsr_after;
        bool valid;
    } Rotation;
    static _Thread_local Rotation cache[2][512];
    static _Thread_local int mode = -1;
    static _Thread_local uint64_t checks, matches, mismatches, misses;
    if (mode < 0) {
        const char *setting = getenv("XCDE_FOLIAGE_ROTATION");
        mode = setting && strcmp(setting, "baseline") == 0 ? 1 :
               setting && strcmp(setting, "verify") == 0 ? 2 : 0;
    }
    if (mode == 1 && component >= 2) {
        guest_math(cpu);
        return;
    }

    uint32_t angle = (uint32_t)cpu->v[0];
    uint32_t magnitude = angle & 0x7fffffffu;
    // Exceptional results can have guest-library side effects such as errno.
    if (magnitude > 0x41000000u || (magnitude && magnitude < 0x00800000u)) {
        guest_math(cpu);
        return;
    }
    unsigned slot = ((angle >> 9) ^ (angle >> 18) ^ angle) & 511;
    Rotation *entry = &cache[component & 1][slot];
    unsigned mxcsr = _mm_getcsr();
    if (entry->valid && entry->input == cpu->v[0] && entry->fpcr == cpu->fpcr &&
        entry->fpsr_before == cpu->fpsr && entry->mxcsr_before == mxcsr) {
        if (mode == 2) {
            guest_math(cpu);
            bool match = cpu->v[0] == entry->output && cpu->fpsr == entry->fpsr_after &&
                         _mm_getcsr() == entry->mxcsr_after;
            matches += match;
            mismatches += !match;
            if (!match) {
                entry->valid = false;
                rt_logf("[foliage-rotation] mismatch angle=%08x variant=%u\n", angle, component);
            }
            if (++checks == 1 || checks % 1048576 == 0)
                rt_logf("[foliage-rotation] checked=%llu matched=%llu mismatches=%llu uncached=%llu\n",
                        (unsigned long long)checks, (unsigned long long)matches,
                        (unsigned long long)mismatches, (unsigned long long)misses);
            return;
        }
        cpu->v[0] = entry->output;
        cpu->fpsr = entry->fpsr_after;
        if (mxcsr != entry->mxcsr_after) _mm_setcsr(entry->mxcsr_after);
        return;
    }
    if (mode == 2) ++misses;
    Rotation result = {.input = cpu->v[0], .fpcr = cpu->fpcr, .fpsr_before = cpu->fpsr,
                       .mxcsr_before = mxcsr, .valid = true};
    guest_math(cpu);
    result.output = cpu->v[0];
    result.fpsr_after = cpu->fpsr;
    result.mxcsr_after = _mm_getcsr();
    *entry = result;
}
#endif

bool xcde_foliage_refreshing(void) { return refresh_pass; }

float xcde_foliage_shading_distance(float near_r, float far_r) {
    float detail_scale = active_detail_scale;
    float result = xcde_foliage_far_scaled(near_r, far_r, detail_scale);
    static int trace = -1, printed;
    if (trace < 0) trace = getenv("XCDE_GRASS_TRACE") != NULL;
    if (trace && printed < 12) {
        ++printed;
        rt_logf("[foliage-shading] near=%g far=%g -> %g visibility=%g detail=%g\n",
                near_r, far_r, result, active_scale, detail_scale);
    }
    return result;
}

static bool heap_range(uint64_t addr, uint64_t size) {
    return size <= HEAP_MAX && addr >= HEAP_BASE && addr - HEAP_BASE <= HEAP_MAX - size;
}

static void refresh_resident_cutoffs(uint64_t collection, unsigned count) {
    // The grid builders store the effective cutoff in each new cell at +0x10.
    // Reselection keeps cells already in range, so update their cutoff too.
    uint64_t groups = LD64(collection + 8);
    uint64_t heads = LD64(collection + 0x158);
    if (!heap_range(groups, (uint64_t)count * 12) || !heap_range(heads, (uint64_t)count * 8))
        return;
    for (unsigned group = 0; group < count; ++group) {
        uint64_t descriptor = groups + 12 * group;
        uint32_t bits = LD32(descriptor + 8);
        float authored;
        memcpy(&authored, &bits, sizeof authored);
        // The default type-3 path replaces the descriptor radius with 50.
        unsigned variant = LD8(descriptor + 5);
        if (LD8(descriptor + 1) == 3 && variant != 1 && variant != 2)
            authored = 50.f;
        float cutoff = xcde_foliage_far_scaled(0.f, authored, active_scale);
        memcpy(&bits, &cutoff, sizeof bits);
        for (uint64_t cell = LD64(heads + 8 * group); cell; cell = LD64(cell + 0x28))
            if (LD32(cell + 0x10) != 0)
                ST32(cell + 0x10, bits);
    }
}

#if defined(__x86_64__)
static bool group_position(uint64_t points, uint32_t first, uint32_t index, float position[3]) {
    uint64_t address = points + (uint64_t)(first + index) * 16;
    if (!heap_range(address, 12)) return false;
    memcpy(position, (const void *)(uintptr_t)address, 12);
    return true;
}

bool xcde_foliage_reject_group(Cpu *cpu) {
    static _Thread_local int trace = -1;
    static _Thread_local uint64_t groups, candidates;
    if (trace < 0) {
        const char *mode = getenv("XCDE_FOLIAGE_GROUP_TRACE");
        trace = mode && strcmp(mode, "shadow") == 0 ? 2 : mode && strcmp(mode, "1") == 0;
    }
    if (!trace) return false;
    uint64_t collection = cpu->x[0], indices = cpu->x[2], view = cpu->x[4];
    uint32_t group = (uint32_t)cpu->x[1];
    uint32_t count = (uint32_t)cpu->x[3];
    static _Thread_local uint64_t checked;
    if (trace && (++checked == 1 || checked % 16384 == 0))
        rt_logf("[foliage-group] visited=%llu eligible=%u example-count=%u\n",
                (unsigned long long)checked,
                (unsigned)(count >= 8 && count <= UINT16_MAX && group <= UINT16_MAX &&
                           heap_range(collection, 0x18) && heap_range(indices, count * 4ull) &&
                           heap_range(view, 0x584)), count);
    if (count < 8 || count > UINT16_MAX || group > UINT16_MAX ||
        !heap_range(collection, 0x18) || !heap_range(indices, count * 4ull) ||
        !heap_range(view, 0x584))
        return false;

    uint64_t descriptor = LD64(collection) + group * 24ull;
    uint64_t point_table = LD64(collection + 0x10);
    if (!heap_range(descriptor, 20) || !heap_range(point_table, 8)) return false;

    uint64_t points = LD64(point_table);
    if (!heap_range(points, 12)) return false;
    uint32_t first = LD32(descriptor + 0x10);
    uint32_t radius_bits = LD32(descriptor + 8);
    float radius, point[3];
    memcpy(&radius, &radius_bits, sizeof radius);
    if (!isfinite(radius) || !group_position(points, first, LD32(indices), point))
        return false;

    // Pick a plane that rejects the first point. If it also rejects every
    // other point, the original loop would submit no instances. Strict >
    // is sufficient on every plane, including the final ordered <= test.
    float normal[3], bias;
    unsigned plane = 0;
    for (; plane < 5; ++plane) {
        uint64_t address = view + 0x4f0 + plane * 32;
        memcpy(normal, (const void *)(uintptr_t)address, sizeof normal);
        memcpy(&bias, (const void *)(uintptr_t)(address + 16), sizeof bias);
        float distance = ((point[0] * normal[0] + point[2] * normal[2]) +
                          point[1] * normal[1]) + bias;
        if (distance > radius) break;
    }
    if (plane == 5) return false;

    __m128 nx = _mm_set1_ps(normal[0]), ny = _mm_set1_ps(normal[1]);
    __m128 nz = _mm_set1_ps(normal[2]), offset = _mm_set1_ps(bias);
    __m128 limit = _mm_set1_ps(radius);
    uint32_t i = 1;
    for (; i + 4 <= count; i += 4) {
        float p[4][3];
        for (unsigned lane = 0; lane < 4; ++lane)
            if (!group_position(points, first, LD32(indices + (i + lane) * 4ull), p[lane]))
                return false;
        __m128 x = _mm_setr_ps(p[0][0], p[1][0], p[2][0], p[3][0]);
        __m128 y = _mm_setr_ps(p[0][1], p[1][1], p[2][1], p[3][1]);
        __m128 z = _mm_setr_ps(p[0][2], p[1][2], p[2][2], p[3][2]);
        __m128 distance = _mm_add_ps(_mm_mul_ps(x, nx), _mm_mul_ps(z, nz));
        distance = _mm_add_ps(_mm_add_ps(distance, _mm_mul_ps(y, ny)), offset);
        if (_mm_movemask_ps(_mm_cmpgt_ps(distance, limit)) != 15) return false;
    }
    for (; i < count; ++i) {
        if (!group_position(points, first, LD32(indices + i * 4ull), point)) return false;
        float distance = ((point[0] * normal[0] + point[2] * normal[2]) +
                          point[1] * normal[1]) + bias;
        if (!(distance > radius)) return false;
    }

    if (trace) {
        candidates += count;
        if (++groups == 1 || groups % 1024 == 0)
            rt_logf("[foliage-group] mode=%s rejected=%llu candidates=%llu\n",
                    trace == 2 ? "shadow" : "active",
                    (unsigned long long)groups, (unsigned long long)candidates);
    }
    return trace != 2;
}
#endif

void xcde_foliage_refresh_selection(Cpu *c) {
    if (!refresh_pass || !heap_range(c->x[0], 0x160)) return;
    uint64_t collection = c->x[0];
    uint64_t header = LD64(collection), bounds = LD64(collection + 0xc0);
    if (!heap_range(header, 4)) return;
    uint32_t count = LD32(header);
    if (!count || count > 64 || !heap_range(bounds, (uint64_t)count * 16)) return;
    refresh_resident_cutoffs(collection, count);
    /* These are the old camera X/Z values read by all three selectors. Force
     * their ordinary rebuild even with a stationary camera. Never clear pools
     * or touch instance/GPU lifetimes. The guest retires old patches normally. */
    float invalid = -1000000.f;
    uint32_t bits;
    memcpy(&bits, &invalid, 4);
    for (uint32_t i = 0; i < count; ++i) {
        ST32(bounds + i * 16, bits);
        ST32(bounds + i * 16 + 8, bits);
    }
    c->x[1] |= 1; // use the game's existing all-groups update path for this pass
}

/* Called before CPU selection and uniform upload; never changes game assets
 * or accumulates a multiplier in the material records. */
float xcde_foliage_distance(float near_r, float far_r) {
    float scale = active_scale;
    static int trace, printed_radius, printed_fade, printed_fixed;
    static bool traced;
    if (!traced) { trace = getenv("XCDE_GRASS_TRACE") != NULL; traced = true; }
    float result = xcde_foliage_far_scaled(near_r, far_r, scale);
    if (trace) {
        if (near_r == 0.f && far_r == 50.f && !printed_fixed) {
            printed_fixed = 1;
            rt_logf("[foliage-fixed-radius] %g -> %g scale=%g\n", far_r, result, scale);
        }
        int *printed = near_r == 0.f ? &printed_radius : &printed_fade;
        if (*printed < 12) {
            ++*printed;
            rt_logf("[foliage-distance] near=%g far=%g -> %g scale=%g\n",
                    near_r, far_r, result, scale);
        }
    }
    return result;
}

uint32_t xcde_foliage_pool_layout(int part) {
    const uint32_t metadata = XCDE_FOLIAGE_BITMAP_BYTES + XCDE_FOLIAGE_POOL_BYTES;
    const uint32_t scratch = metadata + XCDE_FOLIAGE_METADATA_BYTES;
    switch (part) {
    case 0: return scratch + 0x3a20u; // entire allocation
    case 1: return XCDE_FOLIAGE_BITMAP_BYTES;
    case 2: return scratch;
    case 3: return scratch + 0x1e00u; // distribution tables
    case 4: return metadata;
    case 5: return XCDE_FOLIAGE_POOL_BYTES;
    default: return 0;
    }
}

