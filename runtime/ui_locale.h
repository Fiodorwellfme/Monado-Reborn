// [XCDE] UI locale registry: the launcher/F1-menu/performance-overlay languages. Pure C and header-only so the
// settings loader (runtime/host/settings_ini.c), the launcher (tools/launcher/launcher.cpp) and native tests can all
// share it without ImGui or SDL. The translated strings live in translations/ui/strings.tsv, split into per-locale
// runtime files at build time (runtime/ui/i18n.h loads them); this header only knows the locale list and codes.
//
// Adding a language: (1) add its enum/code/endonym here, (2) add a column to translations/ui/strings.tsv (in enum
// order), (3) make sure both font loaders cover its script (glyph ranges + fallback font), (4) translate the column.
#pragma once
#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && defined(XCDE_UI_LOCALE_HAVE_WINDOWS)
// The TU opted in (the two settings loaders): allows the OS-locale fallback in xcde_ui_lang_detect() below.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  // (full include, as in runtime/host/utf8_path.h: shellapi.h etc. stay available)
#endif

enum { XCDE_UI_EN = 0, XCDE_UI_ES = 1, XCDE_UI_JA = 2, XCDE_UI_ZH_TW = 3, XCDE_UI_ZH_CN = 4, XCDE_UI_RU = 5, XCDE_UI_FR = 6, XCDE_UI_DE = 7, XCDE_UI_IT = 8, XCDE_UI_PT_BR = 9, XCDE_UI_LANG_COUNT };

// Persisted in xcde.ini as launcher_lang = <code> (BCP-47-ish). readers of older builds map unknown codes to English.
static const char *const xcde_ui_codes[XCDE_UI_LANG_COUNT] = {"en", "es", "ja", "zh-TW", "zh-CN", "ru", "fr", "de", "it", "pt-BR"};
// Endonyms: shown in the language selector as-is in every language (a language's own name for itself).
static const char *const xcde_ui_names[XCDE_UI_LANG_COUNT] = {"English", "Español", "日本語", "繁體中文", "简体中文", "Русский", "Français", "Deutsch", "Italiano", "Português (Brasil)"};

// Decode one UTF-8 code point at *p, advancing it past the character; an invalid byte is skipped (returns 0).
static inline unsigned int xcde_ui_utf8_next(const unsigned char **pp) {
    const unsigned char *p = *pp;
    unsigned int cp = *p++;
    int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
    if (cp >= 0x80) {
        if (!extra || (*p & 0xC0) != 0x80) { *pp = p; return 0; }  // (invalid lead/continuation: skip a byte and resync)
        cp &= extra == 3 ? 0x07 : extra == 2 ? 0x0F : 0x1F;
        for (int i = 0; i < extra; i++, p++) {
            if ((*p & 0xC0) != 0x80) { *pp = p; return 0; }
            cp = (cp << 6) | (*p & 0x3F);
        }
    }
    *pp = p;
    return cp;
}

// Glyph ranges (start,end pairs + 0 terminator, ImGui style) covering every code point of the endonyms above.
// The selector shows each language's own name in EVERY UI language, so the font atlas must rasterize those glyphs
// even when that language is not the active one - otherwise e.g. the Japanese entry shows as "???" in English.
// `out` holds unsigned short (ImWchar in the default 16-bit build); returns the entries written incl. the 0
// terminator, or 0 if `cap` is too small or a code point does not fit 16 bits (callers then get an empty range).
static inline int xcde_ui_endonym_glyph_ranges(unsigned short *out, int cap) {
    unsigned int cps[64];
    int n = 0;
    for (int li = 0; li < XCDE_UI_LANG_COUNT; li++) {
        const unsigned char *p = (const unsigned char *)xcde_ui_names[li];
        while (p && *p) {
            unsigned int cp = xcde_ui_utf8_next(&p);
            if (!cp) continue;
            if (cp > 0xFFFF) return 0;
            int dup = 0;
            for (int i = 0; i < n; i++) dup |= cps[i] == cp;
            if (dup) continue;
            if (n >= (int)(sizeof cps / sizeof *cps)) return 0;
            cps[n++] = cp;
        }
    }
    for (int i = 1; i < n; i++) {  // (insertion sort: ImGui expects ascending, non-overlapping ranges)
        unsigned int v = cps[i];
        int j = i - 1;
        while (j >= 0 && cps[j] > v) { cps[j + 1] = cps[j]; j--; }
        cps[j + 1] = v;
    }
    int ranges = 0;
    for (int i = 0; i < n; i++) if (!i || cps[i] > cps[i - 1] + 1) ranges++;
    if (2 * ranges + 1 > cap) return 0;
    int o = 0;
    for (int i = 0; i < n;) {
        int j = i;
        while (j + 1 < n && cps[j + 1] == cps[j] + 1) j++;
        out[o++] = (unsigned short)cps[i];
        out[o++] = (unsigned short)cps[j];
        i = j + 1;
    }
    out[o++] = 0;
    return o;
}

static inline char xcde_ui_lower(char c) { return (char)tolower((unsigned char)c); }
// The primary language subtag of a code ("pt-BR" -> "pt", "ja_JP.UTF-8" -> "ja"); "" for empty/invalid input.
static inline void xcde_ui_primary_subtag(const char *code, char *out, size_t cap) {
    size_t n = 0;
    if (code) for (; code[n] && code[n] != '-' && code[n] != '_' && code[n] != '.' && code[n] != '@' && code[n] != ':'; n++) {
        if (n + 1 < cap) out[n] = xcde_ui_lower(code[n]);
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
}
// Split a locale code into language/script/region (each lowercased into a char[16], "" = absent). Separators:
// - _ . @ ("zh-Hans-CN" -> zh/hans/cn, "pt-BR" -> pt//br, "zh_CN.UTF-8" -> zh//cn: the 8-char UTF-8 token is neither
// a 4-letter script nor a 2-letter region, so it is ignored). The script is the 4-letter subtag; the region the
// 2-letter (or 3-digit) one.
static inline void xcde_ui_code_subtags(const char *code, char *lang, char *script, char *region) {
    lang[0] = script[0] = region[0] = 0;
    if (!code) return;
    char tok[16];
    size_t n = 0;
    int part = 0;
    for (size_t i = 0;; i++) {
        char c = code[i];
        int sep = !c || c == '-' || c == '_' || c == '.' || c == '@';
        if (!sep) {
            if (n + 1 < sizeof tok) tok[n++] = xcde_ui_lower(c);
            continue;
        }
        tok[n] = 0;
        if (part == 0) {
            strcpy(lang, tok);
        } else if (!*script && n == 4 && tok[0] >= 'a' && tok[0] <= 'z') {
            strcpy(script, tok);
        } else if (!*region && ((n == 2 && tok[0] >= 'a' && tok[0] <= 'z') || (n == 3 && tok[0] >= '0' && tok[0] <= '9'))) {
            strcpy(region, tok);
        }
        n = 0;
        part++;
        if (!c) break;
    }
}
// Exact (case-insensitive) code match first; then, among codes sharing the primary language, the best script/region
// match wins ("zh-Hans-CN"/"zh_CN" -> zh-CN, "zh-Hant-TW"/"zh-HK" -> zh-TW, "es-ES" -> es; a bare primary takes the
// first registered code for it). -1 if no language matches.
static inline int xcde_ui_lang_find(const char *code) {
    if (!code || !*code) return -1;
    for (int i = 0; i < XCDE_UI_LANG_COUNT; i++) {
        const char *want = xcde_ui_codes[i];
        size_t n = 0;
        while (want[n] && code[n] && xcde_ui_lower(want[n]) == xcde_ui_lower(code[n])) n++;
        if (!want[n] && !code[n]) return i;
    }
    char lang[16], script[16], region[16];
    xcde_ui_code_subtags(code, lang, script, region);
    if (!*lang) return -1;
    int best = -1, best_score = -1;
    for (int i = 0; i < XCDE_UI_LANG_COUNT; i++) {
        char clang[16], cscript[16], cregion[16];
        xcde_ui_code_subtags(xcde_ui_codes[i], clang, cscript, cregion);
        if (strcmp(lang, clang)) continue;
        if (!*cscript) {  // (the registered Chinese codes carry no script: zh-TW/HK/MO imply Hant, zh-CN/SG Hans)
            if (!strcmp(cregion, "tw") || !strcmp(cregion, "hk") || !strcmp(cregion, "mo")) strcpy(cscript, "hant");
            else if (!strcmp(cregion, "cn") || !strcmp(cregion, "sg")) strcpy(cscript, "hans");
        }
        int score = 0;
        if (*region && *cregion && !strcmp(region, cregion)) score += 4;
        if (*script && *cscript && !strcmp(script, cscript)) score += 2;
        if (score > best_score) { best_score = score; best = i; }
    }
    return best;
}
static inline int xcde_ui_lang_parse(const char *code) {
    int lang = xcde_ui_lang_find(code);
    return lang >= 0 ? lang : XCDE_UI_EN;
}
static inline const char *xcde_ui_lang_code(int lang) {
    return lang >= 0 && lang < XCDE_UI_LANG_COUNT ? xcde_ui_codes[lang] : xcde_ui_codes[XCDE_UI_EN];
}
// Language-selector presentation order: registry indices sorted by endonym (byte-wise strcmp, i.e. Unicode
// code-point order for UTF-8), so the menu reads alphabetically by each language's own name (Deutsch, English,
// Español, ..., then Cyrillic, then CJK) while the registry and TSV column order stay the fixed data order.
// Writes XCDE_UI_LANG_COUNT entries to out; returns that count.
static inline int xcde_ui_display_order(int *out) {
    for (int i = 0; i < XCDE_UI_LANG_COUNT; i++) out[i] = i;
    for (int i = 1; i < XCDE_UI_LANG_COUNT; i++) {
        int v = out[i], j = i - 1;
        while (j >= 0 && strcmp(xcde_ui_names[out[j]], xcde_ui_names[v]) > 0) { out[j + 1] = out[j]; j--; }
        out[j + 1] = v;
    }
    return XCDE_UI_LANG_COUNT;
}
// A locale string or LANGUAGE-style list ("ja_JP.UTF-8:en_US.UTF-8"): the first entry we support wins.
static inline int xcde_ui_lang_detect_str(const char *text) {
    if (!text) return -1;
    for (const char *p = text; *p;) {
        const char *end = strchr(p, ':');
        char entry[64];
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n >= sizeof entry) n = sizeof entry - 1;
        memcpy(entry, p, n);
        entry[n] = 0;
        int lang = xcde_ui_lang_find(entry);
        if (lang >= 0) return lang;
        if (!end) break;
        p = end + 1;
    }
    return -1;
}
// First-run default when xcde.ini has no launcher_lang: $XCDE_UI_LANG, then the OS locale, then English.
static inline int xcde_ui_lang_detect(void) {
    const char *env = getenv("XCDE_UI_LANG");
    int lang = xcde_ui_lang_detect_str(env);
    if (lang >= 0) return lang;
    static const char *const vars[] = {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"};
    for (size_t i = 0; i < sizeof vars / sizeof *vars; i++)
        if ((lang = xcde_ui_lang_detect_str(getenv(vars[i]))) >= 0) return lang;
#if defined(_WIN32) && defined(XCDE_UI_LOCALE_HAVE_WINDOWS)
    wchar_t wide[64];
    if (GetUserDefaultLocaleName(wide, (int)(sizeof wide / sizeof *wide)) > 0) {
        char utf8[96];
        if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, (int)sizeof utf8, NULL, NULL) > 0 &&
            (lang = xcde_ui_lang_detect_str(utf8)) >= 0) return lang;
    }
#endif
    return XCDE_UI_EN;
}
