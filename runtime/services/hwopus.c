// hwopus: the system's hardware Opus decoder, over libopus (FR-041, ADR 0008).  [XCDE]
// Wwise (inside the game) hands it Switch-format packets: 4-byte big-endian payload size, 4-byte final range, payload.
#include "../diag/diag.h"
#include <opus/opus.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

// The Wwise Switch Opus stream reaches hwopus with its packet bytes intact.
// Match two consecutive packet prefixes from the start of a localized clip.
#include "voice_subtitles.h"
#include "../hle/textswap.h"  // [XCDE] effective swap state + target language, for swapped subtitle lines
#include "../host/utf8_path.h"
#include "../platform.h"
#include "../settings.h"
#include <SDL3/SDL_stdinc.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>

typedef struct {
    uint64_t first, second;
    uint32_t media_id, duration_ms;
    char *text;
    char *alt_text;  // [XCDE] swap-target language line for the same media (NULL = none)
    bool has_dub_text;
} VoiceCaption;

static VoiceCaption *voice_catalog;
static size_t voice_count, voice_capacity;
static uint8_t voice_glyphs[65536 / 8];
static pthread_once_t voice_load_once = PTHREAD_ONCE_INIT;
static _Atomic bool voice_enabled = true;
static pthread_mutex_t voice_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    const VoiceCaption *caption;
    uint64_t expires;
} voice_active[VOICE_SUBTITLE_ROWS];

static int voice_compare(const void *a, const void *b) {
    const VoiceCaption *left = a, *right = b;
    if (left->first != right->first) return left->first < right->first ? -1 : 1;
    return (left->second > right->second) - (left->second < right->second);
}

static const char *voice_locale_for(const char *language) {
    if (!strcmp(language, "zh-CN")) return "zh-Hans";
    const char *const localized[] = {"ja", "es", "fr", "de", "it", "ko", "zh-Hans", "zh-Hant"};
    for (unsigned i = 0; i < sizeof localized / sizeof *localized; ++i)
        if (!strcmp(language, localized[i])) return localized[i];
    return "en-US";
}

static const char *voice_subtitle_locale(void) { return voice_locale_for(settings_language()); }  // [XCDE]

const char *voice_subtitle_standard_font(void) {
    const char *locale = voice_subtitle_locale();
    if (!strcmp(locale, "ko")) return "font/standard_kr.wifnt";
    if (!strcmp(locale, "zh-Hans")) return "font/standard_cn.wifnt";
    if (!strcmp(locale, "zh-Hant")) return "font/standard_tw.wifnt";
    return "font/standard.wifnt";
}

static const char *voice_catalog_language(const char *locale) {
    static const struct { const char *locale, *name; } catalogs[] = {
        {"en-US", "english"}, {"fr", "french"},
        {"de", "german"}, {"es", "spanish"},
        {"it", "italian"}, {"ja", "japanese"},
        {"ko", "korean"}, {"zh-Hans", "simplified-chinese"},
        {"zh-Hant", "traditional-chinese"},
    };
    for (unsigned i = 0; i < sizeof catalogs / sizeof *catalogs; ++i)
        if (!strcmp(locale, catalogs[i].locale)) return catalogs[i].name;
    return catalogs[0].name;
}

static FILE *voice_catalog_in(const char *dir, const char *name, const char *legacy) {
    char path[1200];
    int size = snprintf(path, sizeof path, "%s/translations/%s", dir, name);
    FILE *file = size > 0 && (size_t)size < sizeof path ? xcde_utf8_fopen(path, "rb") : NULL;
    if (!file && legacy) {
        size = snprintf(path, sizeof path, "%s/%s", dir, legacy);
        if (size > 0 && (size_t)size < sizeof path) file = xcde_utf8_fopen(path, "rb");
    }
    return file;
}

static FILE *voice_catalog_open(const char *name, const char *legacy) {
    char dir[1100];
    FILE *file = NULL;
    if (xcde_utf8_getenv("LARECOMP_DATA_ROOT", dir, sizeof dir) && *dir)
        file = voice_catalog_in(dir, name, legacy);
    if (!file) file = voice_catalog_in(".", name, legacy);
#ifndef _WIN32
    if (!file) {
        plat_data_dir(dir, sizeof dir);
        file = voice_catalog_in(dir, name, legacy);
    }
#endif
    if (!file && plat_exe_path(dir, sizeof dir)) {
        char *slash = strrchr(dir, '/'), *backslash = strrchr(dir, '\\');
        if (backslash && (!slash || backslash > slash)) slash = backslash;
        if (slash) {
            *slash = '\0';
            file = voice_catalog_in(dir, name, legacy);
        }
    }
    return file;
}

static bool voice_append(VoiceCaption entry) {
    if (voice_count == voice_capacity) {
        size_t capacity = voice_capacity ? voice_capacity * 2 : 32;
        VoiceCaption *entries = realloc(voice_catalog, capacity * sizeof *entries);
        if (!entries) return false;
        voice_catalog = entries;
        voice_capacity = capacity;
    }
    voice_catalog[voice_count++] = entry;
    return true;
}

static const VoiceCaption *voice_find_media(uint32_t media_id, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (voice_catalog[i].media_id == media_id) return &voice_catalog[i];
    return NULL;
}

static void voice_record_glyphs(const char *text) {
    for (const char *p = text; *p;) {
        const uint32_t code = SDL_StepUTF8(&p, NULL);
        if (code < 65536) voice_glyphs[code / 8] |= 1u << (code % 8);
    }
}

static void voice_read_catalog(FILE *file, bool fallback) {
    char line[2048];
    while (fgets(line, sizeof line, file)) {
        size_t length = strcspn(line, "\r\n");
        if (length == sizeof line - 1) {
            int ch;
            while ((ch = fgetc(file)) != EOF && ch != '\n') {}
            continue;
        }
        line[length] = '\0';
        VoiceCaption entry = {0};
        int end = 0;
        if (sscanf(line, "%" SCNx64 "\t%" SCNx64 "\t%" SCNu32 "\t%" SCNu32 "%n",
                   &entry.first, &entry.second, &entry.media_id, &entry.duration_ms, &end) != 4 ||
            line[end] != '\t' || !line[end + 1] || !entry.duration_ms || entry.duration_ms > 60000)
            continue;
        if (fallback && voice_find_media(entry.media_id, voice_count)) continue;
        entry.text = strdup(line + end + 1);
        if (!entry.text) break;
        if (!voice_append(entry)) {
            free(entry.text);
            break;
        }
        voice_record_glyphs(entry.text);
    }
    fclose(file);
}

static void voice_read_english_matches(FILE *file, size_t caption_count) {
    char line[128];
    while (fgets(line, sizeof line, file)) {
        VoiceCaption entry = {0};
        if (sscanf(line, "%" SCNx64 "\t%" SCNx64 "\t%" SCNu32 "\t%" SCNu32,
                   &entry.first, &entry.second, &entry.media_id, &entry.duration_ms) != 4 ||
            !entry.duration_ms || entry.duration_ms > 60000)
            continue;
        const VoiceCaption *caption = voice_find_media(entry.media_id, caption_count);
        if (!caption || !voice_compare(caption, &entry)) continue;
        entry.text = caption->text;
        if (!voice_append(entry)) break;
    }
    fclose(file);
}

// The dub catalog adds a reviewed text field to rows from english-voice-matches.tsv.
static void voice_read_dub_catalog(FILE *file, size_t caption_count) {
    char line[2048];
    while (fgets(line, sizeof line, file)) {
        size_t length = strcspn(line, "\r\n");
        if (length == sizeof line - 1) {
            int ch;
            while ((ch = fgetc(file)) != EOF && ch != '\n') {}
            continue;
        }
        line[length] = '\0';
        VoiceCaption key = {0};
        int end = 0;
        if (sscanf(line, "%" SCNx64 "\t%" SCNx64 "\t%" SCNu32 "\t%" SCNu32 "%n",
                   &key.first, &key.second, &key.media_id, &key.duration_ms, &end) != 4 ||
            line[end] != '\t' || !line[end + 1])
            continue;
        for (size_t i = caption_count; i < voice_count; ++i) {
            VoiceCaption *entry = &voice_catalog[i];
            if (entry->has_dub_text || entry->media_id != key.media_id || voice_compare(entry, &key))
                continue;
            char *text = strdup(line + end + 1);
            if (text) {
                entry->text = text;
                entry->has_dub_text = true;
                voice_record_glyphs(text);
            }
            break;
        }
    }
    fclose(file);
}

// [XCDE] Swap-target lines keyed by media ID: while the text-swap latch is
// effective, voice_subtitles_active returns these instead of the boot lines.
static void voice_read_alt_catalog(FILE *file) {
    char line[2048];
    while (fgets(line, sizeof line, file)) {
        size_t length = strcspn(line, "\r\n");
        if (length == sizeof line - 1) {
            int ch;
            while ((ch = fgetc(file)) != EOF && ch != '\n') {}
            continue;
        }
        line[length] = '\0';
        uint64_t first, second;
        uint32_t media_id, duration_ms;
        int end = 0;
        if (sscanf(line, " %" SCNx64 "\t%" SCNx64 "\t%" SCNu32 "\t%" SCNu32 "%n",
                   &first, &second, &media_id, &duration_ms, &end) != 4 ||
            line[end] != '\t' || !line[end + 1] || !duration_ms || duration_ms > 60000)
            continue;
        (void)first; (void)second;
        for (size_t i = 0; i < voice_count; ++i) {
            VoiceCaption *entry = &voice_catalog[i];
            if (entry->media_id != media_id || entry->alt_text) continue;
            entry->alt_text = strdup(line + end + 1);
            if (!entry->alt_text) break;
            voice_record_glyphs(entry->alt_text);
        }
    }
    fclose(file);
}

static void voice_load(void) {
    const char *locale = voice_subtitle_locale();
    const bool is_english = !strcmp(locale, "en-US");
    const char *language = voice_catalog_language(locale);
    char name[64], legacy[64];
    snprintf(name, sizeof name, "%s-subtitles.tsv", language);
    snprintf(legacy, sizeof legacy, "japanese-subtitles.%s.tsv", locale);
    FILE *file = voice_catalog_open(name, is_english ? "japanese-subtitles.tsv" : legacy);
    if (file) voice_read_catalog(file, false);
    if (!is_english) {
        file = voice_catalog_open("english-subtitles.tsv", "japanese-subtitles.tsv");
        if (file) voice_read_catalog(file, true);
    }
    if (voice_count) {
        const size_t caption_count = voice_count;
        file = voice_catalog_open("english-voice-matches.tsv", NULL);
        if (file) voice_read_english_matches(file, caption_count);
        // [XCDE] T-VOICE-LOCALES. Both dubs share media IDs. Resolve English audio independently so a
        // translated Japanese line cannot mask the matching English performance.
        if (!is_english) {
            snprintf(name, sizeof name, "%s-dub-subtitles.tsv", language);
            file = voice_catalog_open(name, NULL);
            if (file) voice_read_dub_catalog(file, caption_count);
        }
        file = voice_catalog_open("english-dub-subtitles.tsv", NULL);
        if (file) voice_read_dub_catalog(file, caption_count);
        {   // [XCDE] target-language lines, matched by media ID, for live subtitle swapping
            const char *target = voice_locale_for(textswap_target_language());
            if (textswap_is_active() && strcmp(target, locale)) {  // [XCDE] boot-disabled: no alt catalogs, exactly as if unimplemented
                snprintf(name, sizeof name, "%s-subtitles.tsv", voice_catalog_language(target));
                file = voice_catalog_open(name, NULL);
                if (file) voice_read_alt_catalog(file);
            }
        }
        qsort(voice_catalog, voice_count, sizeof *voice_catalog, voice_compare);
        LOG("[voice-subtitles] Loaded %zu clips (%s) and %zu English voice matches\n",
            caption_count, locale, voice_count - caption_count);
    }
}

bool voice_subtitles_available(void) {
    pthread_once(&voice_load_once, voice_load);
    return voice_count != 0;
}

bool voice_subtitles_uses_glyph(unsigned code) {
    return voice_subtitles_available() && code < 65536 && (voice_glyphs[code / 8] & (1u << (code % 8)));
}

void voice_subtitles_set_enabled(bool enabled) {
    pthread_mutex_lock(&voice_lock);
    atomic_store(&voice_enabled, enabled);
    if (!enabled) memset(voice_active, 0, sizeof voice_active);
    pthread_mutex_unlock(&voice_lock);
}

static void voice_packet(uint64_t *previous, const uint8_t *payload, uint32_t length) {
    if (!atomic_load(&voice_enabled) || !voice_subtitles_available()) {
        *previous = 0;
        return;
    }
    if (length < 32) {
        *previous = 0;
        return;
    }
    uint64_t hash = UINT64_C(14695981039346656037);
    for (unsigned i = 0; i < 32; ++i) {
        hash ^= payload[i];
        hash *= UINT64_C(1099511628211);
    }
    VoiceCaption key = {.first = *previous, .second = hash};
    *previous = hash;

    const VoiceCaption *entry = bsearch(&key, voice_catalog, voice_count,
                                       sizeof *voice_catalog, voice_compare);
    if (!entry) return;
    // Refuse ambiguous signatures from identical clips.
    if ((entry > voice_catalog && !voice_compare(entry, entry - 1)) ||
        (entry + 1 < voice_catalog + voice_count && !voice_compare(entry, entry + 1)))
        return;

    uint64_t now = plat_now_ns();
    uint32_t duration = entry->duration_ms < 1200 ? 1200 : entry->duration_ms;
    pthread_mutex_lock(&voice_lock);
    if (!atomic_load(&voice_enabled)) {
        pthread_mutex_unlock(&voice_lock);
        return;
    }
    if (voice_active[0].caption != entry || voice_active[0].expires <= now) {
        // A replay during its fade refreshes the same card.
        if (voice_active[0].caption != entry) voice_active[1] = voice_active[0];
        voice_active[0].caption = entry;
        voice_active[0].expires = now + (uint64_t)duration * 1000000;
    }
    pthread_mutex_unlock(&voice_lock);
    LOG("[voice-subtitles] Media %" PRIu32 "\n", entry->media_id);
}

int voice_subtitles_active(const char *text[VOICE_SUBTITLE_ROWS], float opacity[VOICE_SUBTITLE_ROWS]) {
    const uint64_t fade_ns = 240000000;
    uint64_t now = plat_now_ns();
    int count = 0;
    pthread_mutex_lock(&voice_lock);
    for (int i = 0; i < VOICE_SUBTITLE_ROWS; ++i) {
        const typeof(voice_active[0]) *voice = &voice_active[i];
        if (!voice->caption || now >= voice->expires + fade_ns) continue;
        const float t = now <= voice->expires ? 0.f : (float)(now - voice->expires) / fade_ns;
        text[count] = textswap_enabled() && voice->caption->alt_text ? voice->caption->alt_text : voice->caption->text;  // [XCDE] swapped language while the latch is effective
        opacity[count++] = 1.f - t * t * (3.f - 2.f * t);
    }
    pthread_mutex_unlock(&voice_lock);
    return count;
}

typedef struct {
    OpusDecoder *dec;
    int rate, channels;
    uint64_t voice_previous;
} Decoder;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void decoder_close(Service *s) {
    Decoder *d = s->state;
    if (d) { if (d->dec) opus_decoder_destroy(d->dec); free(d); s->state = NULL; }
}

// one packet -> interleaved s16; returns result code, fills consumed (bytes of the packet incl. header) and samples
static int decode(Decoder *d, IpcReq *req, int32_t *consumed, int32_t *samples) {
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    *consumed = 0, *samples = 0;
    if (!d || !d->dec || !in || !out || in->size < 8) return 1;
    const uint8_t *pkt = (const uint8_t *)(uintptr_t)in->addr;
    uint32_t payload = be32(pkt);
    if (payload > in->size - 8 || payload > INT32_MAX - 8) return 1;
    int max_frame = (int)(out->size / (2u * (unsigned)d->channels));
    int n = opus_decode(d->dec, pkt + 8, (opus_int32)payload, (opus_int16 *)(uintptr_t)out->addr, max_frame, 0);
    if (n < 0) { LOG("[hwopus] opus_decode failed: %d\n", n); return 1; }
    voice_packet(&d->voice_previous, pkt + 8, payload);
    *consumed = (int32_t)(payload + 8);
    *samples = n;
    return 0;
}

static void decoder(Service *s, IpcReq *req, IpcResp *resp) {
    Decoder *d = s->state;
    int32_t consumed, samples;
    switch (req->cmd) {
    case 0:  // DecodeInterleavedOld
        if (decode(d, req, &consumed, &samples)) { resp->result = MAKE_RESULT(111, 3); break; }
        OUT(int32_t, 0) = consumed, OUT(int32_t, 4) = samples;
        resp_size(resp, 8);
        break;
    case 4:  // DecodeInterleavedWithPerfOld
    case 6:  // DecodeInterleavedWithPerfAndResetOld(reset_context)
    case 8:  // DecodeInterleaved(reset_context) (what SDK 9.3.1's nn::codec uses)
        if (req->cmd != 4 && IN(uint8_t, 0) && d && d->dec) {
            opus_decoder_ctl(d->dec, OPUS_RESET_STATE);
            d->voice_previous = 0;
        }
        if (decode(d, req, &consumed, &samples)) { resp->result = MAKE_RESULT(111, 3); break; }
        OUT(int32_t, 0) = consumed, OUT(int32_t, 4) = samples;
        OUT(uint64_t, 8) = 0;  // time taken (perf)
        resp_size(resp, 16);
        break;
    case 1: break;  // SetContext
    default: diag_unimplemented("ipc", "[hwopus] IHardwareOpusDecoder cmd %u", req->cmd);
    }
}

static uint32_t work_size(uint32_t channels) {
    int sz = opus_decoder_get_size((int)channels);
    return (uint32_t)((sz + 0x400 + 0xFFF) & ~0xFFF);
}

SERVICE("hwopus", hwopus) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // OpenHardwareOpusDecoder(params{rate, channels}, work_buffer_size) -> IHardwareOpusDecoder
        Decoder *d = calloc(1, sizeof *d);
        d->rate = (int)IN(uint32_t, 0), d->channels = (int)IN(uint32_t, 4);
        int err = 0;
        d->dec = opus_decoder_create(d->rate, d->channels, &err);
        if (!d->dec) LOG("[hwopus] opus_decoder_create(%d, %d) failed: %d\n", d->rate, d->channels, err);
        Service *dec = service_new("IHardwareOpusDecoder", decoder, d);
        dec->on_close = decoder_close;
        ipc_return_object(resp, dec);
        break;
    }
    case 1:  // GetWorkBufferSize(params) -> u32
        OUT(uint32_t, 0) = work_size(IN(uint32_t, 4));
        resp_size(resp, 4);
        break;
    case 3:  // GetWorkBufferSizeForMultiStream
        OUT(uint32_t, 0) = work_size(2);
        resp_size(resp, 4);
        break;
    default: diag_unimplemented("ipc", "[hwopus] cmd %u", req->cmd); resp_size(resp, 0x10);
    }
}
