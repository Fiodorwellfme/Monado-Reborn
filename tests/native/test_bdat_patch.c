// [XCDE] runtime/services/bdat_patch.h: BDAT delta patches (JSON row edits merged into .bdat files at boot).
// A synthetic table in the game's layout (scrambled names / member block, as tools/tours/bdat1.py reads it).
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "services/bdat_patch.h"

enum { TBL = 16, NAMES = 0x24, ROW_SIZE = 24, NROWS = 3, BASE_ID = 5 };
static uint8_t g_file[1024];
static size_t g_len;
static int g_rows_off;

static void w16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void scramble(uint8_t *b, size_t start, size_t end, uint16_t key) {  // (the inverse of xbdat_descramble)
    uint8_t k1 = (uint8_t)(((key >> 8) & 0xFF) ^ 0xFF), k2 = (uint8_t)((key & 0xFF) ^ 0xFF);
    for (size_t i = start; i + 1 < end; i += 2) {
        uint8_t c1 = b[i] ^ k1, c2 = b[i + 1] ^ k2;
        b[i] = c1, b[i + 1] = c2;
        k1 = (uint8_t)(k1 + c1), k2 = (uint8_t)(k2 + c2);
    }
}
// Columns: lv u8 @0, Hp s16 @2, hp u32 @4, rate f32 @8, arr u16[3] @12, name str @20.
static void build(bool scrambled) {
    static const struct { const char *name; int kind, vt, off, count; } cols[] = {
        {"lv", 1, XBDAT_VT_U8, 0, 1}, {"Hp", 1, XBDAT_VT_S16, 2, 1}, {"hp", 1, XBDAT_VT_U32, 4, 1},
        {"rate", 1, XBDAT_VT_F32, 8, 1}, {"arr", 2, XBDAT_VT_U16, 12, 3}, {"name", 1, XBDAT_VT_STR, 20, 1},
    };
    enum { NCOLS = 6 };
    memset(g_file, 0, sizeof g_file);
    uint8_t *t = g_file + TBL;
    size_t p = NAMES;
    memcpy(t + p, "TestTable", 10), p += 10;
    const size_t mem_off = p;
    p += 6 * NCOLS;
    for (int i = 0; i < NCOLS; i++) {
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
    g_rows_off = (int)p;
    for (int r = 0; r < NROWS; r++) {
        uint8_t *row = t + p + (size_t)r * ROW_SIZE;
        row[0] = (uint8_t)(10 + r), w16(row + 2, 100), w32(row + 4, 1000u + (uint32_t)r);
        float f = 1.5f;
        memcpy(row + 8, &f, 4);
        w16(row + 12, 1), w16(row + 14, 2), w16(row + 16, 3);
    }
    p += (size_t)NROWS * ROW_SIZE;
    memcpy(t, "BDAT", 4);
    w16(t + 4, scrambled ? 2 : 0), w16(t + 6, NAMES), w16(t + 8, ROW_SIZE), w16(t + 10, (unsigned)hash_off), w16(t + 12, 4);
    w16(t + 14, (unsigned)g_rows_off), w16(t + 16, NROWS), w16(t + 18, BASE_ID), w16(t + 22, 0x9b12);
    w32(t + 24, (uint32_t)p), w32(t + 28, 0), w16(t + 32, (unsigned)mem_off), w16(t + 34, NCOLS);
    if (scrambled) scramble(t, NAMES, hash_off, 0x9b12);
    w32(g_file, 1), w32(g_file + 8, TBL);
    g_len = TBL + p;
    w32(g_file + 4, (uint32_t)g_len);
}
static uint8_t *row(int id) { return g_file + TBL + g_rows_off + (size_t)(id - BASE_ID) * ROW_SIZE; }
static unsigned r16(const uint8_t *p) { return (unsigned)(p[0] | p[1] << 8); }

static int g_logs;
static char g_last_log[512];
static void on_log(void *ud, const char *msg) { (void)ud; g_logs++; snprintf(g_last_log, sizeof g_last_log, "%s", msg); }
static int g_cells;
static char g_cell_list[1024];
static void on_cell(void *ud, const char *table, long r, const char *col) {
    (void)ud;
    g_cells++;
    size_t n = strlen(g_cell_list);
    snprintf(g_cell_list + n, sizeof g_cell_list - n, "%s/%ld/%s;", table, r, col);
}
static XBdatResult apply(const char *json) {
    g_logs = 0, g_cells = 0, g_cell_list[0] = 0, g_last_log[0] = 0;
    return xbdat_apply(g_file, g_len, json, strlen(json), on_log, NULL, on_cell, NULL);
}

static void applies_values(bool scrambled) {
    build(scrambled);
    uint8_t before[sizeof g_file];
    memcpy(before, g_file, sizeof g_file);
    XBdatResult r = apply("\xEF\xBB\xBF{ \"_comment\": \"ignored\", \"TestTable\": {\n"
                          "  \"6\": { \"lv\": 99, \"hp\": 4000000000, \"Hp\": -2, \"rate\": -2.5e-1, \"arr\": [7, null, 65535] }\n"
                          "} }");
    assert(r.cells == 5 && r.errors == 0 && g_logs == 0);
    assert(!strcmp(g_cell_list, "TestTable/6/lv;TestTable/6/hp;TestTable/6/Hp;TestTable/6/rate;TestTable/6/arr;"));
    uint8_t *x = row(6);
    float f;
    memcpy(&f, x + 8, 4);
    assert(x[0] == 99 && x[4] == 0x00 && x[5] == 0x28 && x[6] == 0x6b && x[7] == 0xee);  // 4000000000 = 0xEE6B2800
    assert(r16(x + 2) == 0xFFFE && f == -0.25f);
    assert(r16(x + 12) == 7 && r16(x + 14) == 2 && r16(x + 16) == 65535);  // (null kept element 1)
    // nothing else moved: the header, the (scrambled) names, rows 5 and 7
    const size_t r6 = (size_t)(row(6) - g_file);
    assert(!memcmp(before, g_file, r6) && !memcmp(before + r6 + ROW_SIZE, g_file + r6 + ROW_SIZE, sizeof g_file - r6 - ROW_SIZE));
    assert(x[1] == before[r6 + 1] && !memcmp(x + 18, before + r6 + 18, ROW_SIZE - 18));  // (padding, text column)
}

static void refuses_bad_cells(void) {
    build(true);
    uint8_t before[sizeof g_file];
    memcpy(before, g_file, sizeof g_file);
    XBdatResult r = apply("{\"TestTable\": {\"5\": {\"lv\": 256, \"Hp\": 1.5, \"hp\": -1, \"name\": 3, \"arr\": [1, 2, 3, 4],"
                          " \"rate\": \"x\", \"HP\": 1, \"nope\": 1},"
                          " \"8\": {\"lv\": 1}, \"x5\": {}, \"6\": [1]}, \"testtable\": {}, \"Other\": {}}");
    assert(r.cells == 0 && r.errors == 13);
    assert(!memcmp(before, g_file, sizeof g_file));  // all or nothing: the 4-element array wrote none of its first three
    // a case-only miss names the column it probably meant
    apply("{\"TestTable\": {\"5\": {\"LV\": 1}}}");
    assert(strstr(g_last_log, "no column LV") && strstr(g_last_log, "lv?"));
    // name#N: the Nth column of that name (#1 = the name alone); a missing Nth is an unknown column
    r = apply("{\"TestTable\": {\"5\": {\"lv#1\": 42, \"lv#2\": 1, \"lv#\": 1, \"lv#0\": 1}}}");
    assert(r.cells == 1 && r.errors == 3 && row(5)[0] == 42);
    // u16 array: an out-of-range element refuses the whole array
    apply("{\"TestTable\": {\"5\": {\"arr\": [9, 70000]}}}");
    assert(r16(row(5) + 12) == 1);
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
    const char *json = "{\"_c\": {\"1\": {\"x\": 1}}, \"A\": {\"3\": {\"lv\": 1, \"arr\": [1]}, \"bad\": {}}, \"B\": {\"0\": {\"z\": null}}}";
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
    assert(!xbdat_table_open(g_file, g_len - 1, 0, &t));  // rows run past the end
    g_file[TBL] = 'X';
    assert(!xbdat_table_open(g_file, g_len, 0, &t));  // no magic
    XBdatResult r = apply("{\"TestTable\": {\"5\": {\"lv\": 1}}}");
    assert(r.errors == 1 && strstr(g_last_log, "no table"));
}

int main(void) {
    applies_values(true);
    applies_values(false);
    refuses_bad_cells();
    refuses_bad_json();
    lists_cells_without_a_bdat();
    refuses_broken_tables();
    puts("test_bdat_patch: ok");
    return 0;
}
