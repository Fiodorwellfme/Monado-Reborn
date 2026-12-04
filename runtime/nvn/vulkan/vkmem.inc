// [XCDE] Memory plan and pressure (included at the end of exec.c: it trims exec.c's caches).
// runtime/memory_policy.h sizes the pools from the machine at boot. Here:
//  - vk_mem_plan_init: probe RAM / VRAM / driver budget once, log the plan;
//  - vk_mem_tick (post-present): sample the driver budget and free RAM, step the pressure level, trim the caches;
//  - vkm_image / vkm_buffer: allocations that degrade instead of failing - over the budget a cache entry is simply not
//    made, and an essential resource first gets room (caches evicted, finished work freed), then lands in system memory
//    (slower to read across the bus: FPS, not a crash). Only when RAM is exhausted too does the caller see the error.

static XcdeMemPlan mem_plan;
static bool mem_plan_done;
static _Atomic int mem_level;           // XCDE_MEM_*: this sample's pressure (with a failed allocation's floor)
static _Atomic int mem_ram_level;       // the free-RAM part alone (pipelines and prebuilds are host memory)
static uint64_t mem_fail_until;          // present count until which an allocation failure keeps the level up
static int mem_fail_level;
static pthread_t mem_render_thread;      // evictions touch render-thread-only caches
static bool mem_render_known;
static uint32_t mem_heap = UINT32_MAX;   // the largest device-local heap (VRAM; system RAM on an integrated GPU)

static uint32_t mem_vram_heap(void) {
    if (mem_heap != UINT32_MAX) return mem_heap;
    VkDeviceSize best = 0;
    for (uint32_t i = 0; i < g_vk.memory_props.memoryHeapCount; i++)
        if ((g_vk.memory_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
            g_vk.memory_props.memoryHeaps[i].size > best) { best = g_vk.memory_props.memoryHeaps[i].size; mem_heap = i; }
    if (mem_heap == UINT32_MAX) mem_heap = 0;
    return mem_heap;
}

static uint64_t mem_ram_avail_mb(void) {
    uint64_t total, avail, commit;
    if (!plat_mem_status(&total, &avail, &commit)) return 0;
    if (commit && commit < avail) avail = commit;  // (Windows: the commit charge left runs out first without a pagefile)
    return avail >> 20;
}

static void mem_plan_compute(void) {
    uint64_t total = 0, avail = 0, commit = 0;
    plat_mem_status(&total, &avail, &commit);
    XcdeMemHw hw = {.ram_total_mb = total ? (uint32_t)(total >> 20) : (uint32_t)SDL_GetSystemRAM(),
                    .ram_avail_mb = (uint32_t)((commit && commit < avail ? commit : avail) >> 20)};
    if (g_vk.vma) {
        uint32_t h = mem_vram_heap();
        hw.vram_mb = (uint32_t)(g_vk.memory_props.memoryHeaps[h].size >> 20);
        hw.integrated = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        VmaBudget b[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, b);
        hw.budget_mb = (uint32_t)(b[h].budget >> 20);
    }
    mem_plan = xcde_memory_plan(&hw);
    mem_plan_done = g_vk.vma != NULL;  // (before the device: RAM-only, done again once it exists)
    if (!mem_plan_done) return;
    LOG("[mem] plan: RAM %u MB (%u free), VRAM heap %u MB (budget %u MB%s) -> tier %d; pipelines %u, libraries %u, "
        "vertex cache %llu MB, transient ring %u x 64 MB%s\n",
        hw.ram_total_mb, hw.ram_avail_mb, hw.vram_mb, hw.budget_mb, hw.integrated ? ", shared memory" : "", mem_plan.tier,
        mem_plan.pipe_budget, mem_plan.lib_budget, (unsigned long long)(mem_plan.vcache_bytes >> 20), mem_plan.ring_chunks,
        mem_plan.low_ram_boot ? "; little free RAM at start: caches start trimmed" : "");
    if (mem_plan.low_ram_boot) atomic_store(&mem_level, XCDE_MEM_SOFT);
}

void vk_mem_plan_init(void) { mem_plan_compute(); }

const XcdeMemPlan *vk_mem_plan(void) {
    if (!mem_plan_done) mem_plan_compute();
    return &mem_plan;
}

int vk_mem_level(void) { return atomic_load_explicit(&mem_level, memory_order_relaxed); }
int vk_mem_ram_level(void) { return atomic_load_explicit(&mem_ram_level, memory_order_relaxed); }

// ---- cache trims (render thread). Each releases what it can now; GPU-visible memory comes back once the submissions
// that may still read it are done (deferred frees).
static uint64_t vc_budget(void) {
    return xcde_mem_scaled(vk_mem_plan()->vcache_bytes, vk_mem_level());
}

static void vc_trim(uint64_t target) {
    uint64_t lim = vk_completed_seq() + 1;  // (entries the GPU may still read stay until the next trim)
    while (vc_bytes > target) {
        int lru = -1;
        for (int i = 0; i < VC_TAB; i++)
            if (vc_tab[i].buf && vc_tab[i].used_seq < lim && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
        if (lru < 0 || !vc_drop(&vc_tab[lru])) break;
    }
}

static void xsh_pool_trim(void) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < xsh_npool; i++) {
        if (xsh_pool[i].seq <= done) vmaDestroyBuffer(g_vk.vma, xsh_pool[i].buf, xsh_pool[i].mem);
        else xsh_pool[k++] = xsh_pool[i];
    }
    xsh_npool = k;
}

static void snap_trim(void) {  // feedback snapshots whose texture is gone (kept for reuse otherwise)
    for (int i = 0; i < nsnaps; i++) {
        TexBackend *d = &snaps[i].copy;
        if (snaps[i].key || !d->image) continue;
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
        snaps[i].view = VK_NULL_HANDLE;
    }
}

static void ring_trim(int keep) {  // idle transient chunks beyond `keep`
    if (ring_busy) return;
    uint64_t done = vk_completed_seq();
    for (int i = nchunks - 1; i >= 0 && nchunks > keep; i--) {
        if (i == active || chunks[i].seq > done) continue;
        vmaDestroyBuffer(g_vk.vma, chunks[i].buf, chunks[i].mem);
        chunks[i] = chunks[--nchunks];
        if (active == nchunks) active = i;
    }
}

static void mem_trim(int level) {
    vc_trim(xcde_mem_scaled(vk_mem_plan()->vcache_bytes, level));
    if (level >= XCDE_MEM_SOFT) { xsh_pool_trim(); ring_trim(2); }
    if (level >= XCDE_MEM_HARD) snap_trim();
    vc_free_dead(false);
}

static bool mem_on_render_thread(void) {
    return mem_render_known && pthread_equal(pthread_self(), mem_render_thread);
}

static const char *const mem_level_name[] = {"normal", "soft", "hard", "critical"};

// Post-present (pipe_evict): every ~60 presents, or sooner after a failed allocation.
static void vk_mem_tick(void) {
    if (!mem_render_known) { mem_render_thread = pthread_self(); mem_render_known = true; }
    if (!g_vk.vma) return;
    static uint64_t next;
    static int last = -1;
    if (last < 0) last = vk_mem_level();  // (a low-RAM boot starts in the soft level)
    uint64_t now = renderer_present_count();
    if (now < next) return;
    next = now + 60;
    uint32_t h = mem_vram_heap();
    VmaBudget b[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(g_vk.vma, b);
    uint64_t ram = mem_ram_avail_mb();
    int level = xcde_mem_pressure(b[h].usage, b[h].budget, ram);
    static int last_ram;
    int ram_level = xcde_mem_pressure(0, 0, ram);
    if (ram_level < last_ram) ram_level = last_ram - 1;
    last_ram = ram_level;
    atomic_store(&mem_ram_level, ram_level);
    if (now < mem_fail_until && mem_fail_level > level) level = mem_fail_level;
    if (level < last) level = last - 1;  // (relax one step per sample: no flapping at the edge)
    atomic_store(&mem_level, level);
    if (level != last) {
        LOG("[mem] pressure %s: VRAM heap %llu of %llu MB budget, %llu MB RAM free; vertex cache %llu MB%s\n",
            mem_level_name[level], (unsigned long long)(b[h].usage >> 20), (unsigned long long)(b[h].budget >> 20),
            (unsigned long long)ram, (unsigned long long)(xcde_mem_scaled(vk_mem_plan()->vcache_bytes, level) >> 20),
            ram_level >= XCDE_MEM_SOFT ? ", fewer cached pipelines, no prebuilds" : "");
        last = level;
    }
    if (level > XCDE_MEM_OK) mem_trim(level);
}

// Free what an allocation that just failed can use: the caches, then everything the GPU has finished with.
static void mem_relieve(int level) {
    uint64_t now = renderer_present_count();
    if (level > mem_fail_level || now >= mem_fail_until) mem_fail_level = level;
    mem_fail_until = now + 300;
    if (level > vk_mem_level()) atomic_store(&mem_level, level);
    if (!mem_on_render_thread()) return;
    mem_trim(level);
    uint64_t submitted = vk_pending_seq() - 1;
    if (submitted) vk_wait_seq(submitted);  // (deferred frees of submitted work become due)
    if (level >= XCDE_MEM_CRITICAL) vc_trim(0);
    vc_free_dead(false);  // (not `all`: the pending, unsubmitted commands may still reference some)
    vk_collect_dead_all();
}

void vk_mem_relieve(void) { mem_relieve(XCDE_MEM_CRITICAL); }

static bool vkm_oom(VkResult r) {
    return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_TOO_MANY_OBJECTS ||
           r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL;
}

static void vkm_note(const char *what, uint64_t bytes, const char *outcome) {
    static int n;
    if (n++ < 40) LOG("[mem] %s (%llu KB): %s\n", what, (unsigned long long)(bytes >> 10), outcome);
}

typedef VkResult (*VkmTry)(const void *ci, const VmaAllocationCreateInfo *ai, void *obj, VmaAllocation *mem,
                           VmaAllocationInfo *info);
static VkResult vkm_try_image(const void *ci, const VmaAllocationCreateInfo *ai, void *obj, VmaAllocation *mem,
                              VmaAllocationInfo *info) {
    return vmaCreateImage(g_vk.vma, ci, ai, obj, mem, info);
}
static VkResult vkm_try_buffer(const void *ci, const VmaAllocationCreateInfo *ai, void *obj, VmaAllocation *mem,
                               VmaAllocationInfo *info) {
    return vmaCreateBuffer(g_vk.vma, ci, ai, obj, mem, info);
}

static VkResult vkm_create(VkmTry make, const void *ci, uint64_t bytes, const VmaAllocationCreateInfo *ai, int cls,
                           const char *what, void *obj, VmaAllocation *mem, VmaAllocationInfo *info) {
    VmaAllocationCreateInfo a = *ai;
    // test hook: XCDE_MEM_TEST_FAIL=<n> fails the first try of every n-th allocation, to walk the fallbacks below
    static int fail_every = -1;
    static unsigned fail_count;
    if (fail_every < 0) { const char *e = getenv("XCDE_MEM_TEST_FAIL"); fail_every = e ? atoi(e) : 0; }
    bool fail_first = fail_every > 0 && ++fail_count % (unsigned)fail_every == 0;
    if (cls == VKM_CACHE) {  // a cache only helps in device-local memory and must not push anything else out of it
        a.requiredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        a.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
        return fail_first ? VK_ERROR_OUT_OF_DEVICE_MEMORY : make(ci, &a, obj, mem, info);
    }
    if (cls == VKM_OPTIONAL && vk_mem_level() >= XCDE_MEM_HARD) a.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    VkResult r = fail_first ? VK_ERROR_OUT_OF_DEVICE_MEMORY : make(ci, &a, obj, mem, info);
    if (r == VK_SUCCESS || !vkm_oom(r)) return r;
    a = *ai;
    mem_relieve(XCDE_MEM_HARD);
    if ((r = make(ci, &a, obj, mem, info)) == VK_SUCCESS) { vkm_note(what, bytes, "made after freeing caches"); return r; }
    // system memory: the GPU reads it across the bus (slower), but the frame goes on
    a.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    a.requiredFlags = 0;
    a.preferredFlags = 0;
    a.flags &= ~(VmaAllocationCreateFlags)VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    if ((r = make(ci, &a, obj, mem, info)) == VK_SUCCESS) { vkm_note(what, bytes, "placed in system memory (VRAM full)"); return r; }
    if (cls == VKM_ESSENTIAL) {
        mem_relieve(XCDE_MEM_CRITICAL);
        if ((r = make(ci, &a, obj, mem, info)) == VK_SUCCESS) { vkm_note(what, bytes, "placed in system memory after emptying the caches"); return r; }
    }
    vkm_note(what, bytes, cls == VKM_ESSENTIAL ? "FAILED: video and system memory exhausted" : "skipped: out of memory");
    return r;
}

VkResult vkm_image(const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, int cls, const char *what,
                   VkImage *img, VmaAllocation *mem, VmaAllocationInfo *info) {
    uint64_t bytes = (uint64_t)ci->extent.width * ci->extent.height * ci->extent.depth * ci->arrayLayers * 4;
    return vkm_create(vkm_try_image, ci, bytes, ai, cls, what, img, mem, info);
}

VkResult vkm_buffer(const VkBufferCreateInfo *bi, const VmaAllocationCreateInfo *ai, int cls, const char *what,
                    VkBuffer *buf, VmaAllocation *mem, VmaAllocationInfo *info) {
    return vkm_create(vkm_try_buffer, bi, bi->size, ai, cls, what, buf, mem, info);
}

// The essential allocations with no lower-quality path: after every fallback above, the game cannot go on.
static void vkm_out_of_memory(const char *what, VkResult r) {
    FATAL("[vk] out of video and system memory: %s could not be created even in system memory (%d). "
          "Close other programs, lower the internal resolution or the texture-heavy settings.\n", what, r);
}

void vkm_image_must(const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, const char *what,
                    VkImage *img, VmaAllocation *mem, VmaAllocationInfo *info) {
    VkResult r = vkm_image(ci, ai, VKM_ESSENTIAL, what, img, mem, info);
    if (r != VK_SUCCESS) vkm_out_of_memory(what, r);
}

void vkm_buffer_must(const VkBufferCreateInfo *bi, const VmaAllocationCreateInfo *ai, const char *what,
                     VkBuffer *buf, VmaAllocation *mem, VmaAllocationInfo *info) {
    VkResult r = vkm_buffer(bi, ai, VKM_ESSENTIAL, what, buf, mem, info);
    if (r != VK_SUCCESS) vkm_out_of_memory(what, r);
}
