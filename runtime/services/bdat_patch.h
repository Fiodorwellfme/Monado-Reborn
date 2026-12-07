// [XCDE] BDAT delta patches: row-level edits to the game's .bdat tables, merged when the RomFS image is built at boot
// (runtime/services/romfs_virtual.c), so balance / difficulty / QoL mods that touch the same .bdat file stack instead
// of one replacing the other.
//
// A mod ships mods/<name>/bdat/<file>.json next to (or instead of) its romfs/ folder; the path below bdat/ names the
// table file: bdat/bdat_common.json -> romfs bdat/bdat_common.bdat, bdat/gb/bdat_common_ms.json -> bdat/gb/... .
//
//   { "_comment": "keys starting with _ are ignored",
//     "BTL_enelist": { "1234": { "lv": 50, "hp": 9000 },     <- table, row ID (as the game numbers rows), columns
//                      "1235": { "resist": [10, null, 30] },  <- array column: null keeps that element
//                      "3551": { "_from": 1234, "lv": 70 } }, <- a new row (right after the last one), copying 1234
//     "BTL_enelist_ms": { "12": { "name": "Lord Text" } } }   <- text
//
// Table and column names are case-sensitive, as the game spells them; "name#2" picks the second column of a repeated
// name (bdat_common JNL_PCrelatelist has two on_pain6). Numbers are checked against the column's type (u8/u16/u32/
// s8/s16/s32 range, f32). Text values and new rows rebuild the table (xbdat_rebuild): the file grows, nothing is
// removed. Mods apply in load order on top of whatever file won the romfs/ overlay; when two mods set the same cell,
// the later one wins and the log says so.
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
    size_t off;        // where the table starts in the file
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
    t->raw = h, t->limit = len - o, t->off = o;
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
    if (c->vt == XBDAT_VT_STR) return "a text column";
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

// ---- table rebuild: text values and new rows change a table's size ----
// Layout (checked over every table of the game's 618 .bdat files): header, names + member definitions (scrambled),
// name hash, rows (16-aligned), string block (at the next 16-byte boundary after the rows, scrambled, its length a
// multiple of 4, each string NUL-terminated and 2-aligned), then the next table at once. Every string pointer is
// table-relative and points into the table's own string block; rows share strings, so an edit appends a new string
// and re-points only its own cell.
typedef struct { uint8_t *p; size_t len, cap; bool oom; } XBuf;
static inline void xbuf_put(XBuf *b, const void *src, size_t n) {  // src NULL: n zero bytes
    if (b->oom || !n) return;
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap : 256;
        while (ncap < b->len + n) ncap *= 2;
        uint8_t *np = (uint8_t *)realloc(b->p, ncap);
        if (!np) { b->oom = true; return; }
        b->p = np, b->cap = ncap;
    }
    if (src) memcpy(b->p + b->len, src, n); else memset(b->p + b->len, 0, n);
    b->len += n;
}
static inline void xbdat_w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void xbdat_scramble(uint8_t *b, size_t start, size_t end, uint16_t key) {  // (xbdat_descramble's inverse)
    uint8_t k1 = (uint8_t)(((key >> 8) & 0xFF) ^ 0xFF), k2 = (uint8_t)((key & 0xFF) ^ 0xFF);
    for (size_t i = start; i + 1 < end; i += 2) {
        uint8_t c1 = b[i] ^ k1, c2 = b[i + 1] ^ k2;
        b[i] = c1, b[i + 1] = c2;
        k1 = (uint8_t)(k1 + c1), k2 = (uint8_t)(k2 + c2);
    }
}
// Appends a NUL-terminated string, padded to an even length (strings are 2-aligned). Returns its offset in b.
static inline size_t xbdat_put_string(XBuf *b, const char *s, size_t n) {
    size_t at = b->len;
    xbuf_put(b, s, n);
    xbuf_put(b, NULL, (n + 1) % 2 ? 2 : 1);
    return at;
}
typedef struct { int row, off; size_t rel; } XBdatText;  // row index, pointer's byte offset in the row, offset in extra

// Rebuilds table t of *file: `add` rows appended (from[k]: the row index to copy, -1: zeros with empty text), the
// strings in `extra` appended to the string block and pointed to by `texts`. *file is replaced (the old buffer freed).
// NULL on success, else why not (the file is left as it was).
static inline const char *xbdat_rebuild(uint8_t **file, size_t *len, const XBdatTable *t, int add, const int *from,
                                        const uint8_t *extra, size_t extra_len, const XBdatText *texts, int ntexts) {
    uint8_t *f = *file;
    const size_t o = t->off;
    size_t end = *len;
    const int n = xbdat_table_count(f, *len);
    for (int i = 0; i < n; i++) {
        size_t x = xbdat_u32(f + 8 + 4 * (size_t)i);
        if (x > o && x < end) end = x;
    }
    const uint8_t *h = f + o;
    const uint16_t flags = xbdat_u16(h + 4), key = xbdat_u16(h + 22);
    const uint32_t str_off = xbdat_u32(h + 24), str_len = xbdat_u32(h + 28);
    const size_t rows_end = (size_t)t->rows_off + (size_t)t->nrows * t->row_size;
    if (str_off < rows_end || (size_t)str_off + str_len > end - o || str_len % 4 || t->rows_off % 16) return "unexpected table layout";
    if ((long)t->nrows + add > 0xFFFF || (long)t->base_id + t->nrows + add - 1 > 0xFFFF) return "too many rows";
    int scols[64][2], nscols = 0;  // text columns: (byte offset, element count)
    for (int m = 0; m < t->nmem; m++) {
        size_t mo = (size_t)t->mem_off + 6u * (size_t)m;
        if (mo + 6 > t->meta_len) return "unexpected table layout";
        size_t info = xbdat_u16(t->meta + mo);
        if (info + 6 > t->meta_len) return "unexpected table layout";
        int kind = t->meta[info], vt = t->meta[info + 1], off = xbdat_u16(t->meta + info + 2);
        int cnt = kind == 2 ? xbdat_u16(t->meta + info + 4) : 1;
        if ((kind == 1 || kind == 2) && vt == XBDAT_VT_STR) {
            if (nscols == 64 || off + 4 * cnt > t->row_size) return "unexpected table layout";
            scols[nscols][0] = off, scols[nscols][1] = cnt, nscols++;
        }
    }
    XBuf strs = {0, 0, 0, false}, tb = {0, 0, 0, false};
    xbuf_put(&strs, h + str_off, str_len);
    if (strs.p && (flags & 2)) xbdat_descramble(strs.p, 0, str_len, key);
    xbuf_put(&strs, extra, extra_len);
    size_t empty_rel = 0;
    bool need_empty = false;
    for (int k = 0; k < add; k++) need_empty |= from[k] < 0;
    if (need_empty && nscols) empty_rel = xbdat_put_string(&strs, "", 0);
    while (strs.len % 4) xbuf_put(&strs, NULL, 1);
    const size_t total_rows = (size_t)t->nrows + (size_t)add;
    const size_t new_str_off = ((size_t)t->rows_off + total_rows * t->row_size + 15) & ~(size_t)15;
    if (new_str_off + strs.len > 0xFFFFFFFFu) { free(strs.p); return "table too large"; }
    const int64_t delta = (int64_t)new_str_off - (int64_t)str_off;
    xbuf_put(&tb, h, rows_end);  // header, names, hash, the old rows
    xbuf_put(&tb, NULL, new_str_off - rows_end);
    xbuf_put(&tb, strs.p, strs.len);
    free(strs.p);
    if (tb.oom) { free(tb.p); return "out of memory"; }
    uint8_t *rows = tb.p + t->rows_off;
    for (size_t r = 0; r < t->nrows; r++)  // the old rows' strings moved with the block
        for (int c = 0; c < nscols; c++)
            for (int e = 0; e < scols[c][1]; e++) {
                uint8_t *q = rows + r * t->row_size + scols[c][0] + 4 * e;
                uint32_t v = xbdat_u32(q);
                if (v >= str_off && v < str_off + str_len) xbdat_w32(q, (uint32_t)((int64_t)v + delta));
            }
    for (int k = 0; k < add; k++) {  // (in order: a new row may copy an earlier new one)
        uint8_t *q = rows + ((size_t)t->nrows + (size_t)k) * t->row_size;
        if (from[k] >= 0) { memcpy(q, rows + (size_t)from[k] * t->row_size, t->row_size); continue; }
        for (int c = 0; c < nscols; c++)
            for (int e = 0; e < scols[c][1]; e++) xbdat_w32(q + scols[c][0] + 4 * e, (uint32_t)(new_str_off + empty_rel));
    }
    for (int i = 0; i < ntexts; i++)
        xbdat_w32(rows + (size_t)texts[i].row * t->row_size + texts[i].off, (uint32_t)(new_str_off + str_len + texts[i].rel));
    if (flags & 2) xbdat_scramble(tb.p, new_str_off, tb.len, key);
    tb.p[16] = (uint8_t)total_rows, tb.p[17] = (uint8_t)(total_rows >> 8);
    xbdat_w32(tb.p + 24, (uint32_t)new_str_off), xbdat_w32(tb.p + 28, (uint32_t)(tb.len - new_str_off));
    // Splice the table in; the tables after it move (each table's length stays a multiple of 4: they stay 4-aligned).
    const size_t old_size = end - o, new_len = *len - old_size + tb.len;
    uint8_t *nf = (uint8_t *)malloc(new_len);
    if (!nf) { free(tb.p); return "out of memory"; }
    memcpy(nf, f, o);
    memcpy(nf + o, tb.p, tb.len);
    memcpy(nf + o + tb.len, f + end, *len - end);
    free(tb.p);
    for (int i = 0; i < n; i++) {
        size_t x = xbdat_u32(nf + 8 + 4 * (size_t)i);
        if (x > o) xbdat_w32(nf + 8 + 4 * (size_t)i, (uint32_t)(x + tb.len - old_size));
    }
    xbdat_w32(nf + 4, (uint32_t)new_len);
    free(f);
    *file = nf, *len = new_len;
    return NULL;
}

// ---- patch files ----
typedef void (*XBdatLog)(void *ud, const char *msg);
// Called for every cell a patch names (apply: after it was written). row = the row ID as written in the patch.
typedef void (*XBdatCellFn)(void *ud, const char *table, long row, const char *column);
typedef struct { int cells, errors, rows; } XBdatResult;  // rows: rows added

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
static inline bool xbdat_meta_key(const XJNode *n) { return n->key_len && n->key[0] == '_'; }  // ("_from", "_about")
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
static inline int xj_hex4(const char *s, const char *end) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        if (s + i >= end) return -1;
        char c = s[i];
        v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -100);
        if (v < 0) return -1;
    }
    return v;
}
// A JSON string's text as UTF-8 into out. NULL on success, else why not.
static inline const char *xj_unescape(const char *s, size_t n, XBuf *out) {
    const char *end = s + n;
    while (s < end) {
        if (*s != '\\') { xbuf_put(out, s++, 1); continue; }
        if (++s >= end) return "bad escape";
        char c = *s++;
        const char *simple = strchr("\"\\/bfnrt", c);
        if (c && simple) { static const char map[] = "\"\\/\b\f\n\r\t"; xbuf_put(out, &map[simple - "\"\\/bfnrt"], 1); continue; }
        if (c != 'u') return "bad escape";
        int u = xj_hex4(s, end);
        if (u < 0) return "bad \\u escape";
        s += 4;
        if (u >= 0xD800 && u < 0xDC00) {  // a surrogate pair
            int lo = s + 1 < end && s[0] == '\\' && s[1] == 'u' ? xj_hex4(s + 2, end) : -1;
            if (lo < 0xDC00 || lo > 0xDFFF) return "bad \\u surrogate pair";
            s += 6;
            u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
        } else if (u >= 0xDC00 && u < 0xE000) return "bad \\u surrogate pair";
        if (!u) return "text cannot contain \\u0000";
        uint8_t b[4];
        size_t bn;
        if (u < 0x80) b[0] = (uint8_t)u, bn = 1;
        else if (u < 0x800) b[0] = (uint8_t)(0xC0 | u >> 6), b[1] = (uint8_t)(0x80 | (u & 0x3F)), bn = 2;
        else if (u < 0x10000) b[0] = (uint8_t)(0xE0 | u >> 12), b[1] = (uint8_t)(0x80 | (u >> 6 & 0x3F)), b[2] = (uint8_t)(0x80 | (u & 0x3F)), bn = 3;
        else b[0] = (uint8_t)(0xF0 | u >> 18), b[1] = (uint8_t)(0x80 | (u >> 12 & 0x3F)), b[2] = (uint8_t)(0x80 | (u >> 6 & 0x3F)), b[3] = (uint8_t)(0x80 | (u & 0x3F)), bn = 4;
        xbuf_put(out, b, bn);
    }
    return out->oom ? "out of memory" : NULL;
}

// The cells a patch file names, without a .bdat (the conflict indicator). False: the file is not a valid patch.
static inline bool xbdat_patch_cells(const char *json, size_t len, XBdatCellFn cell, void *ud, XBdatLog log, void *log_ud) {
    XJson j;
    bool ok = xj_parse(&j, json, len) && j.nodes[0].type == XJ_OBJ;
    if (!ok) xbdat_logf(log, log_ud, NULL, "not a patch: %s", j.err[0] ? j.err : "the top level must be { \"table\": ... }");
    for (int ti = ok ? j.nodes[0].first : -1; ti >= 0; ti = j.nodes[ti].next) {
        const XJNode *tn = &j.nodes[ti];
        if (xbdat_meta_key(tn) || tn->type != XJ_OBJ) continue;
        char table[128];
        snprintf(table, sizeof table, "%.*s", (int)(tn->key_len < 127 ? tn->key_len : 127), tn->key);
        for (int ri = tn->first; ri >= 0; ri = j.nodes[ri].next) {
            long row;
            if (!xbdat_row_key(&j.nodes[ri], &row) || j.nodes[ri].type != XJ_OBJ) continue;
            for (int ci = j.nodes[ri].first; ci >= 0; ci = j.nodes[ci].next) {
                if (xbdat_meta_key(&j.nodes[ci])) continue;
                char col[128];
                snprintf(col, sizeof col, "%.*s", (int)(j.nodes[ci].key_len < 127 ? j.nodes[ci].key_len : 127), j.nodes[ci].key);
                if (cell) cell(ud, table, row, col);
            }
        }
    }
    xj_free(&j);
    return ok;
}

static inline int xbdat_find_row(const XJson *j, int table_node, long id) {  // the patch's row object for id, or -1
    for (int ri = j->nodes[table_node].first; ri >= 0; ri = j->nodes[ri].next) {
        long row;
        if (j->nodes[ri].type == XJ_OBJ && xbdat_row_key(&j->nodes[ri], &row) && row == id) return ri;
    }
    return -1;
}
static inline bool xbdat_open_named(uint8_t *bdat, size_t len, const char *name, size_t name_len, XBdatTable *t) {
    const int n = xbdat_table_count(bdat, len);
    for (int i = 0; i < n; i++) {
        if (!xbdat_table_open(bdat, len, i, t)) continue;
        const char *tn = xbdat_table_name(t);
        if (tn && xbdat_eq(name, name_len, tn)) return true;
        xbdat_table_free(t);
    }
    return false;
}
static inline void xbdat_cell_done(XBdatResult *res, XBdatCellFn cell, void *ud, const char *table, long row, const XJNode *cn) {
    res->cells++;
    if (!cell) return;
    char col[128];
    snprintf(col, sizeof col, "%.*s", (int)(cn->key_len < 127 ? cn->key_len : 127), cn->key);
    cell(ud, table, row, col);
}

// Applies one patch file to a .bdat file in memory. Numbers are written in place; text values and new rows rebuild
// their table, so *bdat may be replaced (the old buffer freed) and *len change.
//   new rows: the IDs right after the table's last row, in order (a gap stops them); each starts as zeros with empty
//   text, or as a copy of another row with "_from": <row ID> (that row as it was before this file's values).
static inline XBdatResult xbdat_apply(uint8_t **bdat, size_t *len, const char *json, size_t json_len, XBdatLog log, void *log_ud,
                                      XBdatCellFn cell, void *cell_ud) {
    XBdatResult res = {0, 0, 0};
    XJson j;
    if (!xj_parse(&j, json, json_len) || j.nodes[0].type != XJ_OBJ) {
        xbdat_logf(log, log_ud, &res, "not a patch: %s", j.err[0] ? j.err : "the top level must be { \"table\": ... }");
        xj_free(&j);
        return res;
    }
    for (int ti = j.nodes[0].first; ti >= 0; ti = j.nodes[ti].next) {
        const XJNode *tn = &j.nodes[ti];
        if (xbdat_meta_key(tn)) continue;  // ("_comment", "_about": notes for people)
        XBdatTable t;
        if (!xbdat_open_named(*bdat, *len, tn->key, tn->key_len, &t)) {
            xbdat_logf(log, log_ud, &res, "no table %.*s in this file (names are case-sensitive)", (int)tn->key_len, tn->key);
            continue;
        }
        char tname[128];
        snprintf(tname, sizeof tname, "%s", xbdat_table_name(&t));
        if (tn->type != XJ_OBJ) { xbdat_logf(log, log_ud, &res, "%s: expected { \"row ID\": { ... } }", tname); xbdat_table_free(&t); continue; }

        // 1. Structure: new rows (contiguous after the last) and text values, applied in one rebuild of the table.
        const long last = (long)t.base_id + t.nrows - 1;
        int add = 0;
        while (add < 0xFFFF && xbdat_find_row(&j, ti, last + 1 + add) >= 0) add++;
        int *from = add ? (int *)malloc(sizeof *from * (size_t)add) : NULL;
        if (add && !from) { xbdat_logf(log, log_ud, &res, "%s: out of memory", tname); xbdat_table_free(&t); continue; }
        XBuf extra = {0, 0, 0, false};
        XBdatText *texts = NULL;
        int ntexts = 0, ctexts = 0;
        for (int k = 0; k < add; k++) {
            from[k] = -1;
            const int ri = xbdat_find_row(&j, ti, last + 1 + k);
            for (int ci = j.nodes[ri].first; ci >= 0; ci = j.nodes[ci].next) {
                const XJNode *cn = &j.nodes[ci];
                if (!xbdat_eq(cn->key, cn->key_len, "_from")) continue;
                const double v = cn->num;
                if (cn->type != XJ_NUM || v != (double)(long)v || v < t.base_id || v > last + k)
                    xbdat_logf(log, log_ud, &res, "%s row %ld _from: not a row before it (rows %u..%ld)", tname, last + 1 + k, t.base_id, last + k);
                else from[k] = (int)((long)v - t.base_id);
            }
        }
        for (int ri = tn->first; ri >= 0; ri = j.nodes[ri].next) {
            const XJNode *rn = &j.nodes[ri];
            long row;
            if (rn->type != XJ_OBJ || !xbdat_row_key(rn, &row) || row < t.base_id || row > last + add) continue;
            for (int ci = rn->first; ci >= 0; ci = j.nodes[ci].next) {
                const XJNode *cn = &j.nodes[ci];
                XBdatColumn c;
                if (xbdat_eq(cn->key, cn->key_len, "_from") && row <= last)
                    xbdat_logf(log, log_ud, &res, "%s row %ld _from: only for new rows (after row %ld)", tname, row, last);
                if (xbdat_meta_key(cn) || !xbdat_column_find(&t, cn->key, cn->key_len, &c, NULL) || c.vt != XBDAT_VT_STR) continue;
                const char *why = c.kind != 1 ? "text arrays cannot be patched" : cn->type != XJ_STR ? "a text column: give \"text\"" : NULL;
                XBuf u = {0, 0, 0, false};
                if (!why) why = xj_unescape(cn->str, cn->str_len, &u);
                if (!why && (size_t)c.off + 4 > t.row_size) why = "column outside the row";
                if (why) { xbdat_logf(log, log_ud, &res, "%s row %ld %.*s: %s", tname, row, (int)cn->key_len, cn->key, why); free(u.p); continue; }
                if (ntexts == ctexts) {
                    XBdatText *nt = (XBdatText *)realloc(texts, sizeof *nt * (size_t)(ctexts = ctexts ? ctexts * 2 : 16));
                    if (!nt) { free(u.p); extra.oom = true; break; }
                    texts = nt;
                }
                texts[ntexts].row = (int)(row - t.base_id), texts[ntexts].off = c.off;
                texts[ntexts++].rel = xbdat_put_string(&extra, u.p ? (const char *)u.p : "", u.len);
                free(u.p);
            }
        }
        bool skip_table = false;  // (then t is closed)
        if (extra.oom) { xbdat_logf(log, log_ud, &res, "%s: out of memory", tname); xbdat_table_free(&t); skip_table = true; }
        else if (add || ntexts) {
            const char *why = xbdat_rebuild(bdat, len, &t, add, from, extra.p, extra.len, texts, ntexts);
            xbdat_table_free(&t);
            if (why) { xbdat_logf(log, log_ud, &res, "%s: cannot add rows / text: %s", tname, why); skip_table = true; }
            else if (!xbdat_open_named(*bdat, *len, tn->key, tn->key_len, &t)) {
                xbdat_logf(log, log_ud, &res, "%s: lost after the rebuild", tname);  // (cannot happen: same name, same index)
                skip_table = true;
            } else res.rows += add;
        }
        free(from);
        free(extra.p);
        if (!skip_table && ntexts) {  // (report the text cells now that they are in)
            for (int ri = tn->first; ri >= 0; ri = j.nodes[ri].next) {
                long row;
                if (j.nodes[ri].type != XJ_OBJ || !xbdat_row_key(&j.nodes[ri], &row) || row < t.base_id || row >= (long)t.base_id + t.nrows) continue;
                for (int ci = j.nodes[ri].first; ci >= 0; ci = j.nodes[ci].next) {
                    XBdatColumn c;
                    const XJNode *cn = &j.nodes[ci];
                    if (!xbdat_meta_key(cn) && cn->type == XJ_STR && xbdat_column_find(&t, cn->key, cn->key_len, &c, NULL) &&
                        c.vt == XBDAT_VT_STR && c.kind == 1)
                        xbdat_cell_done(&res, cell, cell_ud, tname, row, cn);
                }
            }
        }
        free(texts);
        if (skip_table) continue;

        // 2. Numbers, in place (the rows are final now).
        for (int ri = tn->first; ri >= 0; ri = j.nodes[ri].next) {
            const XJNode *rn = &j.nodes[ri];
            long row;
            if (!xbdat_row_key(rn, &row) || rn->type != XJ_OBJ) {
                xbdat_logf(log, log_ud, &res, "%s: \"%.*s\" is not a row ID with { \"column\": value }", tname, (int)rn->key_len, rn->key);
                continue;
            }
            if (row < t.base_id || row >= (long)t.base_id + t.nrows) {
                xbdat_logf(log, log_ud, &res, "%s: no row %ld (rows %u..%u; new rows continue from %u without gaps)", tname, row,
                           t.base_id, t.base_id + t.nrows - 1, t.base_id + t.nrows);
                continue;
            }
            for (int ci = rn->first; ci >= 0; ci = j.nodes[ci].next) {
                const XJNode *cn = &j.nodes[ci];
                if (xbdat_meta_key(cn)) continue;
                XBdatColumn c;
                const char *hint;
                if (!xbdat_column_find(&t, cn->key, cn->key_len, &c, &hint)) {
                    xbdat_logf(log, log_ud, &res, "%s row %ld: no column %.*s%s%s%s", tname, row, (int)cn->key_len, cn->key,
                               hint ? " (names are case-sensitive: " : "", hint ? hint : "", hint ? "?)" : "");
                    continue;
                }
                if (c.vt == XBDAT_VT_STR) continue;  // (done in 1.)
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
                } else why = c.kind == 2 ? "an array column: give [ ... ]" : "expected a number";
                if (why) { xbdat_logf(log, log_ud, &res, "%s row %ld %.*s: %s", tname, row, (int)cn->key_len, cn->key, why); continue; }
                xbdat_cell_done(&res, cell, cell_ud, tname, row, cn);
            }
        }
        xbdat_table_free(&t);
    }
    xj_free(&j);
    return res;
}
