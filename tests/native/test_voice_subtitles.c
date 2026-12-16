// Synthetic packet pairs and catalogs are supplied by test_voice_subtitles.py.
#include "services/hwopus.c"
#include <assert.h>

static bool swap_enabled;
const char *settings_language(void) { return "fr"; }
const char *textswap_target_language(void) { return "en-US"; }
bool textswap_is_active(void) { return true; }
bool textswap_enabled(void) { return swap_enabled; }
void plat_data_dir(char *buf, size_t size) { snprintf(buf, size, "."); }
bool plat_exe_path(char *buf, size_t size) { return false; }
uint64_t plat_now_ns(void) { return 1000000000; }
void rt_logf(const char *fmt, ...) {}

static void check_caption(const char *expected) {
    const char *text[VOICE_SUBTITLE_ROWS];
    float opacity[VOICE_SUBTITLE_ROWS];
    assert(voice_subtitles_active(text, opacity) > 0);
    assert(!strcmp(text[0], expected));
}

static void check_clip(int first, const char *expected) {
    uint8_t packet[32];
    uint64_t previous = 0;
    for (int i = 0; i < 2; ++i) {
        memset(packet, first + i, sizeof packet);
        voice_packet(&previous, packet, sizeof packet);
    }
    check_caption(expected);
}

int main(void) {
    check_clip(1, "FR-JA1");
    // Toggling the language updates the visible caption without another packet.
    swap_enabled = true;
    check_caption("JA1");
    swap_enabled = false;
    check_caption("FR-JA1");

    check_clip(5, "EN1");
    check_clip(3, "JA2");
    check_clip(7, "FR-EN2");
}
