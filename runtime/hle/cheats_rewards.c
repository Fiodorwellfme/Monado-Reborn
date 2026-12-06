// [XCDE] (ported from Monado II, MIT; LINUX-072) scale new awards once, retaining native eligibility, level-up,
// bonus-EXP behavior, skill handling, notifications and caps. No balance edits.
#include "../hle.h"
#include "../cheats_options.h"
#include "cheats_math.h"
#include "cheats_rewards.h"

#define REWARD_FUNCTION 0x70000ba860ull
#define REWARD_BYTES 0x14u
#define REWARD_STACK 0x1000u
#define EXP_CAP 199999998u
#define AP_CAP 99999999u
#define SP_CAP 999999u
#define GOLD_CAP 999999999u

static bool range(uint64_t address, uint64_t size) {
    return address >= GUEST_LO && address < GUEST_HI && size <= GUEST_HI - address;
}

static bool changed_setting(bool enabled, int percent) {
    return enabled && percent >= 0 && percent <= 2000 && percent != 100;
}

bool xcde_cheats_rewards_call(Cpu *c) {
    const XcdeCheats options = xcde_cheats_snapshot();
    const int percent[3] = {xcde_cheats_effective_percent(&options, XCDE_CHEAT_EXP),
                            xcde_cheats_effective_percent(&options, XCDE_CHEAT_AP),
                            xcde_cheats_effective_percent(&options, XCDE_CHEAT_SP)};
    const bool enabled[3] = {percent[0] != 100, percent[1] != 100, percent[2] != 100};
    if (!enabled[0] && !enabled[1] && !enabled[2]) return false;
    uint64_t input = c->x[1];
    if (!range(input, REWARD_BYTES)) FATAL("[cheats] invalid native reward input\n");
    // Native eligibility remains authoritative. These are the playable IDs in
    // the two stories; ordinary rejected IDs keep their exact original call.
    uint16_t character = LD16(input);
    if (!(character >= 1 && character <= 8) && character != 14 && character != 15)
        return false;
    const uint32_t cap[3] = {EXP_CAP, AP_CAP, SP_CAP};
    uint8_t record[REWARD_BYTES];
    memcpy(record, (const void *)(uintptr_t)input, sizeof record);
    bool changed = false;
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t before;
        memcpy(&before, record + 4 + i * 4, sizeof before);
        // The native award interface carries unsigned magnitudes. Preserve any
        // signed-negative sentinel/correction rather than turning it into a gain.
        if (!enabled[i] || !before || (before & 0x80000000u)) continue;
        uint32_t after = (uint32_t)xcde_cheat_scale(before, percent[i], cap[i]);
        if (ENV("XCDE_CHEAT_TRACE")) LOG("[cheats] award char %u %s %u -> %u\n", character, i == 0 ? "EXP" : i == 1 ? "AP" : "SP", before, after);
        memcpy(record + 4 + i * 4, &after, sizeof after);
        changed |= before != after;
    }
    if (!changed) return false;

    // Each checked caller owns its input above SP. Reserve separate guest stack
    // storage so callers, other threads and yields never observe a mutated input.
    // The native callee grows below the lowered SP; the copied record sits above
    // it. No global/TLS lease is needed, so fiber switches cannot mix ownership.
    const uint64_t old_sp = c->sp, old_pc = c->pc;
    if ((old_sp & 15) || old_sp < GUEST_LO + REWARD_STACK ||
        !range(old_sp - REWARD_STACK, REWARD_STACK) ||
        input < old_sp || input - old_sp >= REWARD_STACK)
        FATAL("[cheats] invalid native reward stack/layout\n");
    const uint64_t scratch = old_sp - 0x20;
    uint8_t previous[REWARD_BYTES];
    memcpy(previous, (const void *)(uintptr_t)scratch, sizeof previous);
    memcpy((void *)(uintptr_t)scratch, record, sizeof record);
    c->sp = old_sp - REWARD_STACK;
    c->x[1] = scratch;
    guest_call(c, REWARD_FUNCTION);
    if (c->sp != old_sp - REWARD_STACK)
        FATAL("[cheats] native reward call changed its stack\n");
    memcpy((void *)(uintptr_t)scratch, previous, sizeof previous);
    c->sp = old_sp;
    c->pc = old_pc;
    c->x[1] = input;
    return true;
}

void xcde_cheats_gold(Cpu *c) {
    const XcdeCheats options = xcde_cheats_snapshot();
    int percent = xcde_cheats_effective_percent(&options, XCDE_CHEAT_GOLD);
    if (!changed_setting(true, percent)) return;
    uint32_t amount = (uint32_t)c->x[1];
    if (!amount || (amount & 0x80000000u)) return;
    // The native add path caps the resulting balance separately. Capping this
    // one gain first also prevents its 32-bit balance+award addition overflowing.
    c->x[1] = xcde_cheat_scale(amount, percent, GOLD_CAP);
    if (ENV("XCDE_CHEAT_TRACE")) LOG("[cheats] gold %u -> %u\n", amount, (uint32_t)c->x[1]);
}

// The drop roll already resolved the current story's save at x19 - 0x41c0
// and kept its root handle at [sp+8]. Read the item quest tables from
// the same BDAT manager slots as f_700013d448..0x700013d46c, without caching pointers.
static uint64_t quest_drop_table(uint64_t save, uint32_t slot) {
    const uint64_t address = save + 0x1b0640 + 0xfd0 + 8ull * slot;
    if (!range(address, 8)) return 0;
    const uint64_t table = LD64(address);
    return range(table, 0x18) ? table : 0;
}

void xcde_cheats_quest_material_roll(Cpu *c) {
    // These are return PCs from the two rate getters in f_70000c8750.
    const bool first = c->x[30] == 0x70000c87f0ull;
    if (!first && c->x[30] != 0x70000c88e8ull) return;
    const uint32_t rate = (uint8_t)c->x[0];
    const uint32_t roll = (uint32_t)c->x[first ? 23 : 22];
    if (rate == 0 || rate >= 100 || roll < rate || (c->x[25] & 1)) return;
    // A native slot-1 miss guarantees slot 2. With room for only one material
    // we cannot boost slot 1 without displacing that fallback.
    if (first && (uint32_t)c->x[22] < 2) return;
    const XcdeCheats options = xcde_cheats_snapshot();
    const int percent = xcde_cheats_effective_percent(&options, XCDE_CHEAT_QUEST_MATERIAL_DROPS);
    if (percent == 100) return;
    const uint32_t boosted = (uint32_t)xcde_cheat_scale(rate, percent, 100);
    if (roll >= boosted) return;

    const uint64_t sp = c->sp;
    enum { CONTEXT_BYTES = 0xe0 };
    if ((sp & 15) || sp < GUEST_LO + CONTEXT_BYTES || !range(sp - CONTEXT_BYTES, CONTEXT_BYTES + 80)) return;
    // Limit this to the three material-roll calls from enemy chest generation.
    const uint64_t caller = LD64(sp + 72);
    if (caller != 0x70000c959cull && caller != 0x70000c95c8ull && caller != 0x70000c9614ull) return;
    const uint64_t root = LD64(sp + 8);
    if (!range(root, 8) || c->x[19] < GUEST_LO + 0x41c0) return;
    const uint64_t save = c->x[19] - 0x41c0;
    const uint64_t drops = quest_drop_table(save, 0x175);
    const uint64_t item_index = quest_drop_table(save, 0x1c6);  // qst_itemlist
    const uint64_t item_quests = quest_drop_table(save, 0x1c7); // qst_itemlistQst
    if (!drops || c->x[21] != drops || !item_index || !item_quests) return;

    const Cpu saved = *c;
    c->x[0] = drops;
    c->x[1] = (uint16_t)c->x[20];
    guest_call(c, first ? 0x70000cd410ull : 0x70000cd4c0ull);
    const uint16_t item = (uint16_t)c->x[0];
    bool needed = false;
    if (item) {
        // f_70000ffd20 is the game's own "still needed by a current quest?"
        // check for field collectibles. It only uses these four fields of its
        // context and doesn't retain it. Put the adapter above the guest
        // callee's SP, not in global or host-thread-local memory.
        const uint64_t scratch = sp - CONTEXT_BYTES;
        const uint64_t context = scratch + 0x10;
        uint8_t previous[CONTEXT_BYTES];
        memcpy(previous, (const void *)(uintptr_t)scratch, sizeof previous);
        ST64(scratch + 8, context);
        ST64(context + 8, root);
        ST64(context + 0xb8, item_index);
        ST64(context + 0xc0, item_quests);
        c->sp = scratch;
        c->x[0] = scratch;
        c->x[1] = item;
        guest_call(c, 0x70000ffd20ull);
        needed = (c->x[0] & 1) != 0;
        memcpy((void *)(uintptr_t)scratch, previous, sizeof previous);
    }
    *c = saved;
    if (needed) {
        (void)subs32(c, roll, boosted);
        // BIC leaves the successful slot-1 result unchanged, and the same
        // bit then guarantees slot 2 just as the vanilla miss would have.
        if (first) c->x[25] = 1;
    }
    if (item && getenv("XCDE_CHEAT_TRACE"))
        LOG("[cheats] quest material %u slot %u roll %u rate %u -> %u (needed=%d)\n",
            (unsigned)item, first ? 1u : 2u, roll, rate, needed ? boosted : rate, needed);
}

// [XCDE] GH-368: Optional automatic collection of enemy drops and suppression of
// blocking enemy-chest loot popups. Both options are independent and default off.
// Static drop buffer filled by f_70000c9420 (4 entries x 0x30 bytes, count at +0xc0).
#define DROP_BUF_ITEMS_ADDR   0x7000b9c508ull
#define DROP_BUF_COUNT_ADDR   0x7000b9c5c8ull
#define DROP_BUF_MAX          4u
#define DROP_ITEM_BYTES       0x30u
#define FN_GET_MENU_MGR       0x7000592a90ull
#define FN_GET_SAVE           0x7000592b80ull
#define FN_ROLL_ENEMY_CHEST   0x70000c9420ull
#define FN_OPEN_ENEMY_LOOT_UI 0x70000ebeb0ull
#define FN_CLEAR_DROP_BUF     0x70000c9740ull
#define FN_CHEST_AWARD_COUNT  0x700007c120ull
#define FN_ADD_ITEM_TO_BAG    0x70000bf350ull
#define BAG_STACK_SLOTS       500u
#define BAG_STACK_STRIDE      0x14u
#define BAG_STACK_BASE_OFF    0x2de60ull  // type 0xa..0xd tables (stride 500 * 0x14 = 0x2710 each)
#define BAG_STACK_TABLE_BYTES 0x2710ull
#define BAG_STACK_CAP         99u

// Returns remaining stack room for stackable item types (0xa..0xd), or UINT16_MAX
// if not currently in the bag / not stackable. Avoids f_70000bf350's overwrite
// branch when an existing stack is already at 99.
static uint16_t bag_stack_room(uint64_t bag, uint16_t item_type, uint16_t item_id) {
    if (item_type < 0xa || item_type > 0xd) return UINT16_MAX;
    const uint64_t table = bag + BAG_STACK_BASE_OFF + (uint64_t)(item_type - 0xa) * BAG_STACK_TABLE_BYTES;
    if (!range(table, BAG_STACK_TABLE_BYTES)) return UINT16_MAX;
    for (uint32_t i = 0; i < BAG_STACK_SLOTS; ++i) {
        const uint64_t slot = table + (uint64_t)i * BAG_STACK_STRIDE;
        if (LD8(slot + 0x10) != 0 && LD16(slot + 4) == item_id) {
            const uint16_t cur = LD16(slot + 8);
            return cur >= BAG_STACK_CAP ? 0u : (uint16_t)(BAG_STACK_CAP - cur);
        }
    }
    return UINT16_MAX;
}

bool xcde_cheats_suppress_loot_popup(Cpu *c) {
    if (!xcde_suppress_loot_popup_enabled()) return false;
    const uint64_t menu_mgr = c->x[0];
    if (!range(menu_mgr, 8)) return false;
    const uint64_t root = LD64(menu_mgr);
    if (!range(root, 8)) return false;
    if (!range(DROP_BUF_ITEMS_ADDR, DROP_BUF_MAX * DROP_ITEM_BYTES + 8)) return false;
    const uint64_t count = LD64(DROP_BUF_COUNT_ADDR);
    if (count == 0) return true;
    if (count > DROP_BUF_MAX) return false;

    const uint64_t old_sp = c->sp;
    if ((old_sp & 15) || old_sp < GUEST_LO + 0x1000 || !range(old_sp - 0x40, 0x40)) return false;

    uint8_t orig_items[DROP_BUF_MAX][DROP_ITEM_BYTES];
    uint8_t remaining_items[DROP_BUF_MAX][DROP_ITEM_BYTES];
    memcpy(orig_items, (const void *)(uintptr_t)DROP_BUF_ITEMS_ADDR, count * DROP_ITEM_BYTES);

    const Cpu saved = *c;
    const uint64_t scratch = old_sp - 0x10;
    uint8_t prev_stack[0x10];
    memcpy(prev_stack, (const void *)(uintptr_t)scratch, sizeof prev_stack);

    c->sp = old_sp - 0x20;
    ST64(scratch, root);
    c->x[0] = scratch;
    guest_call(c, FN_GET_SAVE);
    const uint64_t save = c->x[0];
    const uint64_t bag = save + 0x41c0;
    if (!range(bag, BAG_STACK_BASE_OFF + 4 * BAG_STACK_TABLE_BYTES)) {
        memcpy((void *)(uintptr_t)scratch, prev_stack, sizeof prev_stack);
        *c = saved;
        return false;
    }

    size_t remaining = 0;
    unsigned collected = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t item_addr = DROP_BUF_ITEMS_ADDR + i * DROP_ITEM_BYTES;
        const uint16_t item_id = LD16(item_addr + 4);
        const uint16_t item_type = LD16(item_addr + 6);
        uint16_t qty = LD16(item_addr + 8);
        if (item_id == 0 || qty == 0) continue;

        const uint16_t room = bag_stack_room(bag, item_type, item_id);
        if (room == 0) {
            // Stackable already at 99/99: silently discard excess instead of
            // opening a blocking popup or overwriting the stack count.
            ++collected;
            continue;
        }
        if (qty > room) qty = room;

        c->sp = old_sp - 0x20;
        c->x[0] = root;
        c->x[1] = item_addr;
        c->x[2] = qty;
        c->x[3] = 1;  // fire MsgAddItem (quest progress / collectopaedia / awards)
        c->x[4] = 0;
        guest_call(c, FN_ADD_ITEM_TO_BAG);
        if ((uint32_t)c->x[0] != 0) {
            ++collected;
        } else {
            memcpy(remaining_items[remaining++], orig_items[i], DROP_ITEM_BYTES);
        }
    }

    memcpy((void *)(uintptr_t)scratch, prev_stack, sizeof prev_stack);
    *c = saved;

    if (remaining == 0) {
        ST64(DROP_BUF_COUNT_ADDR, 0);
        if (ENV("XCDE_CHEAT_TRACE"))
            LOG("[cheats] suppressed loot popup (%u item(s) collected directly)\n", collected);
        return true;
    }

    // Bag category is full for one or more items: keep only the uncollected items
    // in the drop buffer (with updated low-16-bit slot indices) and fall through to
    // the native Treasure Chest UI so the player can swap or discard them.
    for (size_t j = 0; j < remaining; ++j) {
        uint32_t handle;
        memcpy(&handle, remaining_items[j], sizeof handle);
        handle = (handle & 0xffff0000u) | (uint32_t)j;
        memcpy(remaining_items[j], &handle, sizeof handle);
        memcpy((void *)(uintptr_t)(DROP_BUF_ITEMS_ADDR + j * DROP_ITEM_BYTES),
               remaining_items[j], DROP_ITEM_BYTES);
    }
    ST64(DROP_BUF_COUNT_ADDR, (uint64_t)remaining);
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[cheats] loot popup fallback: %u collected, %zu remaining (bag full)\n", collected, remaining);
    return false;
}

bool xcde_cheats_auto_loot_spawn(Cpu *c) {
    if (!xcde_auto_loot_enabled()) return false;
    const uint64_t root = c->x[0];
    const uint64_t params = c->x[1];
    if (!range(root, 8) || !range(params, 0x2c)) return false;
    const uint32_t rank = LD32(params);
    const uint16_t enemy_id = LD16(params + 0x24);
    const int32_t slot = (int32_t)LD32(params + 0x28);
    if (rank < 1 || rank > 3 || slot != -1) return false;
    // Never clobber an already-populated drop buffer (e.g. pending boss/event drop).
    if (!range(DROP_BUF_COUNT_ADDR, 8) || LD64(DROP_BUF_COUNT_ADDR) != 0) return false;

    const uint64_t old_sp = c->sp;
    if ((old_sp & 15) || old_sp < GUEST_LO + 0x1000 || !range(old_sp - 0x40, 0x40)) return false;

    const Cpu saved = *c;
    const uint64_t scratch = old_sp - 0x10;
    uint8_t prev_stack[0x10];
    memcpy(prev_stack, (const void *)(uintptr_t)scratch, sizeof prev_stack);

    c->sp = old_sp - 0x20;
    ST64(scratch, root);
    c->x[0] = scratch;
    guest_call(c, FN_GET_MENU_MGR);
    const uint64_t menu_mgr = c->x[0];
    if (!range(menu_mgr, 0x608)) {
        memcpy((void *)(uintptr_t)scratch, prev_stack, sizeof prev_stack);
        *c = saved;
        return false;
    }

    // 1. Roll enemy chest contents (preserves native tables + GH-348 quest drop boost).
    c->sp = old_sp - 0x20;
    c->x[0] = root;
    c->x[1] = rank;
    c->x[2] = enemy_id;
    guest_call(c, FN_ROLL_ENEMY_CHEST);

    // 2. Collect through f_70000ebeb0 (silently if suppress_loot_notifications is on,
    //    or via the native Treasure Chest modal if off / if bag is full).
    if (LD64(DROP_BUF_COUNT_ADDR) > 0) {
        c->sp = old_sp - 0x20;
        c->x[0] = menu_mgr;
        c->x[1] = 1;
        c->x[2] = 0;
        guest_call(c, FN_OPEN_ENEMY_LOOT_UI);

        c->sp = old_sp - 0x20;
        c->x[0] = root;
        guest_call(c, FN_CLEAR_DROP_BUF);
    }

    // 3. Preserve native chest-opened achievement / stat counters.
    c->sp = old_sp - 0x20;
    c->x[0] = root;
    c->x[1] = rank;
    guest_call(c, FN_CHEST_AWARD_COUNT);

    memcpy((void *)(uintptr_t)scratch, prev_stack, sizeof prev_stack);
    *c = saved;
    c->x[0] = 0;
    if (ENV("XCDE_CHEAT_TRACE"))
        LOG("[cheats] auto-loot enemy %u chest rank %u\n", (unsigned)enemy_id, rank);
    return true;
}
