// [XCDE] T-LINUX-GTT: driver-owned AMD guest memory, adapted from
// weeping-of-the-empire engine/runtime/linux/plat_posix.cpp, commit fe2345e8.
// Copyright (c) 2026 daniel-madrid-07. MIT; see third_party/weeping-of-the-empire/LICENSE.
// Included only by platform/linux.c. Mapping is permitted only before guest writes.
#pragma once
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
struct MonadoDrmVersion { int major, minor, patch; size_t name_len; char *name; size_t date_len; char *date; size_t desc_len; char *desc; };
struct MonadoGemCreate { uint64_t size, alignment, domains, flags; };
struct MonadoGemMmap { uint64_t value; };
struct MonadoPrime { uint32_t handle, flags; int32_t fd; };
struct MonadoGemClose { uint32_t handle, pad; };
static int gpu_heap_fd = -1;
static uintptr_t gpu_heap_base;
static size_t gpu_heap_size;

// [XCDE] memory plan: the heap BO is populated in full at boot and takes its whole size out of the GTT pool that the
// driver also needs for the renderer's own host-visible memory. Use it only with room to spare on both counts; the
// anonymous heap it replaces is populated as the game touches it. A 0 return: unknown (then allowed, as before).
static uint64_t linux_gpu_read_mb(unsigned major, unsigned minor, const char *file) {
    char path[96];
    snprintf(path, sizeof path, "/sys/dev/char/%u:%u/device/%s", major, minor, file);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long v = 0;
    if (fscanf(f, "%llu", &v) != 1) v = 0;
    fclose(f);
    return v >> 20;
}

static bool linux_gpu_heap_fits(size_t size, unsigned render_major, unsigned render_minor) {
    uint64_t need = (uint64_t)(size >> 20), gtt = linux_gpu_read_mb(render_major, render_minor, "mem_info_gtt_total");
    if (gtt && need + 1024 > gtt) {
        rt_logf("[gpu] guest heap stays in ordinary memory: %llu MiB heap leaves too little of the %llu MiB GTT pool\n",
                (unsigned long long)need, (unsigned long long)gtt);
        return false;
    }
    uint64_t total, avail, commit;
    if (plat_mem_status(&total, &avail, &commit) && avail && (avail >> 20) < need + 1536) {
        rt_logf("[gpu] guest heap stays in ordinary memory: %llu MiB RAM free, %llu MiB heap would be populated at once\n",
                (unsigned long long)(avail >> 20), (unsigned long long)need);
        return false;
    }
    return true;
}

static int linux_gpu_heap_map(void *address, size_t size, unsigned render_major, unsigned render_minor) {
    if (!size || ((uintptr_t)address & 4095) || (size & 4095) || gpu_heap_fd >= 0) return -1;
    if (!linux_gpu_heap_fits(size, render_major, render_minor)) return -1;
    char path[40];
    snprintf(path, sizeof path, "/dev/dri/renderD%u", render_minor);
    int amd = open(path, O_RDWR | O_CLOEXEC);
    if (amd < 0) return -1;
    struct stat st;
    char name[32] = {0};
    struct MonadoDrmVersion version = {.name_len = sizeof name - 1, .name = name};
    if (fstat(amd, &st) || !S_ISCHR(st.st_mode) ||
        st.st_rdev != makedev(render_major, render_minor) ||
        ioctl(amd, _IOWR('d', 0x00, struct MonadoDrmVersion), &version) || strcmp(name, "amdgpu")) {
        close(amd);
        return -1;
    }
    struct MonadoGemCreate create = {size, 2u << 20, 2, 1u << 7}; // GTT, EXPLICIT_SYNC
    if (ioctl(amd, _IOWR('d', 0x40, struct MonadoGemCreate), &create)) { close(amd); return -1; }
    uint32_t handle = (uint32_t)create.size;
    struct MonadoGemMmap map = {handle};
    struct MonadoPrime prime = {handle, O_CLOEXEC | O_RDWR, -1};
    void *p = MAP_FAILED;
    if (!ioctl(amd, _IOWR('d', 0x41, struct MonadoGemMmap), &map) &&
        !ioctl(amd, _IOWR('d', 0x2d, struct MonadoPrime), &prime))
        p = mmap(address, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, amd, (off_t)map.value);
    struct MonadoGemClose release = {handle, 0};
    ioctl(amd, _IOW('d', 0x09, struct MonadoGemClose), &release);
    close(amd);
    if (p != address) {
        if (prime.fd >= 0) close(prime.fd);
        if (p != MAP_FAILED) munmap(p, size);
        // The original reservation has no live data yet. Restore it if MAP_FIXED failed.
        if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != address) {
            rt_logf("FATAL: could not restore guest heap reservation\n");
            _exit(1);
        }
        return -1;
    }
    // Preserve the anonymous-memory zero-initialization contract explicitly.
    memset(address, 0, size);
    gpu_heap_fd = prime.fd;
    gpu_heap_base = (uintptr_t)address;
    gpu_heap_size = size;
    rt_logf("[gpu] guest heap backed by driver-owned GTT (%zu MiB), dma-buf %d\n", size >> 20, prime.fd);
    return prime.fd;
}
