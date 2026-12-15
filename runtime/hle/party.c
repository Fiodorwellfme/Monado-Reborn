// [XCDE] Party mod: Xenoblade 3-style switching of the controlled character (docs/history/plans/plan_party_switch.md,
// docs/history/plans/party_switch_research.md). The game's own leader change, as its Party menu does it on closing: the live party
// list (u16 character ids, leader first; u32 count at +0x18) is reordered and the party manager's set-leader routine
// rebuilds the player's control (pad, camera, action handlers) on the new leader; the old one becomes a follower.
//   f_70000b6790(party manager)    -> the live party list (game data + 0x1545e0)
//   f_70004c5710(party manager, id) set the leader (the Party menu's call: f_7000541e10+0x1672)
//   party manager = the unique object of class vtable 0x7000b35210, + 0x20
// Runs on the game's main thread from the pad read (runtime/hle/input.c fill_state), between the game's own updates.
// XCDE_PARTY_SWITCH_AT=<frame>[,<frame>...]: switch to the next member at those presented frames (tests).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../cpu.h"
#include "../diag/diag.h"
#include "../host/utf8_path.h"  // [XCDE] T278: UTF-8 paths through the wide APIs
#include "../platform.h"
#include "../settings.h"
#include "../hle.h"
#include "../services/voice_subtitles.h"
#include "textswap.h"  // [XCDE] live text-language swap tick
#ifdef XCDE_GFX
#include <SDL3/SDL_stdinc.h>
#endif
#include "footstep_repeat.h"
#include "event_scroll.h"
#include <stdatomic.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>  // [XCDE] T-LINUX: the same object scanner as the Windows build
#include <sys/mman.h>
#include <unistd.h>
#endif

#define PARTY_LIST_FN 0x70000b6790ull
#define SET_LEADER_FN 0x70004c5710ull
#define FOCUS_FN 0x70000507e0ull        // (party manager, entity handle): the Party menu calls it just before
#define HUD_SET_CHAR_FN 0x700054fca0ull // (hud+0x2c0, handle, delay_anim, restore_monado): rebind battle HUD character
#define HUD_SET_MODE_FN 0x700054fa20ull // (hud+0x2c0, mode, force): set palette mode and queue bit 1 rebuild

static volatile int g_switch_req;  // members to advance (set from the input thread: a key / button)

// From the keys / pad (runtime/hle/input.c): only with the option on (launcher: Controls, xcde.ini party_switch = 1)
void party_switch_request(int step) {
    extern bool g_party_switch;
    if (g_party_switch) g_switch_req = step ? step : 1;
}

// [XCDE] GitHub #375: explicit exploration D-pad binding requests a party swap directly.
void party_switch_request_direct(int step) {
    g_switch_req = step ? step : 1;
}

// The guest-heap objects the switch needs, found by class (vtable) with a scan of the whole heap (~0.3 s). The scan runs
// on a thread of its own (party_scanner) ahead of time and again whenever an object is gone or a battle starts: a scan
// on the game's thread is a visible hitch (measured 0.17 - 0.6 s on the first switches). The game's thread only reads
// the result and checks each object's vtable before using it.
#define FIELD_VTABLE 0x7000b35210ull   // the object holding the party manager at +0x20
// The HUD (field and battle: portraits, arts palette): it shows the character whose entity handle is at +0x2d0 (its
// sub-object at +0x2c0: party manager, ?, u32 handle) - set at the battle's start to the leader's, so a switch must
// move it too.
#define HUD_VTABLE 0x7000b63248ull
// The player object (one, vtable 0x7000b3c740): +0xc 1.0 and +0x10 0 while the player has control (field and battle);
// the main menu sets them to 0 / 1.
#define PLAYER_VTABLE 0x7000b3c740ull
// Battle HP gauges (one per character in the battle - party and enemies): -0x38 the entity handle, -0x10 the current HP.
#define GAUGE_VTABLE 0x7000b44b08ull

// The battle arts palette: +0x1c8 the selected slot, left to right (0-3 the left arts, 4 the talent art, 5-8 the right)
#define PALETTE_VTABLE 0x7000b4ac68ull
// [XCDE] T236: the player camera: +0x1f0 / +0x1f4 the yaw, +0x1f8 / +0x1fc the pitch (radians; the right stick turns
// them, the game rebuilds the view from them each frame and clamps the pitch to about -0.99 .. 1.19). Found with
// XCDE_FLOATFIND (colony9 field: the right stick held right 20 frames then left 10 -> exactly -0.5 of the turn back);
// writing +0x1f0 turns the camera that much the next frame.
#define CAMERA_VTABLE 0x7000b381f0ull
// [XCDE] T240: the map jump manager's holder (f_7000542870 reads +0x58 from it; found by its vtable with
// LARECOMP_FNPROF_BT=7000542870 while a save loads)
#define WARP_VTABLE 0x7000b654a0ull

enum { K_FIELD, K_HUD, K_PLAYER, K_GAUGE, K_PAL, K_CAM, K_WARP, K_N };
static const uint64_t k_vtables[K_N] = {FIELD_VTABLE, HUD_VTABLE, PLAYER_VTABLE, GAUGE_VTABLE, PALETTE_VTABLE, CAMERA_VTABLE, WARP_VTABLE};
#define SET_MAX 32
typedef struct { uint64_t obj[K_N][SET_MAX]; int n[K_N]; } Found;

static Found g_found;               // the last scan (under g_found_lock)
static volatile bool g_cam_used;    // (the direct mouse camera asked for the camera object)
static volatile bool g_warp_used;   // (XCDE_WARP: the map jump manager)
static volatile int g_rescan;       // the game's thread asks the scanner for a new scan
#ifdef _WIN32
static SRWLOCK g_found_lock = SRWLOCK_INIT;
static void found_read_lock(void) { AcquireSRWLockShared(&g_found_lock); }
static void found_write_lock(void) { AcquireSRWLockExclusive(&g_found_lock); }
static void found_read_unlock(void) { ReleaseSRWLockShared(&g_found_lock); }
static void found_write_unlock(void) { ReleaseSRWLockExclusive(&g_found_lock); }
#else
static pthread_rwlock_t g_found_lock = PTHREAD_RWLOCK_INITIALIZER;
static void found_read_lock(void) { pthread_rwlock_rdlock(&g_found_lock); }
static void found_write_lock(void) { pthread_rwlock_wrlock(&g_found_lock); }
static void found_read_unlock(void) { pthread_rwlock_unlock(&g_found_lock); }
static void found_write_unlock(void) { pthread_rwlock_unlock(&g_found_lock); }
#endif

static bool obj_ok(uint64_t o, int k) { return o && *(volatile uint64_t *)(uintptr_t)o == k_vtables[k]; }

// [XCDE] GitHub #378: guard guest pointer chains read by field_group() (f_7000593120) and slot_entity() before
// calling into guest code. run_speed_leader() runs on every pad poll while run_speed > 1.0, including during boot,
// loading, or when heap_scan sees a half-initialized/stale FIELD_VTABLE object whose +0x20/+0x680/+0xda8 pointers
// are NULL; f_7000593120 dereferences them unconditionally and crashes.
#ifndef PARTY_FIELD_GROUP_IDX_PTR
#define PARTY_FIELD_GROUP_IDX_PTR 0x7000b84748ull
#endif
#ifndef PARTY_GUEST_PTR_OK
static bool party_guest_ptr_ok(uint64_t addr, uint64_t size, uint64_t align) {
    return (addr & (align - 1)) == 0 && addr >= GUEST_LO && addr < GUEST_HI && size <= GUEST_HI - addr;
}
#define PARTY_GUEST_PTR_OK(addr, size) party_guest_ptr_ok((addr), (size), 8)
#define PARTY_GUEST_PTR_OK_ALIGN(addr, size, align) party_guest_ptr_ok((addr), (size), (align))
#endif

static bool field_pm_ready(uint64_t pm) {
    if (!PARTY_GUEST_PTR_OK(pm, 8)) return false;
    uint64_t p1 = *(volatile uint64_t *)(uintptr_t)pm;
    if (!PARTY_GUEST_PTR_OK(p1, 0x688)) return false;
    uint64_t mgr = *(volatile uint64_t *)(uintptr_t)(p1 + 0x680);
    if (!PARTY_GUEST_PTR_OK(mgr, 0xdb8)) return false;
    uint64_t idx_ptr = *(volatile uint64_t *)(uintptr_t)PARTY_FIELD_GROUP_IDX_PTR;
    if (!PARTY_GUEST_PTR_OK_ALIGN(idx_ptr, 4, 4)) return false;
    int32_t idx = *(volatile int32_t *)(uintptr_t)idx_ptr;
    if (idx < 0) return false;
    uint64_t arr = *(volatile uint64_t *)(uintptr_t)(mgr + 0xda8);
    uint64_t cap = *(volatile uint64_t *)(uintptr_t)(mgr + 0xdb0);
    if (!PARTY_GUEST_PTR_OK(arr, 8) || (uint64_t)idx >= cap) return false;
    return PARTY_GUEST_PTR_OK(arr + ((uint64_t)idx << 3), 8);
}

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

static inline void heap_scan_range(Found *f, const uint64_t *words, size_t nwords) {
#if defined(__x86_64__) || defined(_M_X64)
    const __m128i v70 = _mm_set1_epi32(0x70);
    size_t j = 0;
    for (; j + 2 <= nwords; j += 2) {
        __m128i v = _mm_loadu_si128((const __m128i *)(words + j));
        int m = _mm_movemask_epi8(_mm_cmpeq_epi32(v, v70)) & 0xcccc;
        if (__builtin_expect(m == 0, 1)) continue;
        if (m & 0x00cc) {
            uint64_t w0 = words[j];
            if ((w0 >> 32) == 0x70ull) {
                for (int k = 0; k < K_N; k++)
                    if (w0 == k_vtables[k] && f->n[k] < SET_MAX) f->obj[k][f->n[k]++] = (uint64_t)(uintptr_t)&words[j];
            }
        }
        if (m & 0xcc00) {
            uint64_t w1 = words[j + 1];
            if ((w1 >> 32) == 0x70ull) {
                for (int k = 0; k < K_N; k++)
                    if (w1 == k_vtables[k] && f->n[k] < SET_MAX) f->obj[k][f->n[k]++] = (uint64_t)(uintptr_t)&words[j + 1];
            }
        }
    }
    for (; j < nwords; j++) {
        uint64_t v = words[j];
        if ((v >> 32) != 0x70ull) continue;
        for (int k = 0; k < K_N; k++)
            if (v == k_vtables[k] && f->n[k] < SET_MAX) f->obj[k][f->n[k]++] = (uint64_t)(uintptr_t)&words[j];
    }
#else
    for (size_t j = 0; j < nwords; j++) {
        uint64_t v = words[j];
        if ((v >> 32) != 0x70ull) continue;
        for (int k = 0; k < K_N; k++)
            if (v == k_vtables[k] && f->n[k] < SET_MAX) f->obj[k][f->n[k]++] = (uint64_t)(uintptr_t)&words[j];
    }
#endif
}

static void heap_scan(Found *f) {
    memset(f, 0, sizeof *f);
#ifdef _WIN32
    for (uint64_t a = HEAP_BASE; a < HEAP_BASE + HEAP_MAX;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || !mi.RegionSize) break;
        uint64_t base = (uint64_t)(uintptr_t)mi.BaseAddress, end = base + mi.RegionSize;
        if (mi.State == MEM_COMMIT && (mi.Protect & 0xFF) == PAGE_READWRITE)
            heap_scan_range(f, (const uint64_t *)(uintptr_t)base, (size_t)((end - base) / sizeof(uint64_t)));
        a = end;
    }
#else
    // [XCDE] T-LINUX: scan only resident pages (mincore): reading untouched guest pages would fault in gigabytes.
    size_t page = (size_t)sysconf(_SC_PAGESIZE), count = HEAP_MAX / page;
    unsigned char *resident = malloc(count);
    if (!resident) return;
    if (!mincore((void *)(uintptr_t)HEAP_BASE, HEAP_MAX, resident)) {
        for (size_t i = 0; i < count; i++) if (resident[i] & 1) {
            heap_scan_range(f, (const uint64_t *)(uintptr_t)(HEAP_BASE + i * page), page / sizeof(uint64_t));
        }
    }
    free(resident);
#endif
}

// Everything still there? (a scanned object freed or reused, a battle's gauges not created yet)
static bool found_stale(const Found *f) {
    for (int k = 0; k < K_N; k++)
        for (int i = 0; i < f->n[k]; i++)
            if (!obj_ok(f->obj[k][i], k)) return true;
    for (int k = 0; k < K_GAUGE; k++) if (!f->n[k]) return true;
    if (g_cam_used && !f->n[K_CAM]) return true;
    if (g_warp_used && !f->n[K_WARP]) return true;
    if (f->n[K_GAUGE] && !f->n[K_PAL]) return true;  // (a battle without its palette)
    uint64_t hud = f->obj[K_HUD][0];
    return hud && *(volatile uint64_t *)(uintptr_t)(hud + 0x2c0) && !f->n[K_GAUGE];  // (a battle without its gauges)
}

#ifdef _WIN32
static DWORD WINAPI party_scanner(LPVOID arg)
#else
static void *party_scanner(void *arg)
#endif
{
    (void)arg;
#ifndef _WIN32
    plat_thread_name("party scanner");
    plat_thread_background();  // (Windows: SetThreadPriority at creation)
#endif
    static Found scan;
    for (;;) {
        found_read_lock();
        bool stale = found_stale(&g_found);
        found_read_unlock();
        if (stale || g_rescan) {
            g_rescan = 0;
            heap_scan(&scan);
            found_write_lock();
            g_found = scan;
            found_write_unlock();
            // (at most one scan a second; every 4 s while there's no party yet: title screen, loading)
            plat_sleep_until_ns(plat_now_ns() + (scan.n[K_FIELD] ? 1000000000ull : 4000000000ull));
        } else {
            plat_sleep_until_ns(plat_now_ns() + 250000000ull);
        }
    }
    return 0;
}

// The game's thread: a copy of the last scan (a few hundred bytes)
static void found_get(Found *f) {
    found_read_lock();
    *f = g_found;
    found_read_unlock();
}
#ifndef PARTY_FIELD_GROUP_READY
#define PARTY_FIELD_GROUP_READY(pm) field_pm_ready((pm))
#endif

static uint64_t found_one(const Found *f, int k) {
    for (int i = 0; i < f->n[k]; i++) {
        uint64_t o = f->obj[k][i];
        if (!obj_ok(o, k)) continue;
        if (k == K_FIELD && !PARTY_FIELD_GROUP_READY(o + 0x20)) continue;
        return o;
    }
    g_rescan = 1;
    return 0;
}
// -1: no gauge for that entity (not in a battle, or not scanned yet)
static int64_t battle_hp(const Found *f, uint32_t handle) {
    for (int i = 0; i < f->n[K_GAUGE]; i++) {
        uint64_t o = f->obj[K_GAUGE][i];
        if (obj_ok(o, K_GAUGE) && *(volatile uint32_t *)(uintptr_t)(o - 0x38) == handle) return *(volatile uint32_t *)(uintptr_t)(o - 0x10);
    }
    return -1;
}

// A guest function called from the host on the game's thread: every register restored afterwards (the caller is an
// HLE import, so the game only expects what the import itself returns).
static uint64_t call_guest(Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1) {
    Cpu saved = *c;
    c->x[0] = x0;
    c->x[1] = x1;
    c->sp = (c->sp - 0x400) & ~15ull;  // (room below whatever the caller has on the stack)
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}
static uint64_t call_guest3(Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1, uint64_t x2) {
    Cpu saved = *c;
    c->x[0] = x0;
    c->x[1] = x1;
    c->x[2] = x2;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}
static uint64_t call_guest4(Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
    Cpu saved = *c;
    c->x[0] = x0;
    c->x[1] = x1;
    c->x[2] = x2;
    c->x[3] = x3;
    c->sp = (c->sp - 0x400) & ~15ull;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}

// [XCDE] GitHub #371: rebind the battle HUD palette sub-object (hud + 0x2c0) to the new leader using the game's own
// setters (f_700054fca0 + f_700054fa20, as battle start / Chain Attack do at 0x7000529d5c). Writing only the entity
// handle (+0x2d0) and bit 1 of +0x330 left the previous character's per-frame updater callback (+0x2e0/+0x2e8) intact:
// swapping away from Melia left her Element updater (f_70005506b0) running on a non-Melia character whose +0x4e70 is
// NULL, crashing in f_7000466fc0 at 0x58. f_700054fca0(sub, handle, 0, 0) updates the handle, zeroes the delay timer
// (+0x38), clears the old invoker (+0x20), and sets bit 0 of +0x70 so f_700054feb0 rebinds the Talent Gauge mode
// (standard / Sharla Cool Off / Melia Elements), installs the new character's updater, and rebuilds the palette.
// If Shulk's Monado Arts sub-palette (mode 2 at +0x2c8) was open, drop back to the normal battle palette (mode 1).
static void rebind_battle_hud(Cpu *c, uint64_t hud, uint32_t handle) {
    uint64_t sub = hud + 0x2c0;
    uint32_t mode = *(volatile uint32_t *)(uintptr_t)(hud + 0x2c8);
    call_guest4(c, HUD_SET_CHAR_FN, sub, handle, 0, 0);
    call_guest3(c, HUD_SET_MODE_FN, sub, mode == 2 ? 1u : mode, 1);
}

// The field party group (followers): the deployed members' entity handles in party order (entries of 0x30 at +0x6a0,
// count at +0x730), slot 0 the leader the others follow. The Party menu's close (f_70005419e0) rebuilds it in the new
// order - clear (vtable +0x20), then add each member's handle (vtable +0x28 = f_70004cf9a0) - before its leader change;
// without that the followers keep following the old leader (the old one stays first).
//   group = f_7000593120(&party manager)->+0x40 - 8
static uint64_t field_group(Cpu *c, uint64_t pm) {
    if (!PARTY_FIELD_GROUP_READY(pm)) return 0;
    uint64_t slot = ((c->sp - 0x100) & ~15ull);  // (above the callee's frames: call_guest starts them at sp - 0x400)
    *(volatile uint64_t *)(uintptr_t)slot = pm;
    uint64_t holder = call_guest(c, 0x7000593120ull, slot, 0);
    if (!PARTY_GUEST_PTR_OK(holder, 0x48)) return 0;
    uint64_t g = *(volatile uint64_t *)(uintptr_t)(holder + 0x40);
    if (!PARTY_GUEST_PTR_OK(g, 8) || !PARTY_GUEST_PTR_OK(g - 8, 0x7a8)) return 0;
    return g - 8;
}
// A party member's entity handle (0: none) - the game's own lookup (f_70004c5490(party manager, character id), as the
// Party menu's close uses it through f_7000541c00): the entity whose battle arts control's +0x8 is that character id.
static uint32_t member_handle(Cpu *c, uint64_t pm, uint16_t id) { return (uint32_t)call_guest(c, 0x70004c5490ull, pm, id); }
static void group_rebuild(Cpu *c, uint64_t g, const uint32_t *handles, uint64_t n) {
    uint64_t vt = *(volatile uint64_t *)(uintptr_t)g;
    call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x20), g, 0);
    for (uint64_t i = 0; i < n; i++) call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x28), g, handles[i]);
    uint64_t m = (uint32_t)call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x18), g, 0);
    uint64_t e0 = m ? call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x40), g, 0) : 0;
    LOG("[party] field group: %llu member(s), first %#x\n", (unsigned long long)m, e0 ? *(volatile uint32_t *)(uintptr_t)e0 : 0);
}

// A follower's movement component (party character object, class vtable 0x7000b5de38, + 0x1a38) holds the "follow
// the leader" move it is doing as a pending per-frame callback (+0x198 the bound call, +0x1a0 its invoker
// f_700042d3d0; run by f_700042a280 while set). Made leader while following, the character keeps doing that move and
// ignores the stick until it ends (~0.7 s, measured: running straight, the new leader stops for 20 frames at 30 fps).
// Dropping it hands the movement to the pad at once (the game clears the same invoker when the move ends).
#define CHARA_OBJ_VTABLE 0x7000b5de38ull
#define FOLLOW_MOVE_INVOKER 0x700042d3d0ull
static void drop_follow_move(Cpu *c, uint64_t pm, uint32_t handle) {
    uint64_t scratch = ((c->sp - 0x100) & ~15ull);  // (above the callee's frames: call_guest3 starts them at sp - 0x400)
    memset((void *)(uintptr_t)scratch, 0, 0x20);
    call_guest3(c, 0x700049f8c0ull, scratch, pm, handle);  // (entity handle -> its object, as the game resolves it)
    uint64_t obj = *(volatile uint64_t *)(uintptr_t)scratch;
    if (!obj || *(volatile uint64_t *)(uintptr_t)obj != CHARA_OBJ_VTABLE) return;
    volatile uint64_t *invoker = (volatile uint64_t *)(uintptr_t)(obj + 0x1a38 + 0x1a0);
    if (*invoker == FOLLOW_MOVE_INVOKER) *invoker = 0;
}

// [XCDE][party] GitHub #17: is a cutscene (or a video) playing right now? The three signals the debugger tour
// waits on, any one counting (each alone misses some scenes: a zone's intro flyover, an FMV after a scene, ...).
// xcde_in_cutscene's streak filter is "once a frame": sampled on the first call of each pad read (frame) and
// reused after, so callers in the same frame don't advance it twice.
static bool cutscene_playing(uint64_t frame) {
    extern bool xcde_movie_playing(void), xcde_in_cutscene(void);
    static uint64_t sampled_at;
    static bool in;
    if (frame != sampled_at) { sampled_at = frame; in = xcde_in_cutscene(); }
    uint64_t emgr = *(volatile uint64_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)0x7000b90f40ull;
    for (int k = 0; emgr && k < 4; k++) if (*(volatile uint64_t *)(uintptr_t)(emgr + 0xd8 + k * 0x60)) return true;
    return in || xcde_movie_playing();
}

// A switch at any other time than with the player in control is ignored (the menu would keep showing the old leader;
// loading screens have no party yet).
static bool player_in_control(uint64_t p) {
    if (!p) return false;
    float on;
    memcpy(&on, (const void *)(uintptr_t)(p + 0xc), 4);
    if (on != 1.0f || *(volatile uint32_t *)(uintptr_t)(p + 0x10) != 0) return false;
    // +0x120 .. +0x1a0: a u32 per player action whose upper half counts the locks on it. These are 0 in the field and in
    // battle and non-zero while the main menu or a cutscene holds the controls (measured: faces_1515 field / menu,
    // colony9 battle, a Colony 9 cutscene)
    static const uint16_t locks[] = {0x136, 0x13a, 0x13e, 0x142, 0x146, 0x14a, 0x14e, 0x156, 0x15a, 0x15e, 0x176, 0x17a, 0x19e};
    for (size_t i = 0; i < sizeof locks / sizeof locks[0]; i++)
        if (*(volatile uint16_t *)(uintptr_t)(p + locks[i])) return false;
    return true;
}

// Runs the switch. Returns false when the request must wait and be tried again on a later frame (GitHub #17:
// a switch pressed while a cutscene plays rebuilt the party mid-scene — the game's objects half-built — and
// closed the game): scenes defer, the switch runs as soon as the scene is over (the pending step stays set).
static bool switch_leader(Cpu *c, int step, uint64_t frame) {
    static Found f;
    found_get(&f);
    uint64_t fo = found_one(&f, K_FIELD);
    if (!fo) { LOG("[party] not ready yet\n"); return false; }  // (the scanner's first scan: wait for it)
    static uint64_t scene_told;  // (a waiting switch is logged once every 4 s, not once a frame)
    if (cutscene_playing(frame)) {
        if (frame - scene_told >= 240)
            scene_told = frame, LOG("[party] a cutscene is playing: the switch waits until it is over\n");
        return false;
    }
    if (!player_in_control(found_one(&f, K_PLAYER))) {
        LOG("[party] not now (menu / loading)\n");  // (a press made outside the game: dropped, as before)
        return true;
    }
    uint64_t list = call_guest(c, PARTY_LIST_FN, fo + 0x20, 0);
    if (!list) return false;  // (transient: the party list object not ready - wait for it)
    uint16_t *ids = (uint16_t *)(uintptr_t)list;
    uint64_t n = *(uint64_t *)(uintptr_t)(list + 0x18);
    if (n < 2 || n > 16) { LOG("[party] %llu member(s): no switch\n", (unsigned long long)n); return true; }
    // the list holds the whole roster: the deployed party (the first 3 - the Party menu's slots 1-2-3) and then the
    // reserve. Only the deployed ones take turns (as in Xenoblade 3); the reserve stays as it is.
    uint64_t total = n;
    if (n > 3) n = 3;
    uint64_t hud = found_one(&f, K_HUD);
    bool battle = hud && *(volatile uint64_t *)(uintptr_t)(hud + 0x2c0);  // (the HUD's battle part is set up)
    uint64_t group = field_group(c, fo + 0x20);
    if (!group) { LOG("[party] no field group\n"); return false; }  // (transient: wait for the scan)
    // the next member able to fight leads (in battle a member at 0 HP is skipped, as Xenoblade 3 does); the order of the
    // others is kept (the list rotated left)
    uint16_t old[3];
    memcpy(old, ids, n * 2);
    uint64_t k = 0;
    for (uint64_t t = 1; t < n && !k; t++) {
        // [XCDE] step < 0 (L2 + L1, as Xenoblade 3): the member above - the last one - leads (the list rotated right)
        uint64_t cand = step < 0 ? n - t : t % n;
        if (!cand) continue;
        if (battle) {
            int64_t hp = battle_hp(&f, member_handle(c, fo + 0x20, old[cand]));
            static int test_down = -1;  // (tests: XCDE_PARTY_TEST_DOWN=<character id> counts as down)
            if (test_down < 0) test_down = getenv("XCDE_PARTY_TEST_DOWN") ? atoi(getenv("XCDE_PARTY_TEST_DOWN")) : 0;
            if (test_down && old[cand] == test_down) hp = 0;
            if (hp == 0) { LOG("[party] member %u is down: skipped\n", old[cand]); continue; }
        }
        k = cand;
    }
    if (!k) { LOG("[party] nobody to switch to\n"); return true; }
    uint32_t handles[3];
    for (uint64_t i = 0; i < n; i++) {
        handles[i] = member_handle(c, fo + 0x20, old[(i + k) % n]);
        if (!handles[i]) { LOG("[party] member %u has no entity\n", old[(i + k) % n]); return true; }
    }
    uint32_t handle = handles[0];
    for (uint64_t i = 0; i < n; i++) ids[i] = old[(i + k) % n];
    LOG("[party] leader %u -> %u (party %u %u %u, %llu in the roster), entity %#x\n", old[0], ids[0], ids[0], n > 1 ? ids[1] : 0,
        n > 2 ? ids[2] : 0, (unsigned long long)total, handle);
    group_rebuild(c, group, handles, n);
    call_guest(c, FOCUS_FN, fo + 0x20, handle);  // (as the Party menu does first: the new leader's entity)
    call_guest(c, SET_LEADER_FN, fo + 0x20, ids[0]);
    drop_follow_move(c, fo + 0x20, handle);
    if (battle) rebind_battle_hud(c, hud, handle);
    return true;
}

// Field group slot -> entity handle -> its character object (f_700049f8c0, as the game resolves it) -> vtable +0x38 ->
// the entity. 0 when the slot is empty or not a character (the game's entity handles also name other object kinds).
// obj_out / handle_out (optional) get the character object and the entity handle, for diagnostics.
static uint64_t slot_entity(Cpu *c, uint64_t fo, uint64_t g, uint64_t i, uint64_t *obj_out, uint32_t *handle_out) {
    if (handle_out) *handle_out = 0;
    if (obj_out) *obj_out = 0;
    if (!PARTY_GUEST_PTR_OK(g, 8)) return 0;
    uint64_t vt = *(volatile uint64_t *)(uintptr_t)g;
    if (!PARTY_GUEST_PTR_OK(vt, 0x48)) return 0;
    uint64_t getter = *(volatile uint64_t *)(uintptr_t)(vt + 0x40);
    if (!getter) return 0;
    uint64_t e = call_guest(c, getter, g, i);
    uint32_t h = PARTY_GUEST_PTR_OK_ALIGN(e, 4, 4) ? *(volatile uint32_t *)(uintptr_t)e : 0;
    if (handle_out) *handle_out = h;
    if (!h) return 0;
    uint64_t scratch = ((c->sp - 0x100) & ~15ull);
    memset((void *)(uintptr_t)scratch, 0, 0x20);
    call_guest3(c, 0x700049f8c0ull, scratch, fo + 0x20, h);
    uint64_t obj = *(volatile uint64_t *)(uintptr_t)scratch;
    if (!obj || *(volatile uint64_t *)(uintptr_t)obj != CHARA_OBJ_VTABLE) return 0;
    if (obj_out) *obj_out = obj;
    return call_guest(c, *(volatile uint64_t *)(uintptr_t)(CHARA_OBJ_VTABLE + 0x38), obj, 0);
}

// (tests) Each deployed member's position: field group slot i -> entity -> position at +0x110.
static void party_probe(Cpu *c, uint64_t frame) {
    Found f;
    found_get(&f);
    uint64_t fo = found_one(&f, K_FIELD);
    uint64_t g = fo ? field_group(c, fo + 0x20) : 0;
    if (!g) return;
    uint64_t vt = *(volatile uint64_t *)(uintptr_t)g;
    uint64_t n = (uint32_t)call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x18), g, 0);
    for (uint64_t i = 0; i < n && i < 3; i++) {
        uint32_t h = 0;
        uint64_t ent = slot_entity(c, fo, g, i, NULL, &h);
        if (!ent) continue;
        const float *pos = (const float *)(uintptr_t)(ent + 0x110);
        LOG("[party] pos f%llu slot %llu h %#x %.2f %.2f %.2f\n", (unsigned long long)frame, (unsigned long long)i, h, pos[0], pos[1], pos[2]);
    }
}

// The controlled leader's entity, including a solo party (the field group then has no followers, so its slot 0 may be
// empty): slot 0 of the field group when deployed, else the first id of the live party list -> its entity handle.
static uint64_t leader_entity(Cpu *c, uint64_t fo, uint64_t *obj_out, uint32_t *handle_out) {
    uint64_t pm = fo + 0x20;
    uint64_t g = field_group(c, pm);
    uint64_t ent = g ? slot_entity(c, fo, g, 0, obj_out, handle_out) : 0;
    if (ent) return ent;
    uint64_t list = call_guest(c, PARTY_LIST_FN, pm, 0);
    if (!list) return 0;
    uint16_t id = *(volatile uint16_t *)(uintptr_t)list;
    uint32_t h = member_handle(c, pm, id);
    if (!h) return 0;
    uint64_t scratch = ((c->sp - 0x100) & ~15ull);
    memset((void *)(uintptr_t)scratch, 0, 0x20);
    call_guest3(c, 0x700049f8c0ull, scratch, pm, h);
    uint64_t obj = *(volatile uint64_t *)(uintptr_t)scratch;
    if (!obj || *(volatile uint64_t *)(uintptr_t)obj != CHARA_OBJ_VTABLE) return 0;
    if (obj_out) *obj_out = obj;
    if (handle_out) *handle_out = h;
    return call_guest(c, *(volatile uint64_t *)(uintptr_t)(CHARA_OBJ_VTABLE + 0x38), obj, 0);
}

// [XCDE] T276: optional camera follow for jumps. The field camera keeps its vertical look target (camera + 0x5300,
// and the look point at +0x5400) on the ground while the character jumps; with an 8x jump the character leaves the
// frame. Without writing the camera's position or orientation directly, raise both target Y values with the controlled
// leader's Y: the game's own camera update then computes the position, pitch, collisions and smoothing from them.
// Only with the player in control (not in menus, cutscenes or while an event camera runs), and only while the option is
// on; the game overwrites the targets in its own camera modes, and the horizontal values are left as the game set them.
static void camera_follow_jump(Cpu *c, uint64_t frame) {
    if (!g_settings.cheats_enabled || !g_settings.camera_follow_jump) return;  // [XCDE] master switch off: the original camera
    g_cam_used = true;  // (starts the object scanner: only with the option on)
    Found f;
    found_get(&f);
    uint64_t cam = found_one(&f, K_CAM);
    uint64_t fo = found_one(&f, K_FIELD);
    if (!cam || !fo || !player_in_control(found_one(&f, K_PLAYER)) || cutscene_playing(frame)) return;
    uint64_t obj = 0;
    uint32_t handle = 0;
    uint64_t ent = leader_entity(c, fo, &obj, &handle);
    if (!ent) return;
    const volatile float *pos = (const volatile float *)(uintptr_t)(ent + 0x110);
    volatile float *target = (volatile float *)(uintptr_t)(cam + 0x5300);
    volatile float *look = (volatile float *)(uintptr_t)(cam + 0x5400);
    // The look point sits about 1.66 units above the ground target; keep the game's current offset (clamped, in case a
    // camera mode left something else there) and only move the vertical values.
    float lift = look[1] - target[1];
    if (!(lift > 0.0f && lift < 10.0f)) lift = 1.664f;
    float dx = target[0] - pos[0], dz = target[2] - pos[2];
    if (dx * dx + dz * dz > 100.0f * 100.0f) return;  // (not the camera tracking this character: loading / a scene)
    target[1] = pos[1];
    look[1] = pos[1] + lift;
    static int trace = -1;  // XCDE_CAM_TRACE=1: one line every 15 frames (the jump-follow values)
    if (trace < 0) trace = getenv("XCDE_CAM_TRACE") != NULL;
    if (trace && frame % 15 == 0)
        LOG("[camera] f%llu follow: leader %.3f target %.3f look %.3f (lift %.3f)\n", (unsigned long long)frame,
            (double)pos[1], (double)target[1], (double)look[1], (double)lift);
}

// [XCDE] run speed multiplier (GitHub #100). The game's own movement update (f_70004463b0, see the patch in
// games/xcde/patches.py) computes the max horizontal velocity rate as `state * [movement + 0x11c]`; scale that
// product so the controlled leader moves faster with its own collisions, ground handling and movement. The same
// function also runs for followers and NPCs, so run_speed_leader() locates the field leader (the same slot_entity
// path the earlier position version used) and caches its controller object; the helper also accepts the player
// controller class as a fallback when a story switch leaves the field group behind. The patch passes the controller
// being updated (x20), so only the leader's controller is scaled. No positions are written; the game computes the
// movement itself.
// Off by default: XCDE_RUN_SCALE (1.0 = original, for tests), xcde.ini run_speed for players.
static float run_scale(void) {
    static int init;
    static float env = 1.0f;
    static bool env_set;
    if (!init) {
        init = 1;
        const char *e = getenv("XCDE_RUN_SCALE");
        if (e) {
            char *end = NULL;
            float x = strtof(e, &end);
            if (end != e && x > 0.0f) { env = x; env_set = true; }  // (0 / garbage: use the setting)
        }
    }
    if (!g_settings.cheats_enabled) return 1.0f;  // [XCDE] master switch off: original movement (the env test override is gated too)
    return env_set ? env : g_settings.run_speed;
}

// The field leader (slot 0 of the field group) whose update f_70004463b0 handles. It runs every frame and only reads:
// no position writes, so the old menu/scene guards are not needed. The patch's x20 is the character's controller
// object (the character object from slot_entity + 0x1908; its movement component is the +0x1a38 sibling), so cache
// that controller, not the character object itself.
#define RUN_CONTROLLER_OFFSET 0x1908ull
// The controlled leader's controller class (f_70004463b0's x20): 0x7000b591b8, while followers/NPCs use
// 0x7000b58660. It is the fallback when a story switch (prologue: Dunban -> Shulk) leaves the field group cache behind.
#define PLAYER_CONTROLLER_VTABLE 0x7000b591b8ull
static volatile uint64_t g_run_leader;
static volatile bool g_run_in_battle;

// [XCDE] GitHub #365: the field group's combat-mode flag (+0x7a0 bit 0). Set on entering combat (0x7000412cf0, alongside
// the 0.81x combat movement scale) and cleared on leaving combat (0x7000412520, alongside restoring 1.0x field scale).
#define FIELD_GROUP_IN_BATTLE_OFFSET 0x7a0ull

static void run_speed_leader(Cpu *c) {
    g_run_leader = 0;
    g_run_in_battle = false;
    if (!(run_scale() > 1.0f)) return;
    Found f;
    found_get(&f);
    uint64_t fo = found_one(&f, K_FIELD);
    uint64_t g = fo ? field_group(c, fo + 0x20) : 0;
    if (g) g_run_in_battle = (*(volatile uint8_t *)(uintptr_t)(g + FIELD_GROUP_IN_BATTLE_OFFSET) & 1) != 0;
    uint64_t obj = 0;
    if (g) slot_entity(c, fo, g, 0, &obj, NULL);
    if (obj) g_run_leader = obj + RUN_CONTROLLER_OFFSET;
}

// Called from the f_70004463b0 patch: rate is the game's rate (s8), speed its movement speed (s0) and obj the character
// controller being updated (x20), as float bits / guest pointer. Only the controlled leader gets the multiplier: its
// cached controller, or the player-controller class after a story switch moved control to another character.
// [XCDE] GitHub #365: when run_speed_combat_default is on, combat keeps the game's own 1x movement speed.
uint32_t xcde_run_speed_mul(uint32_t rate, uint32_t speed, uint64_t obj) {
    float scale = run_scale();
    static int reported;
    float x, y, out;
    memcpy(&x, &rate, 4);
    memcpy(&y, &speed, 4);
    out = x * y;
    bool leader = obj && (obj == g_run_leader || *(volatile uint64_t *)(uintptr_t)obj == PLAYER_CONTROLLER_VTABLE);
    bool combat_default = g_settings.run_speed_combat_default && g_run_in_battle;
    if (scale > 1.0f && leader && !combat_default) {  // (also rejects a NaN setting: no movement change)
        if (!reported) { reported = 1; LOG("[run] leader game speed x%.2f (setting %.2f)\n", scale, g_settings.run_speed); }
        out *= scale;
    }
    uint32_t bits;
    memcpy(&bits, &out, 4);
    return bits;
}

// [XCDE] GitHub #402: climbing speed multiplier. Climbing (ladders/vines) does not go through the horizontal rate
// above: the climb state's speed values ([this+0x3c], stored at +0x5f0 in the movement component and passed as
// s0/s1 to the movement helper f_700045e140) only size the velocity-approach headroom and the animation
// vector -- scaling any of them pushes the character into the vine without speeding the climb. The velocity
// the dispatcher sweep integrates instead comes from the helper's final velocity magnitude s2 (2 * clamped
// input factor, 2.0 while climbing; applied to the unit direction and stored to the slot-2 velocity at
// +0x130), so that magnitude is scaled here for the climb caller, with climb_speed (XCDE_CLIMB_SCALE for
// tests). Measured at x2: velocity and climb rate double (2 -> 4 m/s), both directions, no sinking.
// Off by default: 1.0 = original climbing speed.
static float climb_scale(void) {
    static int init;
    static float env = 1.0f;
    static bool env_set;
    if (!init) {
        init = 1;
        const char *e = getenv("XCDE_CLIMB_SCALE");
        if (e) {
            char *end = NULL;
            float x = strtof(e, &end);
            if (end != e && x > 0.0f) { env = x; env_set = true; }  // (0 / garbage: use the setting)
        }
    }
    if (!g_settings.cheats_enabled) return 1.0f;  // [XCDE] master switch off: original climbing (the env test override is gated too)
    return env_set ? env : g_settings.climb_speed;
}

static float climb_f32_from_bits(uint32_t bits) {
    float value;
    memcpy(&value, &bits, 4);
    return value;
}

// Called from the f_700045e140 hook at 0x700045efc8 (mov w22, v18.s[2]). f_700045e140 is the shared
// movement helper, so the climb caller is identified by its saved return address (the
// PcStateFieldClimbMove update returns to 0x700045306c; the entry prologue saved x30 at [sp + 0x170 + 8]).
// s2 (v2 low) holds the final velocity magnitude there (2.0 while climbing); scale it for the climb
// caller so the stored slot-2 velocity (+0x130) and the dispatcher integration speed up.
void xcde_climb_scale_vel(Cpu *c) {
    const float scale = climb_scale();
    if (!(scale > 1.0f)) return;  // (also rejects a NaN setting: no speed change)
    const uint64_t caller = *(volatile uint64_t *)(uintptr_t)(c->sp + 0x178ull);
    if (caller != 0x700045306cull) return;  // climb state update only
    uint32_t bits = (uint32_t)c->v[2];
    float value = climb_f32_from_bits(bits);
    value *= scale;
    bits = 0;
    memcpy(&bits, &value, 4);
    c->v[2] = (c->v[2] & ~0xffffffffull) | bits;
    static int reported;
    if (!reported) { reported = 1; LOG("[run] climb speed x%.2f (setting %.2f)\n", scale, g_settings.climb_speed); }
}

// [XCDE] Arts hotkeys (keyboard 1-8 / T, runtime/hle/input.c): select a palette slot and use it the way a player does -
// the d-pad moves the palette cursor one art at a time (empty slots skipped, wrapping around), A uses the selected one.
// The cursor (the palette's +0x1c8) is read before each press; writing it doesn't move the game's own selection
// (measured). Only in battle with the player in control; the presses go out through party_macro_buttons.
enum { MACRO_A = 0, MACRO_LEFT = 12, MACRO_RIGHT = 14 };
#define MACRO_HOLD 4  // frames a press is held / released
static volatile int g_art_req = -1;
static volatile bool g_art_used;  // (the scanner starts on the first request)
static _Atomic uint64_t g_macro_buttons;
void party_art_request(int slot) {
    if (slot < 0 || slot > 8) return;
    g_art_used = true;
    g_art_req = slot;
}
static volatile uint64_t g_tour_buttons;  // (XCDE_TOUR: A pulses that close tutorial windows and dialogue)
uint64_t party_macro_buttons(void) { return g_macro_buttons | g_tour_buttons; }

static void art_macro(uint64_t frame) {
    static int target = -1, presses, last, dir;
    static bool fire;
    static uint64_t next, asked;
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("XCDE_ART_AT") != NULL;
    int r = g_art_req;
    if (r >= 0) { g_art_req = -1; target = r; presses = 0; last = -1; fire = false; next = asked = frame; }
    if (target < 0 || frame < next) return;
    if (g_macro_buttons) {  // release, then look again
        g_macro_buttons = 0;
        next = frame + MACRO_HOLD;
        if (fire) target = -1;
        return;
    }
    Found f;
    found_get(&f);
    uint64_t pal = found_one(&f, K_PAL), hud = found_one(&f, K_HUD);
    if (!pal || !hud || !*(volatile uint64_t *)(uintptr_t)(hud + 0x2c0) || !player_in_control(found_one(&f, K_PLAYER))) {
        // not in battle / not in control: the key does nothing (a first press waits ~1 s for the scanner's first scan)
        if (dbg) LOG("[party] art f%llu: not now (pal %llx hud %llx)\n", (unsigned long long)frame, (unsigned long long)pal, (unsigned long long)hud);
        if (presses || frame - asked > 60) target = -1;
        return;
    }
    int cur = (int)*(volatile uint32_t *)(uintptr_t)(pal + 0x1c8);
    if (dbg) LOG("[party] art f%llu: slot %d -> %d\n", (unsigned long long)frame, cur, target);
    if (cur < 0 || cur > 8) { target = -1; return; }
    if (cur == target) {
        g_macro_buttons = 1ull << MACRO_A;
        fire = true;
        next = frame + MACRO_HOLD;
        return;
    }
    // the cursor went past the target: that slot is empty
    if (last >= 0 && ((dir > 0 && (target - last + 9) % 9 < (cur - last + 9) % 9) || (dir < 0 && (last - target + 9) % 9 < (last - cur + 9) % 9))) {
        LOG("[party] art slot %d is empty\n", target);
        target = -1;
        return;
    }
    if (presses++ >= 9) { target = -1; return; }
    if (last < 0) dir = (target - cur + 9) % 9 <= 4 ? 1 : -1;  // the shorter way round
    last = cur;
    g_macro_buttons = 1ull << (dir > 0 ? MACRO_RIGHT : MACRO_LEFT);
    next = frame + MACRO_HOLD;
}

// [XCDE] T236: the mouse camera as a PC game's - the mouse's pixels added to the camera's yaw / pitch (0.0025 rad a pixel
// at mouse_sens 50), no stick in between: no dead zone, curve or top speed. The game's thread, each pad read.
static volatile uint64_t g_cam_direct_frame;
bool party_camera_direct(uint64_t frame) { return g_cam_direct_frame && frame - g_cam_direct_frame <= 1; }
static void mouse_camera(uint64_t frame) {
    extern bool input_mouse_take(uint64_t frame, float *dx, float *dy), input_mouse_on(void);
    extern int g_mouse_sens;
    extern bool g_mouse_invert;
    if (!input_mouse_on()) return;  // (the mouse camera off, or the cursor not captured: no scans for it)
    g_cam_used = true;
    Found f;
    found_get(&f);
    uint64_t cam = found_one(&f, K_CAM);
    if (!cam || !player_in_control(found_one(&f, K_PLAYER))) return;  // (the stick fallback moves it, if anything)
    float dx, dy;
    if (!input_mouse_take(frame, &dx, &dy)) return;
    g_cam_direct_frame = frame;
    // [XCDE] T267: the yaw we wrote last frame must still be there. If the game changed it (twice running) it drives
    // the yaw itself (camera reset): hand the mouse to the right stick for a while (input.c input_mouse_fallback).
    static float last_yaw;
    static uint64_t last_frame;
    static int fights;
    extern void input_mouse_fallback(void);
    volatile float *v = (volatile float *)(uintptr_t)(cam + 0x1f0);
    if (last_frame && frame - last_frame <= 2) {
        if (fabsf(v[0] - last_yaw) > 0.01f) { if (++fights >= 2) { fights = 0, last_frame = 0, input_mouse_fallback(); return; } }
        else fights = 0;
    } else fights = 0;
    if (dx == 0 && dy == 0) { last_frame = 0; return; }
    float k = 0.0025f * g_mouse_sens / 50;
    float yaw = v[0] - dx * k, pitch = v[2] + dy * k * (g_mouse_invert ? -1 : 1);
    if (pitch < -0.98f) pitch = -0.98f;
    if (pitch > 1.18f) pitch = 1.18f;
    v[0] = v[1] = yaw;
    v[2] = v[3] = pitch;
    last_yaw = yaw, last_frame = frame;
}

// [XCDE] T249: thresholds use the measured guest update cadence, including fractional FPS.
// Samples come from the limiter boundary, not repeated pad reads or generated presents.
extern uint32_t xcde_frame_threshold_current(uint32_t n);
uint32_t xcde_frames_gt(uint32_t n) {
    static int off = -1;
    if (off < 0) off = getenv("XCDE_FRAMES30_OFF") != NULL;
    return off ? n : xcde_frame_threshold_current(n);
}

// XCDE 2.0.0: follower locomotion blends can rewind/restart their animation
// repeatedly above 30 FPS. The game's marker cache resets on those changes,
// replaying both foot contacts, sometimes on consecutive render frames.
// Retain contact history per physical foot across those resets. The interval
// comes from the current looping clip and playback rate, not a fixed SFX cap.
// This hook runs after the game's own marker eligibility/cache check.
bool xcde_footstep_marker(Cpu *c, uint64_t action, uint64_t marker) {
    static _Atomic int enabled = -1;
    int on = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (on < 0) {
        const char *e = getenv("XCDE_FOOTSTEP_REPEAT");
        on = !e || atoi(e) != 0;
        atomic_store_explicit(&enabled, on, memory_order_relaxed);
    }
    if (!on || (g_settings.fps > 0 && g_settings.fps <= 30)) return true;  // the game's own rate: nothing to guard
    // Only the authored ground-contact markers used by the party's feet.
    if (*(volatile uint8_t *)(uintptr_t)(marker + 0xa) > 1) return true;
    const char *bone = (const char *)(uintptr_t)(marker + 0x1c);
    if (memcmp(bone, "JLft_", 5) || bone[6] || (bone[5] != 'L' && bone[5] != 'R')) return true;
    unsigned foot = bone[5] == 'R';

    uint64_t actor = *(volatile uint64_t *)(uintptr_t)(action + 0x38);
    if (!actor) return true;
    uint32_t handle = *(volatile uint32_t *)(uintptr_t)(actor + 0x34);
    // Resolve the existing field group without enabling the optional heap
    // scanner. The leader and all actors outside its deployed followers pass.
    uint64_t owner = *(volatile uint64_t *)(uintptr_t)(action + 8);
    uint64_t context = owner ? *(volatile uint64_t *)(uintptr_t)(owner + 8) : 0;
    uint64_t pm = context ? *(volatile uint64_t *)(uintptr_t)(context + 0x38) : 0;
    uint64_t group = pm ? field_group(c, pm) : 0;
    if (!group) return true;
    uint64_t count = *(volatile uint64_t *)(uintptr_t)(group + 0x730);
    if (count < 2 || count > 3) return true;
    bool follower = false;
    for (unsigned i = 1; i < count; i++)
        follower |= *(volatile uint32_t *)(uintptr_t)(group + 0x6a0 + i * 0x30) == handle;
    if (!follower) return true;

    // Mirror f_70003f4690's active action/layer lookup. That routine has
    // already resolved this binding, so no resource is loaded by the hook.
    int32_t layer = *(volatile int32_t *)(uintptr_t)(action + 0x1c4);
    if (layer < 0 || layer > 1) return true;
    uint64_t track = action + (uint64_t)layer * 0x138;
    int32_t active = *(volatile int32_t *)(uintptr_t)(track + 0x2d0);
    if (active < 0 || active > 1) return true;
    int32_t animation = *(volatile int32_t *)(uintptr_t)(track + (uint64_t)active * 0x78 + 0x200);
    uint64_t bindings = *(volatile uint64_t *)(uintptr_t)(action + 0x78);
    uint64_t nbindings = *(volatile uint64_t *)(uintptr_t)(action + 0x80);
    if (!bindings || animation < 0 || (uint64_t)animation >= nbindings) return true;
    uint64_t node = *(volatile uint64_t *)(uintptr_t)(bindings + (uint64_t)animation * 0x20 + 8);
    if (!node || !(*(volatile uint8_t *)(uintptr_t)(node + 0x94) & 2)) return true;
    uint64_t clip = *(volatile uint64_t *)(uintptr_t)(node + 0x18);
    uint64_t header = clip ? *(volatile uint64_t *)(uintptr_t)(clip + 0x18) : 0;
    if (!header) return true;
    uint32_t frames = *(volatile uint32_t *)(uintptr_t)(header + 0x2c);
    // f_700076d1e0 multiplies (frames - 1) by this seconds/frame value.
    float frame_seconds = *(volatile float *)(uintptr_t)(header + 0x28);
    float speed = fabsf(*(volatile float *)(uintptr_t)(node + 0x88));
    if (frames < 3 || !isfinite(frame_seconds) || !isfinite(speed) || frame_seconds <= 0 || speed <= 0) return true;
    // Find the preceding contact for this foot in the active action's authored
    // marker list. Some clips contain several contacts per cycle; preserve
    // those instead of assuming every foot appears only once in the loop.
    uint64_t resource = *(volatile uint64_t *)(uintptr_t)(action + 0x58);
    uint64_t state = *(volatile uint64_t *)(uintptr_t)(track + 0x1d8);
    if (!resource || !state) return true;
    uint32_t index = *(volatile uint32_t *)(uintptr_t)(state + 0x10);
    uint64_t states = *(volatile uint64_t *)(uintptr_t)(resource + 0x10);
    uint64_t nstates = *(volatile uint64_t *)(uintptr_t)(resource + 0x18);
    if (!states || index >= nstates) return true;
    uint64_t keys = *(volatile uint64_t *)(uintptr_t)(states + (uint64_t)index * 0xa0 + 8);
    if (!keys) return true;
    uint64_t cursor = keys + *(volatile uint16_t *)(uintptr_t)keys;
    double cycle = (frames - 1.0) * frame_seconds;
    uint16_t frame = *(volatile uint16_t *)(uintptr_t)(marker + 8);
    double at = frame ? frame / 30.0 : cycle;
    if (at > cycle) return true;
    double separation = cycle;
    bool found = false, ended = false;
    for (unsigned i = 0; i < 512; i++) {
        uint16_t size = *(volatile uint16_t *)(uintptr_t)cursor;
        uint16_t type = *(volatile uint16_t *)(uintptr_t)(cursor + 2);
        // Match f_70003eed80: types 0/1 end the list; control records
        // above 0x14 are skipped, not terminators.
        if (type <= 1) { ended = true; break; }
        if (size < 8 || size > 4096) return true;
        found |= cursor == marker;
        if (type == 0xf && size >= 0x23 &&
            *(volatile uint8_t *)(uintptr_t)(cursor + 0xa) <= 1 &&
            !memcmp((const void *)(uintptr_t)(cursor + 0x1c), bone, 7)) {
            uint16_t previous = *(volatile uint16_t *)(uintptr_t)(cursor + 8);
            double before = previous ? previous / 30.0 : cycle;
            if (before > cycle) return true;
            double gap = at - before;
            if (gap <= 0) gap += cycle;
            if (gap < separation) separation = gap;
        }
        cursor += size;
    }
    if (!found || !ended) return true;
    // One authored frame of tolerance accommodates the discrete marker sample.
    double seconds = (separation - 1.0 / 30.0) / speed;
    if (!(seconds >= 0.05 && seconds <= 5.0)) return true;
    uint64_t period = (uint64_t)(seconds * 1e9);
    uint64_t now = diag_deterministic() ? diag_now_ns() : plat_now_ns();

    typedef struct {
        uint64_t action, actor, group;
        uint32_t handle;
        FootstepRepeat feet[2];
    } Contact;
    static Contact contacts[8];
    static atomic_flag lock = ATOMIC_FLAG_INIT;
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {}
    unsigned slot = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (contacts[i].action == action && contacts[i].actor == actor &&
            contacts[i].group == group && contacts[i].handle == handle) { slot = i; break; }
        if (contacts[i].feet[0].last_ns + contacts[i].feet[1].last_ns <
            contacts[slot].feet[0].last_ns + contacts[slot].feet[1].last_ns) slot = i;
    }
    Contact *s = &contacts[slot];
    if (s->action != action || s->actor != actor || s->group != group || s->handle != handle)
        *s = (Contact){.action = action, .actor = actor, .group = group, .handle = handle};
    bool accept = footstep_repeat_accept(&s->feet[foot], now, period);
    atomic_flag_clear_explicit(&lock, memory_order_release);
    static _Atomic bool reported;
    if (!accept && !atomic_exchange_explicit(&reported, true, memory_order_relaxed))
        LOG("[footstep] suppressing repeated follower contacts; authored stride %.1f ms (XCDE_FOOTSTEP_REPEAT=0 disables)\n",
            period / 1e6);
    return accept;
}

// [XCDE] GitHub #331: Event Scrolling ("Automatic") advances cutscene dialogue
// after two integer frame countdowns in f_70003b2450 (+0xf0: 30 frames / 1.0 s
// after text finishes typing; +0xec: 9 frames / 0.3 s after voice finishes).
// Above 30 FPS, decrementing by 1 per rendered frame drains both timers too
// fast. Pace both countdowns at the authored 30 Hz rate in real time.
static EventScrollTimer g_event_scroll_timers[2];
static atomic_flag g_event_scroll_lock = ATOMIC_FLAG_INIT;

void xcde_event_scroll_reset(uint64_t owner) {
    while (atomic_flag_test_and_set_explicit(&g_event_scroll_lock, memory_order_acquire)) {}
    event_scroll_timer_reset(&g_event_scroll_timers[0], owner);
    event_scroll_timer_reset(&g_event_scroll_timers[1], owner);
    atomic_flag_clear_explicit(&g_event_scroll_lock, memory_order_release);
}

uint32_t xcde_event_scroll_step(uint64_t owner, int slot, uint32_t remaining) {
    static _Atomic int enabled = -1;
    int on = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (on < 0) {
        const char *e = getenv("XCDE_EVENT_SCROLL_TIMING");
        on = !e || atoi(e) != 0;
        atomic_store_explicit(&enabled, on, memory_order_relaxed);
    }
    if (!on || (g_settings.fps > 0 && g_settings.fps <= 30) || slot < 0 || slot > 1)
        return remaining ? remaining - 1u : 0u;
    uint64_t now = diag_deterministic() ? diag_now_ns() : plat_now_ns();
    while (atomic_flag_test_and_set_explicit(&g_event_scroll_lock, memory_order_acquire)) {}
    uint32_t next = event_scroll_timer_step(&g_event_scroll_timers[slot], owner, remaining, now);
    atomic_flag_clear_explicit(&g_event_scroll_lock, memory_order_release);
    return next;
}

// [XCDE] T240 debugger: map jump on request. The scripts' "mapJump" native (f_7000512b50, script binding table at
// data 0xb61668) packs its arguments into a request and hands it to f_700051daf0, which queues it on the map jump
// manager (f_70000e19f0) - the game then fades out, loads the map and places the party. Request layout: +0 u16 area,
// +2 u16 sub-area (ma0201 = 2, 1: the game looks "ma%02d%02d" up in FLD_maplist), +0x10/14/18 x y z, +0x20 rotation
// (radians), +0x28 1.0f, +0x44 flags 0x100; the rest zero. The manager: f_700051daf0 reaches it through the script
// engine's current context (zero outside scripts); here through the scanned holder (vtable WARP_VTABLE) +0x58, as
// f_7000542870 does.
static unsigned g_warp_area, g_warp_sub;  // (the last jump's map: the battle step's jump next to an enemy stays on it)
static bool do_warp(Cpu *c, uint64_t frame, unsigned area, unsigned sub, float x, float y, float z, float deg) {
    g_warp_area = area, g_warp_sub = sub;
    Found f;
    found_get(&f);
    uint64_t hold = f.n[K_WARP] ? f.obj[K_WARP][0] : 0;
    uint64_t mgr = hold ? *(volatile uint64_t *)(uintptr_t)(hold + 0x58) : 0;
    if (!mgr) { LOG("[warp] frame %llu: no map jump manager found yet\n", (unsigned long long)frame); return false; }
    uint64_t req = (c->sp - 0x200) & ~15ull;  // (below the caller's frame, above call_guest's callee frames at sp - 0x400)
    uint8_t *r = (uint8_t *)(uintptr_t)req;
    memset(r, 0, 0x60);
    *(uint16_t *)r = (uint16_t)area;
    *(uint16_t *)(r + 2) = (uint16_t)sub;
    memcpy(r + 0x10, &x, 4), memcpy(r + 0x14, &y, 4), memcpy(r + 0x18, &z, 4);
    float rad = deg * 0.017453292f, one = 1.0f;
    memcpy(r + 0x20, &rad, 4), memcpy(r + 0x28, &one, 4);
    *(uint32_t *)(r + 0x44) = 0x100;
    LOG("[warp] frame %llu: map jump to ma%02u%02u at %.1f %.1f %.1f, %.0f deg\n", (unsigned long long)frame, area, sub, x, y, z, deg);
    call_guest(c, 0x70000e19f0ull, mgr, req);  // (queues the jump, as f_700051daf0 does)
    return true;
}

// [XCDE] T240 debugger: cutscene by name, as the scripts' "realtimeEventPlay" native (f_70005161d0, binding table at
// data 0xb61c18) starts it: a request object (0x950 bytes: +0 vtable [[0x7000b8c9a0]] + 0x10, +8 the 8 bytes at
// 0x70009cfd18, +0x10 the event name, +0x50 its length, +0x55 1, +0x60 1.0f, the rest zero) handed to
// f_70004f39e0(event manager [[0x7000b90f40]], request, 0) - not while f_7000503210(manager) says no event can start
// (the native's other check, f_700051e2b0, reads the script engine's context: zero outside scripts). Names from
// bdat_evt EVT_cs (vs01000000 ...), played on their own map.
// [XCDE] T240 debugger: cutscene by name the way the game's Event Theater plays one (menu code f_7000322ae0 at
// 0x7000323fb0): f_700032ae90(map jump manager, {name[0x80], u32 length at +0x80, u8 flag at +0x84, u32 at +0x88})
// queues a task on the map jump manager - the one the teleport uses (the scanned holder +0x58, as f_7000542870 reads
// it) - that loads the scene's map, places it and plays it once ready. The direct request (do_event) is dropped by
// the game when it isn't ready for it: scenes that "ended" after 1 s or never started from a teleport.
static bool do_theater(Cpu *c, uint64_t frame, const char *name) {
    Found f;
    found_get(&f);
    uint64_t hold = f.n[K_WARP] ? f.obj[K_WARP][0] : 0;
    uint64_t mgr = hold ? *(volatile uint64_t *)(uintptr_t)(hold + 0x58) : 0;
    if (!mgr) { LOG("[theater] frame %llu: no map jump manager found yet\n", (unsigned long long)frame); return false; }
    uint64_t req = (c->sp - 0x200) & ~15ull;
    uint8_t *r = (uint8_t *)(uintptr_t)req;
    memset(r, 0, 0x90);
    size_t n = strlen(name);
    if (n > 0x7f) n = 0x7f;
    memcpy(r, name, n);
    *(uint32_t *)(r + 0x80) = (uint32_t)n;
    uint64_t id = call_guest(c, 0x700032ae90ull, mgr, req);
    LOG("[theater] frame %llu: %s queued (task %llu)\n", (unsigned long long)frame, name, (unsigned long long)id);
    return true;
}

static bool do_event(Cpu *c, uint64_t frame, const char *name) {
    uint64_t mgr = *(volatile uint64_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)0x7000b90f40ull;
    bool busy = !mgr || (call_guest(c, 0x7000503210ull, mgr, 0) & 1);
    LOG("[event] frame %llu: %s%s\n", (unsigned long long)frame, name, busy ? " - busy now, skipped" : "");
    if (busy) return false;
    uint64_t req = (c->sp - 0x1000) & ~15ull;  // (0x950 bytes, below the caller; the callee's frames go below it)
    uint8_t *r = (uint8_t *)(uintptr_t)req;
    memset(r, 0, 0x950);
    *(uint64_t *)r = *(volatile uint64_t *)(uintptr_t)0x7000b8c9a0ull + 0x10;
    memcpy(r + 8, (const void *)(uintptr_t)0x70009cfd18ull, 8);
    size_t n = strlen(name);
    if (n > 63) n = 63;
    memcpy(r + 0x10, name, n);
    *(uint32_t *)(r + 0x50) = (uint32_t)n;
    r[0x55] = 1;
    float one = 1.0f;
    memcpy(r + 0x60, &one, 4);
    Cpu saved = *c;
    c->x[0] = mgr, c->x[1] = req, c->x[2] = 0;
    c->sp = (req - 0x400) & ~15ull;
    guest_call(c, 0x70004f39e0ull);
    *c = saved;
    return true;
}

// Fixed frames: XCDE_WARP=<frame>:<area>:<sub>[:<x>:<y>:<z>[:<deg>]],... and XCDE_EVENT=<frame>:<name>,...
static void debug_fixed(Cpu *c, uint64_t frame) {
    static struct { uint64_t at; float v[7]; } w[64];
    static struct { uint64_t at; char name[64]; } ev[256];
    static int nw = -1, ne;
    if (nw < 0) {
        nw = ne = 0;
        for (const char *p = getenv("XCDE_WARP"); p && *p && nw < 64;) {
            char *e;
            w[nw].at = strtoull(p, &e, 10);
            int k = 0;
            while (*e == ':' && k < 7) w[nw].v[k++] = strtof(e + 1, &e);
            nw++;
            g_warp_used = true;
            for (p = e; *p == ','; p++) {}
        }
        for (const char *p = getenv("XCDE_EVENT"); p && *p && ne < 256;) {
            char *e;
            ev[ne].at = strtoull(p, &e, 10);
            int n = 0;
            if (*e == ':') for (e++; *e && *e != ',' && n < 63; e++) ev[ne].name[n++] = *e;
            ev[ne].name[n] = 0;
            ne++;
            for (p = e; *p == ','; p++) {}
        }
    }
    for (int i = 0; i < nw; i++)
        if (w[i].at == frame) do_warp(c, frame, (unsigned)w[i].v[0], (unsigned)w[i].v[1], w[i].v[2], w[i].v[3], w[i].v[4], w[i].v[5]);
    for (int i = 0; i < ne; i++)
        if (ev[i].at == frame) do_event(c, frame, ev[i].name);
}

// [XCDE] T240 debugger: XCDE_TOUR=<file> - a sequence the game follows as it gets ready, one step per line:
//   warp <area> <sub> <x> <y> <z> <deg>   map jump, then 600 frames for the fade, load and fade-in
//   event <name>                          cutscene: waits for it to start (<= 300 frames) and to end (<= 18000)
//   look <frames>                         turns the player camera a full circle over that many frames
//   wait <frames>
//   battle <frames>                       fights what is near: R targets, A attacks, an art every 3 s
//   story <n>                             sets the story progress (story-only spawns: bosses)
//   # comment / label                     logged ([tour] lines name what the recording shows)
// Outside cutscenes and videos the tour presses A for 4 frames every 90: tutorial windows (a jump into a new area
// opens them) and conversations would otherwise hold the tour. A step that can't start now (no manager yet, an
// event already playing) is retried every 30 frames.
// XCDE_TOUR_FROM=<n>: start at line n (a long tour in parts); XCDE_TOUR_START=<frame>: the first step's frame (2400);
// XCDE_TOUR_EXIT=1: end the process when the tour is done.
// [XCDE] T240 debugger: the story progress (scenario flag) - u16 at +0x14a0 of the game data object the service
// getter f_7000592b80 returns (f_70000b4220 reads it so for the enemy spawn tables' S_FLG_MIN / MAX checks). 0: not found.
static uint64_t story_ptr(Cpu *c) {
    Found f;
    found_get(&f);
    uint64_t fo = found_one(&f, K_FIELD);
    if (!fo) return 0;
    uint64_t slot = ((c->sp - 0x100) & ~15ull);
    *(volatile uint64_t *)(uintptr_t)slot = fo + 0x20;
    uint64_t g = call_guest(c, 0x7000592b80ull, slot, 0);
    return g ? g + 0x14a0 : 0;
}

// [XCDE] T240 battle tour: the character nearest the leader that isn't in the party (entity handles 1..4095 resolved as
// party_probe does; enemies are character objects too), at least 6 units away. Returns false if none within 600.
static bool nearest_other(Cpu *c, float out[3]) {
    Found f;
    found_get(&f);
    uint64_t fo = found_one(&f, K_FIELD);
    uint64_t g = fo ? field_group(c, fo + 0x20) : 0;
    if (!g) return false;
    uint64_t vt = *(volatile uint64_t *)(uintptr_t)g;
    uint64_t n = (uint32_t)call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x18), g, 0);
    uint32_t party[8] = {0};
    for (uint64_t i = 0; i < n && i < 8; i++) {
        uint64_t e = call_guest(c, *(volatile uint64_t *)(uintptr_t)(vt + 0x40), g, i);
        party[i] = e ? *(volatile uint32_t *)(uintptr_t)e : 0;
    }
    float me[3] = {0}, best = 600.0f * 600.0f;
    bool have_me = false, got = false;
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t h = 1; h < 4096; h++) {
            bool mine = false;
            for (int i = 0; i < 8; i++) mine |= party[i] == h;
            if ((pass == 0) != (h == party[0])) continue;  // (pass 0: the leader's position; pass 1: the others)
            if (pass == 1 && mine) continue;
            uint64_t scratch = ((c->sp - 0x100) & ~15ull);
            memset((void *)(uintptr_t)scratch, 0, 0x20);
            call_guest3(c, 0x700049f8c0ull, scratch, fo + 0x20, h);
            uint64_t obj = *(volatile uint64_t *)(uintptr_t)scratch;
            if (!obj || *(volatile uint64_t *)(uintptr_t)obj != CHARA_OBJ_VTABLE) continue;
            uint64_t ent = call_guest(c, *(volatile uint64_t *)(uintptr_t)(CHARA_OBJ_VTABLE + 0x38), obj, 0);
            if (!ent) continue;
            const volatile float *p = (const volatile float *)(uintptr_t)(ent + 0x110);
            if (pass == 0) { me[0] = p[0], me[1] = p[1], me[2] = p[2], have_me = true; continue; }
            if (!have_me) return false;
            float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2], d = dx * dx + dy * dy + dz * dz;
            if (d > 36.0f && d < best) best = d, out[0] = p[0], out[1] = p[1], out[2] = p[2], got = true;
        }
    return got;
}

static void debug_tour(Cpu *c, uint64_t frame) {
    static char **line;
    static int nline = -1, cur;
    static uint64_t until, deadline;
    static int phase;  // event: 0 issue, 1 waiting for the start, 2 waiting for the end
    static float spin_step;
    static uint64_t spin_until;
    if (nline < 0) {
        nline = 0;
        char tour_env[1100];
        const char *path = xcde_utf8_getenv("XCDE_TOUR", tour_env, sizeof tour_env) ? tour_env : NULL;
        FILE *fp = path ? xcde_utf8_fopen(path, "r") : NULL;
        char buf[256];
        while (fp && fgets(buf, sizeof buf, fp)) {
            buf[strcspn(buf, "\r\n")] = 0;
            if (!buf[0]) continue;
            line = realloc(line, sizeof *line * (nline + 1));
            line[nline++] = strdup(buf);
        }
        if (fp) fclose(fp);
        if (nline) { g_warp_used = g_cam_used = true; LOG("[tour] %d steps from %s\n", nline, path); }
        if (getenv("XCDE_TOUR_FROM")) cur = atoi(getenv("XCDE_TOUR_FROM"));
        until = getenv("XCDE_TOUR_START") ? strtoull(getenv("XCDE_TOUR_START"), NULL, 10) : 2400;  // (after the route's save load)
    }
    {   // (research: XCDE_DUMP_EVMGR=<frame>,...: the event manager's first 0x4000 bytes to build/evmgr_<frame>.bin)
        static uint64_t df[8];
        static int nd = -1;
        if (nd < 0) { nd = 0; for (const char *p = getenv("XCDE_DUMP_EVMGR"); p && *p && nd < 8;) { df[nd++] = strtoull(p, (char **)&p, 10); while (*p == ',') p++; } }
        for (int i = 0; i < nd; i++)
            if (df[i] == frame) {
                uint64_t m = *(volatile uint64_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)0x7000b90f40ull;
                char path[128];
                snprintf(path, sizeof path, "build/evmgr_%llu.bin", (unsigned long long)frame);
                FILE *o = m ? fopen(path, "wb") : NULL;
                if (o) { fwrite(&m, 8, 1, o); fwrite((const void *)(uintptr_t)m, 1, 0x4000, o); fclose(o); }
            }
    }
    {   // (research: XCDE_DUMP_EVOBJ=<from>:<to> - each frame, the playing event objects (manager slots) 0x3000 bytes
        // each, appended to build/evobj.bin as {frame, present count, slot, pointer, bytes})
        static uint64_t f0, f1;
        static int on = -1;
        if (on < 0) on = getenv("XCDE_DUMP_EVOBJ") && sscanf(getenv("XCDE_DUMP_EVOBJ"), "%llu:%llu", (unsigned long long *)&f0, (unsigned long long *)&f1) == 2;
        if (on && frame >= f0 && frame <= f1) {
            extern uint64_t renderer_present_count(void);
            uint64_t m = *(volatile uint64_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)0x7000b90f40ull;
            static FILE *o;
            if (!o) o = fopen("build/evobj.bin", "wb");
            for (int k = 0; m && o && k < 4; k++) {
                uint64_t ev = *(volatile uint64_t *)(uintptr_t)(m + 0xd8 + k * 0x60), hdr[4] = {frame, renderer_present_count(), (uint64_t)k, ev};
                if (!ev) continue;
                fwrite(hdr, 8, 4, o);
                fwrite((const void *)(uintptr_t)ev, 1, 0x3000, o);
            }
            if (o) fflush(o);
        }
    }
    if (!nline) return;
    // an event or a video running (GitHub #17's detector, cutscene_playing: the framepace cutscene state, the event
    // manager's event slots from +0xd8 - +0x100 its state, 4 while it plays, found comparing the manager idle and
    // inside vs01040100 - and a video decoder alive (FMV events such as vs01000000 leave +0xd8 at 0); each signal
    // alone missed a scene (vs01050100 played after a long cutscene left +0xd8 at 0): any of them counts)
    uint64_t emgr = *(volatile uint64_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)0x7000b90f40ull;
    bool playing = cutscene_playing(frame);
    // (bit 0: A, every 1.5 s, also in cutscenes: their text boxes wait for it - vs01110100 and the field talk after a
    // landmark held both tours for an hour; A advances text, it doesn't skip a scene)
    g_tour_buttons = frame % 90 < 4 ? 1 : 0;
    if (spin_until > frame) {  // camera turn in progress (the game reads the yaw back each frame)
        Found f;
        found_get(&f);
        uint64_t cam = f.n[K_CAM] ? f.obj[K_CAM][0] : 0;
        if (cam) {
            volatile float *v = (volatile float *)(uintptr_t)(cam + 0x1f0);
            v[0] += spin_step, v[1] += spin_step;
        }
    }
    if (frame < until || cur >= nline) {
        static bool told;  // (>= until, once: a last step that sets no wait - a scene that never started - ended
                           // the tour with until in the past, and the run never exited)
        if (cur >= nline && frame >= until && !told) {
            told = true;
            LOG("[tour] done at frame %llu\n", (unsigned long long)frame);
            if (getenv("XCDE_TOUR_EXIT")) { fflush(stderr); plat_terminate(); }  // (XCDE_TOUR_EXIT=1: end the run)
        }
        return;
    }
    const char *l = line[cur];
    if (l[0] == '#') { LOG("[tour] frame %llu: %s\n", (unsigned long long)frame, l); cur++; return; }
    if (!strncmp(l, "warp ", 5)) {
        float v[7] = {0};
        sscanf(l + 5, "%f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
        static uint64_t wait_from;  // (a scene that doesn't end: after 60 s the jump goes anyway, logged)
        if (!wait_from) wait_from = frame;
        bool force = frame - wait_from > 3600;
        if (playing && force) LOG("[tour] frame %llu: still in a scene after 60 s, jumping anyway\n", (unsigned long long)frame);
        if ((playing && !force) || !do_warp(c, frame, (unsigned)v[0], (unsigned)v[1], v[2], v[3], v[4], v[5])) { until = frame + 30; return; }
        wait_from = 0;
        LOG("[tour] frame %llu: step %d %s\n", (unsigned long long)frame, cur, l);
        // (fade, load, fade-in; a jump inside the same map loads less: XCDE_TOUR_WARP_WAIT=<frames>, default 600)
        static int ww = -1;
        if (ww < 0) ww = getenv("XCDE_TOUR_WARP_WAIT") ? atoi(getenv("XCDE_TOUR_WARP_WAIT")) : 600;
        until = frame + (uint64_t)ww, cur++;
    } else if (!strncmp(l, "theaterq ", 9)) {  // "theaterq <name>": queue it as the theater does and go on (a teleport next)
        char qn[64] = {0};
        sscanf(l + 9, "%63s", qn);
        if (!do_theater(c, frame, qn)) { until = frame + 30; return; }
        LOG("[tour] frame %llu: step %d %s\n", (unsigned long long)frame, cur, l);
        until = frame + 30, cur++;
    } else if (!strncmp(l, "event ", 6) || !strncmp(l, "theater ", 8) || !strncmp(l, "await ", 6)) {
        // "theater <name> [<seconds>]": the same, queued as the Event Theater does (do_theater: no teleport needed);
        // "await <name> [<seconds>]": only the wait (a theaterq + teleport before it)
        bool theater = l[0] == 't', await_only = l[0] == 'a';
        // "event <name> [<seconds>]": the scene's own length (tour_gen.py: its header's frame count) sets how long
        // it may play (x1.2 + 30 s); one that ends before a quarter of it did not really play ("ended early")
        char ev_name[64] = {0};
        float ev_secs = 0;
        sscanf(l + (theater ? 8 : 6), "%63s %f", ev_name, &ev_secs);
        if (await_only && phase == 0) {
            LOG("[tour] frame %llu: step %d %s\n", (unsigned long long)frame, cur, l);
            phase = 1, deadline = frame + 1800;
            return;
        }
        static uint64_t ev_start;
        static int ev_quiet, ev_seen;
        static uint32_t ev_count0;
        if (phase == 0) {
            if (!(theater ? do_theater(c, frame, ev_name) : do_event(c, frame, ev_name))) { until = frame + 30; return; }
            LOG("[tour] frame %llu: step %d %s\n", (unsigned long long)frame, cur, l);
            // (a scene can take a while to show: the lab one, vs01110100, begins with a walk - XCDE_TOUR_EVENT_WAIT=<frames>)
            static int ew = -1;
            if (ew < 0) ew = getenv("XCDE_TOUR_EVENT_WAIT") ? atoi(getenv("XCDE_TOUR_EVENT_WAIT")) : 3600;  // (vs06060100 took 11 s)
            phase = 1, deadline = frame + (uint64_t)ew;
            ev_start = frame, ev_seen = 0, ev_quiet = 0;
            ev_count0 = emgr ? *(volatile uint32_t *)(uintptr_t)(emgr + 0x3050) : 0;
            // with its length known the scene gets all of it: the "playing" signals miss some scenes for a while
            // (vs01040100 played unseen - its end movie opened after the tour had called it "never started") and
            // blink between shots; it may end sooner only once seen, quiet for 3 s, and 80 % of its length past
            if (ev_secs > 0) phase = 2, deadline = frame + (uint64_t)(ev_secs * 69) + 2700;
        } else if (phase == 1) {
            if (playing) phase = 2, ev_start = frame, ev_seen = 1, deadline = frame + 18000;
            else if (frame >= deadline) { LOG("[tour] frame %llu: %s never started\n", (unsigned long long)frame, ev_name); phase = 0, cur++; }
        } else {
            // (also the event manager's count of scenes started, +0x3050: it goes up for the scenes the playing
            // signals miss - a zone's intro flyover, vs04010070)
            uint32_t cnt = emgr ? *(volatile uint32_t *)(uintptr_t)(emgr + 0x3050) : 0;
            if (cnt != ev_count0 && !ev_seen) {
                LOG("[tour] frame %llu: %s started (scene count %u -> %u)%c", (unsigned long long)frame, ev_name, ev_count0, cnt, 10);
                ev_seen = 1;
            }
            if (playing) ev_seen = 1, ev_quiet = 0;
            else ev_quiet++;
            float played = (float)(frame - ev_start) / 60.0f;
            bool over = ev_seen && ev_quiet >= 180 && (ev_secs <= 0 || played >= ev_secs * 0.8f);
            if (over || frame >= deadline) {
                LOG("[tour] frame %llu: %s %s after %.0f s of %.0f%s\n", (unsigned long long)frame, ev_name, over ? "ended" : "time up", played, ev_secs,
                    ev_seen ? "" : " (never seen playing)");
                phase = 0, cur++, until = frame + 90, ev_quiet = 0;
            }
        }
    } else if (!strncmp(l, "look ", 5)) {
        int n = atoi(l + 5);
        if (n < 1) n = 1;
        spin_step = 6.2831853f / n, spin_until = frame + n;
        LOG("[tour] frame %llu: step %d %s\n", (unsigned long long)frame, cur, l);
        until = frame + n, cur++;
    } else if (!strncmp(l, "battle ", 7)) {
        // "battle <frames>": fights whatever is near (the jump put the party at an enemy spawn): R targets, A attacks
        // (the A pulses above), an art every 3 s through the arts hotkeys (slots 1-8 in turn); time in battle logged
        static uint64_t b_end, b_in, b_from, b_next;
        static int b_slot, b_was, b_look;
        if (!b_end) {
            b_end = frame + (uint64_t)atoi(l + 7), b_in = 0, b_from = frame, b_slot = 0, b_was = 0;
            LOG("[tour] frame %llu: step %d %s\n", (unsigned long long)frame, cur, l);
            b_look = 1;
        }
        // next to the nearest other character (an enemy, usually): a jump within the map, 4 units off it; nobody yet
        // (spawns appear a while after a jump, some only at certain hours): looked for again every 5 s, 5 times
        if (b_look && (b_look == 1 || frame >= b_next)) {
            float e[3];
            if (nearest_other(c, e) && do_warp(c, frame, g_warp_area, g_warp_sub, e[0] + 4.0f, e[1] + 1.0f, e[2], 0)) {
                LOG("[tour] frame %llu: battle: jumping next to the character at %.0f %.0f %.0f\n", (unsigned long long)frame, e[0], e[1], e[2]);
                b_end = frame + (b_end - b_from) + 400, b_look = 0;  // (the whole fight after the jump's fade and load)
            } else if (b_look++ >= 6) {
                LOG("[tour] frame %llu: battle: nobody near\n", (unsigned long long)frame);
                b_look = 0;
            } else {
                b_next = frame + 300;
            }
        }
        Found f;
        found_get(&f);
        uint64_t hud = found_one(&f, K_HUD);
        int in = hud && *(volatile uint64_t *)(uintptr_t)(hud + 0x2c0) != 0;
        if (in != b_was) LOG("[tour] frame %llu: battle %s\n", (unsigned long long)frame, in ? "started" : "over"), b_was = in;
        b_in += in;
        // (R: the next target - also "in battle": the HUD's +0x2c0 is set in the field too, so it doesn't tell)
        if (frame % 90 >= 45 && frame % 90 < 49) g_tour_buttons |= 1ull << 7;
        if (in && frame % 180 == 0) party_art_request(1 + b_slot++ % 8);
        if (frame >= b_end) {
            LOG("[tour] frame %llu: battle step over: %.0f s of %.0f in battle\n", (unsigned long long)frame, b_in / 60.0, (frame - b_from) / 60.0);
            b_end = 0, cur++, until = frame + 60;
        }
    } else if (!strncmp(l, "story ", 6)) {  // "story <n>": set the story progress (spawns of that point of the story)
        uint64_t sp = story_ptr(c);
        if (!sp) { until = frame + 30; return; }
        uint16_t was = *(volatile uint16_t *)(uintptr_t)sp;
        *(volatile uint16_t *)(uintptr_t)sp = (uint16_t)atoi(l + 6);
        LOG("[tour] frame %llu: step %d %s (was %u)\n", (unsigned long long)frame, cur, l, was);
        cur++, until = frame + 30;
    } else if (!strncmp(l, "wait ", 5)) {
        until = frame + (uint64_t)atoi(l + 5), cur++;
    } else {
        LOG("[tour] unknown step: %s\n", l);
        cur++;
    }
}

// (research: XCDE_ENT_SCAN=<frame>,...: every entity handle 1..4095 resolved as party_probe does - object, vtable,
// and for character objects the position - to find the enemies near the player)
static void ent_scan(Cpu *c, uint64_t frame) {
    static uint64_t at[8];
    static int n = -1;
    if (n < 0) { n = 0; for (const char *p = getenv("XCDE_ENT_SCAN"); p && *p && n < 8;) { at[n++] = strtoull(p, (char **)&p, 10); while (*p == ',') p++; } }
    bool now = false;
    for (int i = 0; i < n; i++) now |= at[i] == frame;
    if (!now) return;
    Found f;
    found_get(&f);
    uint64_t fo = found_one(&f, K_FIELD);
    if (!fo) { LOG("[ents] f%llu: no field\n", (unsigned long long)frame); return; }
    int shown = 0;
    for (uint32_t h = 1; h < 4096; h++) {
        uint64_t scratch = ((c->sp - 0x100) & ~15ull);
        memset((void *)(uintptr_t)scratch, 0, 0x20);
        call_guest3(c, 0x700049f8c0ull, scratch, fo + 0x20, h);
        uint64_t obj = *(volatile uint64_t *)(uintptr_t)scratch;
        if (!obj) continue;
        uint64_t vt = *(volatile uint64_t *)(uintptr_t)obj;
        if (vt == CHARA_OBJ_VTABLE) {
            uint64_t ent = call_guest(c, *(volatile uint64_t *)(uintptr_t)(CHARA_OBJ_VTABLE + 0x38), obj, 0);
            const float *pos = ent ? (const float *)(uintptr_t)(ent + 0x110) : NULL;
            if (pos && shown++ < 200)
                LOG("[ents] f%llu h %#x chara obj %llx ent %llx pos %.1f %.1f %.1f\n", (unsigned long long)frame, h, (unsigned long long)obj,
                    (unsigned long long)ent, pos[0], pos[1], pos[2]);
        } else if (shown++ < 200) {
            LOG("[ents] f%llu h %#x obj %llx vtable %llx\n", (unsigned long long)frame, h, (unsigned long long)obj, (unsigned long long)vt);
        }
    }
    LOG("[ents] f%llu: %d objects\n", (unsigned long long)frame, shown);
}

#ifdef XCDE_GFX
static uint64_t party_subtitle_roster(Cpu *c) {
    uint64_t packed = 0;
    Found found;
    found_get(&found);
    uint64_t field = found_one(&found, K_FIELD);
    if (field && found_one(&found, K_HUD) && player_in_control(found_one(&found, K_PLAYER))) {
        uint64_t list = call_guest(c, PARTY_LIST_FN, field + 0x20, 0);
        if (list) {
            uint64_t count = LD64(list + 0x18);
            if (count <= 16) {
                for (unsigned i = 0; i < count && i < 3; ++i) {
                    uint16_t id = *(const uint16_t *)(uintptr_t)(list + 2 * i);
                    packed |= (uint64_t)id << (16 * i);
                }
            }
        }
    }
    return packed;
}

// The notification resource owns the factory, while each factory call creates
// an independent mnu003 layout. Each portrait owns a plate and an optional
// second copy of the one-line achievement widget.
typedef struct {
    uint64_t wrapper, layout, anchor, body, buffer;
    _Atomic(const char *) displayed;
    bool closing;
    uint64_t closing_frame;
    _Atomic(const char *) retired;
} SubtitlePane;

static SubtitlePane subtitle_panes[3][2];
static uint64_t subtitle_notice_owner;
static _Atomic unsigned subtitle_native_rows;
static uint64_t subtitle_notice_factory;
static uint64_t subtitle_notice_context;
static uint64_t subtitle_game_layout;


static uint64_t subtitle_native_call(Cpu *cpu, uint64_t function, uint64_t a, uint64_t b, uint64_t d) {
    cpu->x[0] = a;
    cpu->x[1] = b;
    cpu->x[2] = d;
    guest_call(cpu, function);
    return cpu->x[0];
}

static void subtitle_release_layout(Cpu *cpu, uint64_t layout) {
    // Same strong reference returned by the factory and released by the
    // notification owner at 700034cd88.
    uint32_t refs = LD32(layout + 0x18);
    if (!refs) return;
    ST32(layout + 0x18, refs - 1);
    if (refs == 1) {
        uint64_t drop = LD64(LD64(layout) + 8);
        subtitle_native_call(cpu, drop, layout, 0, 0);
    }
}

static void subtitle_release(Cpu *game) {
    Cpu cpu = *game;
    cpu.sp = (cpu.sp - 0x400) & ~15ull;
    for (unsigned i = 0; i < 6; ++i) {
        SubtitlePane *pane = &subtitle_panes[i / 2][i % 2];
        atomic_store(&pane->displayed, NULL);
        pane->closing = false;
        atomic_store(&pane->retired, NULL);
        if (!pane->layout) continue;
        subtitle_native_call(&cpu, 0x70001b4450ull, pane->wrapper + 0x10, 0, 0);
        subtitle_native_call(&cpu, 0x7000230140ull, pane->wrapper, 0, 0);
        subtitle_release_layout(&cpu, pane->layout);
        pane->layout = pane->anchor = pane->body = 0;
    }
    atomic_store(&subtitle_native_rows, 0);
    subtitle_notice_owner = subtitle_notice_factory = subtitle_notice_context = subtitle_game_layout = 0;
}

static void subtitle_notice_loaded(Cpu *cpu) {
    uint64_t owner = cpu->x[0];
    dispatch_lookup(0x700034cfb0ull)(cpu);
    if (!voice_subtitles_available()) return;
    uint64_t context = LD64(owner + 0x480);
    uint64_t factory = LD64(owner + 0x28);
    uint64_t layout = context ? LD64(context + 0x10) : 0;
    if (!layout || !factory) return;
    if (subtitle_notice_context == context && subtitle_game_layout == layout) return;
    if (subtitle_notice_owner) subtitle_release(cpu);
    subtitle_notice_owner = owner;
    subtitle_notice_factory = factory;
    subtitle_notice_context = context;
    subtitle_game_layout = layout;
}

static void subtitle_notice_destroy(Cpu *cpu, uint64_t original) {
    if (cpu->x[0] == subtitle_notice_owner) subtitle_release(cpu);
    dispatch_lookup(original)(cpu);
}

static void subtitle_notice_destructor(Cpu *cpu) { subtitle_notice_destroy(cpu, 0x700034cd60ull); }
static void subtitle_notice_delete(Cpu *cpu) { subtitle_notice_destroy(cpu, 0x700034ced0ull); }

__attribute__((constructor)) static void register_subtitle_notice(void) {
    hle_override(0x700034cfb0ull, subtitle_notice_loaded, "subtitle_notice_loaded");
    hle_override(0x700034cd60ull, subtitle_notice_destructor, "subtitle_notice_destructor");
    hle_override(0x700034ced0ull, subtitle_notice_delete, "subtitle_notice_delete");
}

RT_ON_RESET(native_subtitle_reset) {
    atomic_store(&subtitle_native_rows, 0);
    subtitle_notice_owner = subtitle_notice_factory = subtitle_notice_context = subtitle_game_layout = 0;
    for (unsigned i = 0; i < 6; ++i) {
        SubtitlePane *pane = &subtitle_panes[i / 2][i % 2];
        pane->wrapper = pane->layout = pane->anchor = pane->body = pane->buffer = 0;
        atomic_store(&pane->displayed, NULL);
        pane->closing = false;
        atomic_store(&pane->retired, NULL);
    }
}

static bool subtitle_pane_create(Cpu *cpu, SubtitlePane *pane) {
    if (!pane->wrapper) {
        pane->wrapper = (uintptr_t)hle_alloc(0x3b0);
        pane->buffer = (uintptr_t)hle_alloc(2048);
    }

    // x8 points to the factory's out parameter. The returned layout is
    // reference-counted and already registered with the native renderer.
    cpu->x[8] = pane->buffer;
    ST64(pane->buffer, 0);
    subtitle_native_call(cpu, 0x70001b7a30ull, subtitle_notice_factory, 0, 0);
    uint64_t layout = LD64(pane->buffer);
    if (!layout) return false;
    if (layout == subtitle_game_layout) {
        subtitle_release_layout(cpu, layout);
        return false;
    }

    memset((void *)(uintptr_t)pane->wrapper, 0, 0x3b0);
    subtitle_native_call(cpu, 0x700022fdb0ull, pane->wrapper, layout, LD64(subtitle_notice_context + 8));
    subtitle_native_call(cpu, 0x7000231720ull, pane->wrapper, 0, 0);
    subtitle_native_call(cpu, 0x70001b3b20ull, pane->wrapper + 0x20, 1, 0);

    const uint64_t native = subtitle_native_call(cpu, 0x7000579860ull, layout, 0, 0);
    memcpy((void *)(uintptr_t)pane->buffer, "up_mc", sizeof "up_mc");
    pane->anchor = subtitle_native_call(cpu, 0x700057aeb0ull, native, pane->buffer, 0);
    const uint32_t group = LD32(pane->wrapper + 0x18);
    const uint64_t body = subtitle_native_call(cpu, 0x700057a830ull, native, group, 0x70009b6f17ull);
    pane->body = body ? LD64(body + 0x38) : 0;
    if (!pane->anchor || !pane->body) {
        subtitle_native_call(cpu, 0x7000230140ull, pane->wrapper, 0, 0);
        subtitle_release_layout(cpu, layout);
        return false;
    }
    subtitle_native_call(cpu, 0x70001b44a0ull, pane->wrapper + 0x10,
                         0x70009b7219ull, 0); // up_mc/rect_text_Category_mc
    pane->layout = layout;
    return true;
}

static const char *subtitle_party_name(unsigned id) {
    // BTL_pclist_ms. Several story slots share a character name.
    static const char *const names[] = {
        "", "Shulk", "Reyn", "Fiora", "Dunban", "Sharla", "Riki", "Melia",
        "Fiora", "Dickson", "Mumkhar", "Alvis", "Dunban", "Dunban", "Kino", "Nene",
        "Wunwun", "Tutu", "DryDry", "Fofora", "Faifa", "Hekasa", "Setset", "Tei-Tei",
        "Nonona", "Dekadeka", "Evelen", "Tentoo"
    };
    return id < sizeof(names) / sizeof(*names) ? names[id] : "";
}

extern unsigned subtitle_glyph_advance(uint32_t code);

static bool subtitle_east_asian(uint32_t code) {
    return (code >= 0x3000 && code <= 0x9fff) ||
           (code >= 0xff00 && code <= 0xffef);
}

static bool subtitle_closing_punctuation(uint32_t code) {
    return code == 0x3001 || code == 0x3002 || code == 0x300d || code == 0x300f ||
           code == 0xff01 || code == 0xff09 || code == 0xff0c || code == 0xff1a || code == 0xff1f;
}

static float subtitle_wrap(char *text, size_t capacity, char **second) {
    // At native size the notification's text area fits about 450 font units beside the round portrait.
    const unsigned limit = 450;
    unsigned width = 0;
    for (const char *p = text; *p;)
        width += subtitle_glyph_advance(SDL_StepUTF8(&p, NULL));
    *second = NULL;
    if (width <= limit) return 1.f;

    unsigned left = 0, longest = width, punctuation_width = width;
    char *split = NULL, *punctuation_split = NULL;
    uint32_t previous = 0;
    for (const char *p = text; *p;) {
        const char *start = p;
        const uint32_t code = SDL_StepUTF8(&p, NULL);
        const unsigned advance = subtitle_glyph_advance(code);
        const bool space = code == ' ' && *p;
        const bool east_asian_break = subtitle_east_asian(previous) && subtitle_east_asian(code) &&
            !subtitle_closing_punctuation(code) && previous != 0x300c && previous != 0x300e && previous != 0xff08;
        if (start != text && (space || east_asian_break)) {
            const unsigned right = width - left - (space ? advance : 0);
            const unsigned candidate = left > right ? left : right;
            if (east_asian_break && subtitle_closing_punctuation(previous) && candidate < punctuation_width) {
                punctuation_width = candidate;
                punctuation_split = (char *)start;
            }
            if (candidate < longest) {
                longest = candidate;
                split = (char *)start;
            }
        }
        left += advance;
        previous = code;
    }
    if (punctuation_split && punctuation_width <= limit && punctuation_width <= longest + longest / 10) {
        split = punctuation_split;
        longest = punctuation_width;
    }
    if (split) {
        if (*split != ' ') {
            if (strlen(text) + 1 >= capacity) return (float)limit / width;
            memmove(split + 1, split, strlen(split) + 1);
        }
        *split = '\0';
        *second = split + 1;
    }
    return longest > limit ? (float)limit / longest : 1.f;
}

static void subtitle_copy_text(const char *caption, char *text, size_t capacity) {
    snprintf(text, capacity, "%s", caption);
    // Square brackets are layout markup. Show caption cues as text.
    for (char *p = text; *p; ++p) {
        if (*p == '[') *p = '(';
        if (*p == ']') *p = ')';
    }
}

float party_subtitle_format(const char *caption, char *text, size_t capacity) {
    subtitle_copy_text(caption, text, capacity);
    char *second;
    const float scale = subtitle_wrap(text, capacity, &second);
    if (second) second[-1] = '\n';
    return scale;
}

static void subtitle_pane_xy(Cpu *cpu, uint64_t function, uint64_t pane, float x, float y) {
    memcpy(&cpu->v[0], &x, sizeof x);
    memcpy(&cpu->v[1], &y, sizeof y);
    subtitle_native_call(cpu, function, pane, 0, 0);
}

static void subtitle_draw_line(Cpu *cpu, SubtitlePane *pane, uint64_t text,
                               float scale, float x, float y, float body_x, float body_y) {
    subtitle_native_call(cpu, 0x70001b3b90ull, pane->wrapper + 0x20, 0x70009afd47ull, 0); // wait
    subtitle_native_call(cpu, 0x70001b4570ull, pane->wrapper + 0x10,
                         0x70009b6f17ull, text); // achievement body pane
    subtitle_pane_xy(cpu, 0x700074e7b0ull, pane->body, scale, scale);
    subtitle_pane_xy(cpu, 0x700074e6a0ull, pane->body, body_x, body_y);
    subtitle_pane_xy(cpu, 0x700074e6a0ull, pane->anchor, x, y);
    subtitle_native_call(cpu, 0x70001b4450ull, pane->wrapper + 0x10, 1, 0);
}

static _Atomic(uint64_t) subtitle_roster;

int party_subtitle_speaker_slot(const char *caption) {
    const uint64_t roster = atomic_load(&subtitle_roster);
    for (unsigned slot = 0; slot < VOICE_SUBTITLE_PARTY_ROWS; ++slot) {
        const char *name = subtitle_party_name((roster >> (16 * slot)) & 0xffffu);
        const size_t len = strlen(name);
        if (len && !SDL_strncasecmp(caption, name, len) && !strncmp(caption + len, ": ", 2))
            return (int)slot;
    }
    return -1;
}

static void subtitle_native_tick(Cpu *game, uint64_t roster, uint64_t frame) {
    atomic_store(&subtitle_roster, roster);
    if (!subtitle_notice_owner) return;
    const char *captions[VOICE_SUBTITLE_ROWS];
    float opacity[VOICE_SUBTITLE_ROWS];
    const int count = roster ? voice_subtitles_active(captions, opacity) : 0;
    Cpu cpu = *game;
    cpu.sp = (cpu.sp - 0x400) & ~15ull;
    bool claimed[VOICE_SUBTITLE_ROWS] = {false};
    unsigned native_rows = 0;
    for (unsigned slot = 0; slot < VOICE_SUBTITLE_PARTY_ROWS; ++slot) {
        SubtitlePane *pane = &subtitle_panes[slot][0];
        SubtitlePane *lower = &subtitle_panes[slot][1];
        const char *name = subtitle_party_name((roster >> (16 * slot)) & 0xffffu);
        const size_t len = strlen(name);
        if (len) native_rows |= 1u << slot;
        const char *active = NULL;
        float alpha = 0.f;
        for (int i = 0; len && i < count; ++i) {
            if (!claimed[i] && (captions[i] != atomic_load(&pane->retired) || opacity[i] >= 1.f) &&
                SDL_strncasecmp(captions[i], name, len) == 0 &&
                !strncmp(captions[i] + len, ": ", 2)) {
                claimed[i] = true;
                active = captions[i];
                alpha = opacity[i];
                break;
            }
        }
        const char *displayed = atomic_load(&pane->displayed);
        if (active == displayed && (!active || alpha >= 1.f)) continue;
        if (displayed && (!active || active == displayed) && party_subtitle_speaker_slot(displayed) == (int)slot) {
            if (!pane->closing) {
                // Same "out" animation as the base notification timeout.
                subtitle_native_call(&cpu, 0x70001b3b90ull, pane->wrapper + 0x20, 0x70009b18a8ull, 0);
                if (lower->layout)
                    subtitle_native_call(&cpu, 0x70001b3b90ull, lower->wrapper + 0x20, 0x70009b18a8ull, 0);
                pane->closing_frame = frame;
                pane->closing = true;
                continue;
            }

            // The native animation updater clears the closing clip when done.
            subtitle_native_call(&cpu, 0x70001b39a0ull, pane->wrapper + 0x20, 0, 0);
            if (lower->layout)
                subtitle_native_call(&cpu, 0x70001b39a0ull, lower->wrapper + 0x20, 0, 0);
            if (LD32(pane->wrapper + 0x44) != UINT32_MAX && frame - pane->closing_frame < 90)
                continue;
            atomic_store(&pane->retired, displayed);
            active = NULL;
        }
        if (active && (pane->layout || subtitle_pane_create(&cpu, pane))) {
            char *text = (char *)(uintptr_t)pane->buffer;
            subtitle_copy_text(active + len + 2, text, 2048);
            char *second;
            const float scale = subtitle_wrap(text, 2048, &second);
            const bool wrapped = second && (lower->layout || subtitle_pane_create(&cpu, lower));
            if (!second || wrapped) {
                const float y = -246.f + 116.f * slot;
                const float anchor_x = -730.f;
                const float center_adjust = wrapped ? 5.f * (scale - 0.6f) : 0.f;
                subtitle_draw_line(&cpu, pane, pane->buffer, scale, anchor_x, y, 0.f,
                                   wrapped ? -24.f - center_adjust : -10.f);
                if (wrapped) {
                    // Tag the second plate vertically so the renderer can
                    // discard it without changing either text box's width.
                    subtitle_draw_line(&cpu, lower, (uintptr_t)second, scale,
                                       anchor_x, y + VOICE_SUBTITLE_SECOND_PANE_Y, 0.f,
                                       5.f - center_adjust - VOICE_SUBTITLE_SECOND_PANE_Y / (0.660f * scale));
                    // Use the wider row's native fit bounds for both strings.
                    // The guest derives its draw scale from these horizontal
                    // bounds at 0x700075ed78 and 0x700075ee5c.
                    const uint16_t left = LD16(pane->body + 0x2d2);
                    const uint16_t right = LD16(pane->body + 0x2d6);
                    const uint16_t lower_left = LD16(lower->body + 0x2d2);
                    const uint16_t lower_right = LD16(lower->body + 0x2d6);
                    const bool upper_wider = right >= lower_right;
                    ST16(pane->body + 0x2d2, upper_wider ? left : lower_left);
                    ST16(lower->body + 0x2d2, upper_wider ? left : lower_left);
                    // The native renderer fits this width into the card. Use
                    // a slightly smaller fit width to enlarge both rows together.
                    const unsigned fit_right = ((upper_wider ? right : lower_right) * 100u + 52u) / 104u;
                    ST16(pane->body + 0x2d6, fit_right);
                    ST16(lower->body + 0x2d6, fit_right);
                } else if (lower->layout) {
                    subtitle_native_call(&cpu, 0x70001b4450ull, lower->wrapper + 0x10, 0, 0);
                }
                pane->closing = false;
                atomic_store(&pane->retired, NULL);
                atomic_store(&pane->displayed, active);
                continue;
            }
        }
        if (active) native_rows &= ~(1u << slot);
        if (pane->layout) subtitle_native_call(&cpu, 0x70001b4450ull, pane->wrapper + 0x10, 0, 0);
        if (lower->layout) subtitle_native_call(&cpu, 0x70001b4450ull, lower->wrapper + 0x10, 0, 0);
        atomic_store(&pane->displayed, NULL);
        pane->closing = false;
    }
    atomic_store(&subtitle_native_rows, native_rows);
}

bool party_subtitle_native_managed(const char *caption) {
    const int slot = party_subtitle_speaker_slot(caption);
    return slot >= 0 && (atomic_load(&subtitle_native_rows) & (1u << slot));
}

bool party_subtitle_native_active(void) {
    for (unsigned slot = 0; slot < VOICE_SUBTITLE_PARTY_ROWS; ++slot)
        if (atomic_load(&subtitle_panes[slot][0].displayed)) return true;
    return false;
}

const char *party_subtitle_row(unsigned row) {
    return row < VOICE_SUBTITLE_PARTY_ROWS ? atomic_load(&subtitle_panes[row][0].displayed) : NULL;
}

bool party_subtitle_retired(const char *caption) {
    for (unsigned slot = 0; slot < VOICE_SUBTITLE_PARTY_ROWS; ++slot)
        if (atomic_load(&subtitle_panes[slot][0].retired) == caption) return true;
    return false;
}

#endif

void party_game_tick(Cpu *c, uint64_t frame) {
    camera_follow_jump(c, frame);
    ent_scan(c, frame);
    debug_fixed(c, frame);
    debug_tour(c, frame);
    run_speed_leader(c);
    extern bool g_party_switch;
    static int subtitles = -1;
    if (subtitles < 0) subtitles = voice_subtitles_available();
    static uint64_t at[16];
    static int nat = -1;
    if (nat < 0) {
        nat = 0;
        for (const char *p = getenv("XCDE_PARTY_SWITCH_AT"); p && *p && nat < 16;) {
            at[nat++] = strtoull(p, (char **)&p, 10);
            while (*p == ',') p++;
        }
    }
#ifdef _WIN32
    static bool scanner;
    if (!scanner && (g_party_switch || subtitles || nat || g_art_used || g_cam_used || g_warp_used || run_scale() > 1.0f ||
                     xcde_dpad_action_is_party_switch(g_settings.dpad_left_action) ||
                     xcde_dpad_action_is_party_switch(g_settings.dpad_right_action))) {  // (only with an option on: no thread, no scans otherwise)
        scanner = true;
        HANDLE t = CreateThread(NULL, 0, party_scanner, NULL, 0, NULL);
        if (t) { SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(t); }
    }
#else
    static bool scanner;
    if (!scanner && (g_party_switch || subtitles || nat || g_art_used || g_cam_used || g_warp_used || run_scale() > 1.0f ||
                     xcde_dpad_action_is_party_switch(g_settings.dpad_left_action) ||
                     xcde_dpad_action_is_party_switch(g_settings.dpad_right_action))) {
        scanner = true;
        pthread_t t;
        if (!pthread_create(&t, NULL, party_scanner, NULL)) pthread_detach(t);
    }
#endif
    static uint64_t subtitle_frame = UINT64_MAX;
    if (subtitles && subtitle_frame != frame) {
        subtitle_frame = frame;
#ifdef XCDE_GFX
        subtitle_native_tick(c, party_subtitle_roster(c), frame);
#endif
    }
#ifdef XCDE_GFX
    textswap_tick(c, frame);  // [XCDE] live text swap replays on toggle (guest thread)
#endif
    for (int i = 0; i < nat; i++) if (at[i] == frame) { at[i] = 0; g_switch_req = 1; }
    static int probe = -1;  // (tests: XCDE_PARTY_PROBE=<n>: the deployed members' positions every n frames)
    if (probe < 0) probe = getenv("XCDE_PARTY_PROBE") ? atoi(getenv("XCDE_PARTY_PROBE")) : 0;
    if (probe && frame % (uint64_t)probe == 0) party_probe(c, frame);
    static uint64_t art_at[8], art_v[8];  // (tests: XCDE_ART_AT=<frame>:<slot>,...: an arts hotkey pressed then)
    static int nart = -1;
    if (nart < 0) {
        nart = 0;
        for (const char *p = getenv("XCDE_ART_AT"); p && *p && nart < 8;) {
            art_at[nart] = strtoull(p, (char **)&p, 10);
            art_v[nart++] = *p == ':' ? strtoull(p + 1, (char **)&p, 10) : 0;
            while (*p == ',') p++;
        }
    }
    for (int i = 0; i < nart; i++) if (art_at[i] == frame) { art_at[i] = 0; party_art_request((int)art_v[i]); }
    art_macro(frame);
    mouse_camera(frame);
    int step = g_switch_req;
    if (!step) return;
    g_switch_req = 0;
    if (!switch_leader(c, step, frame)) g_switch_req = step;  // (a scene holds it: retry on a later frame)
}
