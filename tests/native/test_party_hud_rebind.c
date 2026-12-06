// [XCDE] GitHub #371: regression test for battle HUD character rebind on party switch.
// clang -D_GNU_SOURCE -ffunction-sections -fdata-sections -Wl,--gc-sections \
//   tests/native/test_party_hud_rebind.c -lpthread -lm -o /tmp/test-party-hud-rebind
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../runtime/hle/party.c"

void rt_logf(const char *fmt, ...) { (void)fmt; }

Settings g_settings;
uint64_t plat_now_ns(void) { return 1000000000ull; }
bool diag_deterministic(void) { return false; }
uint64_t diag_now_ns(void) { return 1000000000ull; }

typedef struct {
    uint64_t fn;
    uint64_t x0, x1, x2, x3;
} GuestCallRec;

static GuestCallRec g_calls[8];
static int g_ncalls;

void guest_call(Cpu *c, uint64_t fn) {
    assert(g_ncalls < 8);
    g_calls[g_ncalls++] = (GuestCallRec){fn, c->x[0], c->x[1], c->x[2], c->x[3]};
    if (fn == HUD_SET_CHAR_FN) {
        // Mirror f_700054fca0(sub, handle, delay_anim=0, restore_monado=0).
        uint64_t sub = c->x[0];
        *(uint32_t *)(uintptr_t)(sub + 0x10) = (uint32_t)c->x[1];
        *(uint32_t *)(uintptr_t)(sub + 0x38) = 0;
        *(uint64_t *)(uintptr_t)(sub + 0x20) = 0;
        uint32_t flags = *(uint32_t *)(uintptr_t)(sub + 0x70);
        flags = (flags & ~0x10u) | 1u;
        *(uint32_t *)(uintptr_t)(sub + 0x70) = flags;
    } else if (fn == HUD_SET_MODE_FN) {
        // Mirror f_700054fa20(sub, mode, force).
        uint64_t sub = c->x[0];
        uint32_t cur = *(uint32_t *)(uintptr_t)(sub + 0x08);
        if (cur != (uint32_t)c->x[1] || (c->x[2] & 1)) {
            *(uint32_t *)(uintptr_t)(sub + 0x70) |= 2u;
            *(uint32_t *)(uintptr_t)(sub + 0x08) = (uint32_t)c->x[1];
        }
    }
    c->x[0] = 0xdeadbeefull;
}

int main(void) {
    uint8_t hud_mem[0x400];
    uint64_t hud = (uint64_t)(uintptr_t)hud_mem;
    uint64_t sub = hud + 0x2c0;
    Cpu cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = 0x723ffffb00ull;
    cpu.x[0] = 0x1111;
    cpu.x[1] = 0x2222;
    cpu.x[2] = 0x3333;
    cpu.x[3] = 0x4444;

    // 1. Normal battle (mode 1): swapping away from Melia clears her invoker (+0x2e0), zeroes delay (+0x2f8),
    //    sets bit 0 (full character rebind) and bit 1 (palette rebuild), and updates handle (+0x2d0).
    memset(hud_mem, 0, sizeof hud_mem);
    *(uint32_t *)(uintptr_t)(sub + 0x08) = 1;
    *(uint32_t *)(uintptr_t)(sub + 0x10) = 0x48;                  // Melia handle
    *(uint64_t *)(uintptr_t)(sub + 0x20) = 0x7000551e50ull;       // active invoker
    *(uint64_t *)(uintptr_t)(sub + 0x28) = 0x70005506b0ull;       // Melia updater
    *(uint32_t *)(uintptr_t)(sub + 0x38) = 0x3e4ccccdu;           // stale 0.2f delay
    *(uint32_t *)(uintptr_t)(sub + 0x70) = 0x14u;                 // bit 2 (active) + bit 4

    g_ncalls = 0;
    rebind_battle_hud(&cpu, hud, 0x44);

    assert(g_ncalls == 2);
    assert(g_calls[0].fn == HUD_SET_CHAR_FN && g_calls[0].x0 == sub && g_calls[0].x1 == 0x44 && g_calls[0].x2 == 0 && g_calls[0].x3 == 0);
    assert(g_calls[1].fn == HUD_SET_MODE_FN && g_calls[1].x0 == sub && g_calls[1].x1 == 1 && g_calls[1].x2 == 1);
    assert(*(uint32_t *)(uintptr_t)(sub + 0x10) == 0x44);
    assert(*(uint64_t *)(uintptr_t)(sub + 0x20) == 0);
    assert(*(uint32_t *)(uintptr_t)(sub + 0x38) == 0);
    assert((*(uint32_t *)(uintptr_t)(sub + 0x70) & 0x17u) == 0x07u); // bits 0, 1, 2 set; bit 4 cleared
    assert(*(uint32_t *)(uintptr_t)(sub + 0x08) == 1);
    // Caller CPU registers are restored.
    assert(cpu.sp == 0x723ffffb00ull && cpu.x[0] == 0x1111 && cpu.x[1] == 0x2222 && cpu.x[2] == 0x3333 && cpu.x[3] == 0x4444);

    // 2. Shulk's Monado Arts sub-palette open (mode 2): drops back to normal battle palette (mode 1).
    memset(hud_mem, 0, sizeof hud_mem);
    *(uint32_t *)(uintptr_t)(sub + 0x08) = 2;
    g_ncalls = 0;
    rebind_battle_hud(&cpu, hud, 0x46);
    assert(g_ncalls == 2);
    assert(g_calls[1].fn == HUD_SET_MODE_FN && g_calls[1].x1 == 1 && g_calls[1].x2 == 1);
    assert(*(uint32_t *)(uintptr_t)(sub + 0x08) == 1);

    // 3. Chain Attack / special mode (mode 3) and sheathed mode (mode 0) are preserved.
    for (uint32_t m = 0; m <= 3; m += 3) {
        memset(hud_mem, 0, sizeof hud_mem);
        *(uint32_t *)(uintptr_t)(sub + 0x08) = m;
        g_ncalls = 0;
        rebind_battle_hud(&cpu, hud, 0x48);
        assert(g_ncalls == 2);
        assert(g_calls[1].fn == HUD_SET_MODE_FN && g_calls[1].x1 == m && g_calls[1].x2 == 1);
        assert(*(uint32_t *)(uintptr_t)(sub + 0x08) == m);
    }

    puts("test_party_hud_rebind: OK");
    return 0;
}
