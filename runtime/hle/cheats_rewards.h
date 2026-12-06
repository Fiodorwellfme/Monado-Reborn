// [XCDE] (ported from Monado II, MIT; LINUX-072) opt-in positive reward adapters; native saves stay unchanged.
#pragma once
#include <stdbool.h>
#include "../cpu.h"

// Called at checked award BL sites after setting their original link register.
// False means execute the exact original call; true means that same native
// function ran once with a private scaled input. Expert-mode transfers bypass it.
bool xcde_cheats_rewards_call(Cpu *c);
void xcde_cheats_gold(Cpu *c);
// Runs after the native material CMP. May replace its flags and carry the
// original first-slot miss's guarantee into slot 2.
void xcde_cheats_quest_material_roll(Cpu *c);
// [XCDE] GH-368: called at enemy chest spawn (f_70003fafa0 -> f_70004b4000).
// Returns true when the drop was collected directly without spawning a 3D chest.
bool xcde_cheats_auto_loot_spawn(Cpu *c);
// [XCDE] GH-368: called at f_70000ebeb0 entry. Returns true when all dropped
// items fit into the bag and were added directly without opening the modal UI.
bool xcde_cheats_suppress_loot_popup(Cpu *c);
