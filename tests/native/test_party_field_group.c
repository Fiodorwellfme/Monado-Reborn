// [XCDE] GitHub #378: regression test for field_group() / found_one(K_FIELD) pointer-chain guards.
// clang -D_GNU_SOURCE -ffunction-sections -fdata-sections -Wl,--gc-sections \
//   tests/native/test_party_field_group.c -lpthread -lm -o /tmp/test-party-field-group
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t g_test_idx_slot;
static bool test_ptr_ok(uint64_t addr, uint64_t size, uint64_t align) {
    (void)size;
    return addr != 0 && (addr & (align - 1)) == 0 && addr >= 0x10000ull;
}
#define PARTY_FIELD_GROUP_IDX_PTR ((uint64_t)(uintptr_t)&g_test_idx_slot)
#define PARTY_GUEST_PTR_OK(addr, size) test_ptr_ok((addr), (size), 8)
#define PARTY_GUEST_PTR_OK_ALIGN(addr, size, align) test_ptr_ok((addr), (size), (align))

#include "../../runtime/hle/party.c"

void rt_logf(const char *fmt, ...) { (void)fmt; }

Settings g_settings;
uint64_t plat_now_ns(void) { return 1000000000ull; }
bool diag_deterministic(void) { return false; }
uint64_t diag_now_ns(void) { return 1000000000ull; }

static int g_calls;
static uint64_t g_holder_ret;

void guest_call(Cpu *c, uint64_t fn) {
    assert(fn == 0x7000593120ull);
    g_calls++;
    c->x[0] = g_holder_ret;
}

int main(void) {
    static uint8_t stack_buf[0x1000];
    static uint8_t fo_bad[0x40];
    static uint8_t fo_good[0x40];
    static uint8_t p1_buf[0x700];
    static uint8_t mgr_buf[0xe00];
    static uint64_t arr_buf[4];
    static uint8_t holder_buf[0x80];
    static uint8_t group_buf[0x800];
    static int32_t idx_val;

    Cpu cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = (uint64_t)(uintptr_t)(stack_buf + sizeof(stack_buf) - 0x40);

    // 1. Half-initialized FIELD_VTABLE object (fo + 0x20 == NULL): must not call f_7000593120.
    memset(fo_bad, 0, sizeof fo_bad);
    *(uint64_t *)fo_bad = FIELD_VTABLE;
    g_calls = 0;
    assert(field_group(&cpu, (uint64_t)(uintptr_t)(fo_bad + 0x20)) == 0);
    assert(g_calls == 0);

    // 2. Non-null p1, but p1 + 0x680 (mgr) is NULL.
    memset(fo_good, 0, sizeof fo_good);
    memset(p1_buf, 0, sizeof p1_buf);
    *(uint64_t *)fo_good = FIELD_VTABLE;
    *(uint64_t *)(fo_good + 0x20) = (uint64_t)(uintptr_t)p1_buf;
    assert(field_group(&cpu, (uint64_t)(uintptr_t)(fo_good + 0x20)) == 0);
    assert(g_calls == 0);

    // 3. Non-null mgr, but global idx_ptr is NULL.
    memset(mgr_buf, 0, sizeof mgr_buf);
    *(uint64_t *)(p1_buf + 0x680) = (uint64_t)(uintptr_t)mgr_buf;
    g_test_idx_slot = 0;
    assert(field_group(&cpu, (uint64_t)(uintptr_t)(fo_good + 0x20)) == 0);
    assert(g_calls == 0);

    // 4. Non-null idx_ptr, but arr == NULL or idx >= cap or idx < 0.
    g_test_idx_slot = (uint64_t)(uintptr_t)&idx_val;
    idx_val = 0;
    assert(field_group(&cpu, (uint64_t)(uintptr_t)(fo_good + 0x20)) == 0);
    assert(g_calls == 0);

    *(uint64_t *)(mgr_buf + 0xda8) = (uint64_t)(uintptr_t)arr_buf;
    *(uint64_t *)(mgr_buf + 0xdb0) = 2;
    idx_val = 2; // out of bounds
    assert(field_group(&cpu, (uint64_t)(uintptr_t)(fo_good + 0x20)) == 0);
    assert(g_calls == 0);

    idx_val = -1; // negative
    assert(field_group(&cpu, (uint64_t)(uintptr_t)(fo_good + 0x20)) == 0);
    assert(g_calls == 0);

    // 5. Valid chain: calls f_7000593120 and returns holder->+0x40 - 8.
    idx_val = 1;
    memset(holder_buf, 0, sizeof holder_buf);
    *(uint64_t *)(holder_buf + 0x40) = (uint64_t)(uintptr_t)(group_buf + 8);
    g_holder_ret = (uint64_t)(uintptr_t)holder_buf;
    uint64_t g = field_group(&cpu, (uint64_t)(uintptr_t)(fo_good + 0x20));
    assert(g_calls == 1);
    assert(g == (uint64_t)(uintptr_t)group_buf);

    // 6. found_one(K_FIELD) skips a stale/uninitialized FIELD_VTABLE object in favor of a ready one.
    Found f;
    memset(&f, 0, sizeof f);
    f.obj[K_FIELD][0] = (uint64_t)(uintptr_t)fo_bad;
    f.obj[K_FIELD][1] = (uint64_t)(uintptr_t)fo_good;
    f.n[K_FIELD] = 2;
    assert(found_one(&f, K_FIELD) == (uint64_t)(uintptr_t)fo_good);

    // 7. found_one(K_FIELD) returns 0 and requests a rescan if only uninitialized objects exist.
    f.n[K_FIELD] = 1;
    g_rescan = 0;
    assert(found_one(&f, K_FIELD) == 0);
    assert(g_rescan == 1);

    // 8. slot_entity rejects null/invalid vtable cleanly.
    memset(group_buf, 0, sizeof group_buf);
    assert(slot_entity(&cpu, (uint64_t)(uintptr_t)fo_good, (uint64_t)(uintptr_t)group_buf, 0, NULL, NULL) == 0);

    puts("test_party_field_group: OK");
    return 0;
}
