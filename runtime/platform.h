// Host OS layer: everything the runtime needs that differs between macOS and Windows.
// Implementations: runtime/platform/macos.c, runtime/platform/windows.c (the Makefile picks one).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include "platform/win_compat.h"
#elif defined(__linux__)
#include "platform/linux_compat.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// [VEGA-FIX] Runs fn(arg); returns false if it died with an integer divide by zero meanwhile (a graphics driver compiler
// bug: amdvlk64.dll on Vega iGPUs) - the thread then continues after the call instead of taking the process down.
bool plat_try_call(void (*fn)(void *), void *arg);
// ---- guest address space
// Claim [lo, hi) for the guest at exactly that address, readable/writable (pages may be backed lazily).
bool plat_reserve_guest(uint64_t lo, uint64_t hi);
// Make sure [addr, addr+size) inside the guest window is backed (before the OS itself writes there, e.g.
// file reads); a no-op where the whole window is backed from the start.
void plat_commit(uint64_t addr, uint64_t size);
// In-place reboot: every page of [lo, hi) back to zero (and unbacked), the window still claimed.
bool plat_reset_guest(uint64_t lo, uint64_t hi);
// Pages of [addr, addr+size) in the guest window the CPU wrote since the last call over them (write tracking: Windows
// MEM_WRITE_WATCH, Linux mprotect+SIGSEGV), their addresses into pages[] (at most max), and the tracking reset for the
// range. Returns the count (max: maybe more), or -1 where there is no tracking (macOS). Page size: *page.
int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page);
// Prepare [addr, addr+size) for a direct OS write (e.g. pread into guest memory) so write-protected tracked pages
// are made writable and marked dirty instead of failing the syscall with EFAULT.
void plat_will_write(uint64_t addr, uint64_t size);
enum { PLAT_PROT_NONE = 0, PLAT_PROT_READ = 1, PLAT_PROT_RW = 3 };
int plat_protect(uint64_t addr, uint64_t size, int prot);  // 0 on success
#define PLAT_PAGE 0x4000ull  // largest page size we deal with (macOS 16K; multiple of Windows' 4K)
// [XCDE] Memory plan (runtime/memory_policy.h): physical RAM, the part free or reclaimable now, and (Windows) the
// commit charge still available (RAM + pagefile; 0 where the OS has no such limit). Bytes. false when unknown.
bool plat_mem_status(uint64_t *total, uint64_t *avail, uint64_t *commit_avail);
// [XCDE] memory plan (windowed guest heap): has the process touched any page of [addr, addr + size) - is any of it
// resident? Unknown: true.
bool plat_range_touched(uint64_t addr, uint64_t size);

#ifdef __linux__
// [XCDE] T-LINUX-GTT: the dma-buf of a driver-owned guest heap (borrowed: the caller duplicates it), -1 if none.
int plat_gpu_heap_fd(uint64_t address, uint64_t size, uint64_t *allocation_size);
bool plat_gpu_heap_prepare(unsigned render_major, unsigned render_minor);
void plat_gpu_heap_discard(void);  // startup only, before the guest touches its heap
// [XCDE] memory plan (low-RAM PCs): the heap as a memfd (startup only, before guest writes); a window of it as a new
// dma-buf fd the caller owns (-1: not available).
bool plat_gpu_heap_prepare_windows(void);
int plat_gpu_heap_window_fd(uint64_t offset, uint64_t size);
#endif

// ---- time
uint64_t plat_now_ns(void);                // monotonic
uint64_t plat_wall_ns(void);               // UTC since the Unix epoch (timestamped log lines, [XCDE] T275)
void plat_sleep_until_ns(uint64_t t);      // precise wait for plat_now_ns() >= t
void plat_thread_realtime(uint64_t period_ns);  // periodic timing thread (vsync): don't coalesce its timers

// ---- process
void plat_init(void);                                // first thing in main()
bool plat_exe_path(char *buf, size_t size);
#ifdef __linux__
void plat_data_dir(char *buf, size_t size);  // [XCDE] #88: the default data folder (runtime/paths.h)
#endif
void plat_exec(char *const argv[]);  // replace the process (NULL = same command line); returns only on failure
#ifdef _WIN32
// [XCDE] T278: argv parsed from the wide command line (the CRT decodes argv in the ANSI code page, so a non-ASCII
// --game / --minidump / --precompile path would arrive mangled; GitHub #218). On failure *out is argv.
int plat_argv_utf8(int argc, char **argv, char ***out);
#endif
#if defined(_WIN32) || defined(__linux__)
void plat_terminate(void);  // end the process now, skipping DLL teardown (exit status 0)
// [XCDE] F1 "Restart game": start the game again with the same command line, environment and log, then end this
// process (Linux: exec, same PID, so the AppImage mount and the launcher's view of it stay). Returns only on failure.
void plat_restart(void);
#endif

// Child processes (seed generator, game-file extraction). stdout + stderr go to log_path (NULL = /dev/null).
typedef intptr_t PlatProc;  // 0 = failed to start
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log);
int plat_proc_wait(PlatProc p, bool block);  // exit code, or -1 while still running (block = false)
void plat_proc_kill(PlatProc p);             // end it and what it started (then it's gone: no wait)
bool plat_remove_tree(const char *dir);      // rm -rf
#ifdef _WIN32
#define PLAT_EXE_SUFFIX ".exe"
#define PLAT_VENV_PYTHON "venv/Scripts/python.exe"  // relative to the venv's parent
#else
#define PLAT_EXE_SUFFIX ""
#define PLAT_VENV_PYTHON "venv/bin/python"
#endif

// ---- diagnostics
// [XCDE] T275: timestamped diagnostics log (runtime/log.c). LOG in rt.h and the direct diagnostics writes use it: each
// new line of stderr starts with its local wall-clock time. One write per call, no allocation for ordinary lines.
void rt_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Name of the host function containing pc (guest functions are f_<addr>), NULL if unknown.
const char *plat_symbol(uint64_t pc, uint64_t *offset);
void plat_print_backtrace(void);
// [XCDE] T122/T-SCENE-SYNC: sample a peer instruction pointer; 0 if unavailable.
uint64_t plat_thread_pc(void *pthread_handle);
int plat_cpu_count(void);  // [XCDE] logical CPUs the process may use (affinity)
void plat_thread_background(void);  // [XCDE] T160: the calling thread runs below normal priority (build workers)
void plat_thread_audio(void);  // [XCDE] the calling thread feeds the audio device: above the game threads
void plat_thread_name(const char *name);  // names the calling thread (profiler, debugger)
int plat_thread_backtrace(void *pthread_handle, uint64_t *pcs, int max);  // full stack where supported; Linux returns one sampled PC
void plat_fatal_notice(void);  // a fatal error is about to end the process: tell the user (Windows release: message box)
void plat_crash_handler_install(void);  // per thread where the OS needs it (alternate signal stack)
// Called by the crash handler (runtime/dispatch.c): true = fault handled (watchpoint), resume.
bool rt_fault_watch(uint64_t fault_addr, uint64_t host_pc);
void rt_fault_report(const char *what, uint64_t fault_addr, uint64_t host_pc, uint64_t host_lr) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
