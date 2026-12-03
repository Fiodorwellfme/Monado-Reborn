#pragma once

// [XCDE] GitHub #58 / #268: Deferred character lighting local-light scaling.
//
// XCDE compiles multiple permutations of the deferred character lighting fragment shader (for example,
// with atmospheric fog for regular field/night scenes and without fog for the epilogue space scene).
// Each permutation zeroes three local-light RGB accumulator registers at the light-loop prologue,
// accumulates point/spot lights (cb4/cb5), and then executes the same diffuse epilogue:
//
//     r<sunR> = as_u((as_f(r<sunS>) * as_f(cb3[13][0])));
//     r<sunG> = as_u((as_f(r<sunS>) * as_f(cb3[13][1])));
//     r<sunB> = as_u((as_f(r<sunS>) * as_f(cb3[13][2])));
//     r<accR> = as_u(fma(as_f(r<ao>), as_f(r<sunR>), as_f(r<accR>)));
//     r<accG> = as_u(fma(as_f(r<ao>), as_f(r<sunG>), as_f(r<accG>)));
//     r<accB> = as_u(fma(as_f(r<ao>), as_f(r<sunB>), as_f(r<accB>)));
//     r<outR> = as_u((as_f(r<accR>) * as_f(cb3[9][2])));
//     r<outG> = as_u((as_f(r<accG>) * as_f(cb3[9][2])));
//     r<outB> = as_u((as_f(r<accB>) * as_f(cb3[9][2])));
//     ... * as_f(0x3ea2f983u) (1/pi)
//
// Matching this epilogue structurally (instead of a single SASS code hash) handles every deferred
// character lighting permutation — including the no-fog space-scene variant — under structured CFG,
// switch CFG, and annotated dumps (LARECOMP_SAVE_MSL=1), while leaving sun lighting and all
// non-character shaders untouched.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline bool xcde_cl_parse_uint(const char **p, int *out) {
    const char *s = *p;
    if (*s < '0' || *s > '9') return false;
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        if (v > 10000) return false;
        v = v * 10 + (*s - '0');
        s++;
    }
    *p = s;
    *out = v;
    return true;
}

static inline bool xcde_cl_parse_reg(const char **p, int *out) {
    if (**p != 'r') return false;
    (*p)++;
    return xcde_cl_parse_uint(p, out);
}

static inline bool xcde_cl_lit(const char **p, const char *lit) {
    size_t n = strlen(lit);
    if (strncmp(*p, lit, n) != 0) return false;
    *p += n;
    return true;
}

static inline const char *xcde_cl_skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return p;
}

static inline bool xcde_cl_line_has_brace(const char *s, const char *e) {
    for (const char *p = s; p < e; p++)
        if (*p == '{' || *p == '}') return true;
    return false;
}

// Match: r<dst> = as_u((as_f(r<src>) * as_f(cb3[13][<ch>])));
static inline bool xcde_cl_match_sun_mul(const char *s, const char *e, int *dst, int *src, int *ch) {
    const char *p = xcde_cl_skip_ws(s, e);
    if (!xcde_cl_parse_reg(&p, dst)) return false;
    if (!xcde_cl_lit(&p, " = as_u((as_f(")) return false;
    if (!xcde_cl_parse_reg(&p, src)) return false;
    if (!xcde_cl_lit(&p, ") * as_f(cb3[13][")) return false;
    if (!xcde_cl_parse_uint(&p, ch) || *ch < 0 || *ch > 2) return false;
    if (!xcde_cl_lit(&p, "])));")) return false;
    return xcde_cl_skip_ws(p, e) == e;
}

// Match: r<acc> = as_u(fma(as_f(r<a0>), as_f(r<a1>), as_f(r<acc>)));
static inline bool xcde_cl_match_sun_fma(const char *s, const char *e, int *acc, int *a0, int *a1) {
    const char *p = xcde_cl_skip_ws(s, e);
    int acc2 = -1;
    if (!xcde_cl_parse_reg(&p, acc)) return false;
    if (!xcde_cl_lit(&p, " = as_u(fma(as_f(")) return false;
    if (!xcde_cl_parse_reg(&p, a0)) return false;
    if (!xcde_cl_lit(&p, "), as_f(")) return false;
    if (!xcde_cl_parse_reg(&p, a1)) return false;
    if (!xcde_cl_lit(&p, "), as_f(")) return false;
    if (!xcde_cl_parse_reg(&p, &acc2) || acc2 != *acc) return false;
    if (!xcde_cl_lit(&p, ")));")) return false;
    return xcde_cl_skip_ws(p, e) == e;
}

// Match: r<out> = as_u((as_f(r<acc>) * as_f(cb3[9][2])));
static inline bool xcde_cl_match_diffuse_scale(const char *s, const char *e, int *acc) {
    const char *p = xcde_cl_skip_ws(s, e);
    int out = -1;
    if (!xcde_cl_parse_reg(&p, &out)) return false;
    if (!xcde_cl_lit(&p, " = as_u((as_f(")) return false;
    if (!xcde_cl_parse_reg(&p, acc)) return false;
    if (!xcde_cl_lit(&p, ") * as_f(cb3[9][2])));")) return false;
    return xcde_cl_skip_ws(p, e) == e;
}

static inline char *xcde_char_light_patch(const char *src, float scale, int out_regs[3]) {
    if (!src || !(scale > 0.0f) || scale == 1.0f) return NULL;
    if (!strstr(src, "cb3[9][2]") || !strstr(src, "0x3ea2f983u") || !strstr(src, "cb3[13][0]")) return NULL;

    static const char needle[] = "* as_f(cb3[13][0])));\n";
    for (const char *hit = strstr(src, needle); hit; hit = strstr(hit + 1, needle)) {
        const char *line_start = hit;
        while (line_start > src && line_start[-1] != '\n') line_start--;
        const char *line_end = hit + sizeof(needle) - 2;  // points to '\n'

        int sun_r = -1, sun_s = -1, ch0 = -1;
        if (!xcde_cl_match_sun_mul(line_start, line_end, &sun_r, &sun_s, &ch0) || ch0 != 0) continue;

        int sun_reg[3] = {sun_r, -1, -1};
        const char *insert_at = line_start;

        // Also check up to 4 preceding non-comment lines in the same block in case cb3[13][1..2]
        // were scheduled ahead of cb3[13][0].
        const char *back = line_start;
        for (int seen = 0; seen < 4 && back > src; ) {
            const char *pe = back - 1;  // '\n' of previous line
            const char *ps = pe;
            while (ps > src && ps[-1] != '\n') ps--;
            back = ps;
            const char *pt = xcde_cl_skip_ws(ps, pe);
            if (pt == pe || (pt + 1 < pe && pt[0] == '/' && pt[1] == '/')) continue;
            if (xcde_cl_line_has_brace(ps, pe)) break;
            seen++;
            int d = -1, s_reg = -1, ch = -1;
            if (xcde_cl_match_sun_mul(ps, pe, &d, &s_reg, &ch) && s_reg == sun_s && sun_reg[ch] < 0) {
                sun_reg[ch] = d;
                insert_at = ps;
            }
        }

        // Scan forward up to 24 non-comment lines in the same basic block for the remaining sun
        // multiplies, the 3 accumulator FMAs, and the 3 cb3[9][2] diffuse-scale multiplies.
        int acc_reg[3] = {-1, -1, -1};
        bool scaled_ok[3] = {false, false, false};
        int ao_reg = -1;
        const char *cur = (*line_end == '\n') ? line_end + 1 : line_end;
        for (int seen = 0; seen < 24 && *cur; ) {
            const char *ls = cur;
            const char *le = strchr(cur, '\n');
            if (!le) le = cur + strlen(cur);
            cur = (*le == '\n') ? le + 1 : le;

            const char *lt = xcde_cl_skip_ws(ls, le);
            if (lt == le || (lt + 1 < le && lt[0] == '/' && lt[1] == '/')) continue;
            if (xcde_cl_line_has_brace(ls, le)) break;
            seen++;

            int d = -1, s_reg = -1, ch = -1;
            if (xcde_cl_match_sun_mul(ls, le, &d, &s_reg, &ch)) {
                if (s_reg == sun_s && sun_reg[ch] < 0) sun_reg[ch] = d;
                continue;
            }
            int acc = -1, a0 = -1, a1 = -1;
            if (xcde_cl_match_sun_fma(ls, le, &acc, &a0, &a1)) {
                for (int c = 0; c < 3; c++) {
                    if (sun_reg[c] < 0 || acc_reg[c] >= 0) continue;
                    int cand_ao = -1;
                    if (a1 == sun_reg[c]) cand_ao = a0;
                    else if (a0 == sun_reg[c]) cand_ao = a1;
                    else continue;
                    if (ao_reg < 0 || ao_reg == cand_ao) {
                        ao_reg = cand_ao;
                        acc_reg[c] = acc;
                    }
                    break;
                }
                continue;
            }
            int sc_acc = -1;
            if (xcde_cl_match_diffuse_scale(ls, le, &sc_acc)) {
                for (int c = 0; c < 3; c++) {
                    if (acc_reg[c] == sc_acc) scaled_ok[c] = true;
                }
                if (scaled_ok[0] && scaled_ok[1] && scaled_ok[2]) break;
            }
        }

        if (sun_reg[0] < 0 || sun_reg[1] < 0 || sun_reg[2] < 0) continue;
        if (acc_reg[0] < 0 || acc_reg[1] < 0 || acc_reg[2] < 0) continue;
        if (acc_reg[0] == acc_reg[1] || acc_reg[0] == acc_reg[2] || acc_reg[1] == acc_reg[2]) continue;
        if (!scaled_ok[0] || !scaled_ok[1] || !scaled_ok[2]) continue;

        const char *indent_end = insert_at;
        while (*indent_end == ' ' || *indent_end == '\t') indent_end++;
        int indent_len = (int)(indent_end - insert_at);
        if (indent_len > 32) indent_len = 32;

        char f[32], ins[256];
        snprintf(f, sizeof f, "%.6g", (double)scale);
        int ins_len = snprintf(
            ins, sizeof ins,
            "%.*sr%d = as_u(as_f(r%d) * %sf);\n"
            "%.*sr%d = as_u(as_f(r%d) * %sf);\n"
            "%.*sr%d = as_u(as_f(r%d) * %sf);\n",
            indent_len, insert_at, acc_reg[0], acc_reg[0], f,
            indent_len, insert_at, acc_reg[1], acc_reg[1], f,
            indent_len, insert_at, acc_reg[2], acc_reg[2], f);
        if (ins_len <= 0 || (size_t)ins_len >= sizeof ins) return NULL;

        size_t head = (size_t)(insert_at - src), n = strlen(src), k = (size_t)ins_len;
        char *buf = (char *)malloc(n + k + 1);
        if (!buf) return NULL;
        memcpy(buf, src, head);
        memcpy(buf + head, ins, k);
        memcpy(buf + head + k, insert_at, n - head + 1);
        if (out_regs) {
            out_regs[0] = acc_reg[0];
            out_regs[1] = acc_reg[1];
            out_regs[2] = acc_reg[2];
        }
        return buf;
    }
    return NULL;
}
