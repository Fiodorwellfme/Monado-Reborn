// [XCDE] Cheat settings published to the guest hooks (ported from Monado II, MIT; LINUX-120/129).
#include "../cheats_options.h"
#include "../platform.h"
#include "cheats_math.h"
#include "achievements.h"
#include <pthread.h>
#include <stdatomic.h>

static pthread_mutex_t request_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int enemy_health_percent = 100;
static _Atomic bool auto_loot_enemy_drops = false;
static _Atomic bool suppress_loot_notifications = false;
static _Atomic bool overflow_inventory_stash = false;
static XcdeCheats request = {.percent = {100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100}};
_Static_assert(XCDE_CHEAT_COUNT == 16, "list every multiplier's 1x default above and in xcde_cheats_publish");

void xcde_cheats_publish(const Settings *settings) {
    XcdeCheats next = {.percent = {100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100}};
    if (settings) {
        // [XCDE] Quality-of-life features (GH-368/GH-379) have their own toggles on the Quality of life tab and are not gated by the cheats master switch.
        next.auto_loot_enemy_drops = settings->auto_loot_enemy_drops;
        next.suppress_loot_notifications = settings->suppress_loot_notifications;
        next.overflow_inventory_stash = settings->overflow_inventory_stash;
        if (settings->cheats_enabled) {  // [XCDE] master switch: off publishes the inert defaults above and Settings keeps the configured values
            next.cheats_enabled = true;
#define COPY(kind, name) next.enabled[kind] = settings->cheat_##name; \
    next.percent[kind] = xcde_cheat_percent_bound(settings->cheat_##name##_percent, xcde_cheats_minimum_percent(kind));
        COPY(XCDE_CHEAT_DAMAGE_DEALT, damage_dealt)
        COPY(XCDE_CHEAT_DAMAGE_RECEIVED, damage_received)
        COPY(XCDE_CHEAT_EXP, exp)
        COPY(XCDE_CHEAT_AP, ap)
        COPY(XCDE_CHEAT_SP, sp)
        COPY(XCDE_CHEAT_GOLD, gold)
        COPY(XCDE_CHEAT_ENEMY_HEALTH, enemy_health)
        COPY(XCDE_CHEAT_QUEST_MATERIAL_DROPS, quest_material_drops)
        COPY(XCDE_CHEAT_PARTY_AFFINITY, party_affinity)
        COPY(XCDE_CHEAT_COLLECTIBLES, collectibles)  // [XCDE] GH-392
        COPY(XCDE_CHEAT_MATERIALS, materials)
        COPY(XCDE_CHEAT_COLLECT_RANGE, collect_range)
        COPY(XCDE_CHEAT_AFFINITY_COINS, affinity_coins)
        COPY(XCDE_CHEAT_ARTS_COINS, arts_coins)
        COPY(XCDE_CHEAT_VALUABLES, valuables)  // [XCDE] GH-223
        COPY(XCDE_CHEAT_NOPONSTONES, noponstones)
#undef COPY
        next.no_fall_damage = settings->cheat_no_fall_damage;
        next.mine_no_delay = settings->cheat_mine_no_delay;  // [XCDE] GH-401
        next.high_jump = settings->cheat_high_jump;  // [XCDE] T276
        next.chest_tier = settings->cheat_chest_tier >= 0 && settings->cheat_chest_tier < XCDE_CHEST_TIER_COUNT
            ? settings->cheat_chest_tier : XCDE_CHEST_TIER_NATIVE;  // [XCDE] GH-392
        }  // [XCDE] cheats_enabled: while it is off the cheat fields above stay at their inert defaults
    }
    // Hold only for the copy: reward callbacks can yield or re-enter guest hooks.
    pthread_mutex_lock(&request_lock);
    request = next;
    atomic_store_explicit(&enemy_health_percent,
        xcde_cheats_effective_percent(&next, XCDE_CHEAT_ENEMY_HEALTH), memory_order_release);
    atomic_store_explicit(&auto_loot_enemy_drops, next.auto_loot_enemy_drops, memory_order_release);
    atomic_store_explicit(&suppress_loot_notifications, next.suppress_loot_notifications, memory_order_release);
    atomic_store_explicit(&overflow_inventory_stash, next.overflow_inventory_stash, memory_order_release);
    pthread_mutex_unlock(&request_lock);
    xcde_achievements_cheats(xcde_cheats_any_active(&next));  // [XCDE] Recomp Achievements: cheats make unlocks Casual
}

int xcde_cheats_enemy_health_percent(void) {
    return atomic_load_explicit(&enemy_health_percent, memory_order_acquire);
}

bool xcde_auto_loot_enabled(void) {
    return atomic_load_explicit(&auto_loot_enemy_drops, memory_order_acquire);
}

bool xcde_suppress_loot_popup_enabled(void) {
    return atomic_load_explicit(&suppress_loot_notifications, memory_order_acquire);
}

bool xcde_overflow_stash_enabled(void) {
    return atomic_load_explicit(&overflow_inventory_stash, memory_order_acquire);
}

XcdeCheats xcde_cheats_snapshot(void) {
    pthread_mutex_lock(&request_lock);
    XcdeCheats result = request;
    pthread_mutex_unlock(&request_lock);
    return result;
}

uint32_t xcde_cheats_party_affinity(uint32_t delta) {
    if (!delta || delta > INT32_MAX) return delta;  // leave zero and losses alone
    const XcdeCheats options = xcde_cheats_snapshot();
    const int percent = xcde_cheats_effective_percent(&options, XCDE_CHEAT_PARTY_AFFINITY);
    if (percent == 100) return delta;
    // Limit the gain before the native signed add. The guest still clamps the total to 5000.
    const uint32_t scaled = (uint32_t)xcde_cheat_scale(delta, percent, 5000);
    if (scaled != delta && getenv("XCDE_CHEAT_TRACE"))
        rt_logf("[cheats] party affinity gain %u -> %u\n", delta, scaled);
    return scaled;
}

// [XCDE] GH-392: value-only helpers for the reward hooks in games/xcde/patches.py. Native caps stay in the guest code
// after each one; these only bound a single gain so the native 32-bit adds cannot wrap.
static int gain_percent(int kind) {
    const XcdeCheats options = xcde_cheats_snapshot();
    return xcde_cheats_effective_percent(&options, kind);
}

static uint32_t scaled_gain(int kind, uint32_t gain, uint32_t cap, const char *what) {
    if (!gain || gain > INT32_MAX) return gain;  // zero and losses stay native
    const int percent = gain_percent(kind);
    if (percent == 100) return gain;
    uint32_t scaled = (uint32_t)xcde_cheat_scale(gain, percent, cap);
    if (scaled < gain) scaled = gain;  // a cap below the native gain never lowers it
    if (scaled != gain && getenv("XCDE_CHEAT_TRACE")) rt_logf("[cheats] %s %u -> %u\n", what, gain, scaled);
    return scaled;
}

uint32_t xcde_cheats_collectibles(void) {
    return scaled_gain(XCDE_CHEAT_COLLECTIBLES, 1, 99, "collection point items");
}

uint32_t xcde_cheats_material_count(uint32_t count) {
    // The native code passes the stack after its own + 1 (1..98: the store that reaches 99 skips the first slot's
    // hook). Re-apply the + 1 scaled, at least once, never past the 99 stack cap.
    count &= 0xffff;
    if (!count || count > 99) return count;
    const uint32_t gain = scaled_gain(XCDE_CHEAT_MATERIALS, 1, 99, "enemy material");
    const uint32_t total = count - 1 + gain;
    return total > 99 ? 99 : total;
}

uint32_t xcde_cheats_collect_radius_sq(uint32_t bits) {
    const int percent = gain_percent(XCDE_CHEAT_COLLECT_RANGE);
    float radius_sq;
    memcpy(&radius_sq, &bits, sizeof radius_sq);
    if (percent == 100 || !(radius_sq > 0.0f && radius_sq < 1.0e6f)) return bits;
    const float scale = (float)percent / 100.0f;
    radius_sq *= scale * scale;
    memcpy(&bits, &radius_sq, sizeof bits);
    return bits;
}

uint32_t xcde_cheats_affinity_coins(uint32_t gain) {
    return scaled_gain(XCDE_CHEAT_AFFINITY_COINS, gain, 999, "affinity coins");
}

uint32_t xcde_cheats_arts_coins(uint32_t gain) {
    return scaled_gain(XCDE_CHEAT_ARTS_COINS, gain, 99, "arts coins");
}

// [XCDE] GH-223: valuables are item type 12 (ITM_valuablelist) in the generic add-item function f_70000afaf0; its
// stackable branch handles types 10..13, so only type 12 is scaled here (collectibles and enemy-chest materials
// keep their GH-392 hooks, arts books stay native). The guest still caps the stack at 99 after this.
uint32_t xcde_cheats_valuables_count(uint32_t type, uint32_t count) {
    if (type != 12) return count;
    return scaled_gain(XCDE_CHEAT_VALUABLES, count, 99, "valuables");
}

uint32_t xcde_cheats_noponstones(uint32_t gain) {
    // The trial result screen adds this to the balance with its own 999999999 cap (f_70001a0f30 store).
    return scaled_gain(XCDE_CHEAT_NOPONSTONES, gain, 999999999u, "noponstones");
}

// [XCDE] GH-401: a mined crystal deposit stays unavailable for a native 1.0s cooldown (the entry timer at +0x50,
// decremented by dt in f_7000122a40; the deposit is restored when it reaches zero). With the cheat on, any
// positive remainder expires on the next decrement, so the deposit can be mined again at once.
uint32_t xcde_cheats_mine_timer(uint32_t timer, uint32_t dt) {
    float remaining, step;
    memcpy(&remaining, &timer, sizeof remaining);
    memcpy(&step, &dt, sizeof step);
    float next = remaining - step;
    if (next > 0.0f) {
        const XcdeCheats options = xcde_cheats_snapshot();
        if (options.cheats_enabled && options.mine_no_delay) {  // [XCDE] master switch off: the native cooldown stands
            next = 0.0f;
            if (getenv("XCDE_CHEAT_TRACE")) rt_logf("[cheats] crystal deposit cooldown skipped (%f s left)\n", (double)remaining);
        }
    }
    uint32_t bits;
    memcpy(&bits, &next, sizeof bits);
    return bits;
}

uint32_t xcde_cheats_chest_tier(uint32_t rank) {
    if (rank < 1 || rank > 3) return rank;  // no chest (0) stays none
    const XcdeCheats options = xcde_cheats_snapshot();
    if (!options.cheats_enabled) return rank;  // [XCDE] master switch off: the game's roll
    const uint32_t forced = options.chest_tier == XCDE_CHEST_TIER_SILVER ? 2 : options.chest_tier == XCDE_CHEST_TIER_GOLD ? 3 : rank;
    if (forced != rank && getenv("XCDE_CHEAT_TRACE")) rt_logf("[cheats] enemy chest tier %u -> %u\n", rank, forced);
    return forced;
}
