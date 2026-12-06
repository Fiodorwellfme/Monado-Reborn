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
static XcdeCheats request = {.percent = {100, 100, 100, 100, 100, 100, 100, 100, 100}};

void xcde_cheats_publish(const Settings *settings) {
    XcdeCheats next = {.percent = {100, 100, 100, 100, 100, 100, 100, 100, 100}};
    if (settings) {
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
#undef COPY
        next.no_fall_damage = settings->cheat_no_fall_damage;
        next.high_jump = settings->cheat_high_jump;  // [XCDE] T276
        next.auto_loot_enemy_drops = settings->auto_loot_enemy_drops;  // [XCDE] GH-368
        next.suppress_loot_notifications = settings->suppress_loot_notifications;  // [XCDE] GH-368
        next.overflow_inventory_stash = settings->overflow_inventory_stash;  // [XCDE] GH-379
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
