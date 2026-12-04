// [XCDE] The boot-time memory plan and pressure levels (runtime/memory_policy.h).
#include <assert.h>
#include <stdio.h>
#include "../../runtime/memory_policy.h"

static XcdeMemPlan plan(uint32_t ram, uint32_t avail, uint32_t vram, bool igpu) {
    XcdeMemHw hw = {.ram_total_mb = ram, .ram_avail_mb = avail, .vram_mb = vram, .integrated = igpu};
    return xcde_memory_plan(&hw);
}

int main(void) {
    // 32 GB + RX 6900 XT (16 GB, ReBAR): the numbers the renderer used before the plan
    XcdeMemPlan p = plan(31990, 24000, 16368, false);
    assert(p.tier == 3 && p.pipe_budget == 24000 && p.lib_budget == 12000 && p.whole_batch == 0 && p.prelink);
    assert(p.vcache_bytes == 768ull << 20 && p.ring_chunks == 16 && !p.low_ram_boot && !p.heap_windows);
    // 16 GB + 8 GB card: same caches as before, 768 MiB vertex cache kept
    p = plan(15890, 11000, 8176, false);
    assert(p.tier == 2 && p.pipe_budget == 15890 * 25 / 32 && p.lib_budget == 6000 && p.whole_batch == 768 && !p.prelink);
    assert(p.vcache_bytes == 768ull << 20 && p.ring_chunks == 12 && !p.heap_windows);
    // 12 GB: still the whole-heap import
    assert(!plan(11800, 7000, 6144, false).heap_windows);
    // 8 GB + GTX 1650 (4 GB): smaller vertex cache, floors on pipelines, short ring, heap shared in windows
    p = plan(7900, 4200, 4096, false);
    assert(p.tier == 0 && p.pipe_budget == 6171 && p.lib_budget == 3000 && p.whole_batch == 256);
    assert(p.vcache_bytes == 409ull << 20 && p.ring_chunks == 6 && p.heap_windows && !p.low_ram_boot);
    assert(p.heap_merge_pct == 50);
    // 4 GB: windows; low free RAM at boot flagged
    p = plan(3900, 2000, 2048, false);
    assert(p.heap_windows && p.low_ram_boot && p.pipe_budget == 3046 && p.heap_merge_pct == 75);
    assert(plan(5900, 3000, 2048, false).heap_merge_pct == 75);
    // 2 GB card: too small to spare a vertex cache
    p = plan(7900, 6000, 2048, false);
    assert(p.vcache_bytes == 204ull << 20);
    p = plan(7900, 6000, 1024, false);
    assert(p.vcache_bytes == 0);
    // Steam Deck / APU: shared memory, no vertex cache whatever the heap says
    p = plan(14800, 9000, 8192, true);
    assert(p.tier == 2 && p.vcache_bytes == 0);
    // unknown RAM: the 8 GB class; tiny RAM keeps the pipeline floor
    p = plan(0, 0, 0, false);
    assert(p.tier == 0 && p.pipe_budget == 6400 && p.vcache_bytes == 0 && !p.low_ram_boot);
    p = plan(2000, 0, 0, false);
    assert(p.pipe_budget == 2000);

    // pressure: budget percentages and free RAM, the worse one wins
    assert(xcde_mem_pressure(80, 100, 0) == XCDE_MEM_OK);
    assert(xcde_mem_pressure(85, 100, 0) == XCDE_MEM_SOFT);
    assert(xcde_mem_pressure(92, 100, 0) == XCDE_MEM_HARD);
    assert(xcde_mem_pressure(99, 100, 0) == XCDE_MEM_CRITICAL);
    assert(xcde_mem_pressure(120, 100, 0) == XCDE_MEM_CRITICAL);
    assert(xcde_mem_pressure(10, 0, 0) == XCDE_MEM_OK);  // nothing known
    assert(xcde_mem_pressure(10, 100, 4000) == XCDE_MEM_OK);
    assert(xcde_mem_pressure(10, 100, 1000) == XCDE_MEM_SOFT);
    assert(xcde_mem_pressure(10, 100, 500) == XCDE_MEM_HARD);
    assert(xcde_mem_pressure(10, 100, 100) == XCDE_MEM_CRITICAL);
    assert(xcde_mem_pressure(93, 100, 1000) == XCDE_MEM_HARD);
    // cache shares per level
    assert(xcde_mem_scaled(800, XCDE_MEM_OK) == 800 && xcde_mem_scaled(800, XCDE_MEM_SOFT) == 400);
    assert(xcde_mem_scaled(800, XCDE_MEM_HARD) == 100 && xcde_mem_scaled(800, XCDE_MEM_CRITICAL) == 0);
    puts("test_memory_policy: ok");
    return 0;
}
