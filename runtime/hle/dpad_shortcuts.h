// [XCDE] GitHub #375: customizable Left/Right D-pad actions during field exploration.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

// Called from runtime/hle/input.c (fill_state, player 1) before macro buttons are OR'd in.
void xcde_dpad_shortcut_edge(uint64_t buttons, uint64_t frame);

// Guest patch hooks (games/xcde/patches.py):
// - f_7000535f90 (field menu shortcut validator & dispatcher)
// - f_7000334940 (Main Menu sequence opener)
void xcde_dpad_field_tick(Cpu *c);
void xcde_dpad_field_commit(void);
void xcde_dpad_field_clear(void);
bool xcde_dpad_redirect_main_menu(Cpu *c);

#ifdef __cplusplus
}
#endif
