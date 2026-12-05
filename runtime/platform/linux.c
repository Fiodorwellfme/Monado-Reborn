// Linux host layer (runtime/platform.h). x86-64 and aarch64.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "../platform.h"
#include "../pgo.h"
#include "../rt.h"  // [XCDE] T-LINUX: guest bounds for memory accounting.
#include "linux_gpu.h"  // [XCDE] T-LINUX-GTT

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static bool guest_heap_reserved;  // [XCDE] T-LINUX-GTT

// ---- Linux page write tracking (mprotect(PROT_READ) + SIGSEGV)
#define WW_PAGE 4096ull
#define WW_NPAGES (HEAP_MAX / WW_PAGE)
enum { WW_UNTRACKED = 0, WW_WATCHED = 1, WW_DIRTY = 2, WW_HOT = 3, WW_EXTERNAL = 4 };
static _Atomic uint8_t *ww_state;
static uint8_t *ww_streak;
static _Atomic int ww_mode;  // 0 uninit, 1 active, -1 disabled
static pthread_mutex_t ww_lock = PTHREAD_MUTEX_INITIALIZER;
static bool ww_sig_installed;

static void crash_handler(int sig, siginfo_t *si, void *ctx);

static bool ww_init(void) {
    int m = atomic_load_explicit(&ww_mode, memory_order_acquire);
    if (m != 0) return m > 0;
    pthread_mutex_lock(&ww_lock);
    m = atomic_load_explicit(&ww_mode, memory_order_relaxed);
    if (m != 0) {
        pthread_mutex_unlock(&ww_lock);
        return m > 0;
    }
    const char *env = getenv("XCDE_LINUX_WRITE_WATCH");
    if ((env && atoi(env) == 0) || !guest_heap_reserved || (size_t)sysconf(_SC_PAGESIZE) != WW_PAGE) {
        atomic_store_explicit(&ww_mode, -1, memory_order_release);
        pthread_mutex_unlock(&ww_lock);
        return false;
    }
    if (!ww_sig_installed) {
        struct sigaction sa = {0};
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL);
        ww_sig_installed = true;
    }
    // Probe mprotect(PROT_READ) on page 0 (works on both anonymous mmap and amdgpu dma-buf GTT).
    if (mprotect((void *)(uintptr_t)HEAP_BASE, WW_PAGE, PROT_READ) != 0 ||
        mprotect((void *)(uintptr_t)HEAP_BASE, WW_PAGE, PROT_READ | PROT_WRITE) != 0) {
        fprintf(stderr, "[plat] linux write-watch disabled: mprotect probe failed (%s)\n", strerror(errno));
        atomic_store_explicit(&ww_mode, -1, memory_order_release);
        pthread_mutex_unlock(&ww_lock);
        return false;
    }
    ww_state = calloc(WW_NPAGES, sizeof *ww_state);
    ww_streak = calloc(WW_NPAGES, sizeof *ww_streak);
    if (!ww_state || !ww_streak) {
        free(ww_state); free(ww_streak);
        ww_state = NULL; ww_streak = NULL;
        atomic_store_explicit(&ww_mode, -1, memory_order_release);
        pthread_mutex_unlock(&ww_lock);
        return false;
    }
    atomic_store_explicit(&ww_mode, 1, memory_order_release);
    fprintf(stderr, "[plat] linux write-watch active (mprotect + SIGSEGV)\n");
    pthread_mutex_unlock(&ww_lock);
    return true;
}

static bool ww_handle_fault(uint64_t fa, int sig, const siginfo_t *si, const ucontext_t *uc) {
    (void)si;
    if (sig != SIGSEGV || atomic_load_explicit(&ww_mode, memory_order_acquire) != 1) return false;
    if (fa < HEAP_BASE || fa >= HEAP_BASE + HEAP_MAX) return false;
#if defined(__x86_64__)
    if (!(uc->uc_mcontext.gregs[REG_ERR] & 2)) return false;
#elif defined(__aarch64__)
    (void)uc;
    if (si->si_code != SEGV_ACCERR) return false;
#else
    (void)uc;
#endif
    uint64_t p = (fa - HEAP_BASE) >> 12;
    uint8_t st = atomic_load_explicit(&ww_state[p], memory_order_acquire);
    if (st == WW_UNTRACKED || st == WW_EXTERNAL) return false;
    mprotect((void *)(uintptr_t)(HEAP_BASE + (p << 12)), WW_PAGE, PROT_READ | PROT_WRITE);
    if (st != WW_HOT) atomic_store_explicit(&ww_state[p], WW_DIRTY, memory_order_release);
    return true;
}

static void ww_protect_run(uint64_t start, uint64_t end) {
    if (start >= end) return;
    if (mprotect((void *)(uintptr_t)(HEAP_BASE + (start << 12)), (end - start) << 12, PROT_READ) != 0) {
        for (uint64_t p = start; p < end; p++)
            atomic_store_explicit(&ww_state[p], WW_HOT, memory_order_release);
    }
}

// ---- guest address space
// Everything readable/writable from the start, like macOS: the guest maps at 4K granularity, and untouched pages
// cost nothing (MAP_NORESERVE: the 12 GB window doesn't count against overcommit).
bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }  // (kernels before 4.17: just a hint)
    guest_heap_reserved = lo <= HEAP_BASE && hi >= HEAP_BASE + HEAP_MAX;
    return true;
}

int plat_gpu_heap_fd(uint64_t address, uint64_t size, uint64_t *allocation_size) {
    if (gpu_heap_fd < 0 || address != gpu_heap_base || size > gpu_heap_size) return -1;
    *allocation_size = gpu_heap_size;
    return gpu_heap_fd;
}

bool plat_gpu_heap_prepare(unsigned render_major, unsigned render_minor) {
    return guest_heap_reserved &&
           linux_gpu_heap_map((void *)(uintptr_t)HEAP_BASE, HEAP_MAX, render_major, render_minor) >= 0;
}

// [XCDE] memory plan (low-RAM PCs): the heap as a memfd mapped over its reservation (before guest writes), so a
// window of it can become an ordinary dma-buf (udmabuf) the GPU imports as a driver buffer, while the CPU keeps
// using the same pages. Pages are allocated as touched, like the anonymous heap; a window's udmabuf pins only that
// window. Unlike a host-pointer (userptr) import, the driver does not re-check the pages on every submission.
static int heap_memfd = -1, udmabuf_dev = -1;

bool plat_gpu_heap_prepare_windows(void) {
    if (!guest_heap_reserved || gpu_heap_fd >= 0 || heap_memfd >= 0) return false;
    int dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (dev < 0) {
        rt_logf("[gpu] guest heap windows: /dev/udmabuf unavailable (%s): host imports\n", strerror(errno));
        return false;
    }
    int fd = memfd_create("monado-guest-heap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0 || ftruncate(fd, (off_t)HEAP_MAX) || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK)) {
        rt_logf("[gpu] guest heap windows: memfd failed (%s): host imports\n", strerror(errno));
        if (fd >= 0) close(fd);
        close(dev);
        return false;
    }
    void *base = (void *)(uintptr_t)HEAP_BASE;
    if (mmap(base, HEAP_MAX, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != base) {
        if (mmap(base, HEAP_MAX, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != base)
            FATAL("could not restore guest heap reservation\n");
        close(fd);
        close(dev);
        return false;
    }
    heap_memfd = fd;
    udmabuf_dev = dev;
    rt_logf("[gpu] guest heap is a memfd: windows become GPU buffers (udmabuf) as they are used\n");
    return true;
}

int plat_gpu_heap_window_fd(uint64_t offset, uint64_t size) {
    if (heap_memfd < 0) return -1;
    struct { uint32_t memfd, flags; uint64_t offset, size; } c = {(uint32_t)heap_memfd, 1 /* UDMABUF_FLAGS_CLOEXEC */,
                                                                 offset, size};
    return ioctl(udmabuf_dev, _IOW('u', 0x42, c), &c);
}

void plat_gpu_heap_discard(void) {
    void *base = (void *)gpu_heap_base;
    if (mmap(base, gpu_heap_size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != base)
        FATAL("could not restore guest heap reservation\n");
    close(gpu_heap_fd);
    gpu_heap_fd = -1;
    gpu_heap_base = 0;
    gpu_heap_size = 0;
}

// Fresh zero pages over the whole window (the old ones are released at once).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    if (atomic_load_explicit(&ww_mode, memory_order_acquire) == 1 && lo <= HEAP_BASE && hi >= HEAP_BASE + HEAP_MAX) {
        memset(ww_state, 0, WW_NPAGES);
        memset(ww_streak, 0, WW_NPAGES);
    }
    // [XCDE] T-LINUX-GTT: keep the driver-owned heap (and its Vulkan import) across a guest reset; zero it instead.
    // The caller has stopped guest and GPU work.
    if (gpu_heap_fd >= 0 && lo <= gpu_heap_base && hi >= gpu_heap_base + gpu_heap_size) {
        if (lo < gpu_heap_base && mmap((void *)(uintptr_t)lo, gpu_heap_base - lo, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != (void *)(uintptr_t)lo) return false;
        uint64_t end = gpu_heap_base + gpu_heap_size;
        if (hi > end && mmap((void *)(uintptr_t)end, hi - end, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != (void *)(uintptr_t)end) return false;
        mprotect((void *)gpu_heap_base, gpu_heap_size, PROT_READ | PROT_WRITE);
        memset((void *)gpu_heap_base, 0, gpu_heap_size);
        return true;
    }
    // [XCDE] memory plan: the memfd heap stays (windows the GPU imported keep pointing at its pages): zero the parts
    // that hold anything, map fresh pages around it
    if (heap_memfd >= 0 && lo <= HEAP_BASE && hi >= HEAP_BASE + HEAP_MAX) {
        if (lo < HEAP_BASE && mmap((void *)(uintptr_t)lo, HEAP_BASE - lo, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != (void *)(uintptr_t)lo) return false;
        uint64_t end = HEAP_BASE + HEAP_MAX;
        if (hi > end && mmap((void *)(uintptr_t)end, hi - end, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != (void *)(uintptr_t)end) return false;
        mprotect((void *)(uintptr_t)HEAP_BASE, HEAP_MAX, PROT_READ | PROT_WRITE);
        for (uint64_t at = HEAP_BASE; at < end; at += 2ull << 20)
            if (plat_range_touched(at, 2ull << 20)) memset((void *)(uintptr_t)at, 0, 2ull << 20);
        return true;
    }
    return mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                -1, 0) == (void *)(uintptr_t)lo;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (!size || max <= 0 || addr < HEAP_BASE || addr - HEAP_BASE > HEAP_MAX ||
        size > HEAP_MAX - (addr - HEAP_BASE) || !ww_init())
        return -1;
    *page = WW_PAGE;
    uint64_t p0 = (addr - HEAP_BASE) >> 12;
    uint64_t p1 = (addr - HEAP_BASE + size + WW_PAGE - 1) >> 12;
    int count = 0;
    uint64_t run_start = 0, run_end = 0;
    for (uint64_t p = p0; p < p1; p++) {
        uint8_t st = atomic_load_explicit(&ww_state[p], memory_order_acquire);
        bool dirty = false, protect = false;
        switch (st) {
        case WW_WATCHED:
            ww_streak[p] = 0;
            break;
        case WW_UNTRACKED:
            dirty = true;
            ww_streak[p] = 0;
            atomic_store_explicit(&ww_state[p], WW_WATCHED, memory_order_release);
            protect = true;
            break;
        case WW_DIRTY:
            dirty = true;
            if (ww_streak[p] < 16) ww_streak[p]++;
            if (ww_streak[p] >= 16) {
                atomic_store_explicit(&ww_state[p], WW_HOT, memory_order_release);
            } else {
                atomic_store_explicit(&ww_state[p], WW_WATCHED, memory_order_release);
                protect = true;
            }
            break;
        case WW_HOT:
            dirty = true;
            if (++ww_streak[p] == 0) {
                atomic_store_explicit(&ww_state[p], WW_WATCHED, memory_order_release);
                protect = true;
            }
            break;
        case WW_EXTERNAL:
            dirty = true;
            break;
        }
        if (dirty) {
            if (count < max) pages[count] = HEAP_BASE + (p << 12);
            count++;
        }
        if (protect) {
            if (run_start == run_end) { run_start = p; run_end = p + 1; }
            else if (run_end == p) { run_end = p + 1; }
            else { ww_protect_run(run_start, run_end); run_start = p; run_end = p + 1; }
        }
    }
    ww_protect_run(run_start, run_end);
    return count > max ? max : count;
}

void plat_will_write(uint64_t addr, uint64_t size) {
    if (!size || atomic_load_explicit(&ww_mode, memory_order_acquire) != 1) return;
    uint64_t end = addr + size;
    if (end < addr) end = HEAP_BASE + HEAP_MAX;
    if (end <= HEAP_BASE || addr >= HEAP_BASE + HEAP_MAX) return;
    uint64_t lo = addr < HEAP_BASE ? HEAP_BASE : addr;
    uint64_t hi = end > HEAP_BASE + HEAP_MAX ? HEAP_BASE + HEAP_MAX : end;
    uint64_t p0 = (lo - HEAP_BASE) >> 12;
    uint64_t p1 = (hi - HEAP_BASE + WW_PAGE - 1) >> 12;
    uint64_t run_start = 0, run_end = 0;
    for (uint64_t p = p0; p < p1; p++) {
        if (atomic_load_explicit(&ww_state[p], memory_order_acquire) == WW_WATCHED) {
            if (run_start == run_end) { run_start = p; run_end = p + 1; }
            else if (run_end == p) { run_end = p + 1; }
            else {
                mprotect((void *)(uintptr_t)(HEAP_BASE + (run_start << 12)), (run_end - run_start) << 12, PROT_READ | PROT_WRITE);
                for (uint64_t q = run_start; q < run_end; q++)
                    atomic_store_explicit(&ww_state[q], WW_DIRTY, memory_order_release);
                run_start = p; run_end = p + 1;
            }
        }
    }
    if (run_start < run_end) {
        mprotect((void *)(uintptr_t)(HEAP_BASE + (run_start << 12)), (run_end - run_start) << 12, PROT_READ | PROT_WRITE);
        for (uint64_t q = run_start; q < run_end; q++)
            atomic_store_explicit(&ww_state[q], WW_DIRTY, memory_order_release);
    }
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    uint64_t end = addr + size;
    if (end < addr) end = HEAP_BASE + HEAP_MAX;
    bool track = size && atomic_load_explicit(&ww_mode, memory_order_acquire) == 1 &&
                 end > HEAP_BASE && addr < HEAP_BASE + HEAP_MAX;
    uint64_t p0 = 0, p1 = 0;
    if (track) {
        uint64_t lo = addr < HEAP_BASE ? HEAP_BASE : addr;
        uint64_t hi = end > HEAP_BASE + HEAP_MAX ? HEAP_BASE + HEAP_MAX : end;
        p0 = (lo - HEAP_BASE) >> 12;
        p1 = (hi - HEAP_BASE + WW_PAGE - 1) >> 12;
        if (prot != PLAT_PROT_RW) {
            for (uint64_t i = p0; i < p1; i++)
                atomic_store_explicit(&ww_state[i], WW_EXTERNAL, memory_order_release);
        }
    }
    int rc = mprotect((void *)(uintptr_t)addr, size, p);
    if (track && rc == 0 && prot == PLAT_PROT_RW) {
        for (uint64_t i = p0; i < p1; i++) {
            if (atomic_load_explicit(&ww_state[i], memory_order_acquire) == WW_EXTERNAL)
                atomic_store_explicit(&ww_state[i], WW_UNTRACKED, memory_order_release);
        }
    }
    return rc;
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

// [XCDE] T275: wall clock for the diagnostics log (vDSO, no syscall in the normal case).
uint64_t plat_wall_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

// Real-time scheduling where the user may have it (rtkit / limits.conf), else just a higher priority: keeps the
// vsync thread on time while the guest threads load every core.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -10);  // (per thread on Linux; fails quietly without CAP_SYS_NICE)
}

// ---- data folder
// [XCDE] GitHub #88: Monado's own data folder, $XDG_DATA_HOME/monado (~/.local/share/monado). It used to be
// lasrecomp, the name inherited from LASRecomp, whose Link's Awakening recomp uses that same folder: both games wrote
// into it. A lasrecomp folder that already holds Monado's settings (xcde.ini) keeps being used while there is no monado
// folder, so an update never loses saves or settings. packaging/linux/AppRun applies the same rule (plus monado-data/
// beside the AppImage) and passes the result in LARECOMP_DATA_ROOT.
void plat_data_dir(char *buf, size_t size) {
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    char base[900], old[1024];
    struct stat st;
    if (xdg && *xdg == '/') snprintf(base, sizeof base, "%s", xdg);
    else snprintf(base, sizeof base, "%s/.local/share", home && *home ? home : "/tmp");
    snprintf(buf, size, "%s/monado", base);
    snprintf(old, sizeof old, "%s/lasrecomp/xcde.ini", base);
    if (stat(buf, &st) != 0 && stat(old, &st) == 0) snprintf(buf, size, "%s/lasrecomp", base);
}

// ---- process
// Started from a desktop (the AppImage) there is no terminal: stdout / stderr go to lasrecomp.log in the data folder
// (runtime/paths.h; rt_paths_init runs later, so the same rule is applied here). Processes started by this one (the
// start screen re-executing itself for the game) append to the same log.
static char g_log_path[1024];

static void log_to_file_without_terminal(void) {
    if (isatty(STDERR_FILENO)) return;
    char dir[900];
    const char *env = getenv("LARECOMP_DATA_ROOT");
    struct stat st;
    // [XCDE] T-LINUX: already redirected to a file or a pipe (the launcher's build/last_game.log, `| tee`): keep it
    if (fstat(STDERR_FILENO, &st) == 0 && (S_ISREG(st.st_mode) || S_ISFIFO(st.st_mode))) return;
    if (env && *env) snprintf(dir, sizeof dir, "%s", env);
    else if (stat("extracted", &st) == 0 && S_ISDIR(st.st_mode)) return;  // dev mode: wherever stderr goes already
    else plat_data_dir(dir, sizeof dir);
    for (char *c = dir + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(dir, 0755); *c = '/'; }
    mkdir(dir, 0755);
    snprintf(g_log_path, sizeof g_log_path, "%s/lasrecomp.log", dir);
    bool append = getenv("LASRECOMP_LOG_APPEND") != NULL;
    if (!freopen(g_log_path, append ? "a" : "w", stderr)) { g_log_path[0] = 0; return; }
    dup2(STDERR_FILENO, STDOUT_FILENO);
    setenv("LASRECOMP_LOG_APPEND", "1", 1);
}

#if defined(__x86_64__)
#include <cpuid.h>
// [XCDE] T-LINUX: match the x86-64-v2 baseline used by both native build paths.
// Direct CPUID leaf 1 check avoids libgcc/compiler-rt __cpu_model differences (e.g. zig cc).
static void require_cpu(void) {
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    const unsigned need = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23);
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & need) == need) return;
    rt_logf("FATAL: this build needs an x86-64-v2 CPU (SSE4.2, POPCNT and CMPXCHG16B).\n");
    exit(1);
}
#else
static void require_cpu(void) {}
#endif

void plat_init(void) {
    log_to_file_without_terminal();
    pgo_start();  // (MONADO_PGO=gen builds only)
    require_cpu();
}

// (inside an AppImage: the binary in its mount, which stays mounted while this process lives - re-exec included)
bool plat_exe_path(char *buf, size_t size) {
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    return true;
}

// Our own command line, from /proc/self/cmdline (NUL-separated).
static char **self_argv(void) {
    static char buf[32768];
    static char *argv[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return NULL;
    buf[n] = 0;
    int k = 0;
    for (char *p = buf; p < buf + n && k < 255; p += strlen(p) + 1) argv[k++] = p;
    argv[k] = NULL;
    return argv;
}

void plat_exec(char *const argv[]) {
    if (argv) { execv(argv[0], argv); return; }
    char path[4096];
    char **av = self_argv();
    if (av && plat_exe_path(path, sizeof path)) execv(path, av);
}

// ---- diagnostics
// Exported symbols only (the Makefile links with -rdynamic); frames in the generated code are left to the caller,
// which maps them to guest functions (runtime/dispatch.c). Static runtime functions come out as the nearest guest
// function, so backtrace lines also give the offset in the executable (addr2line -fe lasrecomp <offset>).
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_sname) return NULL;
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

// Fatal error without a terminal: say so in a message box rather than vanishing (the details are in the log).
void plat_fatal_notice(void) {
    if (!g_log_path[0]) return;
    fflush(stderr);
    char text[1200];
    snprintf(text, sizeof text, "LAS Recomp stopped because of an error.\n\nDetails: %s", g_log_path);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "LAS Recomp", text, NULL);
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

void plat_print_backtrace(void) {
    void *bt[64];
    int n = backtrace(bt, 64);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        const char *s = plat_symbol(pc, &off);
        if (!s && (ours || !strcmp(mod, "lasgame.so"))) s = rt_host_fn_name(pc, &off);
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s && ours) rt_logf("  #%-2d %016llx %s+%llx (lasrecomp+%llx)\n", i, (unsigned long long)pc, s,
                               (unsigned long long)off, (unsigned long long)moff);
        else if (s) rt_logf("  #%-2d %016llx %s+%llx (%s)\n", i, (unsigned long long)pc, s, (unsigned long long)off, mod);
        else rt_logf("  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    if (ww_handle_fault(fa, sig, si, uc)) return;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die)
#if defined(__aarch64__)
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
#else
    // x86-64 has no link register: report the return address on top of the stack (valid at function entry)
    uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP], sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], lr = 0;
    if (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull)) lr = *(uint64_t *)(uintptr_t)sp;
#endif
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    ww_sig_installed = true;
}

// ---- child processes
#include <ftw.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log_path ? log_path : "/dev/null",
                                     O_WRONLY | O_CREAT | (append_log ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;  // (its own process group: plat_proc_kill ends what it starts, e.g. a compiler's own child)
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc ? 0 : (PlatProc)pid;
}

void plat_proc_kill(PlatProc p) {
    kill(-(pid_t)p, SIGKILL);
    waitpid((pid_t)p, NULL, 0);
}

int plat_proc_wait(PlatProc p, bool block) {
    int st = 0;
    pid_t r = waitpid((pid_t)p, &st, block ? 0 : WNOHANG);
    if (r == 0) return -1;
    if (r < 0) return 255;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }

// End the process at once, skipping the library teardown: as on Windows, the GPU driver's threads crashed in exit()
// while the game's threads still submitted work.
// [XCDE] T-LINUX-THREE: diagnostics exit with _exit, bypassing LLVM's atexit writer.
extern int __llvm_profile_write_file(void) __attribute__((weak));
void plat_terminate(void) {
#ifndef MONADO_PGO_GEN
    if (__llvm_profile_write_file) __llvm_profile_write_file();
#endif
    pgo_flush();
    _exit(0);
}

void plat_restart(void) {
#ifndef MONADO_PGO_GEN
    if (__llvm_profile_write_file) __llvm_profile_write_file();
#endif
    pgo_flush();
    unsetenv("XCDE_RELAUNCH");  // (a fresh count for the boot-time retry in main_boot.c)
    fflush(stdout);
    fflush(stderr);
    // Only stdin/out/err (the launcher's log) go to the new image: game files, sockets and device fds opened without
    // O_CLOEXEC would otherwise stay open in it for good.
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
    if (syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */) != 0) {
        struct rlimit rl;
        int max = getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 65536 ? (int)rl.rlim_cur : 65536;
        for (int fd = 3; fd < max; fd++) {
            int fl = fcntl(fd, F_GETFD);
            if (fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
    }
    plat_exec(NULL);
}

// [XCDE] T-SCENE-SYNC: sample peer PCs in-process; no ptrace permissions needed.
// The handler only copies a register into a lock-free preallocated slot. Timed-out
// requests stay reserved until delivered, so a late signal cannot corrupt a new sample.
typedef struct { _Atomic unsigned state; _Atomic uint64_t pc; } PeerSample;
static PeerSample peer_samples[128];
static pthread_mutex_t peer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t peer_once = PTHREAD_ONCE_INIT;
static int peer_signal;
static void peer_sample_handler(int sig, siginfo_t *info, void *context) {
    (void)sig;
    if (!info || info->si_code != SI_QUEUE) return;
    uintptr_t ptr = (uintptr_t)info->si_value.sival_ptr, start = (uintptr_t)peer_samples;
    if (ptr < start || ptr >= start + sizeof(peer_samples) || (ptr-start) % sizeof(PeerSample)) return;
    PeerSample *sample = (PeerSample *)ptr;
    if (atomic_load_explicit(&sample->state, memory_order_relaxed) != 1) return;
    ucontext_t *uc = context;
    uint64_t pc = 0;
#if defined(__x86_64__)
    pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    pc = (uint64_t)uc->uc_mcontext.pc;
#endif
    atomic_store_explicit(&sample->pc, pc, memory_order_relaxed);
    atomic_store_explicit(&sample->state, 2, memory_order_release);
}
static void peer_sample_install(void) {
    if (!atomic_is_lock_free(&peer_samples[0].state) || !atomic_is_lock_free(&peer_samples[0].pc)) return;
    for (int sig = SIGRTMIN + 6; sig <= SIGRTMAX; ++sig) {
        struct sigaction old, sa = {0};
        if (sigaction(sig, NULL, &old) || old.sa_handler != SIG_DFL) continue;
        sa.sa_sigaction = peer_sample_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (!sigaction(sig, &sa, NULL)) { peer_signal = sig; break; }
    }
}
uint64_t plat_thread_pc(void *pthread_handle) {
    if (!pthread_handle) return 0;
    pthread_once(&peer_once, peer_sample_install);
    if (!peer_signal) return 0;
    pthread_mutex_lock(&peer_lock);
    PeerSample *sample = NULL;
    for (unsigned i = 0; i < sizeof(peer_samples)/sizeof(peer_samples[0]); ++i) {
        unsigned state = atomic_load_explicit(&peer_samples[i].state, memory_order_acquire);
        if (state != 1) { sample = &peer_samples[i]; break; }
    }
    uint64_t pc = 0;
    if (sample) {
        atomic_store_explicit(&sample->state, 1, memory_order_relaxed);
        union sigval value = {.sival_ptr = sample};
        if (!pthread_sigqueue(*(pthread_t *)pthread_handle, peer_signal, value)) {
            for (int i = 0; i < 40; ++i) {
                if (atomic_load_explicit(&sample->state, memory_order_acquire) == 2) {
                    pc = atomic_load_explicit(&sample->pc, memory_order_relaxed); break;
                }
                struct timespec pause = {.tv_nsec = 500000}; nanosleep(&pause, NULL);
            }
        } else atomic_store_explicit(&sample->state, 0, memory_order_release);
    }
    pthread_mutex_unlock(&peer_lock);
    return pc;
}
// [XCDE] T-LINUX-UI: prewarm workers should yield CPU priority to the game.
void plat_thread_name(const char *name) {
    char short_name[16];
    snprintf(short_name, sizeof short_name, "%s", name);
    pthread_setname_np(pthread_self(), short_name);
}
void plat_thread_background(void) { setpriority(PRIO_PROCESS, (id_t)gettid(), 10); }
void plat_thread_audio(void) {}
int plat_cpu_count(void) {
    cpu_set_t allowed;
    if (!sched_getaffinity(0, sizeof allowed, &allowed)) {
        int n = CPU_COUNT(&allowed);
        if (n > 0) return n;
    }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 4;
}

// Linux captures the current PC only; do not walk an unsuspended peer stack.
int plat_thread_backtrace(void *pthread_handle, uint64_t *pcs, int max) {
    if (!pcs || max <= 0) return 0;
    uint64_t pc = plat_thread_pc(pthread_handle);
    if (!pc) return 0;
    pcs[0] = pc; return 1;
}
int plat_guest_find(const unsigned char *pat, unsigned long n, unsigned long long *out, int max) { (void)pat; (void)n; (void)out; (void)max; return 0; }  // [XCDE] (not wired)
unsigned long long plat_guest_dump(const char *path) { (void)path; return 0; }  // [XCDE] (not wired)

// [VEGA-FIX] no crash guard on this platform: just run it
bool plat_try_call(void (*fn)(void *), void *arg) { fn(arg); return true; }

bool plat_range_touched(uint64_t addr, uint64_t size) {
    static unsigned char vec[4096];  // (render thread only)
    for (uint64_t at = addr & ~4095ull, end = addr + size; at < end;) {
        uint64_t n = (end - at + 4095) / 4096;
        if (n > sizeof vec) n = sizeof vec;
        if (mincore((void *)(uintptr_t)at, n * 4096, vec) != 0) return true;
        for (uint64_t i = 0; i < n; i++)
            if (vec[i] & 1) return true;
        at += n * 4096;
    }
    return false;
}

bool plat_mem_status(uint64_t *total, uint64_t *avail, uint64_t *commit_avail) {
    *total = *avail = *commit_avail = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return false;
    char line[256];
    unsigned long long kb;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemTotal: %llu kB", &kb) == 1) *total = kb * 1024;
        else if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) *avail = kb * 1024;
    }
    fclose(f);
    return *total != 0;
}

// [XCDE] T-LINUX: renderer memory diagnostics from the kernel's process accounting.
void plat_mem_info(uint64_t *priv, uint64_t *ws, uint64_t *guest_commit) {
    *priv = *ws = *guest_commit = 0;
    FILE *f = fopen("/proc/self/smaps", "r");
    if (!f) return;
    char line[1024];
    unsigned long long lo, hi, kb;
    bool guest = false;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%llx-%llx", &lo, &hi) == 2)
            guest = lo >= GUEST_LO && hi <= GUEST_HI;
        else if (sscanf(line, "Rss: %llu kB", &kb) == 1) {
            *ws += kb * 1024;
            if (guest) *guest_commit += kb * 1024;
        } else if (sscanf(line, "Private_Clean: %llu kB", &kb) == 1 ||
                   sscanf(line, "Private_Dirty: %llu kB", &kb) == 1) *priv += kb * 1024;
    }
    fclose(f);
}
void plat_mem_map(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) rt_logf("%s", line);
    fclose(f);
}
