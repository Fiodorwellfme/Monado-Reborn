// [XCDE] Memory plan: the guest heap shared with the GPU in windows (included in exec.c before gmem_import).
// The whole-heap import (host pointer or Linux GTT dma-buf) makes the driver populate and pin all 3.25 GB of the heap,
// although the game touches about a third of it: on an 8 GB PC that is most of the RAM. On the low-RAM plan
// (runtime/memory_policy.h heap_windows, device.c) gmem_buf is instead one sparse buffer over the heap, and each 2 MiB
// window is imported from its host pages and bound the first time it is needed:
//  - every range the renderer hands the GPU from the heap (vertex / index reads in place, vertex cache and mirror
//    refreshes, storage buffers of global-memory shaders, transform feedback targets, gfast copies, hoisted writers):
//    hw_need, at record time;
//  - every window the game has touched (hw_scan, a few windows per present; the CPU wrote what the GPU may read):
//    covers global-memory loads through pointers the renderer never sees as a range.
// Binds go to the queue at submission (hw_flush) and the submission waits for them. Every buffer the GPU can reach
// costs the driver a little on each submission (~0.35 ms a frame per hundred at the dev PC's rate), so once a share of
// a 32 / 128 / 512 MiB region is in use (the plan's heap_merge_pct: 1/2 at 8 GB, 3/4 below) the region is rebound as
// one buffer over the same pages (no copy; the smaller ones are freed once the GPU is past them). Windows are never unbound. Unbound
// windows read zero (residencyNonResidentStrict, required) - nothing the game touched or the GPU uses stays unbound.
// Off (hw_on false), every hw_* call is one predictable branch: larger PCs keep the whole-heap path unchanged.
#define HW_SHIFT XCDE_MEM_HEAP_WINDOW_SHIFT
#define HW_SIZE (1ull << HW_SHIFT)
#define HW_N ((uint32_t)(HEAP_MAX >> HW_SHIFT))
static bool hw_on;
static uint8_t hw_state[HW_N];  // 0 unbound, 1 queued for the next submission, 2 bound, 3 import failed
static VkDeviceMemory hw_mem[HW_N];
static uint32_t hw_queue[HW_N], hw_nqueue, hw_nbound, hw_type, hw_scan_at;
static VkSemaphore hw_sem;
static VkSparseMemoryBind hw_binds[HW_N];
// Merge levels: a region of 2^HW_LVL_SHIFT[l] bytes is rebound as one buffer once hw_merge_pct of its windows are in use.
#define HW_LEVELS 3
static const uint32_t HW_LVL_SHIFT[HW_LEVELS] = {25, 27, 29};  // 32, 128, 512 MiB
#define HW_NR ((uint32_t)(HEAP_MAX >> 25))
static VkDeviceMemory hw_lvl_mem[HW_LEVELS][HW_NR];
static bool hw_lvl_failed[HW_LEVELS][HW_NR];
static uint8_t hw_cover[HW_N];           // 0: its own window buffer, l + 1: inside the level-l region buffer
static uint32_t hw_nbufs;                // buffers bound into the heap
static uint32_t hw_merge_pct = 75;       // (the plan's heap_merge_pct; XCDE_HEAP_MERGE_PCT)
static struct { VkDeviceMemory mem; uint64_t seq; } hw_retired[HW_N + HW_NR * 2];
static uint32_t hw_nretired;

static void hw_need_slow(uint64_t addr, uint64_t size) {
    if (addr < HEAP_BASE || !size) return;
    uint64_t lo = addr - HEAP_BASE, lim = gmem_size < HEAP_MAX ? gmem_size : HEAP_MAX;
    if (lo >= lim) return;
    uint64_t hi = size > lim - lo ? lim : lo + size;
    for (uint64_t w = lo >> HW_SHIFT; w <= (hi - 1) >> HW_SHIFT; w++)
        if (!hw_state[w]) { hw_state[w] = 1; hw_queue[hw_nqueue++] = (uint32_t)w; }
}
static inline void hw_need(uint64_t addr, uint64_t size) {
    if (__builtin_expect(hw_on, 0)) hw_need_slow(addr, size);
}

// The storage buffers a global-memory shader of `stage` addresses through the heap binding.
static void hw_need_sbufs(int stage) {
    if (__builtin_expect(!hw_on, 1)) return;
    if (stage < 0 || stage > 5) return;
    for (int i = 0; i < 16; i++) hw_need_slow(st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
}

// Windows the game touched since the last look: `n` windows from where the last scan stopped (render thread).
// Each look is a page-residency query of the whole window - kernel time - so hw_tick paces it by time, not frames.
static void hw_scan(uint32_t n) {
    if (!hw_on) return;
    uint32_t lim = (uint32_t)((gmem_size < HEAP_MAX ? gmem_size : HEAP_MAX) >> HW_SHIFT);
    if (!lim) return;
    for (uint32_t k = 0; k < n && k < lim; k++) {
        uint32_t w = hw_scan_at++ % lim;
        if (!hw_state[w] && plat_range_touched(HEAP_BASE + ((uint64_t)w << HW_SHIFT), HW_SIZE)) {
            hw_state[w] = 1;
            hw_queue[hw_nqueue++] = w;
        }
    }
}

// One window's memory: a udmabuf of it (Linux, memfd heap), else its host pages.
static VkResult hw_import_range(uint64_t at, uint64_t size, VkDeviceMemory *mem) {
    *mem = VK_NULL_HANDLE;
#ifdef __linux__
    if (g_vk.sparse_udmabuf) {  // (a udmabuf of the memfd heap: a plain driver buffer, no per-submission page check)
        int fd = plat_gpu_heap_window_fd(at - HEAP_BASE, size);
        if (fd < 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                       .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = fd};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
                                   .allocationSize = size, .memoryTypeIndex = hw_type};
        VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, mem);
        if (r != VK_SUCCESS) close(fd);  // (a successful import owns it)
        return r;
    }
#endif
#ifdef _WIN32
    plat_commit(at, size);  // (a host-pointer import needs committed pages)
#endif
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = (void *)(uintptr_t)at};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
                               .allocationSize = size, .memoryTypeIndex = hw_type};
    return vkAllocateMemory(g_vk.dev, &ai, NULL, mem);
}

// Small buffers a merged region replaced: freed once the submissions that may use their old binding are done.
static void hw_free_retired(void) {
    if (!hw_nretired) return;
    uint64_t done = vk_completed_seq();
    uint32_t k = 0;
    for (uint32_t i = 0; i < hw_nretired; i++) {
        if (hw_retired[i].seq <= done) vkFreeMemory(g_vk.dev, hw_retired[i].mem, NULL);
        else hw_retired[k++] = hw_retired[i];
    }
    hw_nretired = k;
}

// Per present: the whole heap looked at once every ~2 s, whatever the frame rate (a fixed share of one core: at
// uncapped frame rates a per-frame scan cost ~4 ms a frame in kernel time).
static void hw_tick(void) {
    if (__builtin_expect(!hw_on, 1)) return;
    hw_free_retired();
    {   // (a summary every ~10 s while it changes)
        static uint64_t next_log;
        static uint32_t logged_bound, logged_bufs;
        uint64_t t = plat_now_ns();
        if (t >= next_log && (hw_nbound != logged_bound || hw_nbufs != logged_bufs)) {
            next_log = t + 10000000000ull;
            logged_bound = hw_nbound;
            logged_bufs = hw_nbufs;
            LOG("[mem] guest heap: %u MB shared with the GPU in %u buffers\n", hw_nbound * (uint32_t)(HW_SIZE >> 20), hw_nbufs);
        }
    }
    static uint64_t last;
    static double owed;
    uint64_t now = plat_now_ns();
    if (!last) last = now;
    owed += (double)(now - last) * HW_N / 2e9;
    last = now;
    if (owed < 1) return;
    uint32_t n = owed > HW_N ? HW_N : (uint32_t)owed;
    owed -= n;
    hw_scan(n);
}

// At submission, before vkQueueSubmit2: import and bind the queued windows; the submission waits on the returned
// semaphore (VK_NULL_HANDLE: nothing to bind).
static VkSemaphore hw_flush(void) {
    if (!hw_nqueue) return VK_NULL_HANDLE;
    uint32_t n = 0;
    for (uint32_t i = 0; i < hw_nqueue; i++) {
        uint32_t w = hw_queue[i];
        uint64_t at = HEAP_BASE + ((uint64_t)w << HW_SHIFT);
        if (hw_cover[w]) { hw_state[w] = 2; hw_nbound++; continue; }  // (inside a region buffer already)
        VkResult r = hw_import_range(at, HW_SIZE, &hw_mem[w]);
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_TOO_MANY_OBJECTS) {
            mem_relieve(XCDE_MEM_CRITICAL);
            r = hw_import_range(at, HW_SIZE, &hw_mem[w]);
        }
        if (r != VK_SUCCESS) {
            hw_state[w] = 3;
            hw_mem[w] = VK_NULL_HANDLE;
            LOG("[mem] guest heap window %llx could not be shared with the GPU (%d): it reads as zero there\n",
                (unsigned long long)at, r);
            continue;
        }
        hw_state[w] = 2;
        hw_binds[n++] = (VkSparseMemoryBind){.resourceOffset = (uint64_t)w << HW_SHIFT, .size = HW_SIZE,
                                             .memory = hw_mem[w]};
    }
    // regions now mostly in use: one buffer over the region instead of the buffers inside it (the pages are the same)
    uint32_t lim_w = (uint32_t)((gmem_size < HEAP_MAX ? gmem_size : HEAP_MAX) >> HW_SHIFT);
    for (int l = 0; l < HW_LEVELS; l++) {
        uint32_t per = 1u << (HW_LVL_SHIFT[l] - HW_SHIFT);
        for (uint32_t i = 0; i < hw_nqueue; i++) {
            uint32_t rg = hw_queue[i] / per, w0 = rg * per;
            if (w0 + per > lim_w || hw_lvl_failed[l][rg] || hw_cover[w0] > l) continue;
            uint32_t used = 0;
            for (uint32_t w = w0; w < w0 + per; w++) used += hw_state[w] == 2;
            if (used * 100 < per * hw_merge_pct) continue;
            uint64_t off = (uint64_t)w0 << HW_SHIFT;
            if (hw_import_range(HEAP_BASE + off, 1ull << HW_LVL_SHIFT[l], &hw_lvl_mem[l][rg]) != VK_SUCCESS) {
                hw_lvl_failed[l][rg] = true;  // (keep what is inside; never retried)
                hw_lvl_mem[l][rg] = VK_NULL_HANDLE;
                continue;
            }
            uint32_t k = 0;
            for (uint32_t j = 0; j < n; j++) {  // (this batch's binds inside: replaced, their memory never used by the GPU)
                if ((hw_binds[j].resourceOffset >> HW_SHIFT) - w0 >= per) { hw_binds[k++] = hw_binds[j]; continue; }
                VkDeviceMemory m = hw_binds[j].memory;
                vkFreeMemory(g_vk.dev, m, NULL);
                uint32_t wj = (uint32_t)(hw_binds[j].resourceOffset >> HW_SHIFT);
                if (hw_mem[wj] == m) hw_mem[wj] = VK_NULL_HANDLE;
                for (int q = 0; q < l; q++) {
                    uint32_t r = wj >> (HW_LVL_SHIFT[q] - HW_SHIFT);
                    if (hw_lvl_mem[q][r] == m) hw_lvl_mem[q][r] = VK_NULL_HANDLE;
                }
            }
            n = k;
            uint64_t seq = vk_pending_seq();
            #define HW_RETIRE(m) do { hw_retired[hw_nretired].mem = (m); hw_retired[hw_nretired++].seq = seq; hw_nbufs--; } while (0)
            for (uint32_t w = w0; w < w0 + per; w++) {
                if (hw_mem[w]) { HW_RETIRE(hw_mem[w]); hw_mem[w] = VK_NULL_HANDLE; }  // (bound by an earlier batch)
                if (hw_state[w] != 2) hw_nbound++;
                hw_state[w] = 2;
                hw_cover[w] = (uint8_t)(l + 1);
            }
            for (int m = 0; m < l; m++)  // (smaller region buffers inside)
                for (uint32_t r = w0 >> (HW_LVL_SHIFT[m] - HW_SHIFT); r < (w0 + per) >> (HW_LVL_SHIFT[m] - HW_SHIFT); r++)
                    if (hw_lvl_mem[m][r]) { HW_RETIRE(hw_lvl_mem[m][r]); hw_lvl_mem[m][r] = VK_NULL_HANDLE; }
            #undef HW_RETIRE
            hw_binds[n++] = (VkSparseMemoryBind){.resourceOffset = off, .size = 1ull << HW_LVL_SHIFT[l], .memory = hw_lvl_mem[l][rg]};
        }
    }
    hw_nqueue = 0;
    if (!n) return VK_NULL_HANDLE;
    for (uint32_t j = 0; j < n; j++) hw_nbufs++;
    VkSparseBufferMemoryBindInfo bb = {.buffer = gmem_buf, .bindCount = n, .pBinds = hw_binds};
    VkBindSparseInfo bs = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1, .pBufferBinds = &bb,
                           .signalSemaphoreCount = 1, .pSignalSemaphores = &hw_sem};
    VK_CHECK(vkQueueBindSparse(g_vk.queue, 1, &bs, VK_NULL_HANDLE));
    hw_nbound += n;
    static uint32_t logged;
    if (hw_nbound >= logged * 2 || hw_nbound >= logged + 128) {
        logged = hw_nbound;
        LOG("[mem] guest heap shared with the GPU: %u of %u windows (%u MB) in %u buffers\n", hw_nbound,
            (uint32_t)((gmem_size < HEAP_MAX ? gmem_size : HEAP_MAX) >> HW_SHIFT), hw_nbound * (uint32_t)(HW_SIZE >> 20),
            hw_nbufs);
    }
    return hw_sem;
}

// In-place reboot (vk_exec_reset, GPU idle, gmem_buf already destroyed): every window buffer freed; the next boot
// shares the windows again as they are used (the memfd and its pages stay - plat_reset_guest zeroed them).
static void hw_reset(void) {
    if (!hw_on) return;
    for (uint32_t i = 0; i < hw_nretired; i++) vkFreeMemory(g_vk.dev, hw_retired[i].mem, NULL);
    for (uint32_t w = 0; w < HW_N; w++) if (hw_mem[w]) vkFreeMemory(g_vk.dev, hw_mem[w], NULL);
    for (int l = 0; l < HW_LEVELS; l++)
        for (uint32_t r = 0; r < HW_NR; r++) if (hw_lvl_mem[l][r]) vkFreeMemory(g_vk.dev, hw_lvl_mem[l][r], NULL);
    vkDestroySemaphore(g_vk.dev, hw_sem, NULL);
    memset(hw_state, 0, sizeof hw_state); memset(hw_mem, 0, sizeof hw_mem); memset(hw_cover, 0, sizeof hw_cover);
    memset(hw_lvl_mem, 0, sizeof hw_lvl_mem); memset(hw_lvl_failed, 0, sizeof hw_lvl_failed);
    hw_sem = VK_NULL_HANDLE;
    hw_nqueue = hw_nbound = hw_nbufs = hw_nretired = hw_scan_at = 0;
    hw_on = false;
}

// The sparse buffer over the whole heap reservation (once; a larger heap later only widens gmem_size).
static bool hw_import(uint64_t size) {
    if (hw_on) {
        if (size > HEAP_MAX) size = HEAP_MAX;
        gmem_size = size;
        return true;
    }
    if (!g_vk.sparse_heap) return false;
    uint32_t type_bits = 0;
    VkExternalMemoryHandleTypeFlagBits handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
#ifdef __linux__
    if (g_vk.sparse_udmabuf) {  // (the udmabuf windows' memory types)
        PFN_vkGetMemoryFdPropertiesKHR fdp =
            (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdPropertiesKHR");
        VkMemoryFdPropertiesKHR fp = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        int fd = plat_gpu_heap_window_fd(0, HW_SIZE);
        if (fd >= 0 && fdp && fdp(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) == VK_SUCCESS)
            type_bits = fp.memoryTypeBits;
        if (fd >= 0) close(fd);
        if (type_bits) handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        else g_vk.sparse_udmabuf = false;  // (host imports of the memfd pages work as well)
    }
#endif
    if (!type_bits) {
        PFN_vkGetMemoryHostPointerPropertiesEXT props =
            (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
        VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        if (!props || props(g_vk.dev, handle, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS || !mp.memoryTypeBits)
            return false;
        type_bits = mp.memoryTypeBits;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = handle};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb,
                             .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
                             .size = HEAP_MAX,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    uint32_t types = type_bits & req.memoryTypeBits, coherent = types;
    for (uint32_t i = 0; i < g_vk.memory_props.memoryTypeCount; ++i)
        if (!(g_vk.memory_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) coherent &= ~(1u << i);
    if (coherent) types = coherent;
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (!types || HW_SIZE % req.alignment || vkCreateSemaphore(g_vk.dev, &si, NULL, &hw_sem) != VK_SUCCESS) {
        LOG("[mem] guest heap windows unavailable (memory types %x, alignment %llu): whole import\n", types,
            (unsigned long long)req.alignment);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    hw_type = (uint32_t)__builtin_ctz(types);
    hw_merge_pct = getenv("XCDE_HEAP_MERGE_PCT") ? (uint32_t)atoi(getenv("XCDE_HEAP_MERGE_PCT")) : vk_mem_plan()->heap_merge_pct;
    if (!hw_merge_pct || hw_merge_pct > 100) hw_merge_pct = 75;
    if (size > HEAP_MAX) size = HEAP_MAX;
    gmem_buf = buf;
    gmem_mem = VK_NULL_HANDLE;
    gmem_size = size;
    hw_on = true;
    ss.vb_known = 0;
    ss.known &= ~SS_IB;
    hw_scan(HW_N);  // (what the game set up before the first draw)
    LOG("[vk] guest heap shared in %u MiB windows as used (%s): %llu MB heap, memory type %u, %u windows touched so far\n",
        (uint32_t)(HW_SIZE >> 20), g_vk.sparse_udmabuf ? "udmabuf" : "host imports", (unsigned long long)(size >> 20),
        hw_type, hw_nqueue);
    return true;
}
