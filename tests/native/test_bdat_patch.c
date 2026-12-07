// [XCDE] runtime/services/bdat_patch.h: BDAT delta patches (JSON row edits merged into .bdat files at boot).
// A synthetic file in the game's layout (two tables; names / members and strings scrambled, rows 16-aligned, the
// string block at the next 16-byte boundary), as tools/tours/bdat1.py reads it.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "services/bdat_patch.h"

enum { NAMES = 0x24, ROW_SIZE = 24, NROWS = 3, BASE_ID = 5, KEY = 0x9b12 };
static uint8_t *g_file;
static size_t g_len;

static void w16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

typedef struct { const char *name; int kind, vt, off, count; } Col;
// One table at t: cols, nrows rows of row_size from fill(), texts[] in its string block. Returns its size.
static size_t table(uint8_t *t, const char *name, const Col *cols, int ncols, int row_size, int nrows, int base_id,
                    const char *const *texts, int ntexts, void (*fill)(uint8_t *row, int r, const uint32_t *text_at),
                    bool scrambled) {
    size_t p = NAMES;
    memcpy(t + p, name, strlen(name) + 1), p += strlen(name) + 1;
    const size_t mem_off = p;
    p += 6 * (size_t)ncols;
    for (int i = 0; i < ncols; i++) {
        size_t info = p;
        t[p] = (uint8_t)cols[i].kind, t[p + 1] = (uint8_t)cols[i].vt, w16(t + p + 2, (unsigned)cols[i].off);
        if (cols[i].kind == 2) w16(t + p + 4, (unsigned)cols[i].count), p += 2;
        p += 4;
        size_t nameo = p;
        memcpy(t + p, cols[i].name, strlen(cols[i].name) + 1), p += strlen(cols[i].name) + 1;
        w16(t + mem_off + 6 * i, (unsigned)info), w16(t + mem_off + 6 * i + 2, 0), w16(t + mem_off + 6 * i + 4, (unsigned)nameo);
    }
    p = (p + 1) & ~(size_t)1;
    const size_t hash_off = p;
    p += 2 * 4;  // (an empty name hash)
    p = (p + 15) & ~(size_t)15;
    const size_t rows_off = p;
    p += (size_t)nrows * row_size;
    p = (p + 15) & ~(size_t)15;
    const size_t str_off = p;
    uint32_t text_at[8];
    for (int i = 0; i < ntexts; i++) {
        text_at[i] = (uint32_t)p;
        memcpy(t + p, texts[i], strlen(texts[i]) + 1), p += strlen(texts[i]) + 1;
        p = (p + 1) & ~(size_t)1;
    }
    p = (p + 3) & ~(size_t)3;
    for (int r = 0; r < nrows; r++) fill(t + rows_off + (size_t)r * row_size, r, text_at);
    memcpy(t, "BDAT", 4);
    w16(t + 4, scrambled ? 2 : 0), w16(t + 6, NAMES), w16(t + 8, (unsigned)row_size), w16(t + 10, (unsigned)hash_off);
    w16(t + 12, 4), w16(t + 14, (unsigned)rows_off), w16(t + 16, (unsigned)nrows), w16(t + 18, (unsigned)base_id);
    w16(t + 20, 2), w16(t + 22, KEY), w32(t + 24, (uint32_t)str_off), w32(t + 28, (uint32_t)(p - str_off));
    w16(t + 32, (unsigned)mem_off), w16(t + 34, (unsigned)ncols);
    if (scrambled) xbdat_scramble(t, NAMES, hash_off, KEY), xbdat_scramble(t, str_off, p, KEY);
    return p;
}
// TestTable: lv u8 @0, Hp s16 @2, hp u32 @4, rate f32 @8, arr u16[3] @12, name str @20; rows 5..7, names alpha / beta
// / alpha (rows 5 and 7 share one string). Second: v u16 @0, s str @4; rows 1..2, texts x / y.
static void fill1(uint8_t *row, int r, const uint32_t *text_at) {
    row[0] = (uint8_t)(10 + r), w16(row + 2, 100), w32(row + 4, 1000u + (uint32_t)r);
    float f = 1.5f;
    memcpy(row + 8, &f, 4);
    w16(row + 12, 1), w16(row + 14, 2), w16(row + 16, 3);
    w32(row + 20, text_at[r == 1 ? 1 : 0]);
}
static void fill2(uint8_t *row, int r, const uint32_t *text_at) { w16(row, 500u + (unsigned)r), w32(row + 4, text_at[r]); }
static void build(bool scrambled) {
    static const Col c1[] = {{"lv", 1, XBDAT_VT_U8, 0, 1}, {"Hp", 1, XBDAT_VT_S16, 2, 1}, {"hp", 1, XBDAT_VT_U32, 4, 1},
                             {"rate", 1, XBDAT_VT_F32, 8, 1}, {"arr", 2, XBDAT_VT_U16, 12, 3}, {"name", 1, XBDAT_VT_STR, 20, 1}};
    static const Col c2[] = {{"v", 1, XBDAT_VT_U16, 0, 1}, {"s", 1, XBDAT_VT_STR, 4, 1}};
    static const char *const t1[] = {"alpha", "beta"}, *const t2[] = {"x", "y"};
    free(g_file);
    g_file = (uint8_t *)calloc(1, 2048);
    size_t o1 = 16, n1 = table(g_file + o1, "TestTable", c1, 6, ROW_SIZE, NROWS, BASE_ID, t1, 2, fill1, scrambled);
    size_t o2 = o1 + n1, n2 = table(g_file + o2, "Second", c2, 2, 8, 2, 1, t2, 2, fill2, scrambled);
    g_len = o2 + n2;
    w32(g_file, 2), w32(g_file + 4, (uint32_t)g_len), w32(g_file + 8, (uint32_t)o1), w32(g_file + 12, (uint32_t)o2);
}
static unsigned r16(const uint8_t *p) { return (unsigned)(p[0] | p[1] << 8); }
static XBdatTable open_table(int i) {
    XBdatTable t;
    assert(xbdat_table_open(g_file, g_len, i, &t));
    return t;
}
static uint8_t *row(int table_index, int id) {
    XBdatTable t = open_table(table_index);
    assert(id >= t.base_id && id < t.base_id + t.nrows);
    uint8_t *r = t.raw + t.rows_off + (size_t)(id - t.base_id) * t.row_size;
    xbdat_table_free(&t);
    return r;
}
static int nrows(int table_index) { XBdatTable t = open_table(table_index); int n = t.nrows; xbdat_table_free(&t); return n; }
// The text of a string cell (from a descrambled copy of the block), "<outside>" when the pointer leaves the block.
static const char *text(int table_index, int id, int col_off) {
    static char out[256];
    XBdatTable t = open_table(table_index);
    uint32_t str_off = xbdat_u32(t.raw + 24), str_len = xbdat_u32(t.raw + 28), v = xbdat_u32(row(table_index, id) + col_off);
    uint8_t *block = (uint8_t *)malloc(str_len + 1);
    memcpy(block, t.raw + str_off, str_len);
    if (xbdat_u16(t.raw + 4) & 2) xbdat_descramble(block, 0, str_len, xbdat_u16(t.raw + 22));
    block[str_len] = 0;
    snprintf(out, sizeof out, "%s", v >= str_off && v < str_off + str_len ? (const char *)block + (v - str_off) : "<outside>");
    free(block);
    xbdat_table_free(&t);
    return out;
}
// Every table rebuilt with nothing added gives the same bytes: the file follows the game's layout.
static bool canonical(void) {
    uint8_t *copy = (uint8_t *)malloc(g_len);
    memcpy(copy, g_file, g_len);
    size_t len = g_len;
    for (int i = 0; i < xbdat_table_count(copy, len); i++) {
        XBdatTable t;
        assert(xbdat_table_open(copy, len, i, &t));
        assert(!xbdat_rebuild(&copy, &len, &t, 0, NULL, NULL, 0, NULL, 0));
        xbdat_table_free(&t);
    }
    bool same = len == g_len && !memcmp(copy, g_file, len) && xbdat_u32(g_file + 4) == g_len;
    free(copy);
    return same;
}

static int g_logs;
static char g_last_log[512];
static void on_log(void *ud, const char *msg) { (void)ud; g_logs++; snprintf(g_last_log, sizeof g_last_log, "%s", msg); }
static int g_cells;
static char g_cell_list[1024];
static void on_cell(void *ud, const char *table_name, long r, const char *col) {
    (void)ud;
    g_cells++;
    size_t n = strlen(g_cell_list);
    snprintf(g_cell_list + n, sizeof g_cell_list - n, "%s/%ld/%s;", table_name, r, col);
}
static XBdatResult apply(const char *json) {
    g_logs = 0, g_cells = 0, g_cell_list[0] = 0, g_last_log[0] = 0;
    return xbdat_apply(&g_file, &g_len, json, strlen(json), on_log, NULL, on_cell, NULL);
}

static void applies_values(bool scrambled) {
    build(scrambled);
    assert(canonical());
    const size_t len = g_len;
    uint8_t *before = (uint8_t *)malloc(len), *file = g_file;
    memcpy(before, g_file, len);
    XBdatResult r = apply("\xEF\xBB\xBF{ \"_comment\": \"ignored\", \"TestTable\": {\n"
                          "  \"6\": { \"lv\": 99, \"hp\": 4000000000, \"Hp\": -2, \"rate\": -2.5e-1, \"arr\": [7, null, 65535] }\n"
                          "} }");
    assert(r.cells == 5 && r.errors == 0 && g_logs == 0);
    assert(g_file == file && g_len == len);  // (numbers only: in place)
    assert(!strcmp(g_cell_list, "TestTable/6/lv;TestTable/6/hp;TestTable/6/Hp;TestTable/6/rate;TestTable/6/arr;"));
    uint8_t *x = row(0, 6);
    float f;
    memcpy(&f, x + 8, 4);
    assert(x[0] == 99 && x[4] == 0x00 && x[5] == 0x28 && x[6] == 0x6b && x[7] == 0xee);  // 4000000000 = 0xEE6B2800
    assert(r16(x + 2) == 0xFFFE && f == -0.25f);
    assert(r16(x + 12) == 7 && r16(x + 14) == 2 && r16(x + 16) == 65535);  // (null kept element 1)
    const size_t r6 = (size_t)(x - g_file);  // nothing else moved: header, names, other rows, the other table
    assert(!memcmp(before, g_file, r6) && !memcmp(before + r6 + ROW_SIZE, g_file + r6 + ROW_SIZE, len - r6 - ROW_SIZE));
    assert(x[1] == before[r6 + 1] && !memcmp(x + 18, before + r6 + 18, ROW_SIZE - 18));  // (padding, text column)
    free(before);
}

static void edits_text(bool scrambled) {
    build(scrambled);
    const uint32_t second_before = xbdat_u32(g_file + 12);
    XBdatResult r = apply("{\"TestTable\": {\"5\": {\"name\": \"gam\\u00e9 \\\"q\\\"\\n\\ud83d\\ude00\"}, \"6\": {\"lv\": 1}}}");
    assert(r.cells == 2 && r.errors == 0);
    assert(!strcmp(text(0, 5, 20), "gam\xC3\xA9 \"q\"\n\xF0\x9F\x98\x80"));  // (UTF-8 from \u escapes, a surrogate pair)
    assert(!strcmp(text(0, 7, 20), "alpha") && !strcmp(text(0, 6, 20), "beta"));  // (row 7 shared row 5's old string)
    assert(row(0, 6)[0] == 1 && row(0, 7)[0] == 12 && r16(row(0, 6) + 14) == 2);
    assert(xbdat_u32(g_file + 12) > second_before && xbdat_u32(g_file + 12) % 4 == 0);  // the next table moved
    assert(r16(row(1, 1)) == 500 && r16(row(1, 2)) == 501 && !strcmp(text(1, 1, 4), "x") && !strcmp(text(1, 2, 4), "y"));
    assert(canonical());
    // an empty text; the other table's text
    r = apply("{\"TestTable\": {\"7\": {\"name\": \"\"}}, \"Second\": {\"2\": {\"s\": \"one\"}}}");
    assert(r.cells == 2 && !strcmp(text(0, 7, 20), "") && !strcmp(text(1, 2, 4), "one") && !strcmp(text(1, 1, 4), "x"));
    assert(canonical());
}

static void adds_rows(bool scrambled) {
    build(scrambled);
    XBdatResult r = apply("{\"TestTable\": {\"9\": {\"name\": \"new\", \"hp\": 5}, \"8\": {\"_from\": 6, \"lv\": 77},"
                          " \"10\": {\"_from\": 8}, \"12\": {\"lv\": 1}}}");
    assert(r.cells == 3 && r.errors == 1 && r.rows == 3 && strstr(g_last_log, "no row 12") && strstr(g_last_log, "from 11"));  // (a gap)
    assert(nrows(0) == 6);
    uint8_t *r6 = row(0, 6), *r8 = row(0, 8), *r9 = row(0, 9), *r10 = row(0, 10);
    assert(r8[0] == 77 && !memcmp(r8 + 1, r6 + 1, ROW_SIZE - 1 - 4) && !strcmp(text(0, 8, 20), "beta"));  // a copy of 6
    // _from copies the row as it was before this patch's values: row 10 is row 6, not row 8 with lv 77
    assert(r10[0] == 11 && !memcmp(r10, r6, ROW_SIZE - 4) && !strcmp(text(0, 10, 20), "beta"));
    static const uint8_t zero[20];
    assert(r9[4] == 5 && !memcmp(r9, zero, 4) && !memcmp(r9 + 5, zero, 15) && !strcmp(text(0, 9, 20), "new"));
    assert(!strcmp(text(0, 5, 20), "alpha") && !strcmp(text(1, 2, 4), "y"));  // old rows, the next table: as they were
    assert(canonical());
    // a new row with nothing set: zeros and empty text
    r = apply("{\"TestTable\": {\"11\": {}}}");
    assert(r.cells == 0 && r.errors == 0 && nrows(0) == 7 && row(0, 11)[0] == 0 && !strcmp(text(0, 11, 20), ""));
    assert(canonical());
}

static void refuses_bad_cells(void) {
    build(true);
    uint8_t *before = (uint8_t *)malloc(g_len);
    const size_t len = g_len;
    memcpy(before, g_file, len);
    XBdatResult r = apply("{\"TestTable\": {\"5\": {\"lv\": 256, \"Hp\": 1.5, \"hp\": -1, \"name\": 3, \"arr\": [1, 2, 3, 4],"
                          " \"rate\": \"x\", \"HP\": 1, \"nope\": 1, \"_from\": 6},"
                          " \"9\": {\"lv\": 1}, \"x5\": {}, \"6\": [1]}, \"testtable\": {}, \"Other\": {}}");
    assert(r.cells == 0 && r.errors == 14);
    assert(g_len == len && !memcmp(before, g_file, len));  // all or nothing: the 4-element array wrote none of its first three
    free(before);
    apply("{\"TestTable\": {\"5\": {\"LV\": 1}}}");  // a case-only miss names the column it probably meant
    assert(strstr(g_last_log, "no column LV") && strstr(g_last_log, "lv?"));
    apply("{\"TestTable\": {\"5\": {\"arr\": [9, 70000]}}}");  // u16 array: an out-of-range element refuses the whole array
    assert(r16(row(0, 5) + 12) == 1);
    r = apply("{\"TestTable\": {\"5\": {\"lv#1\": 42, \"lv#2\": 1, \"lv#\": 1, \"lv#0\": 1}}}");  // name#N
    assert(r.cells == 1 && r.errors == 3 && row(0, 5)[0] == 42);
    // text: bad escapes and NULs refused, the rest of the patch applies
    r = apply("{\"TestTable\": {\"5\": {\"name\": \"a\\u0000b\"}, \"6\": {\"name\": \"\\ud800\"}, \"7\": {\"name\": \"\\x\"}},"
              " \"Second\": {\"1\": {\"s\": \"ok\"}}}");
    assert(r.cells == 1 && r.errors == 3 && !strcmp(text(1, 1, 4), "ok") && !strcmp(text(0, 5, 20), "alpha"));
    // new rows: _from must name a row before it; a bad one leaves zeros
    r = apply("{\"TestTable\": {\"8\": {\"_from\": 8}, \"9\": {\"_from\": \"6\"}, \"10\": {\"_from\": 4}}}");
    assert(r.errors == 3 && nrows(0) == 6 && row(0, 8)[0] == 0 && row(0, 10)[0] == 0);
    assert(canonical());
}

static void refuses_bad_json(void) {
    build(true);
    const char *bad[] = {"", "[]", "{", "{\"TestTable\": {\"5\": {\"lv\": 1}}", "{\"a\\\"b\": 1}", "{\"TestTable\": 1} x",
                         "{\"TestTable\": {\"5\": {\"lv\": 1.}}}", "{\"TestTable\": {\"5\": {\"lv\": -}}}", "{'a': 1}"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        XBdatResult r = apply(bad[i]);
        assert(r.cells == 0 && r.errors == 1 && g_logs == 1);
        assert(strstr(g_last_log, "not a patch"));
    }
    apply("{\n\n  \"TestTable\": {\"5\": {\"lv\" 1}}}");
    assert(strstr(g_last_log, "line 3"));  // (errors say where)
}

static void lists_cells_without_a_bdat(void) {
    g_cells = 0, g_cell_list[0] = 0;
    const char *json = "{\"_c\": {\"1\": {\"x\": 1}}, \"A\": {\"3\": {\"lv\": 1, \"arr\": [1], \"_from\": 2}, \"bad\": {}},"
                       " \"B\": {\"0\": {\"z\": \"text\"}}}";
    assert(xbdat_patch_cells(json, strlen(json), on_cell, NULL, on_log, NULL));
    assert(g_cells == 3 && !strcmp(g_cell_list, "A/3/lv;A/3/arr;B/0/z;"));
    g_logs = 0;
    assert(!xbdat_patch_cells("{", 1, on_cell, NULL, on_log, NULL) && g_logs == 1);
}

static void refuses_broken_tables(void) {
    build(true);
    assert(xbdat_table_count(g_file, 4) == 0);
    XBdatTable t;
    assert(xbdat_table_open(g_file, g_len, 0, &t));
    assert(!strcmp(xbdat_table_name(&t), "TestTable"));
    xbdat_table_free(&t);
    const size_t o2 = xbdat_u32(g_file + 12);
    assert(!xbdat_table_open(g_file, o2 + 0x30, 1, &t));  // rows run past the end
    g_file[16] = 'X';
    assert(!xbdat_table_open(g_file, g_len, 0, &t));  // no magic
    XBdatResult r = apply("{\"TestTable\": {\"5\": {\"lv\": 1}}}");
    assert(r.errors == 1 && strstr(g_last_log, "no table"));
}

int main(void) {
    for (int s = 0; s < 2; s++) applies_values(s), edits_text(s), adds_rows(s);
    refuses_bad_cells();
    refuses_bad_json();
    lists_cells_without_a_bdat();
    refuses_broken_tables();
    free(g_file);
    puts("test_bdat_patch: ok");
    return 0;
}
