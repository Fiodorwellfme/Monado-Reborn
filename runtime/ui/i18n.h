// [XCDE] UI string lookup: translations are runtime files, not embedded. The build splits
// translations/ui/strings.tsv into one <code>.tsv per locale (msgid<TAB>ctx<TAB>translation, same escapes,
// see translations/ui/README.md); the loaders below read them - $XCDE_UI_LOCALE_DIR, then translations/ui in
// the working directory, then beside the executable - so a translation ships or hotfixes as a file copy.
// Anything missing (or English itself) falls back to the msgid the call sites pass. Rows whose placeholders
// do not match the msgid are skipped.
#pragma once
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ui_locale.h"

#if !defined(XCDE_UI_NO_SDL)
// (SDL3 is linked by every TU that reads UI strings; declared here so this header stays SDL-free to include.)
#ifdef __cplusplus
extern "C" {
#endif
const char *SDL_GetBasePath(void);
#ifdef __cplusplus
}
#endif
#endif

// ---- runtime locale files -------------------------------------------------------------
typedef struct {
    char *msgid;
    size_t msgid_len;
    char *ctx;
    size_t ctx_len;
    char *text;
    size_t text_len;
} XcdeUiRuntimeEntry;
static XcdeUiRuntimeEntry *xcde_ui_runtime_entries[XCDE_UI_LANG_COUNT];
static size_t xcde_ui_runtime_counts[XCDE_UI_LANG_COUNT];
static size_t xcde_ui_runtime_caps[XCDE_UI_LANG_COUNT];
static unsigned char xcde_ui_runtime_done[XCDE_UI_LANG_COUNT];

static inline char *xcde_ui_unescape_dup(const char *s, size_t len, size_t *out_len) {
    char *out = (char *)malloc(len + 1);
    if (!out) { *out_len = 0; return NULL; }
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\\' && i + 1 < len) {
            char n = s[++i];
            char v = n == 'n' ? '\n' : n == 't' ? '\t' : n == 'r' ? '\r' : n == '0' ? 0 : '\\';
            out[o++] = v;
            if (v == '\\' && n != '\\') out[o++] = n;  // (unknown escape: keep both chars, as the generator)
        } else out[o++] = s[i];
    }
    out[o] = 0;
    *out_len = o;
    return out;
}

// One format spec at *pos (the generator's SPEC: "% low"/"75 % of" are literal percents, "%%" is not counted).
// Returns 1 and sets [*start, *start+*slen) when a spec is found, advancing *pos past it.
static inline int xcde_ui_spec_at(const char *s, size_t len, size_t *pos, size_t *start, size_t *slen) {
    size_t i = *pos;
    while (i < len && s[i] != '%') i++;
    if (i >= len) { *pos = i; return 0; }
    size_t j = i + 1, t;
    t = j; while (t < len && isdigit((unsigned char)s[t])) t++;  // (positional digits+$)
    if (t > j && t < len && s[t] == '$') j = t + 1;
    while (j < len && strchr("#0-+\\'", s[j])) j++;  // (flags)
    if (j < len && s[j] == '*') { j++; t = j; while (t < len && isdigit((unsigned char)s[t])) t++; if (t > j && t < len && s[t] == '$') j = t + 1; }
    else while (j < len && isdigit((unsigned char)s[j])) j++;  // (width)
    if (j < len && s[j] == '.') {
        j++;
        if (j < len && s[j] == '*') { j++; t = j; while (t < len && isdigit((unsigned char)s[t])) t++; if (t > j && t < len && s[t] == '$') j = t + 1; }
        else while (j < len && isdigit((unsigned char)s[j])) j++;
    }
    if (j < len && (s[j] == 'h' || s[j] == 'l')) j += (j + 1 < len && s[j + 1] == s[j]) ? 2 : 1;  // (hh/ll/h/l)
    else if (j < len && strchr("jztL", s[j])) j++;
    if (j < len && strchr("diouxXeEfFgGaAcsSpn%", s[j])) {
        *pos = j + 1;
        if (j + 1 - i == 2 && s[i + 1] == '%') return xcde_ui_spec_at(s, len, pos, start, slen);  // ("%%": not a placeholder)
        *start = i; *slen = j + 1 - i;
        return 1;
    }
    *pos = i + 1;
    return xcde_ui_spec_at(s, len, pos, start, slen);
}
// The translation must carry exactly the msgid's specs, in order (same rule gen_ui_strings.py enforces).
static inline int xcde_ui_specs_match(const char *a, size_t alen, const char *b, size_t blen) {
    size_t pa = 0, pb = 0, sa = 0, sla = 0, sb = 0, slb = 0;
    for (;;) {
        int ha = xcde_ui_spec_at(a, alen, &pa, &sa, &sla), hb = xcde_ui_spec_at(b, blen, &pb, &sb, &slb);
        if (!ha || !hb) return !ha && !hb;
        if (sla != slb || memcmp(a + sa, b + sb, sla)) return 0;
    }
}

// One line without its trailing CR/LF (malloc'd; NULL at EOF). Overlong lines come back empty (skipped).
static inline char *xcde_ui_read_line(FILE *f, size_t *out_len) {
    size_t cap = 256, n = 0;
    int over = 0, c = EOF;
    char *buf = (char *)malloc(cap);
    if (!buf) { *out_len = 0; return NULL; }
    while ((c = fgetc(f)) != EOF && c != '\n') {
        if (n + 1 >= cap) {
            if (cap >= (1u << 20)) { over = 1; continue; }
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); *out_len = 0; return NULL; }
            buf = nb;
        }
        if (!over) buf[n++] = (char)c;
    }
    if (c == EOF && n == 0 && !over) { free(buf); *out_len = 0; return NULL; }
    while (n && buf[n - 1] == '\r') n--;
    buf[n] = 0;
    *out_len = over ? 0 : n;
    return buf;
}

// Entry order for the lookup binary search: strcmp(msgid) (stops at an embedded NUL, as the callers' strings
// compare), then strcmp(ctx); full bytes/lengths only break ties so the order stays total and deterministic.
static inline int xcde_ui_entry_cmp(const void *pa, const void *pb) {
    const XcdeUiRuntimeEntry *a = (const XcdeUiRuntimeEntry *)pa, *b = (const XcdeUiRuntimeEntry *)pb;
    int c = strcmp(a->msgid, b->msgid);
    if (c) return c;
    c = strcmp(a->ctx, b->ctx);
    if (c) return c;
    if (a->msgid_len != b->msgid_len) return a->msgid_len < b->msgid_len ? -1 : 1;
    c = a->msgid_len ? memcmp(a->msgid, b->msgid, a->msgid_len) : 0;
    if (c) return c;
    if (a->ctx_len != b->ctx_len) return a->ctx_len < b->ctx_len ? -1 : 1;
    return a->ctx_len ? memcmp(a->ctx, b->ctx, a->ctx_len) : 0;
}

static inline void xcde_ui_load_locale_file(const char *path, int lang) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    int first = 1;
    for (;;) {
        size_t len = 0;
        char *line = xcde_ui_read_line(f, &len);
        if (!line) break;
        if (first) {
            first = 0;
            if (len >= 3 && !memcmp(line, "\xEF\xBB\xBF", 3)) { memmove(line, line + 3, len - 2); len -= 3; }  // (UTF-8 BOM)
        }
        if (!len || (len >= 2 && line[0] == '#' && line[1] == ' ')) { free(line); continue; }
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) { free(line); continue; }
        if ((size_t)(t1 - line) == 5 && !memcmp(line, "msgid", 5) && (size_t)(t2 - t1 - 1) == 3 && !memcmp(t1 + 1, "ctx", 3)) { free(line); continue; }  // (header)
        size_t mlen = 0, clen = 0, tlen = 0;
        char *msg = xcde_ui_unescape_dup(line, (size_t)(t1 - line), &mlen);
        char *ctx = xcde_ui_unescape_dup(t1 + 1, (size_t)(t2 - t1 - 1), &clen);
        char *tr = xcde_ui_unescape_dup(t2 + 1, len - (size_t)(t2 + 1 - line), &tlen);
        free(line);
        if (msg && ctx && tr && tlen && xcde_ui_specs_match(msg, mlen, tr, tlen)) {
            size_t i;
            for (i = 0; i < xcde_ui_runtime_counts[lang]; i++) {  // (a later file/row for the same key replaces it)
                XcdeUiRuntimeEntry *e = &xcde_ui_runtime_entries[lang][i];
                if (e->msgid_len == mlen && !memcmp(e->msgid, msg, mlen) && e->ctx_len == clen && !memcmp(e->ctx, ctx, clen)) break;
            }
            if (i < xcde_ui_runtime_counts[lang]) {
                free(xcde_ui_runtime_entries[lang][i].text);
                xcde_ui_runtime_entries[lang][i].text = tr;
                xcde_ui_runtime_entries[lang][i].text_len = tlen;
                tr = NULL;
            } else if (xcde_ui_runtime_counts[lang] == xcde_ui_runtime_caps[lang]) {
                size_t cap = xcde_ui_runtime_caps[lang] ? xcde_ui_runtime_caps[lang] * 2 : 128;
                XcdeUiRuntimeEntry *nb = (XcdeUiRuntimeEntry *)realloc(xcde_ui_runtime_entries[lang], cap * sizeof *nb);
                if (nb) {
                    xcde_ui_runtime_entries[lang] = nb;
                    xcde_ui_runtime_caps[lang] = cap;
                    XcdeUiRuntimeEntry *e = &nb[xcde_ui_runtime_counts[lang]++];
                    e->msgid = msg; e->msgid_len = mlen;
                    e->ctx = ctx; e->ctx_len = clen;
                    e->text = tr; e->text_len = tlen;
                    msg = ctx = tr = NULL;
                }
            } else {
                XcdeUiRuntimeEntry *e = &xcde_ui_runtime_entries[lang][xcde_ui_runtime_counts[lang]++];
                e->msgid = msg; e->msgid_len = mlen;
                e->ctx = ctx; e->ctx_len = clen;
                e->text = tr; e->text_len = tlen;
                msg = ctx = tr = NULL;
            }
        }
        free(msg);
        free(ctx);
        free(tr);
    }
    fclose(f);
}

static inline void xcde_ui_ensure_runtime_lang(int lang) {
    if (lang <= XCDE_UI_EN || lang >= XCDE_UI_LANG_COUNT || xcde_ui_runtime_done[lang]) return;
    xcde_ui_runtime_done[lang] = 1;  // (set first: a lookup can never reenter the loader)
    char dirs[6][1100];
    int n = 0;
    const char *env = getenv("XCDE_UI_LOCALE_DIR");
    if (env && *env && strlen(env) < sizeof dirs[0]) snprintf(dirs[n++], sizeof dirs[0], "%s", env);
    snprintf(dirs[n++], sizeof dirs[0], "translations/ui");  // (cwd: repo root / package root / game data root)
#if !defined(XCDE_UI_NO_SDL)
    const char *base = SDL_GetBasePath();
    if (base && *base) {
        char b[1024];
        snprintf(b, sizeof b, "%s", base);
        size_t bl = strlen(b);
        while (bl > 1 && (b[bl - 1] == '/' || b[bl - 1] == '\\')) b[--bl] = 0;
        snprintf(dirs[n++], sizeof dirs[0], "%s/translations/ui", b);                   // (beside the exe: build/translations/ui, usr/bin/translations/ui)
        snprintf(dirs[n++], sizeof dirs[0], "%s/../translations/ui", b);                // (build/xcde.exe -> package or repo root)
        snprintf(dirs[n++], sizeof dirs[0], "%s/../Resources/translations/ui", b);      // (macOS .app)
    }
#endif
    const char *code = xcde_ui_codes[lang];
    for (int i = n - 1; i >= 0; i--) {  // (lowest priority first: higher dirs overwrite)
        char path[1200];
        if (snprintf(path, sizeof path, "%s/%s.tsv", dirs[i], code) < (int)sizeof path) xcde_ui_load_locale_file(path, lang);
    }
    if (xcde_ui_runtime_counts[lang] > 1)
        qsort(xcde_ui_runtime_entries[lang], xcde_ui_runtime_counts[lang], sizeof *xcde_ui_runtime_entries[lang], xcde_ui_entry_cmp);
}
// Load every registered language's runtime file now (optional: lookups load lazily).
static inline void xcde_ui_load_locales(void) {
    for (int lang = XCDE_UI_EN + 1; lang < XCDE_UI_LANG_COUNT; lang++) xcde_ui_ensure_runtime_lang(lang);
}

static inline const char *xcde_ui_find_text(int lang, const char *msgid, const char *ctx) {
    const XcdeUiRuntimeEntry *entries = xcde_ui_runtime_entries[lang];
    int lo = 0, hi = (int)xcde_ui_runtime_counts[lang] - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int cmp = strcmp(msgid, entries[mid].msgid);
        if (!cmp) cmp = strcmp(ctx, entries[mid].ctx);
        if (cmp < 0) hi = mid - 1;
        else if (cmp > 0) lo = mid + 1;
        else return entries[mid].text;
    }
    return NULL;
}

static inline const char *xcde_ui_text_ctx(int lang, const char *msgid, const char *ctx) {
    if (!msgid) return "";
    if (lang <= XCDE_UI_EN || lang >= XCDE_UI_LANG_COUNT) return msgid;  // (English is the msgid itself)
    if (!ctx) ctx = "";
    xcde_ui_ensure_runtime_lang(lang);
    const char *text = xcde_ui_find_text(lang, msgid, ctx);
    if (!text && *ctx) text = xcde_ui_find_text(lang, msgid, "");
    return text ? text : msgid;
}
static inline const char *xcde_ui_text(int lang, const char *msgid) { return xcde_ui_text_ctx(lang, msgid, ""); }
// Fill out[0..n) with the catalog strings for a borrowed English item list (combo entries kept in English in code).
static inline void xcde_ui_tr_array(int lang, const char *const *en_items, int n, const char **out) {
    for (int i = 0; i < n; i++) out[i] = xcde_ui_text(lang, en_items[i]);
}
static inline void xcde_ui_tr_array_ctx(int lang, const char *ctx, const char *const *en_items, int n, const char **out) {
    for (int i = 0; i < n; i++) out[i] = xcde_ui_text_ctx(lang, en_items[i], ctx);
}

// Glyph ranges (start,end pairs + 0) covering every code point used in lang's runtime texts, for merging a
// fallback font whose predefined ImGui set does not fit (Chinese: SimplifiedCommon lacks Traditional-only
// characters, ChineseFull rasterizes ~21000 glyphs). Returns entries written incl. the terminator, or 0 if cap
// is too small or a code point exceeds 16 bits. `out` is caller-owned and must outlive the font atlas build.
static inline int xcde_ui_glyph_ranges_for_locale(int lang, unsigned short *out, int cap) {
    if (lang <= XCDE_UI_EN || lang >= XCDE_UI_LANG_COUNT || !out || cap < 1) return 0;
    xcde_ui_ensure_runtime_lang(lang);
    static unsigned char seen[65536];
    memset(seen, 0, sizeof seen);
    for (size_t i = 0; i < xcde_ui_runtime_counts[lang]; i++) {
        const XcdeUiRuntimeEntry *e = &xcde_ui_runtime_entries[lang][i];
        const unsigned char *p = (const unsigned char *)e->text, *end = p + e->text_len;
        while (p < end) {
            unsigned int cp = xcde_ui_utf8_next(&p);
            if (cp > 0xFFFF) { memset(seen, 0, sizeof seen); return 0; }
            if (cp) seen[cp] = 1;
        }
    }
    int ranges = 0;
    for (int cp = 1; cp < 65536; cp++) if (seen[cp] && !seen[cp - 1]) ranges++;
    if (2 * ranges + 1 > cap) { memset(seen, 0, sizeof seen); return 0; }
    int o = 0;
    for (int cp = 1; cp < 65536;) {
        if (!seen[cp]) { cp++; continue; }
        int start = cp;
        while (cp < 65536 && seen[cp]) cp++;
        out[o++] = (unsigned short)start;
        out[o++] = (unsigned short)(cp - 1);
    }
    memset(seen, 0, sizeof seen);
    out[o++] = 0;
    return o;
}

// Dear ImGui's stb_truetype rasterizer only handles TrueType (glyf-outline) fonts, not CFF/OTF (e.g. Noto CJK):
// font fallback candidates are checked with this before loading, so a CFF file is skipped instead of failing.
static inline int xcde_ui_font_table_tag(const unsigned char *dir, int num_tables, const char tag[4]) {
    for (int i = 0; i < num_tables; i++)
        if (!memcmp(dir + i * 16, tag, 4)) return 1;
    return 0;
}
static inline bool xcde_ui_font_is_truetype(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char head[4096];  // (sfnt header + table directory; a face has at most a few dozen tables)
    bool ok = false;
    size_t got = fread(head, 1, sizeof head, f);
    if (got >= 12) {
        long face_off = 0;
        if (!memcmp(head, "ttcf", 4)) {  // (a collection: check the first face)
            face_off = ((long)head[12] << 24) | (head[13] << 16) | (head[14] << 8) | head[15];
            size_t at = 0;
            if (face_off > 0 && fseek(f, face_off, SEEK_SET) == 0) at = fread(head, 1, sizeof head, f);
            got = at;
        } else if (memcmp(head, "\0\1\0\0", 4)) got = 0;  // (not TrueType/OpenType: "OTTO" would be CFF)
        if (got >= 12) {
            int num_tables = (head[4] << 8) | head[5];
            ok = num_tables > 0 && num_tables <= 256 && (size_t)(12 + num_tables * 16) <= got &&
                 xcde_ui_font_table_tag(head + 12, num_tables, "glyf") &&
                 !xcde_ui_font_table_tag(head + 12, num_tables, "CFF ");
        }
    }
    fclose(f);
    return ok;
}