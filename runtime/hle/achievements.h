// [XCDE] Recomp Achievements for RecompLauncher (third_party/rl_achievements; docs/guides/RECOMPLAUNCHER.md).
// The game's own 200 achievements (MNU_playaward) reach the launcher as code events named award_<row id>. Started
// without RecompLauncher (no RL_SESSION), every call returns at once.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../cpu.h"

#define XCDE_AWARD_FIRST 1u
#define XCDE_AWARD_LAST 200u  // MNU_playaward rows 1..200 (bdat_menu_award.bdat)

// The event name the achievement list maps to an award: award_<id>. False (and no name) for an id outside the table.
bool xcde_award_event_name(uint32_t id, char *out, size_t size);

// Once, at start, before the game runs: connects when RecompLauncher started us.
void xcde_achievements_init(void);
// Once per game frame (the native frame limiter's exit, runtime/hle/framepace.c): reads the launcher's messages.
void xcde_achievements_frame(void);
// A save finished loading (runtime/hle/quickstep_save.c, after the native story finalization).
void xcde_achievements_save_loaded(void);
// The cheat settings changed (runtime/hle/cheats_options.c): any active cheat makes this session's unlocks Casual.
void xcde_achievements_cheats(bool any_active);
// games/xcde/patches.py hook in the native award setter (f_70000b5c50), on its "newly completed" path:
// x19 = the award id, x20 = the game context.
void xcde_award_unlocked(Cpu *c);
