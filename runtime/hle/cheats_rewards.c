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
