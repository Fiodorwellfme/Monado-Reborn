#ifndef XCDE_VOICE_SUBTITLES_H
#define XCDE_VOICE_SUBTITLES_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool voice_subtitles_available(void);
void voice_subtitles_set_enabled(bool enabled);
bool voice_subtitles_uses_glyph(unsigned code);
const char *voice_subtitle_standard_font(void);

#define VOICE_SUBTITLE_ROWS 2
#define VOICE_SUBTITLE_PARTY_ROWS 3
#define VOICE_SUBTITLE_SECOND_PANE_Y 4.f

// Return up to two active captions, newest first. Strings live for the process.
int voice_subtitles_active(const char *text[VOICE_SUBTITLE_ROWS], float opacity[VOICE_SUBTITLE_ROWS]);

#ifdef __cplusplus
}
#endif

#endif
