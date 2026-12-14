// [XCDE] GH-379: Opt-in overflow inventory stash for crystals, gems, and equipment.
// Native save payloads and native 500-slot Bag arrays remain untouched.
#include "../hle.h"
#include "../cheats_options.h"
#include "../host/utf8_path.h"
#include "overflow_stash.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef _WIN32
#include <io.h>
#define STASH_O_BINARY O_BINARY
#else
#define STASH_O_BINARY 0
#endif

#define FN_GET_SAVE        0x7000592b80ull
#define FN_INIT_CRYSTAL    0x70000bf8b0ull
#define FN_INIT_GEM        0x70000c0950ull
#define FN_INIT_CYLINDER   0x70000c1f80ull

static const char STASH_DIR_NAME[] = ".monado-stash";
static const uint8_t STASH_MAGIC[8] = {'M','D','O','S','T','S','H','1'};
enum { STASH_VERSION = 1, STASH_HEADER_BYTES = 88, STASH_ENTRY_BYTES = 52, STASH_PATH_CAP = 1200 };

static pthread_mutex_t g_stash_lock = PTHREAD_MUTEX_INITIALIZER;
static XcdeStashItem  *g_items = NULL;
static size_t          g_count = 0;
static size_t          g_cap = 0;
static uint64_t        g_next_seq = 1;
static uint64_t        g_active_bag = 0;
static uint32_t        g_active_story = 0;

static _Atomic bool     g_pending_auto_refill = false;
static _Atomic bool     g_pending_refill_all = false;
static _Atomic uint64_t g_pending_withdraw_seq = 0;

// Guest-visible scratch record returned by crystal/gem/cylinder overflow hooks so
// callers like f_70001223b0 (pickup notification UI) can read the generated item.
static alignas(16) uint8_t g_stash_scratch[0x40];

static bool range(uint64_t addr, uint64_t size) {
    return addr >= GUEST_LO && addr < GUEST_HI && size <= GUEST_HI - addr;
}

bool xcde_stash_type_supported(uint16_t item_type) {
    return item_type >= 2 && item_type <= 9;
}

uint32_t xcde_stash_type_bag_offset(uint16_t item_type) {
    switch (item_type) {
        case 2: return 0x00000u;  // Weapons
        case 3: return 0x28870u;  // Gems
        case 4: return 0x05dc0u;  // Head
        case 5: return 0x0bb80u;  // Torso
        case 6: return 0x11940u;  // Arm
        case 7: return 0x17700u;  // Leg
        case 8: return 0x1d4c0u;  // Foot
        case 9: return 0x23280u;  // Crystals
        default: return 0u;
    }
}

uint32_t xcde_stash_type_stride(uint16_t item_type) {
    if (item_type == 3 || item_type == 9) return 0x2cu;
    if (item_type >= 2 && item_type <= 8) return 0x30u;
    return 0u;
}

uint32_t xcde_stash_type_native_cap(uint16_t item_type) {
    if (item_type == 3) return XCDE_STASH_GEM_NATIVE_CAP;
    if (xcde_stash_type_supported(item_type)) return XCDE_STASH_SLOT_COUNT;
    return 0u;
}

// ---- Small self-contained SHA-256 for sidecar integrity ----
static uint32_t sha_rr(uint32_t n, unsigned b) { return (n >> b) | (n << (32 - b)); }

static void sha_block(uint32_t s[8], const uint8_t *p) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
    };
    uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i)
        w[i] = ((uint32_t)p[i*4]<<24) | ((uint32_t)p[i*4+1]<<16) | ((uint32_t)p[i*4+2]<<8) | p[i*4+3];
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t a = w[i-15], b = w[i-2];
        w[i] = w[i-16] + (sha_rr(a,7)^sha_rr(a,18)^(a>>3)) + w[i-7] + (sha_rr(b,17)^sha_rr(b,19)^(b>>10));
    }
    uint32_t a=s[0],b=s[1],c=s[2],d=s[3],e=s[4],f=s[5],g=s[6],h=s[7];
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t t = h + (sha_rr(e,6)^sha_rr(e,11)^sha_rr(e,25)) + ((e&f)^(~e&g)) + k[i] + w[i];
        uint32_t u = (sha_rr(a,2)^sha_rr(a,13)^sha_rr(a,22)) + ((a&b)^(a&c)^(b&c));
        h=g; g=f; f=e; e=d+t; d=c; c=b; b=a; a=t+u;
    }
    s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d; s[4]+=e; s[5]+=f; s[6]+=g; s[7]+=h;
}

static void stash_sha256(const void *data, size_t bytes, uint8_t out[32]) {
    uint32_t s[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    const uint8_t *p = (const uint8_t *)data;
    size_t left = bytes;
    while (left >= 64) { sha_block(s, p); p += 64; left -= 64; }
    uint8_t tail[128] = {0};
    if (left) memcpy(tail, p, left);
    tail[left] = 0x80;
    size_t used = left < 56 ? 64 : 128;
    uint64_t bits = (uint64_t)bytes * 8ull;
    for (unsigned i = 0; i < 8; ++i) tail[used - 1 - i] = (uint8_t)(bits >> (i * 8));
    sha_block(s, tail);
    if (used == 128) sha_block(s, tail + 64);
    for (unsigned i = 0; i < 8; ++i)
        for (unsigned j = 0; j < 4; ++j)
            out[i*4 + j] = (uint8_t)(s[i] >> (24 - j * 8));
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// ---- Native Bag helpers (guest memory) ----
static uint32_t bag_count_occupied(uint64_t bag, uint16_t item_type) {
    const uint32_t off = xcde_stash_type_bag_offset(item_type);
    const uint32_t stride = xcde_stash_type_stride(item_type);
    if (!stride || !range(bag + off, (uint64_t)XCDE_STASH_SLOT_COUNT * stride)) return XCDE_STASH_SLOT_COUNT;
    uint32_t n = 0;
    for (uint32_t i = 0; i < XCDE_STASH_SLOT_COUNT; ++i) {
        if (LD8(bag + off + (uint64_t)i * stride + 0x10ull) != 0) ++n;
    }
    return n;
}

static int bag_find_free_slot(uint64_t bag, uint16_t item_type, uint32_t max_allowed) {
    const uint32_t off = xcde_stash_type_bag_offset(item_type);
    const uint32_t stride = xcde_stash_type_stride(item_type);
    if (!stride || !range(bag + off, (uint64_t)XCDE_STASH_SLOT_COUNT * stride)) return -1;
    uint32_t occupied = 0;
    int first_free = -1;
    for (uint32_t i = 0; i < XCDE_STASH_SLOT_COUNT; ++i) {
        if (LD8(bag + off + (uint64_t)i * stride + 0x10ull) != 0) {
            ++occupied;
        } else if (first_free < 0) {
            first_free = (int)i;
        }
    }
    if (occupied >= max_allowed) return -1;
    return first_free;
}

static bool bag_insert_item(uint64_t bag, const XcdeStashItem *item) {
    if (!item || !xcde_stash_type_supported(item->item_type)) return false;
    const uint32_t stride = xcde_stash_type_stride(item->item_type);
    const uint32_t off = xcde_stash_type_bag_offset(item->item_type);
    const uint32_t cap = xcde_stash_type_native_cap(item->item_type);
    if (!stride || item->raw_len != stride) return false;
    if (!range(bag, XCDE_STASH_BAG_BYTES)) return false;

    const int slot_idx = bag_find_free_slot(bag, item->item_type, cap);
    if (slot_idx < 0) return false;

    const uint64_t slot_addr = bag + off + (uint64_t)slot_idx * stride;
    const uint64_t order_addr = bag + XCDE_STASH_ORDER_BASE + (uint64_t)item->item_type * 4ull;
    const uint32_t handle = ((uint32_t)item->item_type << 16) | (uint32_t)slot_idx;
    const uint32_t next_order = LD32(order_addr) + 1u;

    memcpy((void *)(uintptr_t)slot_addr, item->raw, stride);
    ST32(slot_addr + 0x00ull, handle);
    ST16(slot_addr + 0x06ull, item->item_type);
    ST16(slot_addr + 0x08ull, 1u);
    ST32(slot_addr + 0x0cull, next_order);
    ST16(slot_addr + 0x10ull, 1u);
    ST32(order_addr, next_order);
    return true;
}

static void stash_clear_locked(void) {
    free(g_items);
    g_items = NULL;
    g_count = 0;
    g_cap = 0;
}

static bool stash_push_locked(uint16_t item_type, const uint8_t *raw, uint8_t raw_len) {
    if (!xcde_stash_type_supported(item_type)) return false;
    const uint32_t expected_len = xcde_stash_type_stride(item_type);
    if (!raw || raw_len != expected_len || g_count >= XCDE_STASH_MAX_ITEMS) return false;
    if (g_count == g_cap) {
        size_t new_cap = g_cap ? g_cap * 2 : 64;
        if (new_cap > XCDE_STASH_MAX_ITEMS) new_cap = XCDE_STASH_MAX_ITEMS;
        XcdeStashItem *grown = (XcdeStashItem *)realloc(g_items, new_cap * sizeof *grown);
        if (!grown) return false;
        g_items = grown;
        g_cap = new_cap;
    }
    XcdeStashItem *dst = &g_items[g_count++];
    memset(dst, 0, sizeof *dst);
    dst->seq = g_next_seq++;
    dst->item_type = item_type;
    dst->raw_len = raw_len;
    memcpy(dst->raw, raw, raw_len);
    // Normalize bag-slot-dependent fields (handle & order) and active flags.
    wr32(dst->raw + 0x00, 0u);
    wr16(dst->raw + 0x06, item_type);
    wr16(dst->raw + 0x08, 1u);
    wr32(dst->raw + 0x0c, 0u);
    wr16(dst->raw + 0x10, 1u);
    dst->item_id = rd16(dst->raw + 0x04);
    return true;
}

bool xcde_overflow_stash_push_raw(uint16_t item_type, const uint8_t *raw, uint8_t raw_len) {
    pthread_mutex_lock(&g_stash_lock);
    bool ok = stash_push_locked(item_type, raw, raw_len);
    pthread_mutex_unlock(&g_stash_lock);
    return ok;
}

void xcde_overflow_stash_reset_state(void) {
    pthread_mutex_lock(&g_stash_lock);
    stash_clear_locked();
    g_active_bag = 0;
    g_active_story = 0;
    g_next_seq = 1;
    pthread_mutex_unlock(&g_stash_lock);
    atomic_store_explicit(&g_pending_auto_refill, false, memory_order_release);
    atomic_store_explicit(&g_pending_refill_all, false, memory_order_release);
    atomic_store_explicit(&g_pending_withdraw_seq, 0, memory_order_release);
}

void xcde_overflow_stash_bind_bag(uint64_t bag_addr, uint32_t story) {
    pthread_mutex_lock(&g_stash_lock);
    g_active_bag = bag_addr;
    g_active_story = story;
    pthread_mutex_unlock(&g_stash_lock);
}

size_t xcde_overflow_stash_refill_bag(uint64_t bag_addr, uint64_t only_seq) {
    if (!bag_addr || !range(bag_addr, XCDE_STASH_BAG_BYTES)) return 0;
    size_t moved = 0;
    pthread_mutex_lock(&g_stash_lock);
    size_t write_idx = 0;
    for (size_t i = 0; i < g_count; ++i) {
        bool try_move = (only_seq == 0) || (g_items[i].seq == only_seq);
        if (try_move && bag_insert_item(bag_addr, &g_items[i])) {
            ++moved;
            continue;
        }
        if (write_idx != i) g_items[write_idx] = g_items[i];
        ++write_idx;
    }
    g_count = write_idx;
    pthread_mutex_unlock(&g_stash_lock);
    if (moved && ENV("XCDE_CHEAT_TRACE"))
        LOG("[stash] moved %zu item(s) from overflow stash into native bag\n", moved);
    return moved;
}

// ---- Guest resolution helper ----
static uint64_t resolve_bag_from_root(Cpu *c, uint64_t root) {
    const uint64_t old_sp = c->sp;
    if ((old_sp & 15) || old_sp < GUEST_LO + 0x1000 || !range(old_sp - 0x40, 0x40)) return 0;
    const Cpu saved = *c;
    const uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr();
    const uint64_t scratch = old_sp - 0x10;
    uint8_t prev_stack[0x10];
    memcpy(prev_stack, (const void *)(uintptr_t)scratch, sizeof prev_stack);

    c->sp = old_sp - 0x20;
    ST64(scratch, root);
    c->x[0] = scratch;
    guest_call(c, FN_GET_SAVE);
    const uint64_t save = c->x[0];

    memcpy((void *)(uintptr_t)scratch, prev_stack, sizeof prev_stack);
    *c = saved;
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);

    if (!save || !range(save + XCDE_STASH_BAG_OFFSET, XCDE_STASH_BAG_BYTES)) return 0;
    const uint64_t bag = save + XCDE_STASH_BAG_OFFSET;
    pthread_mutex_lock(&g_stash_lock);
    g_active_bag = bag;
    pthread_mutex_unlock(&g_stash_lock);
    return bag;
}

// ---- Guest Hooks ----
bool xcde_overflow_stash_add_item(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return false;
    const uint64_t root = c->x[0];
    const uint64_t item_ptr = c->x[1];
    if (!item_ptr || !range(item_ptr, XCDE_STASH_RAW_MAX)) return false;

    const uint16_t item_type = LD16(item_ptr + 0x6ull);
    if (!xcde_stash_type_supported(item_type)) return false;

    const uint64_t bag = resolve_bag_from_root(c, root);
    if (!bag) return false;

    // If native f_70000bf350 / f_700009a480 has room under the category's native cap, let it run untouched.
    const uint32_t cap = xcde_stash_type_native_cap(item_type);
    if (bag_find_free_slot(bag, item_type, cap) >= 0) return false;

    const uint32_t stride = xcde_stash_type_stride(item_type);
    uint8_t raw[XCDE_STASH_RAW_MAX] = {0};
    memcpy(raw, (const void *)(uintptr_t)item_ptr, stride);
    if (!xcde_overflow_stash_push_raw(item_type, raw, (uint8_t)stride)) return false;

    c->x[0] = ((uint32_t)item_type << 16) | 0xfffeu;
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[stash] stashed overflow item type=%u id=%u (total=%zu)\n",
            item_type, rd16(raw + 4), xcde_overflow_stash_total_count());
    return true;
}

bool xcde_overflow_stash_add_crystal(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return false;
    const uint64_t root = c->x[0];
    const uint32_t crystal_id = (uint32_t)c->x[1];
    const uint64_t bag = resolve_bag_from_root(c, root);
    if (!bag) return false;
    if (bag_count_occupied(bag, 9) < XCDE_STASH_SLOT_COUNT) return false;

    const uint64_t old_sp = c->sp;
    if ((old_sp & 15) || old_sp < GUEST_LO + 0x1000) return false;

    memset(g_stash_scratch, 0, sizeof g_stash_scratch);
    const Cpu saved = *c;
    const uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr();
    c->sp = old_sp - 0x40;
    c->x[0] = root;
    c->x[1] = crystal_id;
    c->x[2] = (uint64_t)(uintptr_t)g_stash_scratch;
    guest_call(c, FN_INIT_CRYSTAL);
    *c = saved;
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);

    if (!xcde_overflow_stash_push_raw(9, g_stash_scratch, 0x2cu)) return false;
    c->x[0] = (uint64_t)(uintptr_t)g_stash_scratch;
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[stash] stashed overflow crystal id=%u (total=%zu)\n",
            crystal_id, xcde_overflow_stash_total_count());
    return true;
}

bool xcde_overflow_stash_add_gem(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return false;
    const uint64_t root = c->x[0];
    const uint32_t gem_id = (uint32_t)c->x[1];
    const uint64_t bag = resolve_bag_from_root(c, root);
    if (!bag) return false;
    if (bag_count_occupied(bag, 3) < XCDE_STASH_GEM_NATIVE_CAP) return false;

    const uint64_t old_sp = c->sp;
    if ((old_sp & 15) || old_sp < GUEST_LO + 0x1000) return false;

    memset(g_stash_scratch, 0, sizeof g_stash_scratch);
    const Cpu saved = *c;
    const uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr();
    c->sp = old_sp - 0x40;
    c->x[0] = root;
    c->x[1] = gem_id;
    c->x[2] = (uint64_t)(uintptr_t)g_stash_scratch;
    guest_call(c, FN_INIT_GEM);
    *c = saved;
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);

    if (!xcde_overflow_stash_push_raw(3, g_stash_scratch, 0x2cu)) return false;
    c->x[0] = (uint64_t)(uintptr_t)g_stash_scratch;
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[stash] stashed overflow gem id=%u (total=%zu)\n",
            gem_id, xcde_overflow_stash_total_count());
    return true;
}

bool xcde_overflow_stash_add_cylinder(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return false;
    const uint64_t root = c->x[0];
    const uint32_t arg1 = (uint32_t)c->x[1];
    const uint32_t arg2 = (uint32_t)c->x[2];
    const uint32_t arg3 = (uint32_t)c->x[3];
    const uint64_t bag = resolve_bag_from_root(c, root);
    if (!bag) return false;
    if (bag_find_free_slot(bag, 9, XCDE_STASH_SLOT_COUNT) >= 0) return false;

    const uint64_t old_sp = c->sp;
    if ((old_sp & 15) || old_sp < GUEST_LO + 0x1000) return false;

    memset(g_stash_scratch, 0, sizeof g_stash_scratch);
    const Cpu saved = *c;
    const uint64_t fpcr = rt_get_fpcr(), fpsr = rt_get_fpsr();
    c->sp = old_sp - 0x40;
    c->x[0] = root;
    c->x[1] = arg1;
    c->x[2] = arg2;
    c->x[3] = arg3;
    c->x[4] = (uint64_t)(uintptr_t)g_stash_scratch;
    guest_call(c, FN_INIT_CYLINDER);
    *c = saved;
    rt_set_fpcr(fpcr);
    rt_set_fpsr(fpsr);

    if (!xcde_overflow_stash_push_raw(9, g_stash_scratch, 0x2cu)) return false;
    c->x[0] = (uint64_t)(uintptr_t)g_stash_scratch;
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[stash] stashed overflow crafted cylinder (total=%zu)\n",
            xcde_overflow_stash_total_count());
    return true;
}

bool xcde_overflow_stash_add_crafted_gem(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return false;
    const uint64_t root = c->x[0];
    const uint64_t gem_ptr = c->x[1];
    if (!gem_ptr || !range(gem_ptr, 0x2cu)) return false;

    const uint64_t bag = resolve_bag_from_root(c, root);
    if (!bag) return false;
    if (bag_count_occupied(bag, 3) < XCDE_STASH_GEM_NATIVE_CAP) return false;

    uint8_t raw[0x2c];
    memcpy(raw, (const void *)(uintptr_t)gem_ptr, sizeof raw);
    if (!xcde_overflow_stash_push_raw(3, raw, (uint8_t)sizeof raw)) return false;
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[stash] stashed overflow crafted gem id=%u (total=%zu)\n",
            rd16(raw + 4), xcde_overflow_stash_total_count());
    return true;
}

bool xcde_overflow_stash_is_category_full(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return false;
    const uint16_t item_type = (uint16_t)(c->x[1] & 0xffffu);
    if (!xcde_stash_type_supported(item_type)) return false;
    if (xcde_overflow_stash_total_count() >= XCDE_STASH_MAX_ITEMS) return false;
    c->x[0] = 0;
    return true;
}

void xcde_overflow_stash_on_destroy(Cpu *c) {
    const uint64_t item_ptr = c->x[1];
    if (!item_ptr || !range(item_ptr, 0x14)) return;
    const uint16_t item_type = LD16(item_ptr + 0x6ull);
    if (!xcde_stash_type_supported(item_type)) return;
    pthread_mutex_lock(&g_stash_lock);
    if (!g_active_bag && range(c->x[0], XCDE_STASH_BAG_BYTES))
        g_active_bag = c->x[0];
    const bool have_items = g_count > 0;
    pthread_mutex_unlock(&g_stash_lock);
    if (have_items)
        atomic_store_explicit(&g_pending_auto_refill, true, memory_order_release);
}

void xcde_overflow_stash_on_consume_ptr(Cpu *c) {
    const uint64_t item_ptr = c->x[1];
    if (!item_ptr || !range(item_ptr, 0x14)) return;
    const uint16_t item_type = LD16(item_ptr + 0x6ull);
    if (!xcde_stash_type_supported(item_type)) return;
    const uint16_t cur_qty = LD16(item_ptr + 0x8ull);
    const uint16_t take_qty = (uint16_t)c->x[2];
    if (cur_qty > take_qty) return;
    if (xcde_overflow_stash_total_count() == 0) return;

    pthread_mutex_lock(&g_stash_lock);
    const uint64_t bag = g_active_bag;
    pthread_mutex_unlock(&g_stash_lock);
    if (!bag) (void)resolve_bag_from_root(c, c->x[0]);
    atomic_store_explicit(&g_pending_auto_refill, true, memory_order_release);
}

void xcde_overflow_stash_on_consume_handle_done(Cpu *c) {
    if (!xcde_overflow_stash_enabled()) return;
    pthread_mutex_lock(&g_stash_lock);
    uint64_t bag = g_active_bag;
    const bool have_items = g_count > 0;
    pthread_mutex_unlock(&g_stash_lock);
    if (!have_items) return;

    if (!bag) bag = resolve_bag_from_root(c, c->x[20]);
    if (bag) (void)xcde_overflow_stash_refill_bag(bag, 0);
}

void xcde_overflow_stash_frame_tick(void) {
    const uint64_t withdraw_seq = atomic_exchange_explicit(&g_pending_withdraw_seq, 0, memory_order_acq_rel);
    const bool refill_all = atomic_exchange_explicit(&g_pending_refill_all, false, memory_order_acq_rel);
    const bool auto_refill = atomic_exchange_explicit(&g_pending_auto_refill, false, memory_order_acq_rel);
    if (!withdraw_seq && !refill_all && !auto_refill) return;

    pthread_mutex_lock(&g_stash_lock);
    const uint64_t bag = g_active_bag;
    const bool have_items = g_count > 0;
    pthread_mutex_unlock(&g_stash_lock);
    if (!bag || !have_items) return;

    if (withdraw_seq)
        (void)xcde_overflow_stash_refill_bag(bag, withdraw_seq);
    if (refill_all || (auto_refill && xcde_overflow_stash_enabled()))
        (void)xcde_overflow_stash_refill_bag(bag, 0);
}

// ---- Binary Codec ----
int xcde_overflow_stash_encode(uint32_t story, const uint8_t save_hash[32],
                               const XcdeStashItem *items, size_t count,
                               uint8_t **out_buf, size_t *out_len) {
    if (!out_buf || !out_len || count > XCDE_STASH_MAX_ITEMS) return -1;
    const size_t body_bytes = count * STASH_ENTRY_BYTES;
    const size_t total = STASH_HEADER_BYTES + body_bytes;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf) return -1;

    memcpy(buf, STASH_MAGIC, 8);
    wr32(buf + 8, STASH_VERSION);
    wr32(buf + 12, story);
    wr32(buf + 16, (uint32_t)count);
    wr32(buf + 20, 0u);
    if (save_hash) memcpy(buf + 24, save_hash, 32);

    uint8_t *p = buf + STASH_HEADER_BYTES;
    for (size_t i = 0; i < count; ++i) {
        wr16(p + 0, items[i].item_type);
        wr16(p + 2, items[i].raw_len);
        memcpy(p + 4, items[i].raw, XCDE_STASH_RAW_MAX);
        p += STASH_ENTRY_BYTES;
    }
    stash_sha256(buf + STASH_HEADER_BYTES, body_bytes, buf + 56);
    *out_buf = buf;
    *out_len = total;
    return 0;
}

int xcde_overflow_stash_decode(const uint8_t *buf, size_t len,
                               uint32_t *out_story, uint8_t out_save_hash[32],
                               XcdeStashItem **out_items, size_t *out_count) {
    if (!buf || len < STASH_HEADER_BYTES || !out_items || !out_count) return -1;
    if (memcmp(buf, STASH_MAGIC, 8) != 0) return -1;
    if (rd32(buf + 8) != STASH_VERSION) return -1;
    const uint32_t story = rd32(buf + 12);
    const uint32_t count = rd32(buf + 16);
    if (count > XCDE_STASH_MAX_ITEMS) return -1;
    const size_t body_bytes = (size_t)count * STASH_ENTRY_BYTES;
    if (len != STASH_HEADER_BYTES + body_bytes) return -1;

    uint8_t body_hash[32];
    stash_sha256(buf + STASH_HEADER_BYTES, body_bytes, body_hash);
    if (memcmp(body_hash, buf + 56, 32) != 0) return -1;

    XcdeStashItem *items = NULL;
    if (count > 0) {
        items = (XcdeStashItem *)calloc(count, sizeof *items);
        if (!items) return -1;
        const uint8_t *p = buf + STASH_HEADER_BYTES;
        for (uint32_t i = 0; i < count; ++i) {
            const uint16_t item_type = rd16(p + 0);
            const uint16_t raw_len = rd16(p + 2);
            if (!xcde_stash_type_supported(item_type) || raw_len != xcde_stash_type_stride(item_type)) {
                free(items);
                return -1;
            }
            items[i].seq = (uint64_t)(i + 1);
            items[i].item_type = item_type;
            items[i].raw_len = (uint8_t)raw_len;
            memcpy(items[i].raw, p + 4, XCDE_STASH_RAW_MAX);
            items[i].item_id = rd16(items[i].raw + 4);
            p += STASH_ENTRY_BYTES;
        }
    }
    if (out_story) *out_story = story;
    if (out_save_hash) memcpy(out_save_hash, buf + 24, 32);
    *out_items = items;
    *out_count = count;
    return 0;
}

// ---- Sidecar File I/O ----
static const char *save_basename(const char *path) {
    if (!path) return NULL;
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *base = path;
    if (slash && slash + 1 > base) base = slash + 1;
    if (bslash && bslash + 1 > base) base = bslash + 1;
    return *base ? base : NULL;
}

static bool is_tracked_save_name(const char *name) {
    if (!name) return false;
    size_t n = strlen(name);
    if (n < 11 || n > 24 || strcmp(name + n - 4, ".sav") != 0) return false;
    return strncmp(name, "bfsgame", 7) == 0 || strncmp(name, "bfsmeria", 8) == 0;
}

static bool build_sidecar_path(const char *root, const char *name, const char *suffix,
                               char out[STASH_PATH_CAP]) {
    if (!root || !*root || !is_tracked_save_name(name)) return false;
    int n = snprintf(out, STASH_PATH_CAP, "%s/%s/%s%s", root, STASH_DIR_NAME, name, suffix ? suffix : "");
    return n > 0 && n < STASH_PATH_CAP;
}

static void ensure_stash_dir(const char *root) {
    char dir[STASH_PATH_CAP];
    int n = snprintf(dir, sizeof dir, "%s/%s", root, STASH_DIR_NAME);
    if (n > 0 && n < (int)sizeof dir) (void)xcde_utf8_mkdir(dir);
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

void xcde_overflow_stash_save_write(const char *root, const char *path,
                                    const void *payload, int64_t off, int64_t size) {
    const char *name = save_basename(path);
    if (!root || !name || !is_tracked_save_name(name)) return;
    if (off != 0 || size != XCDE_STASH_SAVE_BYTES) return;

    char final_path[STASH_PATH_CAP], tmp_path[STASH_PATH_CAP];
    if (!build_sidecar_path(root, name, ".bin", final_path) ||
        !build_sidecar_path(root, name, ".bin.tmp", tmp_path)) return;

    uint8_t *encoded = NULL;
    size_t encoded_len = 0;
    uint8_t save_hash[32] = {0};
    if (payload) stash_sha256(payload, (size_t)size, save_hash);

    pthread_mutex_lock(&g_stash_lock);
    const size_t count = g_count;
    const uint32_t story = g_active_story;
    int rc = count > 0 ? xcde_overflow_stash_encode(story, save_hash, g_items, count, &encoded, &encoded_len) : 0;
    pthread_mutex_unlock(&g_stash_lock);

    if (count == 0) {
        (void)xcde_utf8_remove(final_path);
        return;
    }
    if (rc != 0 || !encoded) return;

    ensure_stash_dir(root);
    int fd = xcde_utf8_open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY | STASH_O_BINARY, 0644);
    if (fd >= 0) {
        bool ok = write_all_fd(fd, encoded, encoded_len) == 0;
#ifdef _WIN32
        if (ok) ok = _commit(fd) == 0;
        _close(fd);
        if (ok) ok = xcde_utf8_replace(tmp_path, final_path) == 0;
#else
        if (ok) ok = fsync(fd) == 0;
        close(fd);
        if (ok) ok = rename(tmp_path, final_path) == 0;
#endif
        if (!ok) {
            (void)xcde_utf8_remove(tmp_path);
            LOG("[stash] failed to write sidecar for %s\n", name);
        }
    }
    free(encoded);
}

void xcde_overflow_stash_save_changed(const char *root, const char *path, const char *dest) {
    const char *src_name = save_basename(path);
    if (!root || !src_name || !is_tracked_save_name(src_name)) return;
    char src_sidecar[STASH_PATH_CAP];
    if (!build_sidecar_path(root, src_name, ".bin", src_sidecar)) return;

    if (!dest) {
        (void)xcde_utf8_remove(src_sidecar);
        return;
    }
    const char *dst_name = save_basename(dest);
    char dst_sidecar[STASH_PATH_CAP];
    if (!dst_name || !build_sidecar_path(root, dst_name, ".bin", dst_sidecar)) {
        (void)xcde_utf8_remove(src_sidecar);
        return;
    }
#ifdef _WIN32
    (void)xcde_utf8_replace(src_sidecar, dst_sidecar);
#else
    (void)rename(src_sidecar, dst_sidecar);
#endif
}

void xcde_overflow_stash_on_load(const char *root, const char *save_name,
                                 uint32_t story, uint64_t playing_data) {
    XcdeStashItem *loaded = NULL;
    size_t loaded_count = 0;

    char path[STASH_PATH_CAP];
    if (root && save_name && build_sidecar_path(root, save_name, ".bin", path)) {
        int fd = xcde_utf8_open(path, O_RDONLY | STASH_O_BINARY, 0);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && st.st_size >= STASH_HEADER_BYTES &&
                st.st_size <= (off_t)(STASH_HEADER_BYTES + (size_t)XCDE_STASH_MAX_ITEMS * STASH_ENTRY_BYTES)) {
                size_t len = (size_t)st.st_size;
                uint8_t *buf = (uint8_t *)malloc(len);
                if (buf) {
                    size_t got = 0;
                    while (got < len) {
                        ssize_t r = read(fd, buf + got, len - got);
                        if (r <= 0) break;
                        got += (size_t)r;
                    }
                    uint32_t file_story = 0;
                    if (got == len && xcde_overflow_stash_decode(buf, len, &file_story, NULL, &loaded, &loaded_count) == 0) {
                        if (file_story != story) {
                            free(loaded);
                            loaded = NULL;
                            loaded_count = 0;
                        }
                    }
                    free(buf);
                }
            }
#ifdef _WIN32
            _close(fd);
#else
            close(fd);
#endif
        }
    }

    pthread_mutex_lock(&g_stash_lock);
    stash_clear_locked();
    g_items = loaded;
    g_count = loaded_count;
    g_cap = loaded_count;
    g_next_seq = loaded_count + 1;
    g_active_bag = playing_data ? playing_data + XCDE_STASH_BAG_OFFSET : 0;
    g_active_story = story;
    pthread_mutex_unlock(&g_stash_lock);

    if (loaded_count > 0)
        LOG("[stash] loaded %zu overflow item(s) for %s\n", loaded_count, save_name ? save_name : "(unknown)");
}

void xcde_overflow_stash_on_new_game(uint64_t playing_data, uint32_t story) {
    pthread_mutex_lock(&g_stash_lock);
    stash_clear_locked();
    g_next_seq = 1;
    g_active_bag = playing_data ? playing_data + XCDE_STASH_BAG_OFFSET : 0;
    g_active_story = story;
    pthread_mutex_unlock(&g_stash_lock);
    atomic_store_explicit(&g_pending_auto_refill, false, memory_order_release);
    atomic_store_explicit(&g_pending_refill_all, false, memory_order_release);
    atomic_store_explicit(&g_pending_withdraw_seq, 0, memory_order_release);
}

void xcde_overflow_stash_on_suspend(void) {
    pthread_mutex_lock(&g_stash_lock);
    g_active_bag = 0;
    pthread_mutex_unlock(&g_stash_lock);
    atomic_store_explicit(&g_pending_auto_refill, false, memory_order_release);
    atomic_store_explicit(&g_pending_refill_all, false, memory_order_release);
    atomic_store_explicit(&g_pending_withdraw_seq, 0, memory_order_release);
}

// ---- Thread-safe UI API ----
size_t xcde_overflow_stash_total_count(void) {
    pthread_mutex_lock(&g_stash_lock);
    size_t n = g_count;
    pthread_mutex_unlock(&g_stash_lock);
    return n;
}

void xcde_overflow_stash_counts(size_t out_by_type[10]) {
    memset(out_by_type, 0, 10 * sizeof *out_by_type);
    pthread_mutex_lock(&g_stash_lock);
    for (size_t i = 0; i < g_count; ++i) {
        if (g_items[i].item_type < 10) ++out_by_type[g_items[i].item_type];
    }
    pthread_mutex_unlock(&g_stash_lock);
}

size_t xcde_overflow_stash_snapshot(XcdeStashItem *out, size_t capacity, uint16_t filter_type) {
    if (!out || capacity == 0) return 0;
    size_t copied = 0;
    pthread_mutex_lock(&g_stash_lock);
    for (size_t i = 0; i < g_count && copied < capacity; ++i) {
        if (filter_type == 0 || g_items[i].item_type == filter_type)
            out[copied++] = g_items[i];
    }
    pthread_mutex_unlock(&g_stash_lock);
    return copied;
}

void xcde_overflow_stash_request_refill(void) {
    atomic_store_explicit(&g_pending_refill_all, true, memory_order_release);
}

void xcde_overflow_stash_request_withdraw(uint64_t seq) {
    if (seq) atomic_store_explicit(&g_pending_withdraw_seq, seq, memory_order_release);
}

bool xcde_overflow_stash_discard(uint64_t seq) {
    if (!seq) return false;
    bool removed = false;
    pthread_mutex_lock(&g_stash_lock);
    for (size_t i = 0; i < g_count; ++i) {
        if (g_items[i].seq == seq) {
            memmove(&g_items[i], &g_items[i + 1], (g_count - i - 1) * sizeof *g_items);
            --g_count;
            removed = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_stash_lock);
    return removed;
}

size_t xcde_overflow_stash_clear_category(uint16_t filter_type) {
    size_t removed = 0;
    pthread_mutex_lock(&g_stash_lock);
    if (filter_type == 0) {
        removed = g_count;
        g_count = 0;
    } else {
        size_t w = 0;
        for (size_t i = 0; i < g_count; ++i) {
            if (g_items[i].item_type == filter_type) {
                ++removed;
                continue;
            }
            if (w != i) g_items[w] = g_items[i];
            ++w;
        }
        g_count = w;
    }
    pthread_mutex_unlock(&g_stash_lock);
    return removed;
}

RT_ON_RESET(overflow_stash_reset) {
    xcde_overflow_stash_reset_state();
}
