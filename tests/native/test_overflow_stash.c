// [XCDE] GH-379: Native unit tests for the opt-in overflow inventory stash.
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cheats_options.h"
#include "hle/overflow_stash.h"

#define AREA  0x7100000000ull
#define SIZE  0x200000ull
#define SAVE  (AREA + 0x10000ull)
#define BAG   (SAVE + XCDE_STASH_BAG_OFFSET)
#define ITEM  (AREA + 0x1e0000ull)
#define SP    (AREA + 0x1f0000ull)
#define ROOT  (AREA + 0x1000ull)

static bool g_stash_on = true;
bool xcde_overflow_stash_enabled(void) { return g_stash_on; }
void rt_logf(const char *fmt, ...) { (void)fmt; }
void rt_fatal_trace(void) { abort(); }

void guest_call(Cpu *c, uint64_t addr) {
    if (addr == 0x7000592b80ull) {
        c->x[0] = SAVE;
    } else if (addr == 0x70000bf8b0ull) {
        // Crystal generator: writes a 0x2c crystal record to c->x[2]
        uint64_t dst = c->x[2];
        ST16(dst + 0x04, (uint16_t)c->x[1]);
        ST16(dst + 0x06, 9u);
        ST16(dst + 0x08, 1u);
        ST16(dst + 0x10, 1u);
        ST8(dst + 0x16, 5u);  // rank V
    } else if (addr == 0x70000c0950ull) {
        // Gem generator: writes a 0x2c gem record to c->x[2]
        uint64_t dst = c->x[2];
        ST16(dst + 0x04, (uint16_t)c->x[1]);
        ST16(dst + 0x06, 3u);
        ST16(dst + 0x08, 1u);
        ST16(dst + 0x10, 1u);
        ST8(dst + 0x16, 6u);  // rank VI
    } else if (addr == 0x70000c1f80ull) {
        // Cylinder generator: writes a 0x2c crystal record to c->x[4]
        uint64_t dst = c->x[4];
        ST16(dst + 0x04, 0x0901u);
        ST16(dst + 0x06, 9u);
        ST16(dst + 0x08, 1u);
        ST16(dst + 0x10, 1u);
        ST8(dst + 0x16, (uint8_t)c->x[3]);
    } else {
        abort();
    }
}

static void fill_category(uint16_t item_type, uint32_t count) {
    const uint32_t off = xcde_stash_type_bag_offset(item_type);
    const uint32_t stride = xcde_stash_type_stride(item_type);
    memset((void *)(uintptr_t)(BAG + off), 0, (size_t)XCDE_STASH_SLOT_COUNT * stride);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t slot = BAG + off + (uint64_t)i * stride;
        ST32(slot + 0x00, ((uint32_t)item_type << 16) | i);
        ST16(slot + 0x04, (uint16_t)(100 + i));
        ST16(slot + 0x06, item_type);
        ST16(slot + 0x08, 1u);
        ST16(slot + 0x10, 1u);
    }
}

int main(void) {
    void *mem = mmap((void *)(uintptr_t)AREA, SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    assert(mem == (void *)(uintptr_t)AREA);

    xcde_overflow_stash_reset_state();
    g_stash_on = true;

    // 1. Non-full weapon category -> passes through to native f_70000bf350.
    fill_category(2, 499);
    memset((void *)(uintptr_t)ITEM, 0, 0x30);
    ST16(ITEM + 0x04, 0x1234u);
    ST16(ITEM + 0x06, 2u);
    ST8(ITEM + 0x15, 3u);  // 3 gem slots
    Cpu c = {.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = ITEM;
    assert(!xcde_overflow_stash_add_item(&c));
    assert(xcde_overflow_stash_total_count() == 0);

    // 2. Full weapon category (500/500) -> intercepted and stashed.
    fill_category(2, 500);
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = ITEM;
    assert(xcde_overflow_stash_add_item(&c));
    assert(c.x[0] == ((2u << 16) | 0xfffeu));
    assert(xcde_overflow_stash_total_count() == 1);

    // 3. Disabled setting -> never intercepts even when full.
    g_stash_on = false;
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = ITEM;
    assert(!xcde_overflow_stash_add_item(&c));
    assert(xcde_overflow_stash_total_count() == 1);
    g_stash_on = true;

    // 4. Material (type 0xa) -> unsupported, always passes through.
    ST16(ITEM + 0x06, 0xau);
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = ITEM;
    assert(!xcde_overflow_stash_add_item(&c));

    // 5. Full crystal (500/500) via f_70000bf790 and gem (450/450) via f_70000c0830.
    fill_category(9, 500);
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = 0x0555u;
    assert(xcde_overflow_stash_add_crystal(&c));
    assert(c.x[0] != 0 && LD16(c.x[0] + 4) == 0x0555u && LD8(c.x[0] + 0x16) == 5u);

    fill_category(3, 450);
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = 0x0777u;
    assert(xcde_overflow_stash_add_gem(&c));
    assert(c.x[0] != 0 && LD16(c.x[0] + 4) == 0x0777u && LD8(c.x[0] + 0x16) == 6u);

    // 6. Crafted cylinder (f_70000c1ef0) when crystals full.
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = 1; c.x[2] = 2; c.x[3] = 4;
    assert(xcde_overflow_stash_add_cylinder(&c));
    assert(c.x[0] != 0 && LD16(c.x[0] + 4) == 0x0901u);

    size_t counts[10];
    xcde_overflow_stash_counts(counts);
    assert(counts[2] == 1 && counts[3] == 1 && counts[9] == 2);
    assert(xcde_overflow_stash_total_count() == 4);

    // 7. Auto-refill on destroy + frame tick: free slot 10 in weapons and slot 5 in gems.
    // Note: gems are at 450, so freeing 1 slot drops gems to 449 -> 1 stashed gem moves in!
    uint64_t freed_weapon = BAG + xcde_stash_type_bag_offset(2) + 10ull * 0x30ull;
    ST16(freed_weapon + 0x10, 0u);
    uint64_t freed_gem = BAG + xcde_stash_type_bag_offset(3) + 5ull * 0x2cull;
    ST16(freed_gem + 0x10, 0u);

    Cpu dc = {.sp = SP};
    dc.x[0] = BAG;
    dc.x[1] = freed_weapon;
    xcde_overflow_stash_on_destroy(&dc);
    xcde_overflow_stash_frame_tick();

    assert(LD8(freed_weapon + 0x10) == 1u);
    assert(LD16(freed_weapon + 0x04) == 0x1234u);
    assert(LD32(freed_weapon + 0x00) == ((2u << 16) | 10u));
    assert(LD8(freed_weapon + 0x15) == 3u);
    assert(LD8(freed_gem + 0x10) == 1u);
    assert(LD16(freed_gem + 0x04) == 0x0777u);
    assert(LD32(freed_gem + 0x00) == ((3u << 16) | 5u));
    assert(xcde_overflow_stash_total_count() == 2);  // 2 crystals still stashed

    // 7b. GH-428: enemy chest UI bag-full gate (f_7000173c30).
    c = (Cpu){.sp = SP};
    c.x[0] = 1;
    c.x[1] = 9u;  // Crystal -> report NOT full when stash enabled
    assert(xcde_overflow_stash_is_category_full(&c));
    assert(c.x[0] == 0u);

    c = (Cpu){.sp = SP};
    c.x[0] = 1;
    c.x[1] = 0xau;  // Material -> pass through to native check
    assert(!xcde_overflow_stash_is_category_full(&c));

    g_stash_on = false;
    c = (Cpu){.sp = SP};
    c.x[0] = 1;
    c.x[1] = 9u;
    assert(!xcde_overflow_stash_is_category_full(&c));
    g_stash_on = true;

    // 7c. GH-428: gem chest pickup via f_70000bf350 respects 450 native gem cap,
    // and crafted gem (f_70000c20b0) also stashes when gems are at 450/450.
    memset((void *)(uintptr_t)ITEM, 0, 0x30);
    ST16(ITEM + 0x04, 0x0888u);
    ST16(ITEM + 0x06, 3u);
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = ITEM;
    assert(xcde_overflow_stash_add_item(&c));
    assert(c.x[0] == ((3u << 16) | 0xfffeu));

    ST16(ITEM + 0x04, 0x0889u);
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = ITEM;
    assert(xcde_overflow_stash_add_crafted_gem(&c));
    assert(xcde_overflow_stash_total_count() == 4);  // 2 crystals + 2 gems

    // 7d. GH-428: discarding 1 crystal from Inventory UI (f_70000be0f0 epilogue)
    // immediately refills the freed slot before the UI rebuilds.
    uint64_t freed_crystal = BAG + xcde_stash_type_bag_offset(9) + 12ull * 0x2cull;
    ST32(freed_crystal + 0x04, 0u);
    ST16(freed_crystal + 0x10, 0u);
    c = (Cpu){.sp = SP};
    c.x[20] = ROOT;
    xcde_overflow_stash_on_consume_handle_done(&c);
    assert(LD8(freed_crystal + 0x10) == 1u);
    assert(LD16(freed_crystal + 0x04) == 0x0555u);
    assert(LD32(freed_crystal + 0x00) == ((9u << 16) | 12u));
    assert(xcde_overflow_stash_total_count() == 3);  // 1 crystal + 2 gems left

    // 7e. GH-428: pointer-based consume/discard (f_70000bdf40) triggers auto-refill on frame tick.
    uint64_t freed_crystal2 = BAG + xcde_stash_type_bag_offset(9) + 13ull * 0x2cull;
    c = (Cpu){.sp = SP};
    c.x[0] = ROOT;
    c.x[1] = freed_crystal2;
    c.x[2] = 1u;
    xcde_overflow_stash_on_consume_ptr(&c);
    ST32(freed_crystal2 + 0x04, 0u);
    ST16(freed_crystal2 + 0x10, 0u);
    xcde_overflow_stash_frame_tick();
    assert(LD8(freed_crystal2 + 0x10) == 1u);
    assert(LD16(freed_crystal2 + 0x04) == 0x0901u);
    assert(LD32(freed_crystal2 + 0x00) == ((9u << 16) | 13u));
    assert(xcde_overflow_stash_total_count() == 2);  // 2 gems left

    // Re-stash 2 crystals and clear the 2 gems so section 8's assertions stay aligned.
    assert(xcde_overflow_stash_clear_category(3) == 2);
    c = (Cpu){.sp = SP}; c.x[0] = ROOT; c.x[1] = 0x0555u;
    assert(xcde_overflow_stash_add_crystal(&c));
    c = (Cpu){.sp = SP}; c.x[0] = ROOT; c.x[1] = 1; c.x[2] = 2; c.x[3] = 4;
    assert(xcde_overflow_stash_add_cylinder(&c));
    assert(xcde_overflow_stash_total_count() == 2);

    // 8. Binary encode / decode round-trip & integrity check.
    XcdeStashItem snap[8];
    assert(xcde_overflow_stash_snapshot(snap, 8, 0) == 2);
    uint8_t *enc = NULL;
    size_t enc_len = 0;
    uint8_t dummy_hash[32] = {0x42};
    assert(xcde_overflow_stash_encode(1u, dummy_hash, snap, 2, &enc, &enc_len) == 0);
    assert(enc && enc_len > 88);

    uint32_t dec_story = 0;
    uint8_t dec_hash[32] = {0};
    XcdeStashItem *dec_items = NULL;
    size_t dec_count = 0;
    assert(xcde_overflow_stash_decode(enc, enc_len, &dec_story, dec_hash, &dec_items, &dec_count) == 0);
    assert(dec_story == 1u && dec_hash[0] == 0x42 && dec_count == 2);
    assert(dec_items[0].item_id == 0x0555u && dec_items[1].item_id == 0x0901u);
    free(dec_items);

    // Flip one bit -> SHA-256 must reject.
    enc[enc_len - 1] ^= 0x01;
    assert(xcde_overflow_stash_decode(enc, enc_len, &dec_story, dec_hash, &dec_items, &dec_count) != 0);
    free(enc);

    // 9. Per-save sidecar write -> reload -> delete.
    char tmpdir[] = "/tmp/monado_stash_test_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    xcde_overflow_stash_bind_bag(BAG, 0u);
    char sav_path[512];
    snprintf(sav_path, sizeof sav_path, "%s/bfsgame00.sav", tmpdir);
    uint8_t *fake_save = (uint8_t *)calloc(1, XCDE_STASH_SAVE_BYTES);
    assert(fake_save);
    xcde_overflow_stash_save_write(tmpdir, sav_path, fake_save, 0, XCDE_STASH_SAVE_BYTES);
    free(fake_save);

    xcde_overflow_stash_on_new_game(SAVE, 0u);
    assert(xcde_overflow_stash_total_count() == 0);

    xcde_overflow_stash_on_load(tmpdir, "bfsgame00.sav", 0u, SAVE);
    assert(xcde_overflow_stash_total_count() == 2);

    // Discard one item, clear remaining.
    assert(xcde_overflow_stash_snapshot(snap, 8, 9) == 2);
    assert(xcde_overflow_stash_discard(snap[0].seq));
    assert(xcde_overflow_stash_total_count() == 1);
    assert(xcde_overflow_stash_clear_category(9) == 1);
    assert(xcde_overflow_stash_total_count() == 0);

    xcde_overflow_stash_save_changed(tmpdir, sav_path, NULL);
    char sidecar_dir[512];
    snprintf(sidecar_dir, sizeof sidecar_dir, "%s/.monado-stash", tmpdir);
    (void)rmdir(sidecar_dir);
    (void)rmdir(tmpdir);

    munmap(mem, SIZE);
    puts("overflow stash: full-bag intercept, crystal/gem/cylinder hooks, auto-refill, codec and sidecar persistence OK");
    return 0;
}
