#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Cpu;

// Live game-text language swap (runtime/hle/textswap.c): hooks the MonoLib
// layout text setter, substitutes strings from the second language's BDAT
// tables at set time, and replays every live label on toggle so on-screen
// text swaps without reopening a menu or advancing dialogue.
void textswap_set_enabled(bool enabled);
bool textswap_enabled(void);
bool textswap_is_active(void);  // boot-time master snapshot: false = feature fully inert this session
bool textswap_toggle(void);
const char *textswap_target_name(void);
const char *textswap_target_language(void);  // g_language_codes entry for the swap target (e.g. "en-US")
void textswap_tick(struct Cpu *c, uint64_t frame);

#ifdef __cplusplus
}
#endif
