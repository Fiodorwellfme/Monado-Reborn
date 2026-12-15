// Live game-text language swap: read the dialogue/menus in one language,
// toggle, and every label already on screen repaints in the other language.
//
// The guest snapshots its system language once at boot and loads BDAT text
// tables from romfs/bdat/<folder>/, so changing the served language cannot
// repaint labels that already copied their string. Instead, lifter entry
// hooks (games/xcde/patches.py) capture every label set at the MonoLib text
// setters and final sinks in registries keyed by (layout, group, part) and
// by part object, always storing the boot-language string:
//   - with the latch on, sets are substituted in place: at the final sinks
//     via the host-side pair map (built with the xbdat parser in
//     services/bdat_patch.h; language tables are row-aligned), and at BDAT
//     resolution (f_70005108e0) by pointing the resolver at a descrambled
//     guest copy of the target-language table, so measuring code sees the
//     target text too,
//   - toggling replays the original setters for every live label on the
//     guest thread (party_game_tick): plain and BDAT-struct setters for
//     menus, the dialogue controller for message pages, so current
//     menus/dialogue repaint in place with correct styles and sizing.
// The second language is g_settings.language2 (auto: ja <-> en-US). Pairs
// that need a different boot font (ko/zh) still show boxes for glyphs the
// boot font lacks; those swaps remain restart territory.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../cpu.h"
#include "../diag/diag.h"
#include "../hle.h"
#include "../rt.h"
#include "../services/bdat_patch.h"
#include "../services/game_files.h"
#include "../settings.h"
#include "textswap.h"

#define TS_SETTER 0x70001b4570ull   // Layout::SetText(handle, partPath, text)
#define TS_SETTER2 0x70001b45e0ull  // sibling overload ({table*, row} struct)
#define TS_MAX_TEXT 8192
#define TS_MAX_PART 256
#define TS_REGISTRY 8192  // round-robin eviction at 1024 overwrote live menu slots during submenu spam (entries then skipped as not-current and stayed frozen)

// Every *_ms.bdat in romfs/bdat/<lang>/ on the 2.0.0 dump, sorted.
static const char *const ts_files[] = {
    "bdat_common_ms.bdat", "bdat_ma0101_ms.bdat", "bdat_ma0201_ms.bdat", "bdat_ma0301_ms.bdat",
    "bdat_ma0401_ms.bdat", "bdat_ma0402_ms.bdat", "bdat_ma0501_ms.bdat", "bdat_ma0601_ms.bdat",
    "bdat_ma0701_ms.bdat", "bdat_ma0901_ms.bdat", "bdat_ma1001_ms.bdat", "bdat_ma1101_ms.bdat",
    "bdat_ma1201_ms.bdat", "bdat_ma1202_ms.bdat", "bdat_ma1301_ms.bdat", "bdat_ma1401_ms.bdat",
    "bdat_ma1501_ms.bdat", "bdat_ma1601_ms.bdat", "bdat_ma1701_ms.bdat", "bdat_ma1901_ms.bdat",
    "bdat_ma2001_ms.bdat", "bdat_ma2501_ms.bdat", "bdat_ma2601_ms.bdat", "bdat_ma5001_ms.bdat",
    "bdat_menu_arts_ms.bdat", "bdat_menu_award_ms.bdat", "bdat_menu_item_ms.bdat", "bdat_menu_kzn_ms.bdat",
    "bdat_menu_mes_ms.bdat", "bdat_menu_psv_ms.bdat", "bdat_menu_slog_ms.bdat", "bdat_menu_ttrl_ms.bdat",
    "bdat_qt0101_ms.bdat", "bdat_qt0201_ms.bdat", "bdat_qt0301_ms.bdat", "bdat_qt0401_ms.bdat",
    "bdat_qt0501_ms.bdat", "bdat_qt0601_ms.bdat", "bdat_qt0701_ms.bdat", "bdat_qt0901_ms.bdat",
    "bdat_qt1001_ms.bdat", "bdat_qt1101_ms.bdat", "bdat_qt1201_ms.bdat", "bdat_qt1202_ms.bdat",
    "bdat_qt1301_ms.bdat", "bdat_qt1401_ms.bdat", "bdat_qt1501_ms.bdat", "bdat_qt1601_ms.bdat",
    "bdat_qt1701_ms.bdat", "bdat_qt1901_ms.bdat", "bdat_qt2001_ms.bdat", "bdat_qt2101_ms.bdat",
    "bdat_qt2201_ms.bdat", "bdat_qt2301_ms.bdat", "bdat_qt2401_ms.bdat", "bdat_qt2501_ms.bdat",
    "bdat_qt2601_ms.bdat", "bdat_trial_ms.bdat", "caption_ms.bdat", "code_ms.bdat", "script_msg_ms.bdat",
};

// ---- language -> romfs bdat folder -------------------------------------------------

static const char *ts_folder_for_code(const char *code) {
    if (!strcmp(code, "ja")) return "jp";
    if (!strcmp(code, "fr")) return "fr";
    if (!strcmp(code, "de")) return "ge";
    if (!strcmp(code, "it")) return "it";
    if (!strcmp(code, "es")) return "sp";
    if (!strcmp(code, "ko")) return "kr";
    if (!strcmp(code, "zh-Hant")) return "tw";
    if (!strcmp(code, "zh-CN") || !strcmp(code, "zh-Hans")) return "cn";
    return "gb";  // en-US / en-GB / nl / pt / ru / auto: the folders this copy has
}

static const char *ts_boot_folder(void) {
    static const char *folder;
    if (!folder) folder = ts_folder_for_code(settings_language());
    return folder;
}

// The swap target as a g_language_codes index: the explicit second language
// when its folder differs from the boot folder, else ja <-> en-US.
static int ts_target_index(void) {
    int want = g_settings.language2;
    if (want > 0 && want < N_LANGUAGES &&
        strcmp(ts_folder_for_code(g_language_codes[want]), ts_boot_folder()))
        return want;
    return !strcmp(ts_boot_folder(), "jp") ? 2 : 1;  // en-US : ja
}

// ---- boot-language string -> target-language string map ---------------------------

typedef struct {
    char *key, *val;
    uint32_t klen, vlen;
    uint64_t hash;
} TsEntry;

static TsEntry *ts_map;
static size_t ts_map_cap, ts_map_count;
static TsEntry *ts_pairs;  // every aligned pair, incl. duplicate boot strings (reverse/substitution lookups)
static size_t ts_pairs_count, ts_pairs_cap;
static int ts_map_target = -1;  // g_language_codes index the map was built for
static pthread_mutex_t ts_map_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t ts_hash(const char *s, size_t n) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ull;
    }
    return h;
}

static TsEntry *ts_map_find(const char *s, size_t n, uint64_t h) {
    if (!ts_map_cap) return NULL;
    size_t at = (size_t)h & (ts_map_cap - 1);
    while (ts_map[at].key) {
        if (ts_map[at].hash == h && ts_map[at].klen == n && !memcmp(ts_map[at].key, s, n)) return &ts_map[at];
        at = (at + 1) & (ts_map_cap - 1);
    }
    return NULL;
}

static void ts_map_grow(void) {
    size_t ncap = ts_map_cap ? ts_map_cap * 2 : 1u << 16;
    TsEntry *fresh = calloc(ncap, sizeof *fresh);
    if (!fresh) return;
    for (size_t i = 0; i < ts_map_cap; i++) {
        if (!ts_map[i].key) continue;
        size_t at = (size_t)ts_map[i].hash & (ncap - 1);
        while (fresh[at].key) at = (at + 1) & (ncap - 1);
        fresh[at] = ts_map[i];
    }
    free(ts_map);
    ts_map = fresh;
    ts_map_cap = ncap;
}

static void ts_pairs_append(const char *k, size_t kn, const char *v, size_t vn) {
    if (ts_pairs_count == ts_pairs_cap) {
        size_t ncap = ts_pairs_cap ? ts_pairs_cap * 2 : 1u << 16;
        TsEntry *fresh = realloc(ts_pairs, ncap * sizeof *fresh);
        if (!fresh) return;
        ts_pairs = fresh, ts_pairs_cap = ncap;
    }
    TsEntry *e = &ts_pairs[ts_pairs_count];
    e->key = malloc(kn + 1);
    e->val = malloc(vn + 1);
    if (!e->key || !e->val) {
        free(e->key), free(e->val);
        e->key = e->val = NULL;
        return;
    }
    memcpy(e->key, k, kn + 1);
    memcpy(e->val, v, vn + 1);
    e->klen = (uint32_t)kn;
    e->vlen = (uint32_t)vn;
    e->hash = ts_hash(k, kn);
    ts_pairs_count++;
}

static void ts_map_insert(const char *k, size_t kn, const char *v, size_t vn) {
    if (!kn || !*k) return;
    uint64_t h = ts_hash(k, kn);
    ts_pairs_append(k, kn, v, vn);  // kept even when the boot string is a duplicate (its target may differ by context)
    if (ts_map_find(k, kn, h)) return;
    if (!ts_map_cap || (ts_map_count + 1) * 10 > ts_map_cap * 7) ts_map_grow();
    if (!ts_map_cap) return;
    size_t at = (size_t)h & (ts_map_cap - 1);
    while (ts_map[at].key) at = (at + 1) & (ts_map_cap - 1);
    ts_map[at].key = malloc(kn + 1);
    ts_map[at].val = malloc(vn + 1);
    if (!ts_map[at].key || !ts_map[at].val) {
        free(ts_map[at].key), free(ts_map[at].val);
        ts_map[at].key = ts_map[at].val = NULL;
        return;
    }
    memcpy(ts_map[at].key, k, kn + 1);
    memcpy(ts_map[at].val, v, vn + 1);
    ts_map[at].klen = (uint32_t)kn;
    ts_map[at].vlen = (uint32_t)vn;
    ts_map[at].hash = h;
    ts_map_count++;
}

static const char *ts_lookup(const char *s, size_t n, uint32_t *out_len) {
    TsEntry *e = ts_map_find(s, n, ts_hash(s, n));
    if (!e) return NULL;
    *out_len = e->vlen;
    return e->val;
}


// The pair for s, malloc-copied under the lock (a target change rebuilds and
// frees the map; callers must not hold its strings across that).
static char *ts_translate_copy(const char *s, size_t n, uint32_t *out_len) {
    pthread_mutex_lock(&ts_map_lock);
    uint32_t olen = 0;
    const char *other = ts_lookup(s, n, &olen);
    char *copy = NULL;
    if (other) {
        copy = malloc((size_t)olen + 1);
        if (copy) {
            memcpy(copy, other, (size_t)olen + 1);
            *out_len = olen;
        }
    }
    pthread_mutex_unlock(&ts_map_lock);
    return copy;
}

// Stock target-language rows the game itself hides ([ML:undisp ]): the same
// (table, row) has no displayed text in the target language (its content is
// carried by a neighbouring merged row). The pair map repeats that
// row for this beat; the resolve hook points the hidden
// row's cell in our guest table copy at that repeated line, so fresh lines and
// replays (be50, struct setter, controller) all resolve to it.
static bool ts_is_undisp(const char *s, size_t n) {
    static const char marker[] = "[ML:undisp ]";
    return s && n == sizeof marker - 1 && !memcmp(s, marker, n);
}

static bool ts_map_has(const char *s, size_t n) {
    pthread_mutex_lock(&ts_map_lock);
    bool hit = ts_map_find(s, n, ts_hash(s, n)) != NULL;
    pthread_mutex_unlock(&ts_map_lock);
    return hit;
}

static bool ts_map_built(void) {
    pthread_mutex_lock(&ts_map_lock);
    bool built = ts_map_count != 0;
    pthread_mutex_unlock(&ts_map_lock);
    return built;
}

// Length in UTF-16 code units (the unit of f_700057bb60's x4 length argument).
static uint32_t ts_utf16_len(const char *s, size_t n) {
    uint32_t units = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x80) {
            units++;
            continue;
        }
        uint32_t cp;
        size_t adv;
        if ((ch & 0xe0) == 0xc0 && i + 1 < n) {
            cp = ch & 0x1f;
            adv = 1;
        } else if ((ch & 0xf0) == 0xe0 && i + 2 < n) {
            cp = ch & 0x0f;
            adv = 2;
        } else if ((ch & 0xf8) == 0xf0 && i + 3 < n) {
            cp = ch & 7;
            adv = 3;
        } else {
            units++;
            continue;
        }
        for (size_t k = 0; k < adv; k++)
            cp = (cp << 6) | ((unsigned char)s[i + 1 + k] & 0x3f);
        units += cp > 0xFFFF ? 2 : 1;
        i += adv;
    }
    return units;
}

static char *ts_string_block(const XBdatTable *t, uint32_t *len_out) {
    uint32_t off = xbdat_u32(t->raw + 24), len = xbdat_u32(t->raw + 28);
    char *blk = malloc(len ? len : 1);
    if (!blk) {
        *len_out = 0;
        return NULL;
    }
    memcpy(blk, t->raw + off, len);
    if (xbdat_u16(t->raw + 4) & 2) xbdat_descramble((uint8_t *)blk, 0, len, xbdat_u16(t->raw + 22));
    *len_out = len;
    return blk;
}

// BDAT strings are UTF-8 (as the setter receives them), so pairs are stored raw.
// Target-language tables by name, for struct-setter substitution: the guest
// copy of a table is made on first use and never freed (hle_alloc).
typedef struct {
    char *name;
    int file_idx;
    uint32_t off, len;
    uint64_t guest_va;
} TsTableInfo;
static TsTableInfo *ts_tables;
static size_t ts_tables_n, ts_tables_cap;
static uint8_t *ts_gb_bufs[sizeof ts_files / sizeof *ts_files];

// Pair insertion shared by the plain pairing loop and undisp synthesis below.
static void ts_add_pair(const char *sa, const char *sb) {
    if (!strcmp(sa, sb)) ts_pairs_append(sa, strlen(sa), sb, strlen(sb));  // identical in both languages: keep for whole-string reverse hits
    else ts_map_insert(sa, strlen(sa), sb, strlen(sb));
}

// Flush one run: every beat in the run pairs with the full merged target
// text. Skipped ([ML:undisp ]) beats repeat the neighbouring line whole -
// proportional fragments ("really helped.") read as broken lines.
static void ts_flush_undisp_run(const int *run, size_t n, const char **sas, const char *leader_sb) {
    if (!n || !leader_sb) return;
    for (size_t i = 0; i < n; i++) ts_add_pair(sas[run[i]], leader_sb);
}

// Pairs every string cell of one file pair, by aligned (table, row, column),
// and records the target file's tables for struct-setter substitution.
static void ts_add_file(const char *boot_folder, const char *target_folder, const char *name, int file_idx) {
    char path[1200];
    size_t la = 0, lb = 0;
    snprintf(path, sizeof path, "%sromfs/bdat/%s/%s", gf_root_prefix(), boot_folder, name);
    uint8_t *fa = gf_read(path, &la);
    if (!fa) return;
    snprintf(path, sizeof path, "%sromfs/bdat/%s/%s", gf_root_prefix(), target_folder, name);
    uint8_t *fb = gf_read(path, &lb);
    if (!fb) {
        free(fa);
        return;
    }
    ts_gb_bufs[file_idx] = fb;  // retained for table copies (freed on rebuild)
    int na = xbdat_table_count(fa, la), nb = xbdat_table_count(fb, lb);
    for (int gi = 0; gi < nb; gi++) {
        XBdatTable tb;
        if (!xbdat_table_open(fb, lb, gi, &tb)) {
            xbdat_table_free(&tb);
            continue;
        }
        const char *nm = xbdat_name(&tb, tb.names_off);
        if (nm) {
            if (ts_tables_n == ts_tables_cap) {
                size_t ncap = ts_tables_cap ? ts_tables_cap * 2 : 1024;
                TsTableInfo *fresh = realloc(ts_tables, ncap * sizeof *fresh);
                if (!fresh) {
                    xbdat_table_free(&tb);
                    break;
                }
                ts_tables = fresh;
                ts_tables_cap = ncap;
            }
            char *copy = strdup(nm);
            if (copy) {
                uint32_t next = gi + 1 < nb ? xbdat_u32(fb + 8 + 4 * (size_t)(gi + 1)) : (uint32_t)lb;
                ts_tables[ts_tables_n++] =
                    (TsTableInfo){copy, file_idx, (uint32_t)tb.off, next - (uint32_t)tb.off, 0};
            }
        }
        xbdat_table_free(&tb);
    }
    int nt = na < nb ? na : nb;
    for (int i = 0; i < nt; i++) {
        XBdatTable ta, tb;
        if (!xbdat_table_open(fa, la, i, &ta) || !xbdat_table_open(fb, lb, i, &tb)) {
            xbdat_table_free(&ta);
            xbdat_table_free(&tb);
            continue;
        }
        if (ta.nrows == tb.nrows && ta.row_size == tb.row_size && ta.nmem == tb.nmem) {
            uint32_t sla = 0, slb = 0;
            char *ba = ts_string_block(&ta, &sla), *bb = ts_string_block(&tb, &slb);
            uint32_t offa = xbdat_u32(ta.raw + 24), offb = xbdat_u32(tb.raw + 24);
            if (ba && bb) {
                for (int m = 0; m < ta.nmem; m++) {
                    size_t mo = (size_t)ta.mem_off + 6u * (size_t)m;
                    if (mo + 6 > ta.meta_len || mo + 6 > tb.meta_len) break;
                    uint16_t ia = xbdat_u16(ta.meta + mo), ib = xbdat_u16(tb.meta + mo);
                    if (ia + 6 > ta.meta_len || ib + 6 > tb.meta_len) continue;
                    int kind = ta.meta[ia], vt = ta.meta[ia + 1];
                    if (vt != XBDAT_VT_STR || (kind != 1 && kind != 2)) continue;
                    if (tb.meta[ib] != kind || tb.meta[ib + 1] != vt) continue;
                    int off = xbdat_u16(ta.meta + ia + 2);
                    int count = kind == 2 ? xbdat_u16(ta.meta + ia + 4) : 1;
                    if (off != xbdat_u16(tb.meta + ib + 2)) continue;
                    for (int k = 0; k < count; k++) {
                        const char **sas = calloc(ta.nrows ? ta.nrows : 1, sizeof *sas);
                        const char **sbs = calloc(ta.nrows ? ta.nrows : 1, sizeof *sbs);
                        int *run = malloc((ta.nrows ? ta.nrows : 1) * sizeof *run);
                        size_t run_n = 0;
                        const char *leader_sb = NULL;
                        if (!sas || !sbs || !run) { free(sas); free(sbs); free(run); continue; }
                        for (int r = 0; r < ta.nrows; r++) {
                            size_t ca = (size_t)ta.rows_off + (size_t)r * ta.row_size + (size_t)off + 4u * (size_t)k;
                            size_t cb = (size_t)tb.rows_off + (size_t)r * tb.row_size + (size_t)off + 4u * (size_t)k;
                            if (ca + 4 > ta.limit || cb + 4 > tb.limit) continue;
                            uint32_t va = xbdat_u32(ta.raw + ca), vb = xbdat_u32(tb.raw + cb);
                            if (va < offa || vb < offb) continue;
                            uint32_t ra = va - offa, rb = vb - offb;
                            if (ra >= sla || rb >= slb) continue;
                            const char *sa = ba + ra, *sb = bb + rb;
                            if (!*sa || !memchr(sa, 0, sla - ra) || !memchr(sb, 0, slb - rb)) continue;
                            sas[r] = sa;
                            sbs[r] = sb;
                        }
                        for (int r = 0; r < ta.nrows; r++) {
                            const char *sa = sas[r], *sb = sbs[r];
                            if (!sa) continue;  // empty/invalid boot row: not a beat, and does not break a run (pause rows sit between beats of a run)
                            if (ts_is_undisp(sb, strlen(sb))) {
                                if (!leader_sb) { ts_add_pair(sa, sb); continue; }  // no preceding merged row to repeat: keep the marker pair as before
                                run[run_n++] = r;
                                continue;
                            }
                            ts_flush_undisp_run(run, run_n, sas, leader_sb);
                            run_n = 0;
                            leader_sb = NULL;
                            if (!*sb) { ts_add_pair(sa, sb); continue; }  // boot beat with empty target text
                            leader_sb = sb;
                            run[run_n++] = r;
                        }
                        ts_flush_undisp_run(run, run_n, sas, leader_sb);
                        free(sas); free(sbs); free(run);
                    }
                }
            }
            free(ba), free(bb);
        }
        xbdat_table_free(&ta);
        xbdat_table_free(&tb);
    }
    free(fa);
}

// Resolution-hook caches (guarded by ts_map_lock): table VA -> guest copy VA,
// and (table VA, row) -> resolved (boot, target) string pair. The resolve hook
// runs on every BDAT string lookup; without these it would descramble table
// metadata and copy whole string blocks per call. Cleared on map rebuild
// (guest copy VAs change with the target language) and on reset.
typedef struct { uint64_t va, gb; char name[128]; } TsVaCache;
static TsVaCache ts_va_cache[256];
static unsigned ts_va_next;
typedef struct { uint64_t va; uint32_t row; char *boot, *target; } TsPairCache;
static TsPairCache ts_pair_cache[1024];
static unsigned ts_pair_next;
typedef struct { uint64_t gb; uint32_t row; uint64_t synth_va; } TsSynthCache;
static TsSynthCache ts_synth_cache[512];
static unsigned ts_synth_next;

static void ts_rescache_clear(void) {  // caller holds ts_map_lock
    memset(ts_va_cache, 0, sizeof ts_va_cache);
    ts_va_next = 0;
    for (unsigned i = 0; i < 1024; i++) free(ts_pair_cache[i].boot), free(ts_pair_cache[i].target);
    memset(ts_pair_cache, 0, sizeof ts_pair_cache);
    ts_pair_next = 0;
    memset(ts_synth_cache, 0, sizeof ts_synth_cache);
    ts_synth_next = 0;
}

static void ts_ensure_map(int target) {
    pthread_mutex_lock(&ts_map_lock);
    if (ts_map_target == target) {
        pthread_mutex_unlock(&ts_map_lock);
        return;
    }
    for (size_t i = 0; i < ts_map_cap; i++) free(ts_map[i].key), free(ts_map[i].val);
    free(ts_map);
    ts_map = NULL, ts_map_cap = ts_map_count = 0;
    for (size_t i = 0; i < ts_pairs_count; i++) free(ts_pairs[i].key), free(ts_pairs[i].val);
    free(ts_pairs);
    ts_pairs = NULL, ts_pairs_cap = ts_pairs_count = 0;
    for (size_t i = 0; i < ts_tables_n; i++) free(ts_tables[i].name);
    ts_tables_n = 0;
    for (size_t i = 0; i < sizeof ts_gb_bufs / sizeof *ts_gb_bufs; i++) {
        free(ts_gb_bufs[i]);
        ts_gb_bufs[i] = NULL;
    }
    ts_rescache_clear();  // guest copy VAs change with the target language
    const char *bf = ts_boot_folder(), *tf = ts_folder_for_code(g_language_codes[target]);
    for (size_t i = 0; i < sizeof ts_files / sizeof *ts_files; i++)
        ts_add_file(bf, tf, ts_files[i], (int)i);
    ts_map_target = target;
    pthread_mutex_unlock(&ts_map_lock);
    LOG("[textswap] %s->%s map: %zu strings\n", bf, tf, ts_map_count);
}

// ---- live label registry ------------------------------------------------------------

typedef struct {
    uint64_t layout, vtable, part_va;
    uint32_t group;
    char *part;   // part path (ASCII), as set
    char *text;   // boot-language string, as set (canonical; never the substituted one)
    uint32_t text_len;
    bool from_struct;  // set through the {table*, row} overload, not the plain setter
    uint64_t table_va;  // struct overload only: BDAT table (for style-correct replay)
    uint32_t row;       // struct overload only: row id in table_va
    uint64_t partobj, partobj_vt;  // part resolved once at capture (the replay pump must not guest-call lookups)
    uint64_t cap_owner;  // caption show-dispatch stamp (owner, generation): cleared beats must not replay
    uint32_t cap_gen;
    bool cap_stamped;
} TsReg;

static TsReg ts_reg[TS_REGISTRY];
static unsigned ts_reg_count, ts_reg_next;
static pthread_mutex_t ts_reg_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t ts_reg_partobj(uint64_t layout, uint32_t group, const char *part, uint64_t *vt) {
    pthread_mutex_lock(&ts_reg_lock);
    uint64_t po = 0;
    *vt = 0;
    for (unsigned i = 0; i < ts_reg_count; i++)
        if (ts_reg[i].layout == layout && ts_reg[i].group == group && !strcmp(ts_reg[i].part, part)) {
            po = ts_reg[i].partobj;
            *vt = ts_reg[i].partobj_vt;
            break;
        }
    pthread_mutex_unlock(&ts_reg_lock);
    return po;
}

// Caption/message show-clear lifecycle, from RE of the guest dispatchers
// f_7000162960 (show) / f_7000162b80 (clear): the cutscene caption tick
// (f_70004fa740) finds the current BDAT row by time (f_70004fa800) and shows
// it through the show dispatcher, clearing (row 0) through the clear one.
// Captures made while a show dispatch is on the stack are stamped with
// (owner, generation); replay only re-sets a stamped part while its owner
// is still visible at that generation, so a finished beat is never
// resurrected after its clear (the stuck-subtitle bug).
typedef struct { uint64_t owner; bool visible; uint32_t gen; } TsCaptionState;
static TsCaptionState ts_caption_state[16];
typedef struct { uint64_t owner; uint32_t gen; bool is_clear; } TsDispFrame;
static TsDispFrame ts_disp_stack[16];
static unsigned ts_disp_depth;

static void ts_caption_stamp_locked(uint64_t *owner, uint32_t *gen, bool *stamped) {
    *owner = 0, *gen = 0, *stamped = false;
    if (!ts_disp_depth) return;
    TsDispFrame *f = &ts_disp_stack[ts_disp_depth - 1];
    if (!f->is_clear) *owner = f->owner, *gen = f->gen, *stamped = true;
}

static void ts_caption_set_state_locked(uint64_t owner, bool visible, uint32_t gen) {
    for (unsigned i = 0; i < 16; i++)
        if (ts_caption_state[i].owner == owner) {
            ts_caption_state[i].visible = visible, ts_caption_state[i].gen = gen;
            return;
        }
    for (unsigned i = 0; i < 16; i++)
        if (!ts_caption_state[i].owner) {
            ts_caption_state[i] = (TsCaptionState){owner, visible, gen};
            return;
        }
}

static bool ts_caption_entry_current(uint64_t owner, uint32_t gen) {
    bool cur = false;
    pthread_mutex_lock(&ts_reg_lock);
    for (unsigned i = 0; i < 16; i++)
        if (ts_caption_state[i].owner == owner)
            cur = ts_caption_state[i].visible && ts_caption_state[i].gen == gen;
    pthread_mutex_unlock(&ts_reg_lock);
    return cur;
}

static void ts_capture(uint64_t layout, uint64_t vtable, uint32_t group, uint64_t part_va,
                       const char *part, const char *text, size_t tlen, bool from_struct,
                       uint64_t table_va, uint32_t row, uint64_t partobj, uint64_t partobj_vt) {
    pthread_mutex_lock(&ts_reg_lock);
    TsReg *slot = NULL;
    for (unsigned i = 0; i < ts_reg_count; i++)
        if (ts_reg[i].layout == layout && ts_reg[i].group == group && !strcmp(ts_reg[i].part, part)) {
            slot = &ts_reg[i];
            break;
        }
    if (!slot) {
        if (ts_reg_count < TS_REGISTRY)
            slot = &ts_reg[ts_reg_count++];
        else {
            slot = &ts_reg[ts_reg_next];
            ts_reg_next = (ts_reg_next + 1) % TS_REGISTRY;
            free(slot->part), free(slot->text);
            slot->part = slot->text = NULL;
        }
        slot->layout = layout;
        slot->group = group;
        slot->partobj = partobj;
        slot->partobj_vt = partobj_vt;
        slot->part = strdup(part);
        if (!slot->part) {
            pthread_mutex_unlock(&ts_reg_lock);
            return;
        }
    }
    char *copy = malloc(tlen + 1);
    if (copy) {
        memcpy(copy, text, tlen + 1);
        free(slot->text);
        slot->text = copy;
        slot->text_len = (uint32_t)tlen;
        slot->vtable = vtable;
        slot->part_va = part_va;
        slot->from_struct = from_struct;
        slot->table_va = table_va;
        slot->row = row;
        ts_caption_stamp_locked(&slot->cap_owner, &slot->cap_gen, &slot->cap_stamped);
        if (!slot->partobj && partobj) {
            slot->partobj = partobj;
            slot->partobj_vt = partobj_vt;
        }
    }
    pthread_mutex_unlock(&ts_reg_lock);
}

// ---- guest memory helpers -----------------------------------------------------------

static size_t ts_read_guest_str(uint64_t va, char *buf, size_t cap) {
    if (!va || !cap) return 0;
    size_t n = 0;
    while (n + 1 < cap) {
        uint8_t ch = LD8(va + n);
        buf[n++] = (char)ch;
        if (!ch) break;
    }
    buf[n] = 0;
    return n ? n - 1 : 0;
}

// UTF-8 BDAT text: no control bytes (markup is plain ASCII).
// Rejects raw pointer bytes if an overload's text argument is not a char*.
static bool ts_plausible_text(const char *s, size_t n) {
    if (n < 2) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r') return false;
    }
    return true;
}

// Guest-formatted numeric label text (digits and number punctuation):
// identical in every language, never BDAT-resolved, never substituted.
static bool ts_is_numeric(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (!((ch >= '0' && ch <= '9') || ch == ' ' || ch == '/' || ch == '%' || ch == '.' || ch == '-' || ch == ':')) return false;
    }
    return true;
}

// Digit-sequence label text (ASCII or fullwidth digits): layout debug
// placeholders and formatted numbers alike. Never substituted; replaying
// them only risks descriptor remnants on neighbouring labels.
static bool ts_is_digit_text(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; ) {
        unsigned char ch = (unsigned char)s[i];
        if ((ch >= '0' && ch <= '9') || ch == ' ' || ch == '/' || ch == '%' || ch == '.' || ch == '-' || ch == ':') { i++; continue; }
        if (ch == 0xEF && i + 2 < n && (unsigned char)s[i + 1] == 0xBC && (unsigned char)s[i + 2] >= 0x90 && (unsigned char)s[i + 2] <= 0x99) { i += 3; continue; }  // fullwidth digits
        return false;
    }
    return true;
}


// Composed-label substring substitution is only meaningful for boot-language
// text. A pure-ASCII canonical under a non-Latin boot language is a native
// (title/host) string: substituting inside it corrupts it (JP "Option" ->
// GB "Options" turns host "Monado Options" into "Monado Optionss").
static bool ts_may_substitute(const char *s, size_t n) {
    const char *bf = ts_boot_folder();
    if (bf && strcmp(bf, "jp") && strcmp(bf, "ko") && strcmp(bf, "zh")) return true;  // Latin boot: composed labels are ASCII
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] >= 0x80) return true;
    return false;
}

static uint64_t ts_guest_copy(uint64_t *slot, size_t *cap, const char *s, size_t n) {
    if (n + 1 > *cap) {
        *cap = (n + 1 + 255) & ~(size_t)255;
        *slot = (uintptr_t)hle_alloc(*cap);
    }
    memset((void *)(uintptr_t)*slot, 0, *cap);  // no stale remnants past the NUL (drawers may read a captured length past the terminator)
    memcpy((void *)(uintptr_t)*slot, s, n + 1);
    return *slot;
}

static uint64_t ts_scratch_text, ts_scratch_part, ts_scratch_handle;
static size_t ts_scratch_text_cap, ts_scratch_part_cap;

// ---- the setter hooks -----------------------------------------------------------------

static _Atomic bool ts_on;
static _Atomic bool ts_replaying;
static _Atomic bool ts_active;         // boot-time master snapshot (settings.textswap at first tick/guest reset)
static _Atomic bool ts_active_ready;
static bool ts_is_active(void) { return atomic_load(&ts_active); }

static uint64_t ts_scratch_struct;
static uint64_t ts_scratch_be50;
static size_t ts_scratch_be50_cap;
static uint64_t ts_scratch_evhandle;
static size_t ts_scratch_evhandle_cap;
// Pending event-setter (f_70003b36a0) capture: the entry hook records the
// layout (owner+0x18 -> +0x40) and request (table,row); the be50 capture
// inside the same synchronous setter call attaches it to the part entry.
static uint64_t ts_evpend_layout, ts_evpend_table;
static uint32_t ts_evpend_row;
static bool ts_evpend_valid;
static uint64_t ts_scratch_itemname;
static size_t ts_scratch_itemname_cap;

// Final-sink captures: every label path ends at the plain text setter
// (f_700057c210) or the struct setter's target (f_700057baa0), keyed by the
// text part object itself. The wrapper hooks miss paths that call these
// directly (e.g. the system menu's list widgets).
typedef struct {
    uint64_t partobj, vtable;
    char *text;
    uint32_t text_len;
    uint64_t x2, x3;   // style args captured at the final sink (bb60/bf20)
    uint32_t x4, x5;   // x4 captured verbatim (length on baa0 paths, style parameter on direct bb60 labels); x5 = substring/page start
    uint64_t x6;       // bf20's extra argument
    uint64_t sink;     // replay target: 0x700057bb60 or 0x700057bf20
    bool have_args;    // true only when captured at a final-sink entry
    // Event-script form (f_700057be50 via f_70003b36a0): (table, row) plus a
    // copy of the caller-built param struct (its stack original dies with the
    // setter frame, so replay re-supplies the captured bytes). Resolution
    // substitution inside be50 produces the toggled text by itself.
    uint64_t be50_table;
    uint32_t be50_row;
    uint8_t be50_param[64];
    bool has_be50;
    uint64_t ev_layout;  // event dialogue layout (via f_70003b36a0 owner): replay redoes the wrapper's layout-shift/Button_mc positioning that be50 alone skips
    uint64_t cap_owner;  // caption show-dispatch stamp (owner, generation): cleared beats must not replay
    uint32_t cap_gen;
    bool cap_stamped;
    uint32_t reg_idx;  // snapshot only: registry slot index for O(1) currency checks
} TsPartReg;

static TsPartReg ts_part_reg[TS_REGISTRY];
static unsigned ts_part_count, ts_part_next;


static bool ts_from_swap_copy(uint64_t va) {
    if (!va) return false;
    if (ts_scratch_text && va >= ts_scratch_text && va < ts_scratch_text + ts_scratch_text_cap) return true;
    pthread_mutex_lock(&ts_map_lock);
    for (size_t i = 0; i < ts_tables_n; i++) {
        TsTableInfo *t = &ts_tables[i];
        if (t->guest_va && va >= t->guest_va && va < t->guest_va + t->len) {
            pthread_mutex_unlock(&ts_map_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&ts_map_lock);
    return false;
}

static void ts_part_capture(uint64_t partobj, uint64_t vtable, const char *text, size_t tlen,
                            uint64_t x2, uint64_t x3, uint32_t x4, uint32_t x5, uint64_t x6,
                            bool have_args, uint64_t sink) {
    pthread_mutex_lock(&ts_reg_lock);
    TsPartReg *slot = NULL;
    for (unsigned i = 0; i < ts_part_count; i++)
        if (ts_part_reg[i].partobj == partobj) {
            slot = &ts_part_reg[i];
            break;
        }
    if (!slot) {
        if (ts_part_count < TS_REGISTRY)
            slot = &ts_part_reg[ts_part_count++];
        else {
            slot = &ts_part_reg[ts_part_next];
            ts_part_next = (ts_part_next + 1) % TS_REGISTRY;
            free(slot->text);
            slot->text = NULL;
            slot->has_be50 = false;
        }
        slot->partobj = partobj;
    }
    if (have_args && sink == 0x700057c810ull && slot->text &&
        ((slot->sink == 0x700057bb60ull && slot->text_len == tlen && !memcmp(slot->text, text, tlen)) ||
         slot->has_be50)) {  // be50 echo: on an event-dialogue part c810 only ever forwards the bf20 set (its text can differ from bf20's capture by tags/trailing bytes); keep the be50 form
        pthread_mutex_unlock(&ts_reg_lock);  // c810 is the broadcast echo of the bb60/bf20 set just made: keep the genuine form/args for replay (c810 capture zeroed x5/x6 and cleared has_be50, losing event-line positioning on later toggles)
        return;
    }
    char *copy = malloc(tlen + 1);
    if (copy) {
        memcpy(copy, text, tlen + 1);
        free(slot->text);
        slot->text = copy;
        slot->text_len = (uint32_t)tlen;
        slot->vtable = vtable;
        ts_caption_stamp_locked(&slot->cap_owner, &slot->cap_gen, &slot->cap_stamped);
        if (have_args) {  // keep earlier style args when a wrapper-level capture has none
            slot->x2 = x2, slot->x3 = x3, slot->x4 = x4, slot->x5 = x5;
            slot->x6 = x6, slot->sink = sink;
            slot->have_args = true;
        }
        if (!(have_args && sink == 0x700057bf20ull)) slot->has_be50 = false;  // a non-bf20 set supersedes any be50 form
        if (have_args && sink == 0x700057bf20ull && !slot->has_be50)
            LOG("[textswap] bf20 capture without be50 form (mid-line toggle cannot replay): %.48s\n", slot->text ? slot->text : "?");
    }
    pthread_mutex_unlock(&ts_reg_lock);
}

// be50 entry capture (event-script lines): remember (table, row) and the
// param struct bytes for replay through be50 itself. The verbatim text/args
// still arrive moments later at the bf20 sink capture below.
static void ts_part_capture_be50(uint64_t partobj, uint64_t table, uint32_t row, uint64_t param_va) {
    uint8_t param[64];
    for (unsigned i = 0; i < sizeof param; i++) param[i] = LD8(param_va + i);
    pthread_mutex_lock(&ts_reg_lock);
    TsPartReg *slot = NULL;
    for (unsigned i = 0; i < ts_part_count; i++)
        if (ts_part_reg[i].partobj == partobj) {
            slot = &ts_part_reg[i];
            break;
        }
    if (!slot) {
        if (ts_part_count < TS_REGISTRY)
            slot = &ts_part_reg[ts_part_count++];
        else {
            slot = &ts_part_reg[ts_part_next];
            ts_part_next = (ts_part_next + 1) % TS_REGISTRY;
            free(slot->text);
            slot->text = NULL;
            slot->have_args = false;
            slot->sink = 0;
        }
        slot->partobj = partobj;
    }
    slot->vtable = LD64(partobj);
    slot->be50_table = table;
    slot->be50_row = row;
    memcpy(slot->be50_param, param, sizeof param);
    slot->has_be50 = true;
    slot->ev_layout = 0;
    if (ts_evpend_valid && ts_evpend_table == table && ts_evpend_row == row) {
        slot->ev_layout = ts_evpend_layout;
        ts_evpend_valid = false;
    }
    pthread_mutex_unlock(&ts_reg_lock);
}

// Final-sink captures key labels by part object (see ts_sink_common below).

// Dialogue controller captures: f_7000295740(widget, text, len, seg) performs
// the full set + measure + resize sequence; replaying through it gives
// correct font size and bubble sizing for the current page.
typedef struct {
    uint64_t widget, vtable;
    char *text;   // full boot-language string (markup included), char* form only
    uint32_t seg;
    uint64_t table;   // BDAT table guest VA (table form only)
    uint32_t row;
    bool is_table;
} TsCtrlReg;

static TsCtrlReg ts_ctrl_reg[64];
static unsigned ts_ctrl_count, ts_ctrl_next;

static char *ts_rev_lookup(const char *en);
static char *ts_canonicalize(const char *text, size_t tlen);
static void ts_part_invalidate(uint64_t partobj);

void textswap_ctrl_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t widget = c->x[0];
    if (!widget) return;
    uint32_t seg = (uint32_t)c->x[3];
    uint64_t table = 0;
    uint32_t row = 0;
    bool is_table = false;
    char *canon_owned = NULL;
    const char *canon = NULL;
    char text[TS_MAX_TEXT];
    if (c->x[1] && !memcmp((const void *)(uintptr_t)c->x[1], "BDAT", 4)) {
        // (table*, row) form: replay re-resolves through the controller, so
        // no text canonicalization is needed here.
        is_table = true;
        table = c->x[1];
        row = (uint32_t)c->x[2] & 0xffff;
    } else {
        if (!c->x[1]) return;
        size_t len = ts_read_guest_str(c->x[1], text, sizeof text);  // x2 is a UTF-16 length, not bytes
        if (!ts_plausible_text(text, len)) return;
        canon = text;
        if (atomic_load(&ts_on)) {
            ts_ensure_map(ts_target_index());
            if (!ts_map_has(text, len)) {
                canon_owned = ts_canonicalize(text, len);
                if (!canon_owned) canon = NULL;  // unknown pair: invalidate the stale slot below (NULL text)
                else canon = canon_owned;
            }
        } else if (ts_map_built() && !ts_map_has(text, len)) {
            canon_owned = ts_canonicalize(text, len);  // cached target-language string while off: store the boot string
            if (canon_owned) canon = canon_owned;
        }
    }
    pthread_mutex_lock(&ts_reg_lock);
    TsCtrlReg *slot = NULL;
    for (unsigned i = 0; i < ts_ctrl_count; i++)
        if (ts_ctrl_reg[i].widget == widget) {
            slot = &ts_ctrl_reg[i];
            break;
        }
    if (!slot) {
        if (ts_ctrl_count < 64)
            slot = &ts_ctrl_reg[ts_ctrl_count++];
        else {
            slot = &ts_ctrl_reg[ts_ctrl_next];
            ts_ctrl_next = (ts_ctrl_next + 1) % 64;
            free(slot->text);
            slot->text = NULL;
        }
        slot->widget = widget;
        slot->vtable = LD64(widget);
    }
    free(slot->text);
    slot->text = canon ? strdup(canon) : NULL;
    slot->seg = seg;
    slot->table = table;
    slot->row = row;
    slot->is_table = is_table;
    pthread_mutex_unlock(&ts_reg_lock);
    free(canon_owned);
}

// NPC name-tab captures: f_7000295370(widget, nameText) sets the name part
// (via c210), measures it (d120/d170) and scales the tab rect accordingly
// (efa0). Replaying through it redoes the guest's own measure+scale, which
// a bare bb60 replay cannot (tab stays sized for the other language).
typedef struct {
    uint64_t widget, vtable, layout;
    char *text;   // canonical boot-language name (NULL = guest default)
} TsNameReg;

static TsNameReg ts_name_reg[16];
static unsigned ts_name_count, ts_name_next;

void textswap_name_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t widget = c->x[0];
    if (!widget) return;
    char *canon_owned = NULL;
    const char *canon = NULL;
    if (c->x[1]) {
        char text[TS_MAX_TEXT];
        size_t len = ts_read_guest_str(c->x[1], text, sizeof text);
        if (!ts_plausible_text(text, len)) return;
        canon = text;
        bool on = atomic_load(&ts_on);
        if (on) ts_ensure_map(ts_target_index());
        if ((on || ts_map_built()) && !ts_map_has(text, len)) {
            canon_owned = ts_canonicalize(text, len);
            if (!canon_owned && on) canon = NULL;  // unknown pair while swapped: invalidate the slot below
            else if (canon_owned) canon = canon_owned;
        }
    }
    pthread_mutex_lock(&ts_reg_lock);
    TsNameReg *slot = NULL;
    for (unsigned i = 0; i < ts_name_count; i++)
        if (ts_name_reg[i].widget == widget) {
            slot = &ts_name_reg[i];
            break;
        }
    if (!slot) {
        if (ts_name_count < 16)
            slot = &ts_name_reg[ts_name_count++];
        else {
            slot = &ts_name_reg[ts_name_next];
            ts_name_next = (ts_name_next + 1) % 16;
            free(slot->text);
            slot->text = NULL;
        }
        slot->widget = widget;
    }
    free(slot->text);
    slot->text = canon ? strdup(canon) : NULL;
    slot->vtable = LD64(widget);
    slot->layout = LD64(widget + 8);
    pthread_mutex_unlock(&ts_reg_lock);
    free(canon_owned);
}

// Battle art description captures: f_70001e7ed0(artsObj, artId) sets the art
// name and description parts (via c160), measures both (d120) and centers
// them (b310 with (w1-w2)/2). It early-outs when the shown art id matches,
// so replay clears the shown-id field first to force the re-set.
typedef struct {
    uint64_t obj, vtable;
    uint64_t part1, part2;  // name/description parts captured at set time (stale-obj validation)
    uint16_t art_id;
} TsArtReg;

static TsArtReg ts_art_reg[8];
static unsigned ts_art_count, ts_art_next;

void textswap_art_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t obj = c->x[0];
    if (!obj) return;
    uint16_t art_id = (uint16_t)c->x[1];
    pthread_mutex_lock(&ts_reg_lock);
    TsArtReg *slot = NULL;
    for (unsigned i = 0; i < ts_art_count; i++)
        if (ts_art_reg[i].obj == obj) {
            slot = &ts_art_reg[i];
            break;
        }
    if (!slot) {
        if (ts_art_count < 8)
            slot = &ts_art_reg[ts_art_count++];
        else {
            slot = &ts_art_reg[ts_art_next];
            ts_art_next = (ts_art_next + 1) % 8;
        }
        slot->obj = obj;
    }
    slot->art_id = art_id;
    slot->vtable = LD64(obj);
    slot->part1 = LD64(obj + 0x18);
    slot->part2 = LD64(obj + 0x20);
    pthread_mutex_unlock(&ts_reg_lock);
}

// Item-name box captures: f_70002990a0(obj, arg1, arg2) sets the item-name
// text parts (plain setter), measures, and repositions the item icon beside
// the text (f_7000232030). Replaying only the setter leaves the icon at its
// boot-language offset, so longer target text slides underneath it (trade
// screen "Item Offered" box). Replaying the wrapper redoes set + measure +
// icon position for the toggled language.
typedef struct {
    uint64_t obj, f0, arg1;
    uint32_t ctr;      // *(u32*)(obj+8) at capture: the wrapper's dead-object gate value
    uint8_t arg2_copy[0x200];  // arg2 is a caller-stack struct (address changes per call): replay passes a fresh copy
    uint64_t part1, part2, part1_vt, part2_vt;  // resolved text parts (paths 0x898/0x877) for reuse validation
} TsItemNameReg;

static uint64_t ts_map_lookup_part(Cpu *c, uint64_t layout, uint32_t group, uint64_t name_va);

static TsItemNameReg ts_itemname_reg[8];
static unsigned ts_itemname_count, ts_itemname_next;

void textswap_itemname_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: fully inert, exactly as if no textswap code existed
    if (atomic_load(&ts_replaying)) return;
    uint64_t obj = c->x[0], arg1 = c->x[1], arg2 = c->x[2];
    if (!obj || !arg1 || !arg2) return;
    uint8_t arg2_copy[0x200];
    for (unsigned i = 0; i < sizeof arg2_copy; i++) arg2_copy[i] = LD8(arg2 + i);
    pthread_mutex_lock(&ts_reg_lock);
    TsItemNameReg *slot = NULL;
    for (unsigned i = 0; i < ts_itemname_count; i++)
        if (ts_itemname_reg[i].obj == obj) {
            slot = &ts_itemname_reg[i];
            break;
        }
    if (!slot) {
        if (ts_itemname_count < 8)
            slot = &ts_itemname_reg[ts_itemname_count++];
        else {
            slot = &ts_itemname_reg[ts_itemname_next];
            ts_itemname_next = (ts_itemname_next + 1) % 8;
        }
        slot->obj = obj;
    }
    slot->f0 = LD64(obj);
    slot->ctr = LD32(obj + 8);
    slot->arg1 = arg1;
    memcpy(slot->arg2_copy, arg2_copy, sizeof arg2_copy);
    slot->part1 = LD64(obj) ? ts_map_lookup_part(c, LD64(obj), LD32(obj + 8), 0x70009bc898ull) : 0;
    slot->part2 = LD64(obj) ? ts_map_lookup_part(c, LD64(obj), LD32(obj + 8), 0x70009bc877ull) : 0;
    slot->part1_vt = slot->part1 ? LD64(slot->part1) : 0;
    slot->part2_vt = slot->part2 ? LD64(slot->part2) : 0;
    pthread_mutex_unlock(&ts_reg_lock);
}

// Shop compare pill captures: f_700020c620(obj, arg1, handle16) sets the pill
// text (struct setter), measures it (d120) and scales the pill rect (9aa0).
// Replaying through it redoes the guest measure+scale for the toggled language.
typedef struct {
    uint64_t obj, vtable, part;
    uint64_t arg1;
    uint64_t handle[2];  // 16-byte {layout, group, ...} struct copied from arg2
} TsPillReg;

static TsPillReg ts_pill_reg[8];
static unsigned ts_pill_count, ts_pill_next;
static uint64_t ts_scratch_pill;
static size_t ts_scratch_pill_cap;
static uint64_t ts_scratch_pill_sess;
static size_t ts_scratch_pill_sess_cap;

void textswap_pill_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: fully inert, exactly as if no textswap code existed
    if (atomic_load(&ts_replaying)) return;
    uint64_t obj = c->x[0];
    if (!obj || !c->x[2]) return;
    uint64_t layout = LD64(c->x[2]);
    uint32_t group = LD32(c->x[2] + 8);
    if (!layout) return;
    Cpu tmp = *c;
    tmp.x[0] = layout;
    tmp.x[1] = group;
    tmp.x[2] = 0x70009b5406ull;  // pill text part path
    guest_call(&tmp, 0x700057a830ull);
    if (!tmp.x[0]) return;  // not a compare-pill widget (or layout not loaded yet)
    pthread_mutex_lock(&ts_reg_lock);
    TsPillReg *slot = NULL;
    for (unsigned i = 0; i < ts_pill_count; i++)
        if (ts_pill_reg[i].obj == obj) {
            slot = &ts_pill_reg[i];
            break;
        }
    if (!slot) {
        if (ts_pill_count < 8)
            slot = &ts_pill_reg[ts_pill_count++];
        else {
            slot = &ts_pill_reg[ts_pill_next];
            ts_pill_next = (ts_pill_next + 1) % 8;
        }
        slot->obj = obj;
    }
    slot->vtable = LD64(0x7000b8adc0ull) + 0x10ull;  // wrapper is a constructor: it stamps this vtable last at entry, so the pre-init *obj cannot be captured
    slot->part = tmp.x[0];
    slot->arg1 = c->x[1];
    slot->handle[0] = LD64(c->x[2]);
    slot->handle[1] = LD64(c->x[2] + 8);
    pthread_mutex_unlock(&ts_reg_lock);
}

// Map label captures: f_70001dc720(widgetHandle, textHandle) sets the label
// text part via c160, measures it (d170/d120) and scales/positions the bubble
// part (9aa0/9af0/9a10). f_70001de230(mapObj, widgetHandle, index) sets the
// landmark tooltip/list texts via f_70001d0920 and runs its show anims.
// Replaying through both redoes the guest measure/scale for the toggled
// language; bare bb60/setter replays leave bubble graphics JP-sized.
typedef struct {
    uint64_t widget_handle[2], text_handle[2];
    uint64_t part1, part2;  // text part / bubble part, resolved at capture
    uint64_t part1_vt, part2_vt;
} TsMapLabelReg;

static TsMapLabelReg ts_maplabel_reg[8];
static unsigned ts_maplabel_count, ts_maplabel_next;

static uint64_t ts_map_lookup_part(Cpu *c, uint64_t layout, uint32_t group, uint64_t name_va) {
    // Dead/reused layouts must never reach the a830 child-scan: freed guest
    // memory reads back 0xFF..., which passes a plain nonzero alive check and
    // then faults (or blocks for seconds) inside a8a0 on a -1 session ptr.
    // Require a plausible layout vtable (guest rodata), the alive flag set
    // (and not the freed pattern), and a sane session pointer at +0x38.
    if (!layout || layout < 0x7000000000ull || layout >= 0x8000000000ull) return 0;
    uint64_t lvt = LD64(layout);
    if (lvt < 0x7000000000ull || lvt >= 0x7100000000ull) return 0;
    uint32_t alive = LD32(layout + 0x18);
    if (!alive || alive == 0xFFFFFFFFu) return 0;
    uint64_t sess = LD64(layout + 0x38);
    if (sess < 0x7000000000ull || sess >= 0x8000000000ull) return 0;
    Cpu tmp = *c;
    tmp.x[0] = layout;
    tmp.x[1] = group;
    tmp.x[2] = name_va;
    guest_call(&tmp, 0x700057a830ull);
    return tmp.x[0];
}

void textswap_maplabel_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: fully inert, exactly as if no textswap code existed
    if (atomic_load(&ts_replaying)) return;
    if (!c->x[0] || !c->x[1]) return;
    uint64_t layout = LD64(c->x[0]);
    uint32_t group = LD32(c->x[0] + 8);
    if (!layout) return;
    uint64_t part1 = ts_map_lookup_part(c, layout, group, 0x70009b1fb7ull);
    if (!part1) return;
    uint64_t part2 = ts_map_lookup_part(c, layout, group, 0x70009b1fccull);
    if (!part2) return;
    pthread_mutex_lock(&ts_reg_lock);
    TsMapLabelReg *slot = NULL;
    for (unsigned i = 0; i < ts_maplabel_count; i++)
        if (ts_maplabel_reg[i].part1 == part1) {
            slot = &ts_maplabel_reg[i];
            break;
        }
    if (!slot) {
        if (ts_maplabel_count < 8)
            slot = &ts_maplabel_reg[ts_maplabel_count++];
        else {
            slot = &ts_maplabel_reg[ts_maplabel_next];
            ts_maplabel_next = (ts_maplabel_next + 1) % 8;
        }
    }
    slot->widget_handle[0] = LD64(c->x[0]);
    slot->widget_handle[1] = LD64(c->x[0] + 8);
    slot->text_handle[0] = LD64(c->x[1]);
    slot->text_handle[1] = LD64(c->x[1] + 8);
    slot->part1 = part1;
    slot->part2 = part2;
    slot->part1_vt = LD64(part1);
    slot->part2_vt = LD64(part2);
    pthread_mutex_unlock(&ts_reg_lock);
}

typedef struct {
    uint64_t obj, vtable, inner, inner_vt;
    uint64_t handle[3];  // widget handle struct copied from arg1 (24 bytes: owner, layout, group)
    uint64_t index;      // arg2 (landmark index)
} TsMapToolReg;

static TsMapToolReg ts_maptool_reg[8];
static unsigned ts_maptool_count, ts_maptool_next;

void textswap_maptooltip_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t obj = c->x[0];
    if (!obj || !c->x[1]) return;
    uint64_t inner = LD64(obj + 8);
    if (!inner) return;
    pthread_mutex_lock(&ts_reg_lock);
    TsMapToolReg *slot = NULL;
    for (unsigned i = 0; i < ts_maptool_count; i++)
        if (ts_maptool_reg[i].obj == obj) {
            slot = &ts_maptool_reg[i];
            break;
        }
    if (!slot) {
        if (ts_maptool_count < 8)
            slot = &ts_maptool_reg[ts_maptool_count++];
        else {
            slot = &ts_maptool_reg[ts_maptool_next];
            ts_maptool_next = (ts_maptool_next + 1) % 8;
        }
        slot->obj = obj;
    }
    slot->vtable = LD64(obj);
    slot->inner = inner;
    slot->inner_vt = LD64(inner);
    slot->handle[0] = LD64(c->x[1]);
    slot->handle[1] = LD64(c->x[1] + 8);
    slot->handle[2] = LD64(c->x[1] + 16);
    slot->index = c->x[2];
    pthread_mutex_unlock(&ts_reg_lock);
}

// Help-bar layout captures: f_70002660e0(obj) iterates the bar's hint items
// (embedded 24-byte entries at obj+0x78, count byte at obj+0x89, key shorts
// at obj+0x1b0), sets each item's icon/text parts, measures the text and
// positions the item at a running cursor. Bare setter/sink replays swap the
// words but leave later items at boot-language offsets, so the longer
// language collides with its neighbour. Replaying the routine redoes the
// set+measure+position for the toggled language.
typedef struct {
    uint64_t obj, vtable, first_item;  // first_item = LD64(obj+0x78)
    uint16_t key16;                    // LD16(obj+0x1b0)
    uint8_t count, key8;               // LD8(obj+0x89), LD8(obj+0x1b2)
} TsHelpReg;

static TsHelpReg ts_help_reg[8];
static unsigned ts_help_count, ts_help_next;

// Sort/filter bar captures: f_70002925d0(outer) re-lays-out the bar widget
// at *(outer+0x12a8) - measuring every entry (via f_7000291e00), then scaling
// and positioning the value pill for the selected entry. Our setter/sink
// replays swap the words but leave the pill sized for the boot language, so
// long target values ("Most Recent") clip under the neighbouring panel.
typedef struct {
    uint64_t obj, bar, arg1, layout, bar_vt;   // bar = LD64(obj+0x12a8); layout = LD64(bar+0x11f0)
    uint32_t group;                    // LD32(bar+0x11f8)
    uint64_t count;                    // LD64(bar+0x11e8): entry count (0x28-byte entries at bar+0x7e8)
} TsSortBarReg;

static TsSortBarReg ts_sortbar_reg[8];
static unsigned ts_sortbar_count, ts_sortbar_next;

void textswap_sortbar_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t obj = c->x[0];
    if (!obj) return;
    uint64_t bar = LD64(obj + 0x12a8);
    if (!bar) return;
    uint64_t layout = LD64(bar + 0x11f0);
    if (!layout) return;
    pthread_mutex_lock(&ts_reg_lock);
    TsSortBarReg *slot = NULL;
    for (unsigned i = 0; i < ts_sortbar_count; i++)
        if (ts_sortbar_reg[i].obj == obj) {
            slot = &ts_sortbar_reg[i];
            break;
        }
    if (!slot) {
        if (ts_sortbar_count < 8)
            slot = &ts_sortbar_reg[ts_sortbar_count++];
        else {
            slot = &ts_sortbar_reg[ts_sortbar_next];
            ts_sortbar_next = (ts_sortbar_next + 1) % 8;
        }
        slot->obj = obj;
    }
    slot->bar = bar;
    slot->bar_vt = LD64(bar);
    slot->arg1 = c->x[1];
    slot->layout = layout;
    slot->group = LD32(bar + 0x11f8);
    slot->count = LD64(bar + 0x11e8);
    pthread_mutex_unlock(&ts_reg_lock);
}

void textswap_helpbar_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t obj = c->x[0];
    if (!obj) return;
    uint64_t vtable = LD64(obj);
    uint64_t first = LD64(obj + 0x78);
    if (!vtable || !first) return;
    uint16_t key16 = LD16(obj + 0x1b0);
    uint8_t count = LD8(obj + 0x89);
    uint8_t key8 = LD8(obj + 0x1b2);
    pthread_mutex_lock(&ts_reg_lock);
    TsHelpReg *slot = NULL;
    for (unsigned i = 0; i < ts_help_count; i++)
        if (ts_help_reg[i].obj == obj) {
            slot = &ts_help_reg[i];
            break;
        }
    if (!slot) {
        if (ts_help_count < 8)
            slot = &ts_help_reg[ts_help_count++];
        else {
            slot = &ts_help_reg[ts_help_next];
            ts_help_next = (ts_help_next + 1) % 8;
        }
        slot->obj = obj;
    }
    slot->vtable = vtable;
    slot->first_item = first;
    slot->key16 = key16;
    slot->count = count;
    slot->key8 = key8;
    pthread_mutex_unlock(&ts_reg_lock);
}

static uint64_t ts_scratch_map;
static size_t ts_scratch_map_cap;

static void ts_final_substitute(const char *text, size_t tlen, uint64_t *arg_slot, uint64_t *len_slot) {
    if (!atomic_load(&ts_on)) return;
    ts_ensure_map(ts_target_index());
    uint32_t olen = 0;
    char *other = ts_translate_copy(text, tlen, &olen);
    if (!other || olen > 0xFFF0) {
        free(other);
        return;
    }
    *arg_slot = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, other, olen);
    if (len_slot) *len_slot = olen;
    free(other);
}

// Fresh guest allocation per replay text (never reused): bb60's descriptor
// cache keys on the text pointer, so a reused scratch VA makes later
// replays look unchanged and the glyphs stay in the previous language.
static uint64_t ts_fresh_text_va(const char *txt, uint32_t tlen) {
    uint64_t va = (uint64_t)(uintptr_t)hle_alloc(tlen + 1);
    memcpy((void *)(uintptr_t)va, txt, tlen);
    return va;
}

void textswap_final_plain_enter(Cpu *c) {  // f_700057c210: (part, char*)
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t part = c->x[0], text_va = c->x[1];
    if (!part || !text_va) return;
    char text[TS_MAX_TEXT];
    size_t tlen = ts_read_guest_str(text_va, text, sizeof text);
    if (!ts_plausible_text(text, tlen)) return;
    bool on = atomic_load(&ts_on);
    if (on) ts_ensure_map(ts_target_index());
    const char *cap_text = text;
    size_t cap_len = tlen;
    char *canon_owned = NULL;
    if ((on || ts_map_built()) && !ts_map_has(text, tlen) && ts_from_swap_copy(text_va)) {
        // Already-substituted text with no boot pair must not be stored as
        // canonical (it would poison restore replay); canonicalize or drop.
        canon_owned = ts_canonicalize(text, tlen);
        if (!canon_owned && on) { ts_part_invalidate(part); return; }
        if (canon_owned) {
            cap_text = canon_owned;
            cap_len = strlen(canon_owned);
        }
    }
    ts_part_capture(part, LD64(part), cap_text, cap_len, 0, 0, 0, 0, 0, false, 0);
    if (!on && canon_owned)  // cached target-language text while off: display the boot string (bb60 below would also catch it)
        c->x[1] = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, cap_text, cap_len);
    ts_final_substitute(cap_text, cap_len, &c->x[1], NULL);
    free(canon_owned);
}

void textswap_c810_enter(Cpu *c) {  // f_700057c810: (part, char* text, styleA, styleB, len) broadcast setter (forwards to children)
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t part = c->x[0], text_va = c->x[1];
    if (!part || !text_va) return;
    char text[TS_MAX_TEXT];
    size_t tlen = ts_read_guest_str(text_va, text, sizeof text);
    if (!ts_plausible_text(text, tlen)) return;
    bool on = atomic_load(&ts_on);
    if (on) ts_ensure_map(ts_target_index());
    const char *cap_text = text;
    size_t cap_len = tlen;
    char *canon_owned = NULL;
    if ((on || ts_map_built()) && !ts_map_has(text, tlen) && ts_from_swap_copy(text_va)) {
        canon_owned = ts_canonicalize(text, tlen);  // as in textswap_final_plain_enter
        if (!canon_owned && on) { ts_part_invalidate(part); return; }
        if (canon_owned) {
            cap_text = canon_owned;
            cap_len = strlen(canon_owned);
        }
    }
    if (!canon_owned && !ts_map_has(text, tlen)) {
        // bb60-internal copy: the pointer gate misses, but a whole-string
        // reverse pair is unambiguous (native/host strings like "Monado
        // Options" plural miss whole-string and stay untouched).
        char *rv = ts_rev_lookup(text);
        if (rv) { canon_owned = rv; cap_text = rv; cap_len = strlen(rv); }
    }
    ts_part_capture(part, LD64(part), cap_text, cap_len, c->x[2], c->x[3], (uint32_t)c->x[4], 0, 0, true, 0x700057c810ull);
    if (!on && canon_owned)  // cached target-language text while off: display the boot string
        c->x[1] = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, cap_text, cap_len);
    ts_final_substitute(cap_text, cap_len, &c->x[1], NULL);
    free(canon_owned);
}

void textswap_event_setter_enter(Cpu *c) {  // f_70003b36a0 entry: (owner, req{table@+0x10, row@+0x18, nameTable@+0x20, nameRow@+0x28})
    if (!ts_is_active()) return;
    if (atomic_load(&ts_replaying)) return;
    uint64_t owner = c->x[0], req = c->x[1];
    if (!owner || !req) return;
    uint64_t mid = LD64(owner + 0x18);
    uint64_t layout = mid ? LD64(mid + 0x40) : 0;
    ts_evpend_layout = layout;
    ts_evpend_table = LD64(req + 0x10);
    ts_evpend_row = (uint32_t)LD16(req + 0x18);
    ts_evpend_valid = layout != 0 && ts_evpend_table != 0;
}

void textswap_final_struct_enter(Cpu *c) {  // f_700057be50/f_700057d000 entries: (part, char* text, len in bytes)
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    if (c->x[30] == 0x70003b37acull && c->x[0] && c->x[1] && c->x[3] &&
        !memcmp((const void *)(uintptr_t)c->x[1], "BDAT", 4)) {
        // Event-script setter f_70003b36a0 calls be50(part, table, row, paramStruct):
        // capture the resolution form so the queued replay can re-set the current
        // autoplay line through be50 on toggle (only the next line, resolved
        // fresh, would otherwise pick up the new language).
        ts_part_capture_be50(c->x[0], c->x[1], (uint32_t)c->x[2] & 0xffff, c->x[3]);
        return;
    }
    uint64_t part = c->x[0], text_va = c->x[1];
    uint32_t len = (uint32_t)c->x[2];
    if (!part || !text_va || !len || len >= TS_MAX_TEXT) return;
    char text[TS_MAX_TEXT];
    for (uint32_t i = 0; i < len; i++) text[i] = (char)LD8(text_va + i);
    text[len] = 0;
    if (!ts_plausible_text(text, len)) return;
    bool on = atomic_load(&ts_on);
    if (on) ts_ensure_map(ts_target_index());
    const char *cap_text = text;
    size_t cap_len = len;
    char *canon_owned = NULL;
    if ((on || ts_map_built()) && !ts_map_has(text, len) && ts_from_swap_copy(text_va)) {
        canon_owned = ts_canonicalize(text, len);  // as in textswap_final_plain_enter
        if (!canon_owned && on) { ts_part_invalidate(part); return; }
        if (canon_owned) {
            cap_text = canon_owned;
            cap_len = strlen(canon_owned);
        }
    }
    ts_part_capture(part, LD64(part), cap_text, cap_len, 0, 0, 0, 0, 0, false, 0);
    if (!on && canon_owned) {  // cached target-language text while off: display the boot string (recompute measures this)
        c->x[1] = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, cap_text, cap_len);
        c->x[2] = (uint64_t)cap_len;
    }
    ts_final_substitute(cap_text, cap_len, &c->x[1], &c->x[2]);
    free(canon_owned);
}



// The boot-language string at (guest table, row id), plus the table's name.
// NULL when the handle does not resolve to a string cell.
static char *ts_resolve_guest_table(uint64_t table_va, uint32_t id, char *name_out, size_t name_cap) {
    if (!table_va || memcmp((const void *)(uintptr_t)table_va, "BDAT", 4)) return NULL;
    uint16_t flags = LD16(table_va + 4), names_off = LD16(table_va + 6), hash_off = LD16(table_va + 10);
    uint16_t rows_off = LD16(table_va + 14), nrows = LD16(table_va + 16);
    uint16_t row_size = LD16(table_va + 8), key = LD16(table_va + 22);
    uint16_t mem_off = LD16(table_va + 32), nmem = LD16(table_va + 34);
    uint32_t str_off = LD32(table_va + 24), str_len = LD32(table_va + 28);
    uint16_t base = LD16(table_va + 0x12);  // row ids are absolute: the guest resolver subtracts base_id (menu tables: 21569) - without this every struct capture on such tables silently failed to resolve
    if (id < base) return NULL;
    id -= base;
    if (id >= nrows) return NULL;
    size_t meta_end = hash_off > rows_off ? hash_off : rows_off;
    uint8_t *meta = malloc(meta_end ? meta_end : 1);
    char *blk = malloc(str_len ? str_len : 1);
    if (!meta || !blk) {
        free(meta), free(blk);
        return NULL;
    }
    memcpy(meta, (const void *)(uintptr_t)table_va, meta_end);
    memcpy(blk, (const void *)(uintptr_t)(table_va + str_off), str_len);
    if (flags & 2) {
        xbdat_descramble(meta, names_off, hash_off < meta_end ? hash_off : meta_end, key);
        xbdat_descramble((uint8_t *)blk, 0, str_len, key);
    }
    if (name_out && name_cap) {
        if (names_off < meta_end && memchr(meta + names_off, 0, meta_end - names_off))
            snprintf(name_out, name_cap, "%s", (const char *)meta + names_off);
        else
            name_out[0] = 0;
    }
    char *result = NULL;
    for (int m = 0; m < nmem && !result; m++) {
        size_t mo = (size_t)mem_off + 6u * (size_t)m;
        if (mo + 6 > meta_end) break;
        uint16_t info = xbdat_u16(meta + mo);
        if (info + 6 > meta_end) continue;
        int kind = meta[info], vt = meta[info + 1];
        if (vt != XBDAT_VT_STR || (kind != 1 && kind != 2)) continue;
        int off = xbdat_u16(meta + info + 2);
        size_t ca = (size_t)rows_off + (size_t)id * row_size + (size_t)off;
        uint32_t so = xbdat_u32((const uint8_t *)(uintptr_t)(table_va + ca));
        if (so < str_off || so - str_off >= str_len) continue;
        const char *str = blk + (so - str_off);
        if (!memchr(str, 0, str_len - (so - str_off))) continue;
        result = strdup(str);
    }
    free(meta), free(blk);
    return result;
}

// A guest copy of the named target-language table (made once, never freed:
// hle_alloc is a bump allocator), or 0 when the name is unknown.
static uint64_t ts_gb_table_guest_va(const char *name) {
    if (!name || !*name) return 0;
    pthread_mutex_lock(&ts_map_lock);
    uint64_t result = 0;
    for (size_t i = 0; i < ts_tables_n; i++) {
        TsTableInfo *t = &ts_tables[i];
        if (strcmp(t->name, name)) continue;
        if (!t->guest_va) {
            const uint8_t *src = ts_gb_bufs[t->file_idx];
            if (!src) break;
            t->guest_va = (uintptr_t)hle_alloc(t->len);
            memcpy((void *)(uintptr_t)t->guest_va, src + t->off, t->len);
            {  // the guest resolver expects a loaded (descrambled) table
                uint8_t *copy = (uint8_t *)(uintptr_t)t->guest_va;
                uint16_t flags = xbdat_u16(copy + 4), names_off = xbdat_u16(copy + 6);
                uint16_t hash_off = xbdat_u16(copy + 10), rows_off = xbdat_u16(copy + 14);
                uint16_t key = xbdat_u16(copy + 22);
                uint32_t str_off = xbdat_u32(copy + 24), str_len = xbdat_u32(copy + 28);
                if (flags & 2) {
                    size_t meta_end = hash_off > rows_off ? hash_off : rows_off;
                    xbdat_descramble(copy, names_off, hash_off < meta_end ? hash_off : meta_end, key);
                    if ((size_t)str_off + str_len <= t->len)
                        xbdat_descramble(copy + str_off, 0, str_len, key);
                }
            }
            LOG("[textswap] guest copy of table %s (%s, %u bytes)\n", name, ts_files[t->file_idx], t->len);
        }
        result = t->guest_va;
        break;
    }
    pthread_mutex_unlock(&ts_map_lock);
    return result;
}


// Reverse resolution cache: target string -> boot string, filled by the
// 5108e0 table-swap hook so final-sink captures stay canonical even when
// the text was already substituted at resolution time.
typedef struct { char *en, *jp; } TsRev;
static TsRev ts_rev[8192];
static unsigned ts_rev_count, ts_rev_next;

static void ts_rev_insert(const char *en, const char *jp) {
    pthread_mutex_lock(&ts_reg_lock);
    for (unsigned i = 0; i < ts_rev_count; i++)
        if (!strcmp(ts_rev[i].en, en)) {
            pthread_mutex_unlock(&ts_reg_lock);
            return;
        }
    TsRev *slot;
    if (ts_rev_count < 8192)
        slot = &ts_rev[ts_rev_count++];
    else {
        slot = &ts_rev[ts_rev_next];
        ts_rev_next = (ts_rev_next + 1) % 8192;
        free(slot->en), free(slot->jp);
        slot->en = slot->jp = NULL;
    }
    slot->en = strdup(en);
    slot->jp = strdup(jp);
    pthread_mutex_unlock(&ts_reg_lock);
}

static char *ts_rev_lookup(const char *en) {
    pthread_mutex_lock(&ts_reg_lock);
    char *hit = NULL;
    for (unsigned i = 0; i < ts_rev_count && !hit; i++)
        if (!strcmp(ts_rev[i].en, en)) hit = strdup(ts_rev[i].jp);
    pthread_mutex_unlock(&ts_reg_lock);
    if (hit) return hit;
    // Fallback: scan the whole pair map in reverse. The cache above is
    // round-robin and evicts, and guest code reuses cached target-string
    // pointers long after the resolution that produced them - a cache miss
    // here must not lose the label's canonical boot text.
    size_t n = strlen(en);
    if (n < 2 || ts_is_numeric(en, n)) return NULL;  // formatted numbers are never pairs
    pthread_mutex_lock(&ts_map_lock);
    for (size_t i = 0; i < ts_pairs_count && !hit; i++) {
        TsEntry *e = &ts_pairs[i];
        if (e->val && e->vlen == n && !memcmp(e->val, en, n)) hit = strdup(e->key);
    }
    pthread_mutex_unlock(&ts_map_lock);
    if (hit) ts_rev_insert(en, hit);
    return hit;
}

typedef struct { size_t off, nlen, rlen; const char *repl; } TsSubMatch;

// Substring substitution over the pair map (forward: boot->target, reverse:
// target->boot), for guest-composed labels (e.g. art name + description)
// whose whole string is in neither language's tables. Returns a malloc'd
// string if any replacement was made, else NULL. Non-overlapping matches,
// longest first at each offset.
static char *ts_substitute_dir(const char *text, size_t tlen, bool forward) {
    TsSubMatch *m = NULL;
    size_t nm = 0, cap = 0;
    pthread_mutex_lock(&ts_map_lock);
    for (size_t i = 0; i < ts_pairs_count; i++) {
        TsEntry *e = &ts_pairs[i];
        const char *needle = forward ? e->key : e->val;
        size_t nlen = forward ? e->klen : e->vlen;
        if (!needle || nlen < 4 || nlen > tlen) continue;
        if (nlen == (forward ? e->vlen : e->klen) && !memcmp(needle, forward ? e->val : e->key, nlen)) continue;  // identical in both languages: not a substitution (would resurrect skipped replays, e.g. digit debug parts)
        const char *p = strstr(text, needle);
        if (!p) continue;
        if (nm == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            TsSubMatch *fresh = realloc(m, ncap * sizeof *fresh);
            if (!fresh) break;
            m = fresh, cap = ncap;
        }
        m[nm++] = (TsSubMatch){(size_t)(p - text), nlen, forward ? e->vlen : e->klen,
                               forward ? e->val : e->key};
    }
    if (!nm) {
        free(m);
        pthread_mutex_unlock(&ts_map_lock);
        return NULL;
    }
    for (size_t a = 1; a < nm; a++) {  // insertion sort: offset asc, length desc
        TsSubMatch v = m[a];
        size_t b = a;
        while (b > 0 && (m[b - 1].off > v.off ||
                         (m[b - 1].off == v.off && m[b - 1].nlen < v.nlen))) {
            m[b] = m[b - 1];
            b--;
        }
        m[b] = v;
    }
    size_t outlen = tlen, last = 0;
    for (size_t a = 0; a < nm; a++) {
        if (m[a].off < last) continue;
        outlen += m[a].rlen - m[a].nlen;
        last = m[a].off + m[a].nlen;
    }
    char *out = malloc(outlen + 1);
    if (!out) {
        free(m);
        pthread_mutex_unlock(&ts_map_lock);
        return NULL;
    }
    size_t o = 0;
    last = 0;
    for (size_t a = 0; a < nm; a++) {
        if (m[a].off < last) continue;
        memcpy(out + o, text + last, m[a].off - last);
        o += m[a].off - last;
        memcpy(out + o, m[a].repl, m[a].rlen);
        o += m[a].rlen;
        last = m[a].off + m[a].nlen;
    }
    memcpy(out + o, text + last, tlen - last);
    o += tlen - last;
    out[o] = 0;
    free(m);
    pthread_mutex_unlock(&ts_map_lock);
    return out;
}

// Boot-language version of an already-substituted string: whole-string
// reverse pair if there is one, else component-wise substitution.
static char *ts_canonicalize(const char *text, size_t tlen) {
    char *rev = ts_rev_lookup(text);
    if (rev) return rev;
    return ts_substitute_dir(text, tlen, false);
}

static bool ts_table_name(uint64_t table_va, char *name_out, size_t name_cap) {
    if (!table_va || memcmp((const void *)(uintptr_t)table_va, "BDAT", 4)) return false;
    uint16_t flags = LD16(table_va + 4), names_off = LD16(table_va + 6);
    uint16_t hash_off = LD16(table_va + 10), rows_off = LD16(table_va + 14);
    uint16_t key = LD16(table_va + 22);
    size_t meta_end = hash_off > rows_off ? hash_off : rows_off;
    if (names_off >= meta_end) return false;
    uint8_t *meta = malloc(meta_end ? meta_end : 1);
    if (!meta) return false;
    memcpy(meta, (const void *)(uintptr_t)table_va, meta_end);
    if (flags & 2) xbdat_descramble(meta, names_off, hash_off < meta_end ? hash_off : meta_end, key);
    bool ok = memchr(meta + names_off, 0, meta_end - names_off) != NULL;
    if (ok) snprintf(name_out, name_cap, "%s", (const char *)meta + names_off);
    free(meta);
    return ok;
}

// String-resolution substitution: (table*, row) -> char* via f_70005108e0.
// With the latch on, point the resolver at our guest copy of the target
// language's table so every downstream consumer (including the dialogue
// controller's bubble measuring) sees the target string. The (text, len)
// form of the overload is untouched (first arg is not a BDAT table).
// Point a hidden ([ML:undisp ]) row's string cell in our guest copy of the
// target table at the neighbouring merged row repeated for this
// beat (pair map), allocated just
// past the copy (the resolver returns table + cell offset unchecked). Runs on
// the resolve pair-cache miss only; the patched cell then serves fresh lines
// and be50/controller replays alike, with their own fresh argument setup.
static void ts_patch_undisp_cell(uint64_t boot_va, uint64_t gb, uint32_t row) {
    uint16_t base = LD16(gb + 0x12);
    if (row < base) return;
    uint32_t idx = row - base;  // the guest resolver subtracts base_id
    if (idx >= LD16(gb + 0x10)) return;
    uint16_t row_size = LD16(gb + 8), rows_off = LD16(gb + 14), mem_off = LD16(gb + 32), nmem = LD16(gb + 34);
    char tag[64];
    ts_read_guest_str(0x70009ab7eaull, tag, sizeof tag);  // column-name tag f_70005108e0 resolves by
    int coloff = -1, fallback = -1;
    for (int m = 0; m < nmem; m++) {
        uint16_t info = LD16(gb + mem_off + 6u * (unsigned)m);
        uint16_t nameo = LD16(gb + mem_off + 6u * (unsigned)m + 4);
        int kind = LD8(gb + info), vt = LD8(gb + info + 1);
        if (vt != XBDAT_VT_STR || kind != 1) continue;  // the resolver only reads kind-1 string cells
        int off = LD16(gb + info + 2);
        if (fallback < 0) fallback = off;
        if (tag[0] && nameo && !strcmp((const char *)(uintptr_t)(gb + nameo), tag)) { coloff = off; break; }
    }
    if (coloff < 0) coloff = fallback;
    if (coloff < 0) return;
    // Read the cell's current string directly: our guest copy is already
    // descrambled, so ts_resolve_guest_table on it would descramble a second
    // time and read garbage (the marker check could never match).
    uint64_t cell_va = gb + rows_off + (size_t)idx * row_size + coloff;
    char cur[64];
    size_t curlen = ts_read_guest_str(gb + LD32(cell_va), cur, sizeof cur);
    if (!ts_is_undisp(cur, curlen)) {
        if (strstr(cur, "undisp")) LOG("[textswap] undisp row %u: cell reads \"%s\" (not the marker)\n", row, cur);
        return;
    }
    char *jp = ts_resolve_guest_table(boot_va, row, NULL, 0);  // row id (resolver subtracts base_id itself)
    if (!jp) { LOG("[textswap] undisp row %u: boot row resolve failed\n", row); return; }
    uint32_t synth_len = 0;
    char *synth = ts_translate_copy(jp, strlen(jp), &synth_len);
    free(jp);
    if (!synth || ts_is_undisp(synth, strlen(synth))) { LOG("[textswap] undisp row %u: no repeated line\n", row); free(synth); return; }
    LOG("[textswap] undisp row %u: repeated line \"%s\"\n", row, synth);
    uint64_t synth_va = 0;
    pthread_mutex_lock(&ts_map_lock);
    for (unsigned i = 0; i < 512; i++)
        if (ts_synth_cache[i].gb == gb && ts_synth_cache[i].row == row) { synth_va = ts_synth_cache[i].synth_va; break; }
    if (!synth_va) {
        synth_va = (uint64_t)(uintptr_t)hle_alloc(strlen(synth) + 1);
        memcpy((void *)(uintptr_t)synth_va, synth, strlen(synth) + 1);
        TsSynthCache *slot = &ts_synth_cache[ts_synth_next];
        ts_synth_next = (ts_synth_next + 1) & 511;
        slot->gb = gb;
        slot->row = row;
        slot->synth_va = synth_va;
    }
    pthread_mutex_unlock(&ts_map_lock);
    free(synth);
    if (synth_va < gb || synth_va - gb > 0xffffff00ull) { LOG("[textswap] undisp row %u: synth VA out of cell range\n", row); return; }  // cell offset is 32-bit from the table base
    ST32(cell_va, (uint32_t)(synth_va - gb));
}

void textswap_resolve_enter(Cpu *c) {
    if (!ts_is_active()) return;  // boot-disabled: fully inert, exactly as if no textswap code existed
    if (!atomic_load(&ts_on)) return;  // (also during replay: controller replays re-resolve)
    uint64_t va = c->x[0];
    if (!va || memcmp((const void *)(uintptr_t)va, "BDAT", 4)) return;
    uint32_t row = (uint32_t)c->x[1] & 0xffff;
    ts_ensure_map(ts_target_index());
    uint64_t gb = 0;
    pthread_mutex_lock(&ts_map_lock);
    for (unsigned i = 0; i < 256; i++)
        if (ts_va_cache[i].va == va) { gb = ts_va_cache[i].gb; break; }
    pthread_mutex_unlock(&ts_map_lock);
    if (!gb) {
        char name[128];
        if (!ts_table_name(va, name, sizeof name) || !*name) return;
        gb = ts_gb_table_guest_va(name);
        if (!gb) return;
        pthread_mutex_lock(&ts_map_lock);
        uint64_t raced = 0;
        for (unsigned i = 0; i < 256; i++)
            if (ts_va_cache[i].va == va) { raced = ts_va_cache[i].gb; break; }
        if (raced) gb = raced;
        else {
            TsVaCache *slot = &ts_va_cache[ts_va_next];
            ts_va_next = (ts_va_next + 1) & 255;
            slot->va = va;
            slot->gb = gb;
            snprintf(slot->name, sizeof slot->name, "%s", name);
        }
        pthread_mutex_unlock(&ts_map_lock);
    }
    c->x[0] = gb;
    char *jp = NULL, *en = NULL;
    pthread_mutex_lock(&ts_map_lock);
    for (unsigned i = 0; i < 1024; i++) {
        TsPairCache *p = &ts_pair_cache[i];
        if (p->va == va && p->row == row) { jp = strdup(p->boot); en = strdup(p->target); break; }
    }
    pthread_mutex_unlock(&ts_map_lock);
    if (!jp && !en) {
        jp = ts_resolve_guest_table(va, row, NULL, 0);
        en = ts_resolve_guest_table(gb, row, NULL, 0);
        if (jp && en) {
            ts_rev_insert(en, jp);
            pthread_mutex_lock(&ts_map_lock);
            TsPairCache *slot = &ts_pair_cache[ts_pair_next];
            ts_pair_next = (ts_pair_next + 1) & 1023;
            free(slot->boot), free(slot->target);
            slot->boot = strdup(jp);
            slot->target = strdup(en);
            slot->va = va;
            slot->row = row;
            pthread_mutex_unlock(&ts_map_lock);
        }
        ts_patch_undisp_cell(va, gb, row);  // hidden target row: point its cell at the repeated merged line in our guest copy
    } else if (jp && en) {
        ts_rev_insert(en, jp);  // pair-cache hit: refresh the reverse entry too (it may have been evicted; without this the sink/setter capture misses and invalidates the label, so restore cannot replay it)
    }
    free(jp), free(en);
}

// Drop a part's registry entry (stale text must never survive to replay):
// called when a set arrives whose target text has no known boot pair, so the
// entry's old text no longer describes what the part displays.
static void ts_part_invalidate(uint64_t partobj) {
    pthread_mutex_lock(&ts_reg_lock);
    for (unsigned i = 0; i < ts_part_count; i++)
        if (ts_part_reg[i].partobj == partobj) {
            free(ts_part_reg[i].text);
            ts_part_reg[i].text = NULL;
            ts_part_reg[i].have_args = false;
            break;
        }
    pthread_mutex_unlock(&ts_reg_lock);
}

static void ts_reg_invalidate(uint64_t layout, uint32_t group, const char *part) {
    pthread_mutex_lock(&ts_reg_lock);
    for (unsigned i = 0; i < ts_reg_count; i++)
        if (ts_reg[i].layout == layout && ts_reg[i].group == group && ts_reg[i].part && !strcmp(ts_reg[i].part, part)) {
            free(ts_reg[i].text);
            ts_reg[i].text = NULL;
            break;
        }
    pthread_mutex_unlock(&ts_reg_lock);
}

// Final-sink entry (bb60 and its sibling bf20, the dialogue setter):
// (part, char* text, styleA, styleB, textLen16, startIdx[, extra]).
// baa0/c210/be50/d000 all tail-call one of these after computing the length
// argument from the text, and the dialogue path reaches bf20 with the full
// BDAT string (markup included: bf20 pages it itself). Capture the boot
// string and the style args (for replay), then substitute, adjusting x4 by
// the UTF-16 length delta. (Direct bb60 menu labels pass a style parameter
// in x4 instead of a length; those arrive already substituted via the
// resolution hook above and take the canonicalize-and-return path, so the
// adjustment does not distort them, and capx4 is always stored verbatim.)

// Caption show/clear dispatch entries (f_7000162960 / f_7000162b80), patched
// in games/xcde/patches.py: track the synchronous dispatch stack so sink
// captures stamp the (owner, generation) being shown; a completed clear
// dispatch marks its owner hidden.
void textswap_caption_show_enter(Cpu *c) {
    if (!ts_is_active() || atomic_load(&ts_replaying)) return;
    uint64_t owner = c->x[0];
    if (!owner) return;
    pthread_mutex_lock(&ts_reg_lock);
    uint32_t gen = 1;
    for (unsigned i = 0; i < 16; i++)
        if (ts_caption_state[i].owner == owner) gen = ts_caption_state[i].gen + 1;
    ts_caption_set_state_locked(owner, true, gen);
    if (ts_disp_depth < 16)
        ts_disp_stack[ts_disp_depth++] = (TsDispFrame){owner, gen, false};
    pthread_mutex_unlock(&ts_reg_lock);
}

void textswap_caption_show_exit(Cpu *c) {
    (void)c;
    if (!ts_is_active() || atomic_load(&ts_replaying)) return;
    pthread_mutex_lock(&ts_reg_lock);
    if (ts_disp_depth && !ts_disp_stack[ts_disp_depth - 1].is_clear) ts_disp_depth--;
    pthread_mutex_unlock(&ts_reg_lock);
}

void textswap_caption_clear_enter(Cpu *c) {
    if (!ts_is_active() || atomic_load(&ts_replaying)) return;
    if (!c->x[0]) return;
    pthread_mutex_lock(&ts_reg_lock);
    if (ts_disp_depth < 16)
        ts_disp_stack[ts_disp_depth++] = (TsDispFrame){c->x[0], 0, true};
    pthread_mutex_unlock(&ts_reg_lock);
}

void textswap_caption_clear_exit(Cpu *c) {
    (void)c;
    if (!ts_is_active() || atomic_load(&ts_replaying)) return;
    pthread_mutex_lock(&ts_reg_lock);
    if (ts_disp_depth && ts_disp_stack[ts_disp_depth - 1].is_clear) {
        ts_caption_set_state_locked(ts_disp_stack[ts_disp_depth - 1].owner, false, 0);
        ts_disp_depth--;
    }
    pthread_mutex_unlock(&ts_reg_lock);
}

static void ts_sink_common(Cpu *c, uint64_t sink) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t part = c->x[0], text_va = c->x[1];
    if (!part || !text_va) return;
    char text[TS_MAX_TEXT];
    size_t tlen = ts_read_guest_str(text_va, text, sizeof text);
    if (!ts_plausible_text(text, tlen)) return;
    bool on = atomic_load(&ts_on);
    if (on) ts_ensure_map(ts_target_index());
    // Resolution may already have substituted this text (5108e0 table swap),
    // and guest code may reuse a cached target-language string pointer even
    // after the latch goes back off: canonicalize to the boot string whenever
    // the pair map exists, so the registry always holds the boot string.
    const char *canon = text;
    char *canon_owned = NULL;
    uint32_t capx4 = (uint32_t)c->x[4];
    if ((on || ts_map_built()) && !ts_map_has(text, tlen) && ts_from_swap_copy(text_va)) {  // canonicalize only substituted text (pointers into swapped guest copies); natively-EN boot strings (title/host labels) stay as captured
        canon_owned = ts_canonicalize(text, tlen);
        if (!canon_owned && on) { LOG("[textswap] unpaired swapped text at sink (entry dropped): %.48s\n", text); ts_part_invalidate(part); return; }  // unknown pair while swapped: drop the stale entry so replay cannot resurrect old text on this part
        if (canon_owned) canon = canon_owned;
        // capx4 kept verbatim: it is a style parameter for direct bb60 labels
    }
    ts_part_capture(part, LD64(part), canon, strlen(canon), c->x[2], c->x[3],
                    capx4, (uint32_t)c->x[5], c->x[6], true, sink);
    bool had_canon = canon_owned != NULL;
    if (!on && canon_owned) {
        // Cached target-language text while the latch is off: show the boot
        // text instead. Length-type x4 (baa0 path) follows the new length;
        // style-parameter x4 (direct labels) is left alone.
        uint32_t clen = (uint32_t)strlen(canon);
        c->x[1] = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, canon, clen);
        if ((uint32_t)c->x[4] == ts_utf16_len(text, tlen)) {
            int64_t d = (int64_t)ts_utf16_len(canon, clen) - (int64_t)ts_utf16_len(text, tlen);
            int64_t nx4 = (int64_t)(uint32_t)c->x[4] + d;
            c->x[4] = (uint64_t)(uint32_t)(nx4 < 0 ? 0 : nx4);
        }
    }
    free(canon_owned);
    if (!on || had_canon) return;  // already target text via resolution swap (or boot text just restored above)
    uint32_t olen = 0;
    char *other = ts_translate_copy(text, tlen, &olen);
    if (!other || olen > 0xFFF0) {
        free(other);
        return;
    }
    c->x[1] = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, other, olen);
    int64_t d = (int64_t)ts_utf16_len(other, olen) - (int64_t)ts_utf16_len(text, tlen);
    int64_t nx4 = (int64_t)(uint32_t)c->x[4] + d;
    c->x[4] = (uint64_t)(uint32_t)(nx4 < 0 ? 0 : nx4);
    free(other);
}

void textswap_bb60_enter(Cpu *c) { ts_sink_common(c, 0x700057bb60ull); }
void textswap_bf20_enter(Cpu *c) { ts_sink_common(c, 0x700057bf20ull); }

static void ts_setter_common(Cpu *c, bool struct_text) {
    if (!ts_is_active()) return;  // boot-disabled: inert
    if (atomic_load(&ts_replaying)) return;
    uint64_t handle = c->x[0], part_va = c->x[1], text_va = c->x[2];
    if (!handle || !part_va || !text_va) return;
    uint64_t layout = LD64(handle);
    uint32_t group = LD32(handle + 8);
    if (!layout || group == 0xFFFFFFFFu) return;
    char part[TS_MAX_PART], text[TS_MAX_TEXT];
    size_t plen = ts_read_guest_str(part_va, part, sizeof part);
    if (!plen) return;
    size_t tlen;
    char table_name[128] = "";
    uint32_t sid = 0;
    uint64_t table_va = 0;
    if (struct_text) {
        // The overload passes a MonoLib BDAT string handle {table*, row id}
        // (f_70001b45e0 -> f_700057c160): resolve the boot-language string
        // from the guest table for the registry.
        table_va = LD64(text_va);
        sid = LD16(text_va + 8);
        char *resolved = ts_resolve_guest_table(table_va, sid, table_name, sizeof table_name);
        if (!resolved) return;
        tlen = strlen(resolved);
        if (tlen >= TS_MAX_TEXT) {
            free(resolved);
            return;
        }
        memcpy(text, resolved, tlen + 1);
        free(resolved);
        if (ts_map_built() && !ts_map_has(text, tlen) && ts_from_swap_copy(table_va)) {
            char *rv = ts_canonicalize(text, tlen);  // guest passed a swapped guest-copy table: store the boot string
            if (rv && strlen(rv) < TS_MAX_TEXT) {
                memcpy(text, rv, strlen(rv) + 1);
                tlen = strlen(rv);
            }
            free(rv);
        }
    } else {
        tlen = ts_read_guest_str(text_va, text, sizeof text);
        if (atomic_load(&ts_on) && ts_plausible_text(text, tlen)) {
            ts_ensure_map(ts_target_index());
            if (!ts_map_has(text, tlen) && ts_from_swap_copy(text_va)) {  // already-substituted text: canonicalize, or drop the stale entry
                char *rv = ts_canonicalize(text, tlen);
                if (!rv || strlen(rv) >= TS_MAX_TEXT) { free(rv); ts_reg_invalidate(layout, group, part); return; }
                memcpy(text, rv, strlen(rv) + 1);
                tlen = strlen(rv);
                free(rv);
            }
        } else if (!atomic_load(&ts_on) && ts_plausible_text(text, tlen) && ts_map_built() && !ts_map_has(text, tlen) && ts_from_swap_copy(text_va)) {
            char *rv = ts_canonicalize(text, tlen);  // cached target-language string reused while off: store the boot string
            if (rv && strlen(rv) < TS_MAX_TEXT) {
                memcpy(text, rv, strlen(rv) + 1);
                tlen = strlen(rv);
            }
            free(rv);
        }
    }
    if (!ts_plausible_text(text, tlen)) return;
    static _Atomic bool captured_once;
    if (!atomic_exchange(&captured_once, true))
        LOG("[textswap] setter hook live: part=%s text=%s\n", part, text);
    uint64_t partobj_vt = 0;
    uint64_t partobj = ts_reg_partobj(layout, group, part, &partobj_vt);
    if (!partobj && ts_is_active()) {
        partobj = ts_map_lookup_part(c, layout, group, part_va);
        partobj_vt = partobj ? LD64(partobj) : 0;
    }
    ts_capture(layout, LD64(layout), group, part_va, part, text, tlen, struct_text, table_va, sid, partobj, partobj_vt);
}

// Entry hooks for the lifter patches on both setters (games/xcde/patches.py):
// menu/dialogue code calls them with direct BLs, which recompilation turns
// into direct C calls that hle_override's dispatch interception never sees,
// so the patches sync-hook their entries instead. The original instruction
// and body run after these return; x2 may be redirected to the paired string.
void textswap_setter_enter(Cpu *c) { ts_setter_common(c, false); }
void textswap_setter2_enter(Cpu *c) { ts_setter_common(c, true); }

RT_ON_RESET(textswap_reset) {
    atomic_store(&ts_active, g_settings.textswap);  // boot/guest-reset snapshot: mid-session settings changes apply at restart
    atomic_store(&ts_active_ready, true);
    pthread_mutex_lock(&ts_reg_lock);
    for (unsigned i = 0; i < ts_reg_count; i++) {
        free(ts_reg[i].part), free(ts_reg[i].text);
        memset(&ts_reg[i], 0, sizeof ts_reg[i]);
    }
    ts_reg_count = ts_reg_next = 0;
    for (unsigned i = 0; i < ts_part_count; i++) {
        free(ts_part_reg[i].text);
        memset(&ts_part_reg[i], 0, sizeof ts_part_reg[i]);
    }
    ts_part_count = ts_part_next = 0;
    memset(ts_caption_state, 0, sizeof ts_caption_state);
    memset(ts_disp_stack, 0, sizeof ts_disp_stack);
    ts_disp_depth = 0;
    for (unsigned i = 0; i < ts_rev_count; i++) {
        free(ts_rev[i].en), free(ts_rev[i].jp);
        memset(&ts_rev[i], 0, sizeof ts_rev[i]);
    }
    ts_rev_count = ts_rev_next = 0;
    for (unsigned i = 0; i < ts_ctrl_count; i++) {
        free(ts_ctrl_reg[i].text);
        memset(&ts_ctrl_reg[i], 0, sizeof ts_ctrl_reg[i]);
    }
    ts_ctrl_count = ts_ctrl_next = 0;
    for (unsigned i = 0; i < ts_name_count; i++) {
        free(ts_name_reg[i].text);
        memset(&ts_name_reg[i], 0, sizeof ts_name_reg[i]);
    }
    ts_name_count = ts_name_next = 0;
    memset(ts_art_reg, 0, sizeof ts_art_reg);
    ts_art_count = ts_art_next = 0;
    memset(ts_itemname_reg, 0, sizeof ts_itemname_reg);
    ts_itemname_count = ts_itemname_next = 0;
    memset(ts_sortbar_reg, 0, sizeof ts_sortbar_reg);
    ts_sortbar_count = ts_sortbar_next = 0;
    memset(ts_pill_reg, 0, sizeof ts_pill_reg);
    ts_pill_count = ts_pill_next = 0;
    memset(ts_maplabel_reg, 0, sizeof ts_maplabel_reg);
    ts_maplabel_count = ts_maplabel_next = 0;
    memset(ts_maptool_reg, 0, sizeof ts_maptool_reg);
    ts_maptool_count = ts_maptool_next = 0;
    memset(ts_help_reg, 0, sizeof ts_help_reg);
    ts_help_count = ts_help_next = 0;
    pthread_mutex_unlock(&ts_reg_lock);
    pthread_mutex_lock(&ts_map_lock);
    ts_rescache_clear();
    pthread_mutex_unlock(&ts_map_lock);
    atomic_store(&ts_on, false);
}

// ---- replay on the guest thread -------------------------------------------------------

typedef struct {
    uint64_t layout, vtable, part_va;
    uint32_t group;
    char *part, *text;
    uint32_t text_len;
    bool from_struct;
    uint64_t table_va;
    uint32_t row;
    uint64_t partobj, partobj_vt;
    uint64_t cap_owner;
    uint32_t cap_gen;
    bool cap_stamped;
    uint32_t reg_idx;  // snapshot only: registry slot index for O(1) currency checks
} TsSnap;

// After a controller replay the dialogue Msg part holds a fresh string
// object (part+0x68) whose reveal accumulator (obj+0xfc) starts at zero, so
// the per-frame tick (f_700057fa20) replays the typewriter. The tick derives
// the visible-char count from obj+0xfc every frame (clamped to the segment),
// so raising the accumulator (and the derived elapsed at obj+0xf8) makes the
// swapped line appear complete instead. Validated via the object's part ptr.
static void ts_force_reveal_part(uint64_t part) {
    uint64_t obj = LD64(part + 0x68);
    if (!obj || LD64(obj + 8) != part) return;
    float big = 1.0e6f;
    uint32_t bits;
    memcpy(&bits, &big, sizeof bits);
    *(uint32_t *)(uintptr_t)(obj + 0xf8) = bits;
    *(uint32_t *)(uintptr_t)(obj + 0xfc) = bits;
}

static void ts_force_reveal_complete(Cpu *cpu, uint64_t widget) {
    uint64_t layout = LD64(widget + 8);
    uint32_t group = LD32(widget + 0x1c);
    if (!layout) return;
    uint64_t part = ts_map_lookup_part(cpu, layout, group, 0x70009bc4e5ull);  // rect_text_Msg_mc
    if (!part) return;
    ts_force_reveal_part(part);
}

// ---- deferred replay queue ---------------------------------------------------
// A toggle used to replay every captured label synchronously on the guest
// thread (~100 ms hitch: each bb60 set rebuilds its descriptor/layout). The
// bulk stages (setter replays, pill tails, final-sink replays) are now queued
// and pumped a few milliseconds per tick; the dialogue controller and the
// bounded wrapper replays still run synchronously so the current line and
// visible widgets swap instantly. Queued entries are revalidated against the
// live registries at exec time (guest sets between chunks update the
// registries; stale snapshots must not clobber newer text), and final-sink
// entries already set by the setter stage are skipped.
static TsSnap *ts_q_snap;
static unsigned ts_q_snap_n;
static TsPillReg *ts_q_pill;
static unsigned ts_q_pill_n;
static TsPartReg *ts_q_part;
static unsigned ts_q_part_n;
static uint64_t *ts_q_doneparts;
static unsigned ts_q_doneparts_n, ts_q_doneparts_cap;
static uint64_t *ts_q_be50parts;  // partobjs with a be50-form stage-2 entry this toggle (stage 0 must not repaint them)
static unsigned ts_q_be50parts_n, ts_q_be50parts_cap;
static int ts_q_stage;  // 0 setters, 1 pill tails, 2 final sinks, 3 done
static unsigned ts_q_idx;
static bool ts_q_active, ts_q_on;
static unsigned ts_q_replayed, ts_q_replayed_sync;

static void ts_q_free_all(void) {
    if (ts_q_snap) {
        for (unsigned i = 0; i < ts_q_snap_n; i++) free(ts_q_snap[i].part), free(ts_q_snap[i].text);
        free(ts_q_snap);
        ts_q_snap = NULL, ts_q_snap_n = 0;
    }
    free(ts_q_pill);
    ts_q_pill = NULL, ts_q_pill_n = 0;
    if (ts_q_part) {
        for (unsigned i = 0; i < ts_q_part_n; i++) free(ts_q_part[i].text);
        free(ts_q_part);
        ts_q_part = NULL, ts_q_part_n = 0;
    }
    free(ts_q_doneparts);
    ts_q_doneparts = NULL, ts_q_doneparts_n = ts_q_doneparts_cap = 0;
    free(ts_q_be50parts);
    ts_q_be50parts = NULL, ts_q_be50parts_n = ts_q_be50parts_cap = 0;
    ts_q_active = false;
    ts_q_stage = 0;
    ts_q_idx = 0;
}

static bool ts_q_setter_current(TsSnap *e) {
    pthread_mutex_lock(&ts_reg_lock);
    bool ok = false;
    if (e->reg_idx < ts_reg_count) {  // O(1) slot check (linear scan over 8192 slots per entry made toggles crawl)
        TsReg *r = &ts_reg[e->reg_idx];
        if (r->layout == e->layout && r->group == e->group && r->part && e->part && !strcmp(r->part, e->part))
            ok = r->text && e->text && !strcmp(r->text, e->text) && r->from_struct == e->from_struct &&
                 r->table_va == e->table_va && r->row == e->row;
        if (ok || (r->layout == e->layout && r->group == e->group)) { pthread_mutex_unlock(&ts_reg_lock); return ok; }
    }
    for (unsigned i = 0; i < ts_reg_count; i++) {
        TsReg *r = &ts_reg[i];
        if (r->layout == e->layout && r->group == e->group && r->part && e->part && !strcmp(r->part, e->part)) {
            ok = r->text && e->text && !strcmp(r->text, e->text) && r->from_struct == e->from_struct &&
                 r->table_va == e->table_va && r->row == e->row;
            break;
        }
    }
    pthread_mutex_unlock(&ts_reg_lock);
    return ok;
}

static bool ts_q_part_current(TsPartReg *e) {
    pthread_mutex_lock(&ts_reg_lock);
    bool ok = false;
    if (e->reg_idx < ts_part_count && ts_part_reg[e->reg_idx].partobj == e->partobj) {  // O(1) slot check
        TsPartReg *r = &ts_part_reg[e->reg_idx];
        ok = r->text && e->text && !strcmp(r->text, e->text) && r->have_args == e->have_args &&
             r->sink == e->sink && r->x2 == e->x2 && r->x3 == e->x3 && r->x4 == e->x4 &&
             r->x5 == e->x5 && r->x6 == e->x6;
        pthread_mutex_unlock(&ts_reg_lock);
        return ok;
    }
    for (unsigned i = 0; i < ts_part_count; i++) {
        TsPartReg *r = &ts_part_reg[i];
        if (r->partobj == e->partobj) {
            ok = r->text && e->text && !strcmp(r->text, e->text) && r->have_args == e->have_args &&
                 r->sink == e->sink && r->x2 == e->x2 && r->x3 == e->x3 && r->x4 == e->x4 &&
                 r->x5 == e->x5 && r->x6 == e->x6;
            break;
        }
    }
    pthread_mutex_unlock(&ts_reg_lock);
    return ok;
}

static bool ts_q_part_done(uint64_t partobj) {
    for (unsigned i = 0; i < ts_q_doneparts_n; i++)
        if (ts_q_doneparts[i] == partobj) return true;
    return false;
}

// Record a part as repainted by the setter stage. Called right after a
// successful setter replay, while its layout is provably alive (resolving
// stale snapshot layouts later, at part-stage time, can fault on dead
// layouts and would also mark skipped entries as done).
static void ts_q_note_set(Cpu *cpu, TsSnap *e) {
    (void)cpu;
    // Use the part resolved at capture instead of a fresh guest lookup here:
    // f_700057a830 on a stale or very large layout (area map) blocked the
    // pump for ~9.5 s inside its child-scan loop, far beyond the tick budget.
    if (!e->partobj || !e->partobj_vt || LD64(e->partobj) != e->partobj_vt) return;
    uint64_t partobj = e->partobj;
    if (ts_q_doneparts_n == ts_q_doneparts_cap) {
        unsigned ncap = ts_q_doneparts_cap ? ts_q_doneparts_cap * 2 : 16;
        uint64_t *np = realloc(ts_q_doneparts, ncap * sizeof *np);
        if (!np) return;
        ts_q_doneparts = np, ts_q_doneparts_cap = ncap;
    }
    ts_q_doneparts[ts_q_doneparts_n++] = partobj;
}

static bool ts_exec_setter(Cpu *cpu, TsSnap *e, bool on) {
        if (!e->layout || !e->part || !e->text) return false;
        if (!LD32(e->layout + 0x18) || LD64(e->layout) != e->vtable) return false;  // layout gone
        if (e->partobj && e->partobj_vt && LD64(e->partobj) != e->partobj_vt) return false;  // part gone/reused since capture: replaying can block ~9.5s in the guest part scan (f_700057a830) on a stale layout
        if (e->cap_stamped && !ts_caption_entry_current(e->cap_owner, e->cap_gen)) return false;  // caption beat cleared since capture: do not re-show it (stuck subtitle)
        if (ts_is_digit_text(e->text, e->text_len)) return false;  // digit debug/formatted text: never replay (descriptor remnant risk)
        if (e->from_struct && e->table_va &&
            !memcmp((const void *)(uintptr_t)e->table_va, "BDAT", 4)) {
            // Struct-setter labels carry their style in the BDAT row (applied
            // via baa0); replaying through the plain setter loses it (huge
            // font). Re-set through the struct overload instead: resolution
            // substitution swaps the table, giving correct text + style.
            uint64_t part_va = e->part_va;
            char check[TS_MAX_PART];
            if (!part_va || ts_read_guest_str(part_va, check, sizeof check) != strlen(e->part) ||
                strcmp(check, e->part))
                part_va = ts_guest_copy(&ts_scratch_part, &ts_scratch_part_cap, e->part, strlen(e->part));
            ST64(ts_scratch_struct, e->table_va);
            ST32(ts_scratch_struct + 8, e->row);
            if (e->partobj) {  // resolved at capture (validity checked above): call c160 directly, bypassing setter2's a830 name scan (loops forever on dying layouts - freeze under F6 spam)
                cpu->x[0] = e->partobj;
                cpu->x[1] = ts_scratch_struct;
                guest_call(cpu, 0x700057c160ull);
            } else {
                ST64(ts_scratch_handle, e->layout);
                ST32(ts_scratch_handle + 8, e->group);
                cpu->x[0] = ts_scratch_handle;
                cpu->x[1] = part_va;
                cpu->x[2] = ts_scratch_struct;
                guest_call(cpu, TS_SETTER2);
            }
            return true;
        }
        if (!on && ts_is_numeric(e->text, e->text_len) && !ts_map_has(e->text, e->text_len)) return false;  // formatted number: never substituted, replay only risks scratch over-reads
        char *owned = NULL;
        const char *txt = e->text;
        uint32_t tlen = e->text_len;
        if (!on && ts_map_built() && !ts_map_has(txt, tlen)) {
            owned = ts_rev_lookup(txt);  // stored text is the target string (capture raced a toggle spam): restore its boot pair
            if (owned) { LOG("[textswap] setter replay: target-captured label restored to boot text: %.40s\n", owned); txt = owned; tlen = (uint32_t)strlen(owned); }
        }
        if (on) {
            owned = ts_translate_copy(e->text, e->text_len, &tlen);
            if (!owned && ts_map_built() && !ts_map_has(e->text, e->text_len)) {
                char *can = ts_canonicalize(e->text, e->text_len);  // stored text is already the target string: translate its boot pair instead
                if (can) { owned = ts_translate_copy(can, strlen(can), &tlen); free(can); }
            }
            if (!owned) owned = ts_may_substitute(e->text, e->text_len) ? ts_substitute_dir(e->text, e->text_len, true) : NULL;  // composed label: swap its parts
            if (!owned) return false;  // no pair: the label stays in the boot language
            if (ts_is_undisp(owned, strlen(owned))) { free(owned); return false; }  // hidden in target language: leave the on-screen label as-is
            tlen = (uint32_t)strlen(owned);
            txt = owned;
        }
        uint64_t text_va = ts_fresh_text_va(txt, tlen);  // fresh VA per replay: bb60's descriptor cache keys on the text pointer and skips the glyph rebuild for a reused scratch VA
        free(owned);
        uint64_t part_va = e->part_va;
        char check[TS_MAX_PART];
        if (!part_va || ts_read_guest_str(part_va, check, sizeof check) != strlen(e->part) ||
            strcmp(check, e->part))
            part_va = ts_guest_copy(&ts_scratch_part, &ts_scratch_part_cap, e->part, strlen(e->part));
        if (e->partobj) {  // resolved at capture: call c210 directly, bypassing setter1's a830 name scan (freeze on dying layouts, see struct branch)
            cpu->x[0] = e->partobj;
            cpu->x[1] = text_va;
            guest_call(cpu, 0x700057c210ull);
        } else {
            ST64(ts_scratch_handle, e->layout);
            ST32(ts_scratch_handle + 8, e->group);
            cpu->x[0] = ts_scratch_handle;
            cpu->x[1] = part_va;
            cpu->x[2] = text_va;
            guest_call(cpu, TS_SETTER);
        }
        return true;
    return false;
}

static uint64_t ts_evpos_part, ts_evpos_layout, ts_evpos_vt;
static float ts_evpos_v8, ts_evpos_meas;
static int ts_evpos_frames;

// The GFx position setter (f_700074e6a0, via f_7000579a10 / f_70001b5080)
// writes obj+idx*0x3c+0xd0 with idx from a global that alternates 0/1 per
// frame: a single call lands in one slot only, leaving the other slot with
// the previous language's layout shift / Button_mc position (traces showed
// read-back alternating between the replay value and the boot value). The
// native setter runs at a deterministic frame phase; our replay does not.
// Re-apply on following frames until both slots have been written.
static void ts_ev_apply_pos(Cpu *cpu, uint64_t layout, float v8, bool play) {
    float shift = -0.5f * v8;
    Cpu tmp = *cpu;
    tmp.x[0] = layout;
    memcpy(&tmp.v[0], &shift, sizeof shift);
    tmp.v[1] = 0;
    guest_call(&tmp, 0x7000579a10ull);  // layout position (shift, 0)
    uint64_t hbuf[2] = {layout, 0};
    uint64_t handle_va = ts_guest_copy(&ts_scratch_evhandle, &ts_scratch_evhandle_cap, (const char *)hbuf, sizeof hbuf);
    float bx = v8 + 2.0f;
    tmp = *cpu;
    tmp.x[0] = handle_va;
    tmp.x[1] = 0x70009b8698ull;  // "Button_mc"
    memcpy(&tmp.v[0], &bx, sizeof bx);
    tmp.v[1] = 0;
    guest_call(&tmp, 0x70001b5080ull);  // set Button_mc position (bx, 0)
    if (play) {
        tmp = *cpu;
        tmp.x[0] = handle_va;
        tmp.x[1] = 0x70009b8698ull;
        tmp.x[2] = 0x70009b6095ull;  // "on_loop"
        guest_call(&tmp, 0x70001b49b0ull);  // play Button_mc "on_loop"
    }
}

static bool ts_exec_part(Cpu *cpu, TsPartReg *e, bool on) {
                if (!e->text || !e->have_args) return false;
                if (LD64(e->partobj) != e->vtable) return false;  // part gone or reused
                if (e->cap_stamped && !ts_caption_entry_current(e->cap_owner, e->cap_gen)) return false;  // caption beat cleared since capture: do not re-show it (stuck subtitle)
                if (ts_is_digit_text(e->text, e->text_len)) return false;  // digit debug/formatted text: never replay (descriptor remnant risk)
                if (e->sink == 0x700057bf20ull) {
                    // Dialogue sink: controller-owned lines replay synchronously
                    // through the controller (no be50 form). Event-script lines
                    // (be50 form) re-set through be50 itself: resolution
                    // substitution yields the toggled text in both directions.
                    if (!e->has_be50 || !e->be50_table ||
                        memcmp((const void *)(uintptr_t)e->be50_table, "BDAT", 4)) return false;
                    uint64_t param_va = ts_guest_copy(&ts_scratch_be50, &ts_scratch_be50_cap,
                                                      (const char *)e->be50_param, sizeof e->be50_param - 1);
                    cpu->x[0] = e->partobj;
                    cpu->x[1] = e->be50_table;
                    cpu->x[2] = e->be50_row;
                    cpu->x[3] = param_va;
                    guest_call(cpu, 0x700057be50ull);
                    ts_force_reveal_part(e->partobj);  // the re-set restarts the typewriter; show the line complete
                    // The setter wrapper (f_70003b36a0) recomputes the layout
                    // shift and Button_mc position from the measured text
                    // after be50; replaying be50 alone kept the boot
                    // language's values (A prompt overlapping the EN text).
                    if (e->ev_layout && LD64(e->ev_layout) && LD64(e->ev_layout + 0x38) && LD64(e->partobj + 0x38)) {
                        Cpu tmp = *cpu;
                        tmp.x[0] = e->partobj;
                        guest_call(&tmp, 0x700057d0e0ull);  // measured text length as float (s0)
                        uint32_t mbits = (uint32_t)tmp.v[0];
                        float meas, floor_v;
                        memcpy(&meas, &mbits, sizeof meas);
                        uint32_t fbits = LD32(0x70009d3c2cull);
                        memcpy(&floor_v, &fbits, sizeof floor_v);
                        float v8 = meas * 1.25f;
                        if (v8 < floor_v) v8 = floor_v;
                        LOG("[textswap] event replay positioning: meas=%.1f v8=%.1f\n", meas, v8);
                        ts_ev_apply_pos(cpu, e->ev_layout, v8, true);
                        // Re-apply on the next frames so both GFx slots (frame-parity indexed) receive the shift/button values; see ts_ev_apply_pos.
                        ts_evpos_part = e->partobj; ts_evpos_layout = e->ev_layout; ts_evpos_vt = e->vtable;
                        ts_evpos_v8 = v8; ts_evpos_meas = meas; ts_evpos_frames = 3;
                    }
                    return true;
                }
                char *owned = NULL;
                const char *txt = e->text;
                uint32_t tlen = e->text_len;
                if (!on && !ts_map_has(e->text, e->text_len)) {
                    owned = ts_rev_lookup(e->text);  // stored text is the target string (capture raced a toggle spam): restore its boot pair instead of replaying it as-is
                    if (!owned) {
                        // Composed canonical text (e.g. art name + description) is in neither
                        // whole-string map: when it contains boot-language parts it was
                        // canonicalized at capture and must replay as-is on restore.
                        if (ts_is_numeric(e->text, e->text_len)) return false;  // formatted number: never substituted (shop digit garbage guard)
                        char *sub = ts_substitute_dir(e->text, e->text_len, true);
                        if (!sub) return false;  // no pair in either cache: never substituted
                        free(sub);
                    } else { txt = owned; tlen = (uint32_t)strlen(owned); }
                }
                if (on) {
                    owned = ts_translate_copy(e->text, e->text_len, &tlen);
                    if (!owned && ts_map_built() && !ts_map_has(e->text, e->text_len)) {
                        char *can = ts_canonicalize(e->text, e->text_len);  // stored text is already the target string: translate its boot pair instead
                        if (can) { owned = ts_translate_copy(can, strlen(can), &tlen); free(can); }
                    }
                    if (!owned) owned = ts_may_substitute(e->text, e->text_len) ? ts_substitute_dir(e->text, e->text_len, true) : NULL;  // composed label: swap its parts
                    if (!owned) return false;  // no pair: stays in the boot language
                    if (ts_is_undisp(owned, strlen(owned))) { free(owned); return false; }  // hidden in target language: leave the on-screen line as-is
                    tlen = (uint32_t)strlen(owned);
                    txt = owned;
                }
                uint64_t text_va = ts_fresh_text_va(txt, tlen);  // fresh VA per replay: bb60's descriptor cache keys on the text pointer and skips the glyph rebuild for a reused scratch VA
                free(owned);
                cpu->x[0] = e->partobj;
                cpu->x[1] = text_va;
                cpu->x[2] = e->x2;
                cpu->x[3] = e->x3;
                cpu->x[4] = e->x4;  // captured verbatim: for direct bb60 labels x4 is a style parameter, not a text length (adjusting it by the length delta produced oversized fonts)
                cpu->x[5] = e->x5;
                cpu->x[6] = e->x6;
                if (e->sink == 0x700057c810ull) {
                    guest_call(cpu, 0x700057bb60ull);  // guest set order is bb60 then c810 broadcast; bb60 carries the displayed text, c810 alone did not move it
                    cpu->x[0] = e->partobj;
                    cpu->x[1] = text_va;
                    cpu->x[2] = e->x2;
                    cpu->x[3] = e->x3;
                    cpu->x[4] = e->x4;
                    guest_call(cpu, 0x700057c810ull);
                    return true;
                }
                guest_call(cpu, 0x700057bb60ull);
                return true;
    return false;
}

static bool ts_exec_pill(Cpu *cpu, TsPillReg *e) {
                if (LD64(e->obj) != e->vtable) return false;
                if (LD64(e->obj + 0x60) != e->handle[0] || LD64(e->obj + 0x68) != e->handle[1]) return false;  // handle copy changed: widget reinitialized/reused
                if (!e->handle[0] || !LD32(e->handle[0] + 0x18)) return false;  // layout gone: keep out of the a830 child-scan
                Cpu tmp = *cpu;
                tmp.x[0] = e->handle[0];
                tmp.x[1] = (uint32_t)e->handle[1];  // group is the low word of the handle's second qword
                tmp.x[2] = 0x70009b5406ull;
                guest_call(&tmp, 0x700057a830ull);
                if (tmp.x[0] != e->part) return false;  // widget reused since capture
                uint64_t handle_va = ts_guest_copy(&ts_scratch_pill, &ts_scratch_pill_cap, (const char *)e->handle, 16);
                // Tail of f_700020c620 only (measure + pill scale/position): the full wrapper is a
                // constructor whose init/hide steps must not re-run on an already-open pill.
                tmp = *cpu;
                tmp.x[0] = 0x210ull;
                guest_call(&tmp, 0x70001b2d40ull);
                uint64_t anim_id = tmp.x[0];
                tmp = *cpu;
                tmp.x[0] = handle_va;
                tmp.x[1] = 0x70009b5419ull;
                tmp.x[2] = anim_id;
                guest_call(&tmp, 0x70001b4f00ull);
                tmp = *cpu;
                tmp.x[0] = e->part;
                guest_call(&tmp, 0x7000579890ull);
                if (!tmp.x[0]) return false;
                tmp = *cpu;
                tmp.x[0] = handle_va;
                tmp.x[1] = 0x70009b542dull;
                guest_call(&tmp, 0x70001b4330ull);
                guest_call(&tmp, 0x70005798c0ull);  // x0 still holds the 1b4330 result
                uint64_t rect = tmp.x[0];
                tmp = *cpu;
                tmp.x[0] = e->part;
                guest_call(&tmp, 0x700057d120ull);
                uint32_t mbits = (uint32_t)tmp.v[0];
                float meas;
                memcpy(&meas, &mbits, sizeof meas);
                uint32_t g1bits = LD32(0x70009d3b3cull), g2bits = LD32(0x70009d3b40ull);
                float g1, g2;
                memcpy(&g1, &g1bits, sizeof g1);
                memcpy(&g2, &g2bits, sizeof g2);
                float v8 = meas + g1;
                float scale = g2 != 0.f ? (v8 + g2) / g2 : 1.f;
                tmp = *cpu;
                tmp.x[0] = rect;
                memcpy(&tmp.v[0], &scale, sizeof scale);
                float one = 1.f;
                memcpy(&tmp.v[1], &one, sizeof one);
                guest_call(&tmp, 0x7000579aa0ull);
                tmp = *cpu;
                tmp.x[0] = e->handle[0];
                tmp.x[1] = 0x70009b543bull;
                guest_call(&tmp, 0x700057aeb0ull);
                uint64_t pos_obj = tmp.x[0];
                float neg_v8 = -v8;
                if (pos_obj) {
                    static const char zeros[32] = {0};
                    uint64_t sess = ts_guest_copy(&ts_scratch_pill_sess, &ts_scratch_pill_sess_cap, zeros, sizeof zeros);
                    tmp = *cpu;
                    tmp.x[0] = sess;
                    tmp.x[1] = pos_obj;
                    guest_call(&tmp, 0x7000749ec0ull);
                    tmp = *cpu;
                    tmp.x[0] = sess;
                    memcpy(&tmp.v[0], &neg_v8, sizeof neg_v8);
                    tmp.v[1] = 0;
                    guest_call(&tmp, 0x7000749ed0ull);
                } else {
                    tmp = *cpu;
                    tmp.x[0] = handle_va;
                    memcpy(&tmp.v[0], &neg_v8, sizeof neg_v8);
                    tmp.v[1] = 0;
                    guest_call(&tmp, 0x70001b5100ull);
                }
                return true;
    return false;
}

static void ts_replay_pump(Cpu *game) {
    if (ts_evpos_frames > 0) {  // re-apply event positioning into the other GFx slot (see ts_ev_apply_pos)
        ts_evpos_frames--;
        uint64_t o38 = ts_evpos_part ? LD64(ts_evpos_part + 0x38) : 0;
        bool valid = ts_evpos_part && LD64(ts_evpos_part) == ts_evpos_vt && o38 &&
                     (float)LD16(o38 + 0x2d6) == ts_evpos_meas && ts_evpos_layout && LD64(ts_evpos_layout + 0x38);
        if (!valid) ts_evpos_frames = 0;  // line advanced: native setter owns positioning now
        else {
            Cpu tmp = *game;
            tmp.sp = (tmp.sp - 0x400) & ~15ull;
            ts_ev_apply_pos(&tmp, ts_evpos_layout, ts_evpos_v8, false);
        }
    }
    if (!ts_q_active) return;
    Cpu cpu = *game;
    cpu.sp = (cpu.sp - 0x400) & ~15ull;
    if (!ts_scratch_handle) ts_scratch_handle = (uintptr_t)hle_alloc(16);
    if (!ts_scratch_struct) ts_scratch_struct = (uintptr_t)hle_alloc(16);
    uint64_t deadline = plat_now_ns() / 1000000ull + 5;  // ~5 ms of replay per tick
    unsigned done_now = 0;
    atomic_store(&ts_replaying, true);
    for (;;) {
        if (ts_q_stage == 0) {
            while (ts_q_idx < ts_q_snap_n) {
                if (done_now && plat_now_ns() / 1000000ull >= deadline) { atomic_store(&ts_replaying, false); return; }
                TsSnap *se = &ts_q_snap[ts_q_idx];
                bool skip_setter = false;  // be50-form parts (event dialogue) repaint through be50 (synchronously in ts_replay): a setter-stage repaint here substitutes composed text partially and its echo can invalidate the slot, breaking the repair (mixed-language lines)
                if (se->partobj)
                    for (unsigned pi = 0; pi < ts_q_be50parts_n; pi++)
                        if (ts_q_be50parts[pi] == se->partobj) { skip_setter = true; break; }
                if (!skip_setter && ts_q_setter_current(se) && ts_exec_setter(&cpu, se, ts_q_on)) {
                    ts_q_replayed++;
                    ts_q_note_set(&cpu, se);
                }
                ts_q_idx++;
                done_now++;
            }
            ts_q_stage = 1;
            ts_q_idx = 0;
            deadline = plat_now_ns() / 1000000ull + 5;  // layout stages follow in the same tick: swapped text at boot layout reads as a visible pop otherwise
            continue;
        }
        if (ts_q_stage == 1) {
            while (ts_q_idx < ts_q_pill_n) {
                if (done_now && plat_now_ns() / 1000000ull >= deadline) { atomic_store(&ts_replaying, false); return; }
                if (ts_exec_pill(&cpu, &ts_q_pill[ts_q_idx])) ts_q_replayed++;
                ts_q_idx++;
                done_now++;
            }
            ts_q_stage = 2;
            ts_q_idx = 0;
            continue;
        }
        if (ts_q_stage == 2) {
            while (ts_q_idx < ts_q_part_n) {
                if (done_now && plat_now_ns() / 1000000ull >= deadline) { atomic_store(&ts_replaying, false); return; }
                TsPartReg *e = &ts_q_part[ts_q_part_n - 1 - ts_q_idx];  // reverse order: most recently captured (menu entries) replay first, so spam supersession cannot starve them
                bool cur = ts_q_part_current(e) && (!ts_q_part_done(e->partobj) || (e->sink == 0x700057bf20ull && e->has_be50));  // be50 entries always exec when current: stage0 may already have repainted the part, but the event layout-shift/Button positioning lives only in this branch
                if (cur && ts_exec_part(&cpu, e, ts_q_on))
                    ts_q_replayed++;
                else if (e->sink == 0x700057bf20ull && e->text)
                    LOG("[textswap] bf20 part replay skipped (current=%d): %.48s\n", cur ? 1 : 0, e->text);
                ts_q_idx++;
                done_now++;
            }
            ts_q_stage = 3;
            ts_q_idx = 0;
            deadline = plat_now_ns() / 1000000ull + 5;
            continue;
        }
        break;
    }
    unsigned total = ts_q_replayed_sync + ts_q_replayed;
    bool on = ts_q_on;
    ts_q_free_all();
    atomic_store(&ts_replaying, false);
    LOG("[textswap] replayed %u labels (%s)\n", total, on ? "swapped" : "restored");
}

static void *ts_map_thread(void *arg) {
    (void)arg;
    ts_ensure_map(ts_target_index());  // pre-build the pair map off the guest thread
    return NULL;
}

static void ts_replay(Cpu *game, bool on) {
    ts_q_free_all();  // a fresh toggle supersedes any in-flight spread
    ts_evpos_frames = 0;  // superseded: the new toggle's exec re-arms if needed
    // Deferred stage 0 snapshot: setter-registry labels (pumped per tick).
    pthread_mutex_lock(&ts_reg_lock);
    unsigned reg_cap = ts_reg_count;
    ts_q_snap = malloc((reg_cap ? reg_cap : 1) * sizeof *ts_q_snap);
    ts_q_snap_n = 0;
    if (ts_q_snap) {
        for (unsigned i = 0; i < reg_cap; i++) {
            // Live entries only: snapshot/pump cost must stay proportional to
            // visible labels, not the (8192-slot) registry history.
            if (!ts_reg[i].text || !ts_reg[i].layout || !LD32(ts_reg[i].layout + 0x18) ||
                LD64(ts_reg[i].layout) != ts_reg[i].vtable ||
                ts_is_digit_text(ts_reg[i].text, ts_reg[i].text_len)) continue;
            ts_q_snap[ts_q_snap_n++] = (TsSnap){ts_reg[i].layout, ts_reg[i].vtable, ts_reg[i].part_va, ts_reg[i].group,
                               ts_reg[i].part ? strdup(ts_reg[i].part) : NULL,
                               strdup(ts_reg[i].text), ts_reg[i].text_len,
                               ts_reg[i].from_struct, ts_reg[i].table_va, ts_reg[i].row,
                               ts_reg[i].partobj, ts_reg[i].partobj_vt, ts_reg[i].cap_owner, ts_reg[i].cap_gen,
                               ts_reg[i].cap_stamped, i};
        }
    }
    pthread_mutex_unlock(&ts_reg_lock);
    if (!ts_q_snap) ts_q_snap_n = 0;

    Cpu cpu = *game;
    cpu.sp = (cpu.sp - 0x400) & ~15ull;
    if (!ts_scratch_handle) ts_scratch_handle = (uintptr_t)hle_alloc(16);
    if (!ts_scratch_struct) ts_scratch_struct = (uintptr_t)hle_alloc(16);
    unsigned replayed = 0;
    atomic_store(&ts_replaying, true);
    {  // dialogue: replay through the controller (set + measure + resize)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned wn = ts_ctrl_count;
        TsCtrlReg *wsnap = malloc((wn ? wn : 1) * sizeof *wsnap);
        if (wsnap) {
            for (unsigned i = 0; i < wn; i++) {
                wsnap[i] = ts_ctrl_reg[i];
                wsnap[i].text = ts_ctrl_reg[i].text ? strdup(ts_ctrl_reg[i].text) : NULL;
            }
        }
        pthread_mutex_unlock(&ts_reg_lock);
        if (wsnap) {
            for (unsigned i = 0; i < wn; i++) {
                TsCtrlReg *e = &wsnap[i];
                if (LD64(e->widget) != e->vtable) continue;
                if (!LD64(e->widget + 8)) continue;  // window layout gone
                if (e->is_table) {
                    if (!e->table || memcmp((const void *)(uintptr_t)e->table, "BDAT", 4)) continue;
                    cpu.x[0] = e->widget;
                    cpu.x[1] = e->table;
                    cpu.x[2] = e->row;
                    cpu.x[3] = e->seg;
                    guest_call(&cpu, 0x7000295740ull);
                    ts_force_reveal_complete(&cpu, e->widget);
                    replayed++;
                    continue;
                }
                if (!e->text) continue;
                char *owned = NULL;
                const char *txt = e->text;
                uint32_t tlen = (uint32_t)strlen(e->text);
                if (on) {
                    uint32_t olen = 0;
                    owned = ts_translate_copy(e->text, strlen(e->text), &olen);
                    if (!owned) continue;
                    if (ts_is_undisp(owned, olen)) { free(owned); continue; }  // hidden in target language: leave the on-screen line as-is
                    txt = owned;
                    tlen = olen;
                }
                uint32_t len16 = ts_utf16_len(txt, tlen);  // controller length arg is in UTF-16 units
                uint64_t text_va = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, txt, tlen);
                free(owned);
                cpu.x[0] = e->widget;
                cpu.x[1] = text_va;
                cpu.x[2] = len16;
                cpu.x[3] = e->seg;
                guest_call(&cpu, 0x7000295740ull);
                ts_force_reveal_complete(&cpu, e->widget);
                replayed++;
            }
            for (unsigned i = 0; i < wn; i++) free(wsnap[i].text);
            free(wsnap);
        }
    }

    {  // NPC name tabs: replay through the name wrapper (set + measure + tab scale)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned nn = ts_name_count;
        TsNameReg *nsnap = malloc((nn ? nn : 1) * sizeof *nsnap);
        if (nsnap) {
            for (unsigned i = 0; i < nn; i++) {
                nsnap[i] = ts_name_reg[i];
                nsnap[i].text = ts_name_reg[i].text ? strdup(ts_name_reg[i].text) : NULL;
            }
        }
        pthread_mutex_unlock(&ts_reg_lock);
        if (nsnap) {
            for (unsigned i = 0; i < nn; i++) {
                TsNameReg *e = &nsnap[i];
                if (LD64(e->widget) != e->vtable) continue;
                if (LD64(e->widget + 8) != e->layout) continue;  // window layout gone or widget reused
                char *owned = NULL;
                uint64_t text_va = 0;
                if (e->text) {
                    uint32_t tlen = (uint32_t)strlen(e->text);
                    const char *txt = e->text;
                    if (on) {
                        owned = ts_translate_copy(e->text, tlen, &tlen);
                        if (!owned) owned = ts_may_substitute(e->text, strlen(e->text)) ? ts_substitute_dir(e->text, strlen(e->text), true) : NULL;
                        if (!owned) continue;  // no pair: the name stays in the boot language
                        if (ts_is_undisp(owned, strlen(owned))) { free(owned); continue; }  // hidden in target language: leave the on-screen name as-is
                        tlen = (uint32_t)strlen(owned);
                        txt = owned;
                    }
                    text_va = ts_guest_copy(&ts_scratch_text, &ts_scratch_text_cap, txt, tlen);
                }
                cpu.x[0] = e->widget;
                cpu.x[1] = text_va;  // 0 = guest default name
                guest_call(&cpu, 0x7000295370ull);
                free(owned);
                replayed++;
            }
            for (unsigned i = 0; i < nn; i++) free(nsnap[i].text);
            free(nsnap);
        }
    }

    {  // battle art name+description: replay through its wrapper (set + measure + center)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned an = ts_art_count;
        TsArtReg *asnap = malloc((an ? an : 1) * sizeof *asnap);
        if (asnap) memcpy(asnap, ts_art_reg, an * sizeof *asnap);
        pthread_mutex_unlock(&ts_reg_lock);
        if (asnap) {
            for (unsigned i = 0; i < an; i++) {
                TsArtReg *e = &asnap[i];
                if (LD64(e->obj) != e->vtable) continue;
                if (LD64(e->obj + 0x18) != e->part1 || LD64(e->obj + 0x20) != e->part2) continue;  // object reused for another purpose since capture
                ST16(e->obj + 0xf6c, 0xFFFFu);  // shown-art guard: force the wrapper to re-set
                cpu.x[0] = e->obj;
                cpu.x[1] = e->art_id;
                guest_call(&cpu, 0x70001e7ed0ull);
                replayed++;
            }
            free(asnap);
        }
    }

    {  // item-name boxes: replay through the name-box wrapper (set + measure + icon position)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned in_n = ts_itemname_count;
        TsItemNameReg *isnap = malloc((in_n ? in_n : 1) * sizeof *isnap);
        if (isnap) memcpy(isnap, ts_itemname_reg, in_n * sizeof *isnap);
        pthread_mutex_unlock(&ts_reg_lock);
        if (isnap) {
            for (unsigned i = 0; i < in_n; i++) {
                TsItemNameReg *e = &isnap[i];
                // Strong reuse validation: the wrapper dereferences obj-derived
                // pointers immediately (a stale entry after leaving the trade
                // screen faulted in f_7000579860 via a reused object).
                if (!e->f0 || LD64(e->obj) != e->f0) continue;          // layout ptr changed
                if (LD32(e->obj + 8) != e->ctr) continue;               // group changed
                if (!LD32(e->f0 + 0x18)) continue;                      // layout gone
                if (!e->part1 || !e->part2) continue;                   // parts never resolved at capture
                if (LD64(e->part1) != e->part1_vt || LD64(e->part2) != e->part2_vt) continue;
                if (ts_map_lookup_part(&cpu, e->f0, e->ctr, 0x70009bc898ull) != e->part1) continue;
                if (ts_map_lookup_part(&cpu, e->f0, e->ctr, 0x70009bc877ull) != e->part2) continue;
                uint64_t arg2_va = ts_guest_copy(&ts_scratch_itemname, &ts_scratch_itemname_cap,
                                                 (const char *)e->arg2_copy, sizeof e->arg2_copy - 1);
                cpu.x[0] = e->obj;
                cpu.x[1] = e->arg1;
                cpu.x[2] = arg2_va;
                // The wrapper sets the name from the arg2 copy's boot-text pointer and
                // then measures it to place the icon. Hooks must substitute during
                // this call (they normally stand down while replaying, which would
                // make it measure the boot text) - inner captures just re-store the
                // same canonical boot strings.
                atomic_store(&ts_replaying, false);
                guest_call(&cpu, 0x70002990a0ull);
                atomic_store(&ts_replaying, true);
                replayed++;
            }
            free(isnap);
        }
    }

    {  // map labels: replay through the label wrapper (set + measure + bubble scale/pos)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned mn = ts_maplabel_count;
        TsMapLabelReg *msnap = malloc((mn ? mn : 1) * sizeof *msnap);
        if (msnap) memcpy(msnap, ts_maplabel_reg, mn * sizeof *msnap);
        pthread_mutex_unlock(&ts_reg_lock);
        if (msnap) {
            for (unsigned i = 0; i < mn; i++) {
                TsMapLabelReg *e = &msnap[i];
                if (!e->widget_handle[0] || !e->part1 || !e->part2) continue;
                if (LD64(e->part1) != e->part1_vt || LD64(e->part2) != e->part2_vt) continue;  // part gone/reused
                uint32_t group = (uint32_t)e->widget_handle[1];
                if (ts_map_lookup_part(&cpu, e->widget_handle[0], group, 0x70009b1fb7ull) != e->part1) continue;
                if (ts_map_lookup_part(&cpu, e->widget_handle[0], group, 0x70009b1fccull) != e->part2) continue;
                uint64_t wh_va = ts_guest_copy(&ts_scratch_map, &ts_scratch_map_cap, (const char *)e->widget_handle, 16);
                uint64_t th_va = ts_guest_copy(&ts_scratch_pill, &ts_scratch_pill_cap, (const char *)e->text_handle, 16);
                cpu.x[0] = wh_va;
                cpu.x[1] = th_va;
                guest_call(&cpu, 0x70001dc720ull);
                replayed++;
            }
            free(msnap);
        }
    }

    {  // map tooltip/list: replay through its wrapper (sets + show anims)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned tn = ts_maptool_count;
        TsMapToolReg *tsnap = malloc((tn ? tn : 1) * sizeof *tsnap);
        if (tsnap) memcpy(tsnap, ts_maptool_reg, tn * sizeof *tsnap);
        pthread_mutex_unlock(&ts_reg_lock);
        if (tsnap) {
            for (unsigned i = 0; i < tn; i++) {
                TsMapToolReg *e = &tsnap[i];
                if (LD64(e->obj) != e->vtable) continue;
                if (LD64(e->obj + 8) != e->inner) continue;
                // The wrapper dereferences the inner object and the handle's layout:
                // a reused inner or dead layout reached a vcall through a null slot
                // (FATAL: no function at 0 via f_7000579860). Same plausibility
                // checks as ts_map_lookup_part, minus its guest-call lookup.
                if (LD64(e->inner) != e->inner_vt) continue;
                uint64_t layout = e->handle[1];
                if (layout < 0x7000000000ull || layout >= 0x8000000000ull) continue;
                uint64_t lvt = LD64(layout);
                if (lvt < 0x7000000000ull || lvt >= 0x7100000000ull) continue;
                uint32_t alive = LD32(layout + 0x18);
                if (!alive || alive == 0xFFFFFFFFu) continue;
                uint64_t sess = LD64(layout + 0x38);
                if (sess < 0x7000000000ull || sess >= 0x8000000000ull) continue;
                uint64_t h_va = ts_guest_copy(&ts_scratch_map, &ts_scratch_map_cap, (const char *)e->handle, 24);
                cpu.x[0] = e->obj;
                cpu.x[1] = h_va;
                cpu.x[2] = e->index;
                guest_call(&cpu, 0x70001de230ull);
                replayed++;
            }
            free(tsnap);
        }
    }

    {  // help bars: replay their layout routine (set + measure + cursor position)
        pthread_mutex_lock(&ts_reg_lock);
        unsigned hn = ts_help_count;
        TsHelpReg *hsnap = malloc((hn ? hn : 1) * sizeof *hsnap);
        if (hsnap) memcpy(hsnap, ts_help_reg, hn * sizeof *hsnap);
        pthread_mutex_unlock(&ts_reg_lock);
        if (hsnap) {
            for (unsigned i = 0; i < hn; i++) {
                TsHelpReg *e = &hsnap[i];
                if (LD64(e->obj) != e->vtable) continue;
                if (LD64(e->obj + 0x78) != e->first_item) continue;
                if (LD8(e->obj + 0x89) != e->count) continue;
                if (LD16(e->obj + 0x1b0) != e->key16) continue;
                if (LD8(e->obj + 0x1b2) != e->key8) continue;
                cpu.x[0] = e->obj;
                guest_call(&cpu, 0x70002660e0ull);
                replayed++;
            }
            free(hsnap);
        }
    }
    {  // sort/filter bars: replay their layout routine (entry measure + pill scale/position)
        // The routine also measures the bar's label parts, so first replay the
        // setter entries on the bar's own layout (labels + values) to swap those
        // texts before measuring; the queued stage replays them again later,
        // which is harmless. Running it in the pump instead left a few frames
        // of target text at boot pill sizes.
        pthread_mutex_lock(&ts_reg_lock);
        unsigned sb_n = ts_sortbar_count;
        TsSortBarReg *sbsnap = malloc((sb_n ? sb_n : 1) * sizeof *sbsnap);
        if (sbsnap) memcpy(sbsnap, ts_sortbar_reg, sb_n * sizeof *sbsnap);
        pthread_mutex_unlock(&ts_reg_lock);
        if (sbsnap) {
            for (unsigned i = 0; i < sb_n; i++) {
                TsSortBarReg *e = &sbsnap[i];
                if (LD64(e->obj + 0x12a8) != e->bar) continue;      // bar widget reinitialized/reused
                if (LD64(e->bar) != e->bar_vt) continue;            // bar object reused
                if (LD64(e->bar + 0x11f0) != e->layout) continue;   // bar layout changed since capture
                if (LD64(e->bar + 0x11e8) != e->count) continue;    // entry set changed since capture
                for (unsigned k = 0; k < ts_q_snap_n; k++) {
                    TsSnap *se = &ts_q_snap[k];
                    if (se->layout != e->layout) continue;
                    if (ts_q_setter_current(se)) ts_exec_setter(&cpu, se, on);
                }
                cpu.x[0] = e->obj;
                cpu.x[1] = e->arg1;
                // Inner sets must substitute so the routine measures the target
                // text (hooks stand down while replaying; see the item-name stage).
                atomic_store(&ts_replaying, false);
                guest_call(&cpu, 0x70002925d0ull);
                atomic_store(&ts_replaying, true);
                replayed++;
            }
            free(sbsnap);
        }
    }
    // Deferred stage 1 snapshot: shop compare pill tails.
    pthread_mutex_lock(&ts_reg_lock);
    ts_q_pill_n = ts_pill_count;
    ts_q_pill = malloc((ts_q_pill_n ? ts_q_pill_n : 1) * sizeof *ts_q_pill);
    if (ts_q_pill) memcpy(ts_q_pill, ts_pill_reg, ts_q_pill_n * sizeof *ts_q_pill);
    pthread_mutex_unlock(&ts_reg_lock);
    if (!ts_q_pill) ts_q_pill_n = 0;
    // Deferred stage 2 snapshot: final-sink (bb60) labels.
    pthread_mutex_lock(&ts_reg_lock);
    unsigned part_cap = ts_part_count;
    ts_q_part = malloc((part_cap ? part_cap : 1) * sizeof *ts_q_part);
    ts_q_part_n = 0;
    if (ts_q_part) {
        for (unsigned i = 0; i < part_cap; i++) {
            // Live entries only (see stage 0): dead/digit/no-arg slots would
            // fail exec validation anyway and only slow the pump spread.
            if (!ts_part_reg[i].text || !ts_part_reg[i].have_args || !ts_part_reg[i].partobj ||
                LD64(ts_part_reg[i].partobj) != ts_part_reg[i].vtable ||
                ts_is_digit_text(ts_part_reg[i].text, ts_part_reg[i].text_len)) continue;
            ts_q_part[ts_q_part_n] = ts_part_reg[i];
            ts_q_part[ts_q_part_n].text = strdup(ts_part_reg[i].text);
            ts_q_part[ts_q_part_n].reg_idx = i;
            ts_q_part_n++;
            if (ts_part_reg[i].has_be50 && ts_part_reg[i].sink == 0x700057bf20ull) {
                if (ts_q_be50parts_n == ts_q_be50parts_cap) {
                    unsigned ncap = ts_q_be50parts_cap ? ts_q_be50parts_cap * 2 : 16;
                    uint64_t *np = realloc(ts_q_be50parts, ncap * sizeof *np);
                    if (np) { ts_q_be50parts = np; ts_q_be50parts_cap = ncap; }
                }
                if (ts_q_be50parts_n < ts_q_be50parts_cap) ts_q_be50parts[ts_q_be50parts_n++] = ts_part_reg[i].partobj;
            }
        }
    }
    pthread_mutex_unlock(&ts_reg_lock);
    if (!ts_q_part) ts_q_part_n = 0;

    {  // Event-dialogue (be50-form) lines replay synchronously, like the
       // controller stage above: during cutscenes they are the visible text,
       // and waiting for the deferred stage-2 spread left seconds of
       // mixed-language frames (name swapped, body still in the boot language).
        unsigned kept = 0;
        for (unsigned i = 0; i < ts_q_part_n; i++) {
            TsPartReg *e = &ts_q_part[i];
            if (e->has_be50 && e->sink == 0x700057bf20ull && ts_q_part_current(e) && ts_exec_part(&cpu, e, on)) {
                replayed++;
                free(e->text);
                continue;  // consumed: drop from the deferred snapshot
            }
            if (kept != i) ts_q_part[kept] = *e;
            kept++;
        }
        ts_q_part_n = kept;
    }

    ts_q_on = on;
    ts_q_replayed_sync = replayed;
    ts_q_replayed = 0;
    ts_q_stage = 0;
    ts_q_idx = 0;
    ts_q_active = ts_q_snap_n || ts_q_pill_n || ts_q_part_n;
    atomic_store(&ts_replaying, false);
    if (ts_q_active)
        ts_replay_pump(game);
    else
        LOG("[textswap] replayed %u labels (%s)\n", replayed, on ? "swapped" : "restored");
}

// ---- public API -------------------------------------------------------------------------

void textswap_set_enabled(bool enabled) {
    if (!ts_is_active()) return;  // [XCDE] boot-disabled: the latch can never turn on
    atomic_store(&ts_on, enabled);
    g_settings.text_swap = enabled;
}

bool textswap_enabled(void) { return ts_is_active() && atomic_load(&ts_on); }

bool textswap_is_active(void) { return ts_is_active(); }

bool textswap_toggle(void) {
    if (!ts_is_active()) return false;  // [XCDE] boot-disabled: the toggle/hotkey is inert and the latch stays off
    bool on = !atomic_load(&ts_on);
    textswap_set_enabled(on);
    return on;
}

const char *textswap_target_name(void) {
    int target = ts_target_index();
    return target > 0 && target < N_LANGUAGES ? g_language_names[target] : settings_language_name();
}

const char *textswap_target_language(void) {
    int target = ts_target_index();
    return target > 0 && target < N_LANGUAGES ? g_language_codes[target] : "en-US";
}

void textswap_tick(Cpu *c, uint64_t frame) {
    (void)frame;
    static bool applied_on;
    static int applied_target = -1;
    if (!atomic_exchange(&ts_active_ready, true)) {
        atomic_store(&ts_active, g_settings.textswap);  // boot-time snapshot: settings changes apply at restart only
        if (g_settings.textswap) {
            LOG("[textswap] active: %s -> %s\n", ts_boot_folder(),
                ts_folder_for_code(g_language_codes[ts_target_index()]));
            pthread_t th; if (!pthread_create(&th, NULL, ts_map_thread, NULL)) pthread_detach(th);  // build the pair map in the background: the first F6 otherwise hitches ~100 ms
        }
    }
    if (!ts_is_active()) return;  // boot-disabled: exactly as if no textswap code existed
    bool on = atomic_load(&ts_on);
    int target = ts_target_index();
    if (on) ts_ensure_map(target);
    if (on == applied_on && target == applied_target) { ts_replay_pump(c); return; }  // continue any in-flight spread
    applied_on = on;
    applied_target = target;
    ts_replay(c, on);
}
