// [XCDE] GH-379: Opt-in overflow inventory stash for crystals, gems, and equipment.
// Stores items beyond XCDE's fixed 500-slot (450 for gems) native Bag arrays in a
// per-save sidecar file (<save_root>/.monado-stash/<save>.bin) without modifying
// native save payloads, and automatically refills free native Bag slots.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    XCDE_STASH_BAG_OFFSET     = 0x41c0,
    XCDE_STASH_BAG_BYTES      = 0x42e28,
    XCDE_STASH_ORDER_BASE     = 0x42df0,
    XCDE_STASH_SLOT_COUNT     = 500,
    XCDE_STASH_GEM_NATIVE_CAP = 450,
    XCDE_STASH_RAW_MAX        = 0x30,
    XCDE_STASH_MAX_ITEMS      = 100000,
    XCDE_STASH_SAVE_BYTES     = 0x153f30,
};

typedef struct {
    uint64_t seq;
    uint16_t item_type;  // 2=Weapon, 3=Gem, 4=Head, 5=Torso, 6=Arm, 7=Leg, 8=Foot, 9=Crystal
    uint16_t item_id;
    uint8_t  raw_len;    // 0x30 (equipment) or 0x2c (crystal/gem)
    uint8_t  raw[XCDE_STASH_RAW_MAX];
} XcdeStashItem;

// Category helpers.
bool xcde_stash_type_supported(uint16_t item_type);
uint32_t xcde_stash_type_bag_offset(uint16_t item_type);
uint32_t xcde_stash_type_stride(uint16_t item_type);
uint32_t xcde_stash_type_native_cap(uint16_t item_type);

// Guest hooks (called from patched lifted functions on the guest thread).
// Return true when the hook handled the full-bag overflow; false runs the native function.
bool xcde_overflow_stash_add_item(Cpu *c);      // f_70000bf350
bool xcde_overflow_stash_add_crystal(Cpu *c);   // f_70000bf790
bool xcde_overflow_stash_add_gem(Cpu *c);       // f_70000c0830
bool xcde_overflow_stash_add_cylinder(Cpu *c);  // f_70000c1ef0
bool xcde_overflow_stash_add_crafted_gem(Cpu *c); // f_70000c20b0
bool xcde_overflow_stash_is_category_full(Cpu *c); // f_7000173c30 (enemy chest loot UI gate)
void xcde_overflow_stash_on_destroy(Cpu *c);    // f_700009bbd0
void xcde_overflow_stash_on_consume_ptr(Cpu *c); // f_70000bdf40
void xcde_overflow_stash_on_consume_handle_done(Cpu *c); // f_70000be0f0 epilogue (0x70000be184)
void xcde_overflow_stash_frame_tick(void);      // xcde_limiter_done (main guest thread frame boundary)

// Save/load lifecycle hooks (called from quickstep_save.c and runtime/services/fs.c).
void xcde_overflow_stash_on_load(const char *root, const char *save_name, uint32_t story, uint64_t playing_data);
void xcde_overflow_stash_on_new_game(uint64_t playing_data, uint32_t story);
void xcde_overflow_stash_on_suspend(void);
void xcde_overflow_stash_save_write(const char *root, const char *path, const void *payload, int64_t off, int64_t size);
void xcde_overflow_stash_save_changed(const char *root, const char *path, const char *dest);

// Thread-safe UI / inspection API (safe to call from ImGui render thread).
size_t xcde_overflow_stash_total_count(void);
void   xcde_overflow_stash_counts(size_t out_by_type[10]);
size_t xcde_overflow_stash_snapshot(XcdeStashItem *out, size_t capacity, uint16_t filter_type);
void   xcde_overflow_stash_request_refill(void);
void   xcde_overflow_stash_request_withdraw(uint64_t seq);
bool   xcde_overflow_stash_discard(uint64_t seq);
size_t xcde_overflow_stash_clear_category(uint16_t filter_type);  // 0 = all

// Direct core helpers (also used by native unit tests).
void   xcde_overflow_stash_reset_state(void);
void   xcde_overflow_stash_bind_bag(uint64_t bag_addr, uint32_t story);
bool   xcde_overflow_stash_push_raw(uint16_t item_type, const uint8_t *raw, uint8_t raw_len);
size_t xcde_overflow_stash_refill_bag(uint64_t bag_addr, uint64_t only_seq);
int    xcde_overflow_stash_encode(uint32_t story, const uint8_t save_hash[32],
                                  const XcdeStashItem *items, size_t count,
                                  uint8_t **out_buf, size_t *out_len);
int    xcde_overflow_stash_decode(const uint8_t *buf, size_t len,
                                  uint32_t *out_story, uint8_t out_save_hash[32],
                                  XcdeStashItem **out_items, size_t *out_count);

#ifdef __cplusplus
}
#endif
