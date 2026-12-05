// [XCDE] near/far are spelled near_r/far_r: <windows.h> defines near and far as empty macros.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define XCDE_FOLIAGE_DEFAULT_SCALE 1.7f
#define XCDE_FOLIAGE_MIN_SCALE .5f
#define XCDE_FOLIAGE_MAX_SCALE 10.f
#define XCDE_FOLIAGE_AUTHORED_MAX_RADIUS 500.f
#define XCDE_FOLIAGE_MAX_RADIUS 10000.f
/* Five layers of 5-unit cells need about 10 MB at the largest radius.
 * A 10x radius covers 100x the authored area, so reserve 256x patch capacity
 * (the 2.56x headroom Ultra had) and keep the placement lists separate from
 * the grid-selector scratch. */
#define XCDE_FOLIAGE_BITMAP_BYTES 0x1000000u
#define XCDE_FOLIAGE_POOL_PARTS 256u
#define XCDE_FOLIAGE_POOL_BYTES (0x380000u * XCDE_FOLIAGE_POOL_PARTS)
#define XCDE_FOLIAGE_METADATA_BYTES 0x4000000u

/* Scale the fade interval and preserve the broad 7000/8000 fallbacks. */
static inline float xcde_foliage_far_scaled(float near_r, float far_r, float scale) {
    if (!isfinite(near_r) || !isfinite(far_r) || near_r < 0.f ||
        far_r <= near_r || far_r > XCDE_FOLIAGE_AUTHORED_MAX_RADIUS || !isfinite(scale) ||
        scale < XCDE_FOLIAGE_MIN_SCALE || scale > XCDE_FOLIAGE_MAX_SCALE)
        return far_r;
    if (scale == 1.f) return far_r;
    float extended = near_r + (far_r - near_r) * scale;
    return extended > XCDE_FOLIAGE_MAX_RADIUS ? XCDE_FOLIAGE_MAX_RADIUS : extended;
}

float xcde_foliage_distance(float near_r, float far_r);
float xcde_foliage_shading_distance(float near_r, float far_r);
void xcde_foliage_configure(int preset); // startup: preset plus legacy diagnostic override
void xcde_foliage_set_preset(int preset); // UI: explicitly supersedes that override
float xcde_foliage_requested_scale(void); // the preset, lowered by any cap below
/* Lower the effective grass scale (to `cap`, or to the next smaller preset) when a fixed native
 * buffer runs short. Never below 1x; false when nothing changed. */
bool xcde_foliage_cap_scale(float cap, const char *why);
bool xcde_foliage_step_down(const char *why);
/* The world instance banks (GPU-visible, fixed size) take this share of their capacity before the
 * grass scale steps down: the native writers never check capacity themselves. */
#define XCDE_WORLD_UPLOAD_HIGH_WATER(capacity) ((capacity) / 8u * 7u)
void xcde_foliage_begin(void); // serial guest foliage-pass boundary
bool xcde_foliage_refreshing(void);
struct Cpu;
void xcde_foliage_refresh_selection(struct Cpu *c);

/* Native MPF allocation layout. One block owns bitmap, variable patch pool,
 * fixed metadata, layer scratch and distribution tables, in that order. */
uint32_t xcde_foliage_pool_layout(int part);

uint64_t xcde_foliage_pool_alloc(uint64_t owner);
void xcde_foliage_pool_free(uint64_t address);

enum { FOLIAGE_CPU_SELECT, FOLIAGE_CPU_PACK, FOLIAGE_CPU_COMMANDS, FOLIAGE_CPU_VULKAN, FOLIAGE_CPU_PHASES };
bool xcde_foliage_cpu_profile_enabled(void);
uint64_t xcde_foliage_cpu_stamp(void);
void xcde_foliage_cpu_elapsed(unsigned phase, uint64_t start);
void xcde_foliage_cpu_report(uint64_t frame);
void xcde_foliage_replay_presented(uint64_t frame);
