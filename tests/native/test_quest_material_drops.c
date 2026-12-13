// Exercise the real CMP adapter against a small guest-memory fixture.
#ifndef _WIN32
#define _GNU_SOURCE
#include <sys/mman.h>
#else
#include <windows.h>
#endif
#include <assert.h>
#include <stdlib.h>
#include "../../runtime/hle/cheats_rewards.h"
#include "../../runtime/cheats_options.h"
#include "../../runtime/rt.h"

#define AREA 0x7100000000ull
#define SAVE AREA
#define ROOT (AREA + 0x1b8000)
#define DROPS (ROOT + 0x100)
#define INDEX (ROOT + 0x200)
#define QUESTS (ROOT + 0x300)
#define SP (AREA + 0x1bf000)
#define SIZE 0x1c0000

static XcdeCheats options;
static uint64_t item_getter;
static unsigned queries;
static bool needed, empty_slot;
static unsigned material_limit = 2;

XcdeCheats xcde_cheats_snapshot(void) { return options; }
bool xcde_auto_loot_enabled(void) { return options.auto_loot_enemy_drops; }
bool xcde_suppress_loot_popup_enabled(void) { return options.suppress_loot_notifications; }
bool xcde_overflow_stash_enabled(void) { return options.overflow_inventory_stash; }
void rt_logf(const char *fmt, ...) { (void)fmt; }
void rt_fatal_trace(void) { abort(); }

void guest_call(Cpu *c, uint64_t addr) {
    ++queries;
    if (addr == item_getter) {
        assert(c->x[0] == DROPS && c->x[1] == 29);
        c->x[0] = empty_slot ? 0 : 2168;
    } else {
        assert(addr == 0x70000ffd20ull && c->x[1] == 2168);
        const uint64_t ctx = LD64(c->x[0] + 8);
        assert(LD64(ctx + 8) == ROOT && LD64(ctx + 0xb8) == INDEX && LD64(ctx + 0xc0) == QUESTS);
        c->x[0] = needed;
    }
    c->x[8] = c->pc = addr; c->v[0] = addr;
}

static void check(unsigned slot, unsigned roll, unsigned rate, bool skipped, bool success, unsigned calls) {
    Cpu c = {.sp = SP, .pc = 0x640};
    c.x[25] = skipped;
    c.x[30] = slot == 1 ? 0x70000c87f0ull : 0x70000c88e8ull;
    c.x[slot == 1 ? 23 : 22] = roll;
    c.x[0] = rate;
    if (slot == 1) c.x[22] = material_limit;
    c.x[19] = SAVE + 0x41c0;
    c.x[20] = 29;
    c.x[21] = DROPS;
    subs32(&c, roll, rate);
    const Cpu prior = c;
    item_getter = slot == 1 ? 0x70000cd410ull : 0x70000cd4c0ull;
    queries = 0;
    xcde_cheats_quest_material_roll(&c);
    assert(!FLAG_C(&c) == success && queries == calls);
    if (slot == 1 && roll >= rate && !skipped && success) {
        // Cute Brog's slot 2 (2157 at 70%) is forced when slot 1's native roll
        // misses. A boosted slot 1 must not make a roll of 90 lose slot 2.
        assert(material_limit >= 2);
        assert(c.x[25] == 1);
        Cpu second = c;
        second.x[22] = 90;
        second.x[0] = 70;
        second.x[30] = 0x70000c88e8ull;
        subs32(&second, 90, 70);
        xcde_cheats_quest_material_roll(&second);
        assert(!(FLAG_C(&second) && !(second.x[25] & 1)));
        assert(queries == calls);
        c.x[25] = prior.x[25];
    }
    c.nzcv = prior.nzcv;
    assert(!memcmp(&c, &prior, sizeof c));
    assert(LD64(SP - 8) == UINT64_MAX);
}

int main(void) {
    void *base = (void *)(uintptr_t)AREA;
#ifdef _WIN32
    assert(VirtualAlloc(base, SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == base);
#else
    assert(mmap(base, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == base);
#endif
    ST64(SP + 8, ROOT);
    ST64(SP + 72, 0x70000c959cull);
    ST64(SP - 8, UINT64_MAX);
    ST64(SAVE + 0x1b0640 + 0xfd0 + 8 * 0x175, DROPS);
    ST64(SAVE + 0x1b2440, INDEX); // qst_itemlist, native slot 0x1c6
    ST64(SAVE + 0x1b2448, QUESTS); // qst_itemlistQst, native slot 0x1c7
    needed = true;
    options.percent[XCDE_CHEAT_QUEST_MATERIAL_DROPS] = 200;
    check(1, 30, 25, false, false, 0); // disabled
    options.cheats_enabled = true;  // [XCDE] master switch: the individual cheat only acts with it on
    options.enabled[XCDE_CHEAT_QUEST_MATERIAL_DROPS] = true;
    check(1, 24, 25, false, true, 0); // native success
    check(1, 30, 25, false, true, 2);
    material_limit = 1;
    check(1, 30, 25, false, false, 0); // don't displace the guaranteed fallback
    material_limit = 2;
    check(2, 49, 25, false, true, 2);
    check(2, 50, 25, false, false, 0); // strict roll < rate
    check(1, 30, 25, true, false, 0); // native skip/override
    check(1, 0, 0, false, false, 0);
    check(1, 99, 100, false, true, 0);
    needed = false;
    check(2, 30, 25, false, false, 2);
    needed = true;
    empty_slot = true;
    check(1, 30, 25, false, false, 1);
    empty_slot = false;
    options.percent[XCDE_CHEAT_QUEST_MATERIAL_DROPS] = 500;
    check(1, 99, 25, false, true, 2);
    check(1, 100, 25, false, false, 0); // saturation
    ST64(SAVE + 0x1b2448, 0);
    check(1, 30, 25, false, false, 0); // quest tables not yet initialized
    ST64(SAVE + 0x1b2448, QUESTS);
    ST64(SP + 72, 0x70000c98b0ull);
    check(1, 30, 25, false, false, 0); // non-chest call site
    options.cheats_enabled = false;  // [XCDE] master switch off: native roll even at 500% with the cheat on
    check(1, 30, 25, false, false, 0);
    return 0;
}
