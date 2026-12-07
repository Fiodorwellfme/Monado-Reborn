// [XCDE] BDAT delta patches: row-level edits to the game's .bdat tables, merged when the RomFS image is built at boot
// (runtime/services/romfs_virtual.c), so balance / difficulty / QoL mods that touch the same .bdat file stack instead
// of one replacing the other.
//
// A mod ships mods/<name>/bdat/<file>.json next to (or instead of) its romfs/ folder; the path below bdat/ names the
// table file: bdat/bdat_common.json -> romfs bdat/bdat_common.bdat, bdat/gb/bdat_common_ms.json -> bdat/gb/... .
//
//   { "_comment": "keys starting with _ are ignored",
//     "BTL_enelist": { "1234": { "lv": 50, "hp": 9000 },     <- table, row ID (as the game numbers rows), columns
//                      "1235": { "resist": [10, null, 30] } } } <- array column: null keeps that element
//
// Table and column names are case-sensitive, as the game spells them; "name#2" picks the second column of a repeated
// name (bdat_common JNL_PCrelatelist has two on_pain6). Numbers only for now (u8/u16/u32/s8/s16/s32 checked against the column's range, f32); text columns are refused,
// since changing a string means rebuilding the table's string block. Mods apply in load order on top of whatever
// file won the romfs/ overlay; when two mods set the same cell, the later one wins and the log says so.
//
// Header-only and C / C++ compatible: the runtime applies patches, and the launcher's / F1 menu's conflict indicator
// (runtime/ui/mod_conflicts.h) lists the cells two mods both set. Table layout as tools/tours/bdat1.py reads it.
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- minimal JSON (objects, arrays, numbers, true/false/null, strings without escapes in keys) ----
enum { XJ_NULL, XJ_BOOL, XJ_NUM, XJ_STR, XJ_ARR, XJ_OBJ };
typedef struct {
    int type;
    double num;
    const char *key, *str;  // (slices of the parser's copy of the text; key: in an object)
    size_t key_len, str_len;
    int first, next;        // first child / next sibling (node indices, -1: none)
} XJNode;
typedef struct {
    char *text;  // NUL-terminated copy
    const char *p;
    XJNode *nodes;
    int n, cap;
    char err[128];
} XJson;

static inline void xj_free(XJson *j) { free(j->text); free(j->nodes); memset(j, 0, sizeof *j); }
static inline int xj_new(XJson *j, int type) {
    if (j->n == j->cap) {
        int ncap = j->cap ? j->cap * 2 : 64;
        XJNode *nn = (XJNode *)realloc(j->nodes, sizeof *nn * (size_t)ncap);
        if (!nn) return -1;
        j->nodes = nn, j->cap = ncap;
    }
    XJNode *x = &j->nodes[j->n];
    memset(x, 0, sizeof *x);
    x->type = type, x->first = x->next = -1;
    return j->n++;
}
static inline void xj_ws(XJson *j) {
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n') j->p++;
}
static inline int xj_fail(XJson *j, const char *what) {
    if (!j->err[0]) {
        int line = 1;
        for (const char *c = j->text; c < j->p; c++) line += *c == '\n';
        snprintf(j->err, sizeof j->err, "%s (line %d)", what, line);
    }
    return -1;
}
// A string's raw contents (escapes kept as written). Returns false on an unterminated string.
static inline bool xj_string(XJson *j, const char **s, size_t *len, bool *escaped) {
    const char *b = ++j->p;
    *escaped = false;
    while (*j->p && *j->p != '"') {
        if (*j->p == '\\') { *escaped = true; if (!*++j->p) break; }
        j->p++;
    }
    if (*j->p != '"') return false;
    *s = b, *len = (size_t)(j->p - b);
    j->p++;
    return true;
}
static inline bool xj_number(XJson *j, double *out) {  // (by hand: strtod follows the C locale's decimal point)
    const char *p = j->p;
    double sign = 1, v = 0;
    if (*p == '-') sign = -1, p++;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    if (*p == '.') {
        double scale = 0.1;
        p++;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') v += (*p++ - '0') * scale, scale *= 0.1;
    }
    if (*p == 'e' || *p == 'E') {
        int es = 1, e = 0;
        p++;
        if (*p == '+' || *p == '-') es = *p++ == '-' ? -1 : 1;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') { if (e < 400) e = e * 10 + (*p - '0'); p++; }
        while (e-- > 0) v = es > 0 ? v * 10 : v / 10;
    }
    *out = sign * v;
    j->p = p;
    return true;
}
static inline int xj_value(XJson *j, int depth) {
    xj_ws(j);
    if (depth > 64) return xj_fail(j, "nested too deep");
    char c = *j->p;
    if (c == '{' || c == '[') {
        const bool obj = c == '{';
        int me = xj_new(j, obj ? XJ_OBJ : XJ_ARR), last = -1;
        if (me < 0) return xj_fail(j, "out of memory");
        j->p++;
        xj_ws(j);
        if (*j->p == (obj ? '}' : ']')) { j->p++; return me; }
        for (;;) {
            const char *key = NULL;
            size_t key_len = 0;
            if (obj) {
                bool esc;
                xj_ws(j);
                if (*j->p != '"' || !xj_string(j, &key, &key_len, &esc)) return xj_fail(j, "expected a \"key\"");
                if (esc) return xj_fail(j, "escapes in keys are not supported");
                xj_ws(j);
                if (*j->p++ != ':') return xj_fail(j, "expected ':'");
            }
            int child = xj_value(j, depth + 1);
            if (child < 0) return -1;
            j->nodes[child].key = key, j->nodes[child].key_len = key_len;
            if (last < 0) j->nodes[me].first = child; else j->nodes[last].next = child;
            last = child;
            xj_ws(j);
            if (*j->p == ',') { j->p++; continue; }
            if (*j->p == (obj ? '}' : ']')) { j->p++; return me; }
            return xj_fail(j, obj ? "expected ',' or '}'" : "expected ',' or ']'");
        }
    }
    if (c == '"') {
        int me = xj_new(j, XJ_STR);
        bool esc;
        if (me < 0) return xj_fail(j, "out of memory");
        if (!xj_string(j, &j->nodes[me].str, &j->nodes[me].str_len, &esc)) return xj_fail(j, "unterminated string");
        return me;
    }
    if (!strncmp(j->p, "true", 4) || !strncmp(j->p, "false", 5) || !strncmp(j->p, "null", 4)) {
        int me = xj_new(j, c == 'n' ? XJ_NULL : XJ_BOOL);
        if (me < 0) return xj_fail(j, "out of memory");
        j->nodes[me].num = c == 't';
        j->p += c == 'f' ? 5 : 4;
        return me;
    }
    int me = xj_new(j, XJ_NUM);
    if (me < 0) return xj_fail(j, "out of memory");
    if (!xj_number(j, &j->nodes[me].num)) return xj_fail(j, "expected a value");
    return me;
}
// Parses text[0..len). Root is node 0. False: j->err says why (j still needs xj_free).
static inline bool xj_parse(XJson *j, const char *text, size_t len) {
    memset(j, 0, sizeof *j);
    j->text = (char *)malloc(len + 1);
    if (!j->text) { snprintf(j->err, sizeof j->err, "out of memory"); return false; }
    memcpy(j->text, text, len);
    j->text[len] = 0;
    j->p = j->text;
    if (len >= 3 && !memcmp(j->p, "\xEF\xBB\xBF", 3)) j->p += 3;  // (a UTF-8 BOM from Windows editors)
    if (xj_value(j, 0) < 0) return false;
    xj_ws(j);
    if (*j->p) { xj_fail(j, "text after the end"); return false; }
    return true;
}

// ---- BDAT tables (Xenoblade 1 / DE layout, little-endian) ----
enum { XBDAT_VT_U8 = 1, XBDAT_VT_U16 = 2, XBDAT_VT_U32 = 3, XBDAT_VT_S8 = 4, XBDAT_VT_S16 = 5, XBDAT_VT_S32 = 6,
       XBDAT_VT_STR = 7, XBDAT_VT_F32 = 8 };
typedef struct {
    uint8_t *raw;      // the table in the file (rows are written here)
    uint8_t *meta;     // header + names / member block, descrambled (column definitions are read here)
    size_t limit;      // bytes from the table start to the end of the file
    size_t meta_len;
    uint16_t row_size, rows_off, nrows, base_id, mem_off, nmem, names_off;
} XBdatTable;
typedef struct { int kind, vt, off, count; } XBdatColumn;

static inline uint16_t xbdat_u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t xbdat_u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void xbdat_descramble(uint8_t *b, size_t start, size_t end, uint16_t key) {
    uint8_t k1 = (uint8_t)(((key >> 8) & 0xFF) ^ 0xFF), k2 = (uint8_t)((key & 0xFF) ^ 0xFF);
    for (size_t i = start; i + 1 < end; i += 2) {
        uint8_t b1 = b[i], b2 = b[i + 1];
        b[i] = b1 ^ k1, b[i + 1] = b2 ^ k2;
        k1 = (uint8_t)(k1 + b1), k2 = (uint8_t)(k2 + b2);
    }
}
static inline int xbdat_ci_eq(const char *a, size_t an, const char *b) {
    size_t i = 0;
    for (; i < an && b[i]; i++) {
        char x = a[i] >= 'A' && a[i] <= 'Z' ? (char)(a[i] + 32) : a[i], y = b[i] >= 'A' && b[i] <= 'Z' ? (char)(b[i] + 32) : b[i];
        if (x != y) return 0;
    }
    return i == an && !b[i];
}
// A NUL-terminated name at off in the descrambled block, or NULL when it runs off the block.
static inline const char *xbdat_name(const XBdatTable *t, size_t off) {
    if (off >= t->meta_len || !memchr(t->meta + off, 0, t->meta_len - off)) return NULL;
    return (const char *)t->meta + off;
}
static inline void xbdat_table_free(XBdatTable *t) { free(t->meta); t->meta = NULL; }

static inline int xbdat_table_count(const uint8_t *f, size_t len) {
    if (len < 8) return 0;
    uint32_t n = xbdat_u32(f);
    return n > (len - 8) / 4 ? 0 : (int)n;
}
// Opens table i of the file. False: not a table this code understands (the caller reports it).
static inline bool xbdat_table_open(uint8_t *f, size_t len, int i, XBdatTable *t) {
    memset(t, 0, sizeof *t);
    if (i < 0 || i >= xbdat_table_count(f, len)) return false;
    size_t o = xbdat_u32(f + 8 + 4 * (size_t)i);
    if (o + 0x24 > len || memcmp(f + o, "BDAT", 4)) return false;
    uint8_t *h = f + o;
    uint16_t flags = xbdat_u16(h + 4), names_off = xbdat_u16(h + 6), hash_off = xbdat_u16(h + 10), key = xbdat_u16(h + 22);
    t->raw = h, t->limit = len - o;
    t->row_size = xbdat_u16(h + 8), t->rows_off = xbdat_u16(h + 14), t->nrows = xbdat_u16(h + 16);
    t->base_id = xbdat_u16(h + 18), t->mem_off = xbdat_u16(h + 32), t->nmem = xbdat_u16(h + 34), t->names_off = names_off;
    uint32_t str_off = xbdat_u32(h + 24), str_len = xbdat_u32(h + 28);
    // The block holding header, names and member definitions ends where the rows (or the name hash) start.
    size_t meta_end = hash_off > t->rows_off ? hash_off : t->rows_off;
    if (meta_end > t->limit || names_off > meta_end || (size_t)t->rows_off + (size_t)t->nrows * t->row_size > t->limit) return false;
    // Rows must lie outside the scrambled ranges, or writing plain values there would corrupt them.
    size_t rs = t->rows_off, re = rs + (size_t)t->nrows * t->row_size;
    if ((flags & 2) && ((rs < hash_off && names_off < re) || (str_len && rs < (size_t)str_off + str_len && str_off < re))) return false;
    t->meta = (uint8_t *)malloc(meta_end ? meta_end : 1);
    if (!t->meta) return false;
    memcpy(t->meta, h, meta_end);
    t->meta_len = meta_end;
    if (flags & 2) xbdat_descramble(t->meta, names_off, hash_off < meta_end ? hash_off : meta_end, key);
    return true;
}
static inline const char *xbdat_table_name(const XBdatTable *t) { return xbdat_name(t, t->names_off); }
static inline int xbdat_eq(const char *a, size_t an, const char *b) { return !strncmp(a, b, an) && !b[an]; }
// Column by its exact name (names can differ only by case: MNU_InputPad has pad_select and pad_SELECT). "name#2" is
// the second column of that name (JNL_PCrelatelist has two on_pain6; no game name contains '#'). When there is no
// exact match, *hint (if given) gets a column whose name matches without case, for the error message.
static inline bool xbdat_column_find(const XBdatTable *t, const char *name, size_t name_len, XBdatColumn *c, const char **hint) {
    if (hint) *hint = NULL;
    int nth = 1;
    for (size_t i = name_len; i-- > 0;) {
        if (name[i] == '#' && i + 1 < name_len && i + 4 >= name_len) {
            int v = 0;
            size_t k = i + 1;
            while (k < name_len && name[k] >= '0' && name[k] <= '9') v = v * 10 + (name[k++] - '0');
            if (k == name_len && v >= 1) nth = v, name_len = i;
            break;
        }
        if (name[i] < '0' || name[i] > '9') break;
    }
    for (int m = 0; m < t->nmem; m++) {
        size_t mo = (size_t)t->mem_off + 6u * (size_t)m;
        if (mo + 6 > t->meta_len) return false;
        size_t info = xbdat_u16(t->meta + mo), nameo = xbdat_u16(t->meta + mo + 4);
        const char *n = xbdat_name(t, nameo);
        if (n && hint && !*hint && xbdat_ci_eq(name, name_len, n)) *hint = n;
        if (!n || !xbdat_eq(name, name_len, n) || --nth > 0) continue;
        if (info + 6 > t->meta_len) return false;
        c->kind = t->meta[info], c->vt = t->meta[info + 1], c->off = xbdat_u16(t->meta + info + 2);
        c->count = c->kind == 2 ? xbdat_u16(t->meta + info + 4) : 1;
        return c->kind == 1 || c->kind == 2;  // (kind 3: a flag bit of another column - not patchable yet)
    }
    return false;
}
static inline int xbdat_vt_size(int vt) {
    switch (vt) {
    case XBDAT_VT_U8: case XBDAT_VT_S8: return 1;
    case XBDAT_VT_U16: case XBDAT_VT_S16: return 2;
    case XBDAT_VT_U32: case XBDAT_VT_S32: case XBDAT_VT_F32: case XBDAT_VT_STR: return 4;
    default: return 0;
    }
}
// Writes v into element k of column c of row index r (write false: only checks). NULL on success, else why not.
static inline const char *xbdat_cell_set(XBdatTable *t, int r, const XBdatColumn *c, int k, double v, bool write) {
    const int sz = xbdat_vt_size(c->vt);
    if (c->vt == XBDAT_VT_STR) return "text columns cannot be patched yet";
    if (!sz) return "unknown column type";
    if (k < 0 || k >= c->count || (size_t)c->off + (size_t)c->count * sz > t->row_size) return "column outside the row";
    size_t at = (size_t)t->rows_off + (size_t)r * t->row_size + (size_t)c->off + (size_t)k * sz;
    if (at + (size_t)sz > t->limit) return "row outside the file";
    uint8_t *p = t->raw + at;
    if (c->vt == XBDAT_VT_F32) {
        float f = (float)v;
        if (write) memcpy(p, &f, 4);  // (little-endian host: x86-64 / arm64)
        return NULL;
    }
    if (v != (double)(int64_t)v) return "not a whole number";
    int64_t i = (int64_t)v, lo = 0, hi = 0;
    switch (c->vt) {
    case XBDAT_VT_U8: hi = 0xFF; break;
    case XBDAT_VT_U16: hi = 0xFFFF; break;
    case XBDAT_VT_U32: hi = 0xFFFFFFFFll; break;
    case XBDAT_VT_S8: lo = -0x80, hi = 0x7F; break;
    case XBDAT_VT_S16: lo = -0x8000, hi = 0x7FFF; break;
    default: lo = -0x80000000ll, hi = 0x7FFFFFFF; break;
    }
    if (i < lo || i > hi) return "out of the column's range";
    uint32_t u = (uint32_t)i;
    for (int b = 0; write && b < sz; b++) p[b] = (uint8_t)(u >> (8 * b));
    return NULL;
}

// ---- patch files ----
typedef void (*XBdatLog)(void *ud, const char *msg);
// Called for every cell a patch names (apply: after it was written). row = the row ID as written in the patch.
typedef void (*XBdatCellFn)(void *ud, const char *table, long row, const char *column);
typedef struct { int cells, errors; } XBdatResult;

static inline bool xbdat_row_key(const XJNode *n, long *row) {
    if (!n->key_len || n->key_len > 9) return false;
    long v = 0;
    for (size_t i = 0; i < n->key_len; i++) {
        if (n->key[i] < '0' || n->key[i] > '9') return false;
        v = v * 10 + (n->key[i] - '0');
    }
    *row = v;
    return true;
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static inline void xbdat_logf(XBdatLog log, void *ud, XBdatResult *res, const char *fmt, ...) {
    char msg[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (res) res->errors++;
    if (log) log(ud, msg);
}

// The cells a patch file names, without a .bdat (the conflict indicator). False: the file is not a valid patch.
static inline bool xbdat_patch_cells(const char *json, size_t len, XBdatCellFn cell, void *ud, XBdatLog log, void *log_ud) {
    XJson j;
    bool ok = xj_parse(&j, json, len) && j.nodes[0].type == XJ_OBJ;
    if (!ok) xbdat_logf(log, log_ud, NULL, "not a patch: %s", j.err[0] ? j.err : "the top level must be { \"table\": ... }");
    for (int ti = ok ? j.nodes[0].first : -1; ti >= 0; ti = j.nodes[ti].next) {
        const XJNode *tn = &j.nodes[ti];
        if (tn->key_len && tn->key[0] == '_') continue;
        if (tn->type != XJ_OBJ) continue;
        char table[128];
        snprintf(table, sizeof table, "%.*s", (int)(tn->key_len < 127 ? tn->key_len : 127), tn->key);
        for (int ri = tn->first; ri >= 0; ri = j.nodes[ri].next) {
            long row;
            if (!xbdat_row_key(&j.nodes[ri], &row) || j.nodes[ri].type != XJ_OBJ) continue;
            for (int ci = j.nodes[ri].first; ci >= 0; ci = j.nodes[ci].next) {
                char col[128];
                snprintf(col, sizeof col, "%.*s", (int)(j.nodes[ci].key_len < 127 ? j.nodes[ci].key_len : 127), j.nodes[ci].key);
                if (cell) cell(ud, table, row, col);
            }
        }
    }
    xj_free(&j);
    return ok;
}

// Applies one patch file to a .bdat file in memory (same size: numbers are written in place).
static inline XBdatResult xbdat_apply(uint8_t *bdat, size_t len, const char *json, size_t json_len, XBdatLog log, void *log_ud,
                                      XBdatCellFn cell, void *cell_ud) {
    XBdatResult res = {0, 0};
    XJson j;
    if (!xj_parse(&j, json, json_len) || j.nodes[0].type != XJ_OBJ) {
        xbdat_logf(log, log_ud, &res, "not a patch: %s", j.err[0] ? j.err : "the top level must be { \"table\": ... }");
        xj_free(&j);
        return res;
    }
    const int ntables = xbdat_table_count(bdat, len);
    for (int ti = j.nodes[0].first; ti >= 0; ti = j.nodes[ti].next) {
        const XJNode *tn = &j.nodes[ti];
        if (tn->key_len && tn->key[0] == '_') continue;  // ("_comment", "_about": notes for people)
        XBdatTable t;
        bool found = false;
        for (int i = 0; i < ntables && !found; i++) {
            if (!xbdat_table_open(bdat, len, i, &t)) continue;
            const char *name = xbdat_table_name(&t);
            found = name && xbdat_eq(tn->key, tn->key_len, name);
            if (!found) xbdat_table_free(&t);
        }
        if (!found) {
            xbdat_logf(log, log_ud, &res, "no table %.*s in this file (names are case-sensitive)", (int)tn->key_len, tn->key);
            continue;
        }
        const char *tname = xbdat_table_name(&t);
        if (tn->type != XJ_OBJ) { xbdat_logf(log, log_ud, &res, "%s: expected { \"row ID\": { ... } }", tname); xbdat_table_free(&t); continue; }
        for (int ri = tn->first; ri >= 0; ri = j.nodes[ri].next) {
            const XJNode *rn = &j.nodes[ri];
            long row;
            if (!xbdat_row_key(rn, &row) || rn->type != XJ_OBJ) {
                xbdat_logf(log, log_ud, &res, "%s: \"%.*s\" is not a row ID with { \"column\": value }", tname, (int)rn->key_len, rn->key);
                continue;
            }
            if (row < t.base_id || row >= (long)t.base_id + t.nrows) {
                xbdat_logf(log, log_ud, &res, "%s: no row %ld (rows %u..%u)", tname, row, t.base_id, t.base_id + t.nrows - 1);
                continue;
            }
            for (int ci = rn->first; ci >= 0; ci = j.nodes[ci].next) {
                const XJNode *cn = &j.nodes[ci];
                XBdatColumn c;
                const char *hint;
                if (!xbdat_column_find(&t, cn->key, cn->key_len, &c, &hint)) {
                    xbdat_logf(log, log_ud, &res, "%s row %ld: no column %.*s%s%s%s", tname, row, (int)cn->key_len, cn->key,
                               hint ? " (names are case-sensitive: " : "", hint ? hint : "", hint ? "?)" : "");
                    continue;
                }
                const char *why = NULL;
                const int r = (int)(row - t.base_id);
                if (cn->type == XJ_NUM && c.kind == 1) why = xbdat_cell_set(&t, r, &c, 0, cn->num, true);
                else if (cn->type == XJ_ARR && c.kind == 2) {
                    for (int pass = 0; pass < 2 && !why; pass++) {  // (check every element first: all or nothing)
                        int k = 0;
                        for (int ei = cn->first; ei >= 0 && !why; ei = j.nodes[ei].next, k++) {
                            if (k >= c.count) why = "more elements than the column has";
                            else if (j.nodes[ei].type == XJ_NUM) why = xbdat_cell_set(&t, r, &c, k, j.nodes[ei].num, pass == 1);
                            else if (j.nodes[ei].type != XJ_NULL) why = "array elements must be numbers or null";
                        }
                    }
                } else why = c.kind == 2 ? "an array column: give [ ... ]" : c.vt == XBDAT_VT_STR ? "text columns cannot be patched yet"
                                                                                                  : "expected a number";
                if (why) { xbdat_logf(log, log_ud, &res, "%s row %ld %.*s: %s", tname, row, (int)cn->key_len, cn->key, why); continue; }
                res.cells++;
                if (cell) {
                    char col[128];
                    snprintf(col, sizeof col, "%.*s", (int)(cn->key_len < 127 ? cn->key_len : 127), cn->key);
                    cell(cell_ud, tname, row, col);
                }
            }
        }
        xbdat_table_free(&t);
    }
    xj_free(&j);
    return res;
}
