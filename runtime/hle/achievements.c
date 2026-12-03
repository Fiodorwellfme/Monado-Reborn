// [XCDE] Recomp Achievements for RecompLauncher: the bridge between the game and the vendored SDK
// (third_party/rl_achievements, Recomp Achievements License 1.0: free for games). See achievements.h and
// docs/guides/RECOMPLAUNCHER.md.
//
// The game keeps its own achievement list (MNU_playaward, 200 rows). Every award is completed in one native function,
// f_70000b5c50 (award id, set, notify), called from the award checker f_700007af60 only after it checked the award was
// not already done; games/xcde/patches.py hooks its "set" path. Each completion is sent as the code event
// award_<row id>, which the achievement list (hosted by RecompLauncher) maps to an achievement.
#include "achievements.h"
#include "../rt.h"
#include "../../third_party/rl_achievements/sdk/include/rl_achievements.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef MONADO_VERSION
#define MONADO_VERSION "dev"
#endif
// The recomp's id on recomplauncher.com (recomplauncher.com/game/monado-fix-portable). A different id is only noted in
// the launcher's developer log.
#define XCDE_RL_GAME_ID "monado-fix-portable"

static atomic_bool g_ready;          // init ran
static atomic_bool g_cheats_active;  // the last published cheat settings had one on
static atomic_bool g_cheats_sent;    // this session was already marked Casual for cheats

bool xcde_award_event_name(uint32_t id, char *out, size_t size) {
    if (!out || !size) return false;
    out[0] = 0;
    if (id < XCDE_AWARD_FIRST || id > XCDE_AWARD_LAST) return false;
    int n = snprintf(out, size, "award_%u", (unsigned)id);
    if (n < 0 || (size_t)n >= size) { out[0] = 0; return false; }
    return true;
}

static void send_cheats(void) {
    if (!atomic_load(&g_ready) || !atomic_load(&g_cheats_active)) return;
    if (atomic_exchange(&g_cheats_sent, true)) return;  // (once: a session is Casual from then on)
    rl_ach_casual("cheats");
    rt_logf("[achievements] cheats are on: unlocks from now on count as Casual\n");
}

void xcde_achievements_init(void) {
    if (atomic_exchange(&g_ready, true)) return;
    rl_ach_set_info(XCDE_RL_GAME_ID, MONADO_VERSION);
    // No console memory: this recomp reports the game's own achievements as code events.
    if (!rl_ach_init("", NULL, NULL)) {
        if (getenv("RL_SESSION")) rt_logf("[achievements] RecompLauncher's channel did not answer: achievements off\n");
        return;
    }
    rt_logf("[achievements] connected to RecompLauncher (%s %s)\n", XCDE_RL_GAME_ID, MONADO_VERSION);
    // Scripted input (replays, deterministic test runs) is not live play.
    if (getenv("XCDE_INPUT_REPLAY")) rl_ach_casual("replay");
    send_cheats();
}

void xcde_achievements_frame(void) {
    if (atomic_load(&g_ready)) rl_ach_frame();
}

void xcde_achievements_save_loaded(void) {
    if (atomic_load(&g_ready)) rl_ach_save_loaded();
}

void xcde_achievements_cheats(bool any_active) {
    atomic_store(&g_cheats_active, any_active);
    send_cheats();
}

void xcde_award_unlocked(Cpu *c) {
    uint32_t id = (uint32_t)c->x[19] & 0xffffu;
    char name[32];
    if (!xcde_award_event_name(id, name, sizeof name)) {
        rt_logf("[achievements] award %u is outside the table: not sent\n", (unsigned)id);
        return;
    }
    if (!rl_ach_connected()) return;
    rl_ach_event(name);
    rt_logf("[achievements] award %u completed: event %s\n", (unsigned)id, name);
}
