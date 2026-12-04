// [XCDE] Boot-time memory plan: one place that sizes the renderer's RAM and VRAM pools from the machine, plus the
// pressure levels the runtime steps through when the driver budget or free RAM runs short (cost FPS, never crash).
// Pure functions of the probed hardware; runtime/nvn/vulkan/vkmem.inc applies them. Tested by
// tests/native/test_memory_policy.c. The 16 GB and 32 GB outputs keep the numbers the renderer used before this plan
// (pipeline / library budgets by RAM, a 768 MiB vertex cache), so the development PCs behave as before.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t ram_total_mb;     // physical RAM
    uint32_t ram_avail_mb;     // free + reclaimable at boot (0: unknown)
    uint32_t vram_mb;          // largest DEVICE_LOCAL heap (with Resizable BAR it is host-visible too)
    uint32_t budget_mb;        // driver budget of that heap at boot, VK_EXT_memory_budget (0: unknown)
    bool integrated;           // shared-memory GPU: "VRAM" is system RAM
} XcdeMemHw;

typedef struct {
    int tier;                  // 0: 8 GB class, 1: 12 GB, 2: 16 GB, 3: 24 GB and up (reported RAM runs a little low)
    uint32_t pipe_budget;      // live whole pipelines before LRU eviction (~0.32 MB of driver memory each)
    uint32_t lib_budget;       // pipeline-library prebuild cap (~90 KB each)
    uint32_t whole_batch;      // whole pipelines prebuilt per registration batch (0: unlimited)
    bool prelink;              // prelink pipelines ahead of their first draw
    uint64_t vcache_bytes;     // device-local vertex/index cache (0: off, draws read the guest heap in place)
    uint32_t ring_chunks;      // 64 MiB transient upload chunks before the ring waits for the GPU instead of growing
    bool low_ram_boot;         // free RAM at boot is below the guest heap plus headroom: start in the soft level
    bool heap_windows;         // share the guest heap with the GPU in 2 MiB windows as they come into use instead of
                               // pinning all of it (8 GB class and below; larger PCs keep the whole-heap import)
    uint32_t heap_merge_pct;   // a heap region becomes one GPU buffer once this share of it is in use: fewer buffers
                               // (the driver pays per buffer per submission) against RAM for the unused rest
} XcdeMemPlan;

// Pressure levels, cheapest reaction first. Each level shrinks the caches further; none stops rendering.
enum { XCDE_MEM_OK, XCDE_MEM_SOFT, XCDE_MEM_HARD, XCDE_MEM_CRITICAL };

#define XCDE_MEM_GUEST_HEAP_MB 3328u  // the guest heap the game commits (HEAP_MAX, runtime/rt.h)
#define XCDE_MEM_HEAP_WINDOW_SHIFT 21  // heap_windows: 2 MiB windows (the game touches its heap in whole 2 MiB runs)

static inline int xcde_mem_tier(uint32_t ram_mb) {
    return ram_mb >= 24000 ? 3 : ram_mb >= 14000 ? 2 : ram_mb >= 11000 ? 1 : 0;
}

static inline XcdeMemPlan xcde_memory_plan(const XcdeMemHw *hw) {
    XcdeMemPlan p = {0};
    uint32_t ram = hw->ram_total_mb ? hw->ram_total_mb : 8192;
    p.tier = xcde_mem_tier(ram);
    // pipelines: a quarter of RAM at 0.32 MB each (the T241 / T268 rule), bounded
    int64_t pipes = (int64_t)ram * 25 / 32;
    p.pipe_budget = (uint32_t)(pipes < 2000 ? 2000 : pipes > 24000 ? 24000 : pipes);
    p.lib_budget = ram >= 24000 ? 12000 : ram >= 12000 ? 6000 : 3000;
    p.whole_batch = ram >= 24000 ? 0 : ram >= 12000 ? 768 : 256;
    p.prelink = ram >= 24000;
    // vertex cache: a tenth of VRAM up to the old 768 MiB; none on shared-memory GPUs (the heap already is local)
    // or on cards too small to spare 160 MiB
    if (!hw->integrated && hw->vram_mb) {
        uint64_t mb = hw->vram_mb / 10;
        if (mb > 768) mb = 768;
        p.vcache_bytes = mb >= 160 ? mb << 20 : 0;
    }
    p.ring_chunks = p.tier >= 3 ? 16 : p.tier == 2 ? 12 : p.tier == 1 ? 8 : 6;
    p.heap_windows = ram < 11000;
    // 8 GB: merge at half (same frame rate as the whole heap, ~0.7 GB more than 3/4); below: at 3/4 (~3% slower uncapped)
    p.heap_merge_pct = ram >= 7000 ? 50 : 75;
    // (with windows only the part of the heap the game touched is resident: about a third of it in the field)
    uint32_t heap_need = p.heap_windows ? XCDE_MEM_GUEST_HEAP_MB / 3 : XCDE_MEM_GUEST_HEAP_MB;
    p.low_ram_boot = hw->ram_avail_mb && hw->ram_avail_mb < heap_need + 1536;
    return p;
}

// Pressure from one sample: the device-local heap's usage against the driver budget, and free RAM. Percentages
// of the budget: soft 85, hard 92, critical 98. RAM: soft below 1.5 GB free, hard below 768 MB, critical below 256 MB.
static inline int xcde_mem_pressure(uint64_t heap_usage, uint64_t heap_budget, uint64_t ram_avail_mb) {
    int level = XCDE_MEM_OK;
    if (heap_budget) {
        uint64_t pct = heap_usage * 100 / heap_budget;
        level = pct >= 98 ? XCDE_MEM_CRITICAL : pct >= 92 ? XCDE_MEM_HARD : pct >= 85 ? XCDE_MEM_SOFT : XCDE_MEM_OK;
    }
    if (ram_avail_mb) {
        int r = ram_avail_mb < 256 ? XCDE_MEM_CRITICAL : ram_avail_mb < 768 ? XCDE_MEM_HARD
              : ram_avail_mb < 1536 ? XCDE_MEM_SOFT : XCDE_MEM_OK;
        if (r > level) level = r;
    }
    return level;
}

// The share of a cache's planned size it may keep at a pressure level.
static inline uint64_t xcde_mem_scaled(uint64_t planned, int level) {
    return level >= XCDE_MEM_CRITICAL ? 0 : level == XCDE_MEM_HARD ? planned / 8
         : level == XCDE_MEM_SOFT ? planned / 2 : planned;
}
