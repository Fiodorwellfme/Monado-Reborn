#pragma once
// [XCDE] Static analysis helpers used by maxwell_translate() to populate ShaderInfo metadata:
//  1. shader_clip_varying_mask(vs_src):
//     Proves which vertex varyings v0..v31 carry gl_Position's (x, y, w) (directly or pre-scaled).
//  2. shader_fs_tex_uv_sources(fs_src, out_src[64]):
//     Records per-slot UV provenance (TEX_UV_FRAGCOORD, TEX_UV_VARYING_BASE + k, or TEX_UV_CONFLICT)
//     without needing the paired vertex shader at fragment-translation time (zero cache impact).
//  3. shader_rigid_cull_attr(vs_src, &out_cb3_row):
//     Structurally proves gl_Position[0..3] is dot3(world, cb3[row0..row0+3].xyz) + cb3[row0..row0+3].w
//     where world = dot4(vec4(a0.xyz, 1), a[base..base+2]).

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "shader.h"

static inline const char *sa_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static inline const char *sa_stmt_end(const char *p) {
    for (; *p && *p != '\n' && *p != ';' && *p != '{' && *p != '}'; p++) {}
    return p;
}

static inline bool sa_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static inline bool sa_parse_uint(const char **pp, unsigned *out) {
    const char *p = *pp;
    if (*p < '0' || *p > '9') return false;
    unsigned v = 0;
    while (*p >= '0' && *p <= '9') {
        if (v > 100000u) return false;
        v = v * 10u + (unsigned)(*p - '0');
        p++;
    }
    *pp = p;
    *out = v;
    return true;
}

static inline bool sa_parse_reg(const char **pp, unsigned *reg) {
    const char *p = *pp;
    if (*p != 'r') return false;
    p++;
    unsigned r = 0;
    if (!sa_parse_uint(&p, &r) || r >= 256u || sa_ident_char(*p)) return false;
    *pp = p;
    *reg = r;
    return true;
}

static inline bool sa_parse_float_hex(const char *p, const char **end, float *out) {
    if (p[0] != '0' || (p[1] != 'x' && p[1] != 'X')) return false;
    char *ep = NULL;
    unsigned long bits = strtoul(p, &ep, 16);
    if (!ep || ep == p) return false;
    if (*ep == 'u' || *ep == 'U') ep++;
    uint32_t u = (uint32_t)bits;
    float f = 0.0f;
    memcpy(&f, &u, sizeof f);
    *out = f;
    if (end) *end = ep;
    return true;
}

static inline const char *sa_skip_parens(const char *p) {
    if (*p != '(') return NULL;
    int depth = 0;
    for (; *p && *p != '\n'; p++) {
        if (*p == '(') depth++;
        else if (*p == ')' && --depth == 0) return p + 1;
    }
    return NULL;
}

static inline const char *sa_find_top(const char *p, const char *end, char sep) {
    int depth = 0;
    for (; p < end; p++) {
        if (*p == '(') depth++;
        else if (*p == ')') {
            if (depth == 0) return NULL;
            depth--;
        } else if (depth == 0 && *p == sep) {
            return p;
        }
    }
    return NULL;
}

static inline void sa_trim_span(const char **ps, const char **pe) {
    const char *s = *ps, *e = *pe;
    while (s < e && (*s == ' ' || *s == '\t')) s++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == ';')) e--;
    for (;;) {
        if (s < e && *s == '(') {
            const char *close = sa_skip_parens(s);
            if (close == e) {
                s++;
                e--;
                while (s < e && (*s == ' ' || *s == '\t')) s++;
                while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
                continue;
            }
        }
        break;
    }
    *ps = s;
    *pe = e;
}

static inline bool sa_unwrap_call1(const char **ps, const char **pe, const char *name) {
    size_t n = strlen(name);
    const char *s = *ps, *e = *pe;
    if ((size_t)(e - s) <= n + 2 || memcmp(s, name, n) != 0 || s[n] != '(') return false;
    const char *close = sa_skip_parens(s + n);
    if (close != e) return false;
    *ps = s + n + 1;
    *pe = e - 1;
    sa_trim_span(ps, pe);
    return true;
}

static inline bool sa_has_unstructured_flow(const char *src) {
    const char *body = strstr(src, "void main()");
    if (!body) return true;
    if (strstr(body, "switch (") || strstr(body, "for (")) return true;
    for (const char *p = body; (p = strstr(p, "while (")); p++)
        if (strncmp(p, "while (false);", 14) != 0) return true;
    return false;
}

typedef struct {
    int brace_depth;
    int branch_depth;
    uint64_t branch_mask;
    bool pending_branch;
    bool overflow;
} SaFlow;

// Advance structured control-flow state for token [p, le) ending at *le ('\n', ';', '{', '}', or '\0').
// Returns true if [p, le) contains an executable statement (with *pp trimmed past any inline if/else prefix
// and *in_branch indicating whether execution is conditional).
static inline bool sa_flow_step(SaFlow *f, const char **pp, const char *le, bool *in_branch) {
    const char *p = *pp;
    if (p == le) {
        if (*le == '{') {
            if (f->brace_depth >= 63) { f->overflow = true; return false; }
            if (f->pending_branch) {
                f->branch_mask |= 1ull << f->brace_depth;
                f->branch_depth++;
                f->pending_branch = false;
            } else {
                f->branch_mask &= ~(1ull << f->brace_depth);
            }
            f->brace_depth++;
        } else if (*le == '}') {
            if (f->brace_depth > 0) {
                f->brace_depth--;
                if (f->branch_mask & (1ull << f->brace_depth)) {
                    f->branch_mask &= ~(1ull << f->brace_depth);
                    if (f->branch_depth > 0) f->branch_depth--;
                }
            }
            f->pending_branch = false;
        }
        return false;
    }
    if (strncmp(p, "else", 4) == 0 && !sa_ident_char(p[4])) {
        f->pending_branch = true;
        p = sa_skip_ws(p + 4);
        if (p >= le) return false;
    }
    if (strncmp(p, "if (", 4) == 0) {
        const char *after = sa_skip_parens(p + 3);
        if (!after || after > le) { f->overflow = true; return false; }
        after = sa_skip_ws(after);
        if (after >= le) {
            f->pending_branch = true;
            return false;
        }
        *pp = after;
        *in_branch = true;
        f->pending_branch = false;
        return true;
    }
    *in_branch = f->branch_depth > 0 || f->pending_branch;
    f->pending_branch = false;
    *pp = p;
    return true;
}

static inline const char *sa_advance(const char *p, const char *le) {
    if (p < le && (*le == '{' || *le == '}')) return le;
    return *le ? le + 1 : le;
}

// ================================================================== 1. VS clip varying analysis

enum {
    SA_VS_OTHER = 0,
    SA_VS_CLIP_X = 1,
    SA_VS_CLIP_Y = 2,
    SA_VS_CLIP_W = 3,
    SA_VS_PROJ_X = 4,
    SA_VS_PROJ_Y = 5,
    SA_VS_HALF = 6,
};

static inline uint8_t sa_vs_atom_tag(const char *s, const char *e, const uint8_t reg_tag[256]) {
    sa_trim_span(&s, &e);
    if (s < e && (*s == '-' || *s == '+')) { s++; sa_trim_span(&s, &e); }
    sa_unwrap_call1(&s, &e, "as_f");
    if (s < e && (*s == '-' || *s == '+')) { s++; sa_trim_span(&s, &e); }
    unsigned r = 0;
    const char *p = s;
    if (sa_parse_reg(&p, &r) && p == e) return reg_tag[r];
    float f = 0.0f;
    const char *ep = NULL;
    if (sa_parse_float_hex(s, &ep, &f) && ep == e) {
        if (fabsf(fabsf(f) - 0.5f) < 1e-6f) return SA_VS_HALF;
        return SA_VS_OTHER;
    }
    char *fend = NULL;
    float fv = strtof(s, &fend);
    if (fend && fend != s) {
        if (*fend == 'f' || *fend == 'F') fend++;
        if (fend == e && fabsf(fabsf(fv) - 0.5f) < 1e-6f) return SA_VS_HALF;
    }
    return SA_VS_OTHER;
}

static inline uint8_t sa_vs_combine_mul(uint8_t a, uint8_t b) {
    if ((a == SA_VS_CLIP_X && b == SA_VS_HALF) || (b == SA_VS_CLIP_X && a == SA_VS_HALF)) return SA_VS_PROJ_X;
    if ((a == SA_VS_CLIP_Y && b == SA_VS_HALF) || (b == SA_VS_CLIP_Y && a == SA_VS_HALF)) return SA_VS_PROJ_Y;
    if ((a == SA_VS_CLIP_W && b == SA_VS_HALF) || (b == SA_VS_CLIP_W && a == SA_VS_HALF)) return SA_VS_CLIP_W;
    return SA_VS_OTHER;
}

static inline uint8_t sa_vs_combine_add(uint8_t a, uint8_t b) {
    if ((a == SA_VS_PROJ_X && b == SA_VS_CLIP_W) || (b == SA_VS_PROJ_X && a == SA_VS_CLIP_W)) return SA_VS_PROJ_X;
    if ((a == SA_VS_PROJ_Y && b == SA_VS_CLIP_W) || (b == SA_VS_PROJ_Y && a == SA_VS_CLIP_W)) return SA_VS_PROJ_Y;
    return SA_VS_OTHER;
}

static inline uint8_t sa_vs_eval_expr(const char *s, const char *e, const uint8_t reg_tag[256]) {
    sa_trim_span(&s, &e);
    sa_unwrap_call1(&s, &e, "as_u");
    sa_unwrap_call1(&s, &e, "as_f");
    uint8_t atom = sa_vs_atom_tag(s, e, reg_tag);
    if (atom != SA_VS_OTHER) return atom;
    if ((size_t)(e - s) > 5 && memcmp(s, "fma(", 4) == 0 && sa_skip_parens(s + 3) == e) {
        const char *a0 = s + 4, *end = e - 1;
        const char *c1 = sa_find_top(a0, end, ',');
        const char *c2 = c1 ? sa_find_top(c1 + 1, end, ',') : NULL;
        if (c1 && c2) {
            uint8_t m = sa_vs_combine_mul(sa_vs_atom_tag(a0, c1, reg_tag), sa_vs_atom_tag(c1 + 1, c2, reg_tag));
            return sa_vs_combine_add(m, sa_vs_atom_tag(c2 + 1, end, reg_tag));
        }
    }
    const char *op = sa_find_top(s, e, '+');
    if (op) return sa_vs_combine_add(sa_vs_atom_tag(s, op, reg_tag), sa_vs_atom_tag(op + 1, e, reg_tag));
    op = sa_find_top(s, e, '*');
    if (op) return sa_vs_combine_mul(sa_vs_atom_tag(s, op, reg_tag), sa_vs_atom_tag(op + 1, e, reg_tag));
    return SA_VS_OTHER;
}

static inline uint32_t shader_clip_varying_mask(const char *vs_src) {
    if (!vs_src || sa_has_unstructured_flow(vs_src)) return 0;
    const char *main_p = strstr(vs_src, "void main()");
    if (!main_p) return 0;

    uint32_t reg_id[256] = {0};
    uint32_t next_id = 1;
    uint32_t pos_id[4] = {0};
    uint32_t v_id[32][4] = {{0}};

    SaFlow flow1 = {0};
    for (const char *line = main_p; *line && !flow1.overflow; ) {
        const char *le = sa_stmt_end(line);
        const char *p = sa_skip_ws(line);
        const char *next = sa_advance(p, le);
        bool in_branch = false;
        if (!sa_flow_step(&flow1, &p, le, &in_branch)) { line = next; continue; }
        if (!in_branch && strncmp(p, "break", 5) == 0 && !sa_ident_char(p[5])) break;
        if (p < le && strncmp(p, "gl_Position[", 12) == 0) {
            const char *q = p + 12;
            unsigned c = 0;
            if (sa_parse_uint(&q, &c) && c < 4 && strncmp(q, "] =", 3) == 0) {
                if (in_branch) {
                    pos_id[c] = 0;
                } else {
                    const char *rs = q + 3, *re = le;
                    sa_trim_span(&rs, &re);
                    sa_unwrap_call1(&rs, &re, "as_f");
                    unsigned r = 0;
                    const char *rp = rs;
                    pos_id[c] = (sa_parse_reg(&rp, &r) && rp == re) ? reg_id[r] : 0;
                }
            }
        } else if (p < le && p[0] == 'v' && p[1] >= '0' && p[1] <= '9') {
            const char *q = p + 1;
            unsigned k = 0, c = 0;
            if (sa_parse_uint(&q, &k) && k < 32 && *q == '[' && (q++, sa_parse_uint(&q, &c)) && c < 4 &&
                strncmp(q, "] =", 3) == 0) {
                if (in_branch) {
                    v_id[k][c] = 0;
                } else {
                    const char *rs = q + 3, *re = le;
                    sa_trim_span(&rs, &re);
                    sa_unwrap_call1(&rs, &re, "as_f");
                    unsigned r = 0;
                    const char *rp = rs;
                    v_id[k][c] = (sa_parse_reg(&rp, &r) && rp == re) ? reg_id[r] : 0;
                }
            }
        } else if (p < le && p[0] == 'r') {
            const char *q = p;
            unsigned rd = 0;
            if (sa_parse_reg(&q, &rd)) {
                q = sa_skip_ws(q);
                if (*q == '=' && q[1] != '=') {
                    if (in_branch) {
                        reg_id[rd] = ++next_id;
                    } else {
                        const char *rs = q + 1, *re = le;
                        sa_trim_span(&rs, &re);
                        unsigned rsrc = 0;
                        const char *rp = rs;
                        if (sa_parse_reg(&rp, &rsrc) && rp == re) reg_id[rd] = reg_id[rsrc];
                        else reg_id[rd] = ++next_id;
                    }
                }
            }
        }
        line = next;
    }
    if (flow1.overflow) return 0;

    uint32_t mask = 0;
    if (!pos_id[0] || !pos_id[1] || !pos_id[3]) return 0;
    for (unsigned k = 0; k < 32; k++) {
        if (v_id[k][0] == pos_id[0] && v_id[k][1] == pos_id[1] && v_id[k][3] == pos_id[3])
            mask |= 1u << k;
    }

    uint32_t reg_id2[256] = {0};
    uint8_t reg_tag[256] = {0};
    uint8_t v_tag[32][4] = {{0}};
    uint32_t next_id2 = 1;
    SaFlow flow2 = {0};
    for (const char *line = main_p; *line && !flow2.overflow; ) {
        const char *le = sa_stmt_end(line);
        const char *p = sa_skip_ws(line);
        const char *next = sa_advance(p, le);
        bool in_branch = false;
        if (!sa_flow_step(&flow2, &p, le, &in_branch)) { line = next; continue; }
        if (!in_branch && strncmp(p, "break", 5) == 0 && !sa_ident_char(p[5])) break;
        if (p < le && p[0] == 'v' && p[1] >= '0' && p[1] <= '9') {
            const char *q = p + 1;
            unsigned k = 0, c = 0;
            if (sa_parse_uint(&q, &k) && k < 32 && *q == '[' && (q++, sa_parse_uint(&q, &c)) && c < 4 &&
                strncmp(q, "] =", 3) == 0) {
                v_tag[k][c] = in_branch ? SA_VS_OTHER : sa_vs_eval_expr(q + 3, le, reg_tag);
            }
        } else if (p < le && p[0] == 'r') {
            const char *q = p;
            unsigned rd = 0;
            if (sa_parse_reg(&q, &rd)) {
                q = sa_skip_ws(q);
                if (*q == '=' && q[1] != '=') {
                    if (in_branch) {
                        reg_id2[rd] = ++next_id2;
                        reg_tag[rd] = SA_VS_OTHER;
                    } else {
                        const char *rs = q + 1, *re = le;
                        sa_trim_span(&rs, &re);
                        unsigned rsrc = 0;
                        const char *rp = rs;
                        if (sa_parse_reg(&rp, &rsrc) && rp == re) {
                            reg_id2[rd] = reg_id2[rsrc];
                            reg_tag[rd] = reg_tag[rsrc];
                        } else {
                            uint32_t id = ++next_id2;
                            reg_id2[rd] = id;
                            uint8_t t = sa_vs_eval_expr(rs, re, reg_tag);
                            if (id == pos_id[0]) t = SA_VS_CLIP_X;
                            else if (id == pos_id[1]) t = SA_VS_CLIP_Y;
                            else if (id == pos_id[3]) t = SA_VS_CLIP_W;
                            reg_tag[rd] = t;
                        }
                    }
                }
            }
        }
        line = next;
    }
    if (flow2.overflow) return 0;
    for (unsigned k = 0; k < 32; k++) {
        bool x_ok = v_tag[k][0] == SA_VS_CLIP_X || v_tag[k][0] == SA_VS_PROJ_X;
        bool y_ok = v_tag[k][1] == SA_VS_CLIP_Y || v_tag[k][1] == SA_VS_PROJ_Y;
        bool w_ok = v_tag[k][3] == SA_VS_CLIP_W;
        if (x_ok && y_ok && w_ok) mask |= 1u << k;
    }
    return mask;
}

// ================================================================== 2. FS per-slot UV provenance analysis

enum {
    SA_FS_NONE = 0,
    SA_FS_X = 1,
    SA_FS_Y = 2,
    SA_FS_W = 3,
    SA_FS_INV_W = 4,
    SA_FS_CONST = 5,
};

typedef struct {
    uint8_t kind;
    uint8_t src;  // TEX_UV_FRAGCOORD (1) or TEX_UV_VARYING_BASE + k (2..33)
} SaFsVal;

static inline SaFsVal sa_fs_none(void) { return (SaFsVal){SA_FS_NONE, 0}; }

static inline bool sa_is_cbuf_expr(const char *s, const char *e) {
    sa_trim_span(&s, &e);
    if (s < e && (*s == '-' || *s == '+')) { s++; sa_trim_span(&s, &e); }
    sa_unwrap_call1(&s, &e, "as_f");
    sa_unwrap_call1(&s, &e, "as_u");
    if ((size_t)(e - s) > 4 && memcmp(s, "cbr(", 4) == 0 && sa_skip_parens(s + 3) == e) return true;
    if ((size_t)(e - s) > 5 && s[0] == 'c' && s[1] == 'b' && s[2] >= '0' && s[2] <= '9') {
        const char *q = s + 2;
        unsigned idx = 0;
        if (sa_parse_uint(&q, &idx) && *q == '[') return true;
    }
    return false;
}

static inline bool sa_is_num_literal(const char *s, const char *e, float *out_f) {
    sa_trim_span(&s, &e);
    bool neg = false;
    if (s < e && (*s == '-' || *s == '+')) { neg = (*s == '-'); s++; sa_trim_span(&s, &e); }
    sa_unwrap_call1(&s, &e, "as_f");
    if (s < e && (*s == '-' || *s == '+')) { if (*s == '-') neg = !neg; s++; sa_trim_span(&s, &e); }
    float f = 0.0f;
    const char *ep = NULL;
    if (sa_parse_float_hex(s, &ep, &f) && ep == e) {
        if (out_f) *out_f = neg ? -f : f;
        return true;
    }
    if (s < e && ((*s >= '0' && *s <= '9') || *s == '.')) {
        char *fend = NULL;
        float fv = strtof(s, &fend);
        if (fend && fend != s) {
            if (*fend == 'f' || *fend == 'F' || *fend == 'u' || *fend == 'U') fend++;
            if (fend == e) {
                if (out_f) *out_f = neg ? -fv : fv;
                return true;
            }
        }
    }
    return false;
}

static inline bool sa_fs_safe_bias(const char *s, const char *e, const SaFsVal tag[256]) {
    float f = 0.0f;
    if (sa_is_num_literal(s, e, &f)) {
        float af = fabsf(f);
        return af <= 0.002f || fabsf(af - 0.5f) < 1e-5f;
    }
    if (sa_is_cbuf_expr(s, e)) return true;
    sa_trim_span(&s, &e);
    if (s < e && (*s == '-' || *s == '+')) { s++; sa_trim_span(&s, &e); }
    sa_unwrap_call1(&s, &e, "as_f");
    unsigned r = 0;
    const char *p = s;
    return sa_parse_reg(&p, &r) && p == e && tag[r].kind == SA_FS_CONST;
}

static inline SaFsVal sa_fs_atom(const char *s, const char *e, const SaFsVal tag[256]) {
    sa_trim_span(&s, &e);
    if (s < e && (*s == '-' || *s == '+')) { s++; sa_trim_span(&s, &e); }
    for (;;) {
        if (sa_unwrap_call1(&s, &e, "as_u") || sa_unwrap_call1(&s, &e, "as_f") ||
            sa_unwrap_call1(&s, &e, "as_i") || sa_unwrap_call1(&s, &e, "uint") ||
            sa_unwrap_call1(&s, &e, "int") || sa_unwrap_call1(&s, &e, "float") ||
            sa_unwrap_call1(&s, &e, "floor") || sa_unwrap_call1(&s, &e, "trunc") ||
            sa_unwrap_call1(&s, &e, "round") || sa_unwrap_call1(&s, &e, "roundEven") ||
            sa_unwrap_call1(&s, &e, "saturate")) {
            if (s < e && (*s == '-' || *s == '+')) { s++; sa_trim_span(&s, &e); }
            continue;
        }
        break;
    }
    if ((size_t)(e - s) > 7 && memcmp(s, "clamp(", 6) == 0 && sa_skip_parens(s + 5) == e) {
        const char *c1 = sa_find_top(s + 6, e - 1, ',');
        if (c1) return sa_fs_atom(s + 6, c1, tag);
    }
    if ((size_t)(e - s) >= 14 && memcmp(s, "gl_FragCoord", 12) == 0) {
        if ((size_t)(e - s) == 15 && memcmp(s + 12, "[0]", 3) == 0) return (SaFsVal){SA_FS_X, TEX_UV_FRAGCOORD};
        if ((size_t)(e - s) == 15 && memcmp(s + 12, "[1]", 3) == 0) return (SaFsVal){SA_FS_Y, TEX_UV_FRAGCOORD};
        if ((size_t)(e - s) == 14 && memcmp(s + 12, ".w", 2) == 0) return (SaFsVal){SA_FS_INV_W, TEX_UV_FRAGCOORD};
        if ((size_t)(e - s) == 15 && memcmp(s + 12, "[3]", 3) == 0) return (SaFsVal){SA_FS_INV_W, TEX_UV_FRAGCOORD};
    }
    if (strstr(s, "gl_FragCoord[0]") && strstr(s, "gl_FragCoord[0]") < e &&
        strstr(s, "rscale[0]") && strstr(s, "rscale[0]") < e) return (SaFsVal){SA_FS_X, TEX_UV_FRAGCOORD};
    if (strstr(s, "gl_FragCoord[1]") && strstr(s, "gl_FragCoord[1]") < e &&
        strstr(s, "rscale[0]") && strstr(s, "rscale[0]") < e) return (SaFsVal){SA_FS_Y, TEX_UV_FRAGCOORD};
    if (s < e && s[0] == 'v' && s[1] >= '0' && s[1] <= '9') {
        const char *q = s + 1;
        unsigned k = 0, c = 0;
        if (sa_parse_uint(&q, &k) && k < 32 && *q == '[' && (q++, sa_parse_uint(&q, &c)) && c < 4 && *q == ']') {
            q++;
            const char *rest = sa_skip_ws(q);
            bool ok = (rest == e);
            if (!ok && rest < e && *rest == '*') {
                rest = sa_skip_ws(rest + 1);
                if ((size_t)(e - rest) >= 14 && memcmp(rest, "gl_FragCoord.w", 14) == 0) {
                    rest = sa_skip_ws(rest + 14);
                    if (rest == e) ok = true;
                    else if (*rest == '*') {
                        SaFsVal mt = sa_fs_atom(rest + 1, e, tag);
                        if (mt.kind == SA_FS_INV_W || mt.kind == SA_FS_W || mt.kind == SA_FS_CONST) ok = true;
                    }
                }
            }
            if (ok) {
                uint8_t src = (uint8_t)(TEX_UV_VARYING_BASE + k);
                if (c == 0) return (SaFsVal){SA_FS_X, src};
                if (c == 1) return (SaFsVal){SA_FS_Y, src};
                if (c == 3) return (SaFsVal){SA_FS_W, src};
            }
        }
    }
    unsigned r = 0;
    const char *p = s;
    if (sa_parse_reg(&p, &r) && p == e) return tag[r];
    if (sa_is_num_literal(s, e, NULL) || sa_is_cbuf_expr(s, e)) return (SaFsVal){SA_FS_CONST, 0};
    return sa_fs_none();
}

static inline bool sa_fs_w_compat(uint8_t coord_src, SaFsVal factor) {
    if (factor.kind == SA_FS_CONST) return true;
    if (factor.kind != SA_FS_INV_W) return false;
    return factor.src == TEX_UV_FRAGCOORD || factor.src == coord_src;
}

static inline SaFsVal sa_fs_combine_mul(SaFsVal a, SaFsVal b) {
    if ((a.kind == SA_FS_X || a.kind == SA_FS_Y) && sa_fs_w_compat(a.src, b)) return a;
    if ((b.kind == SA_FS_X || b.kind == SA_FS_Y) && sa_fs_w_compat(b.src, a)) return b;
    if (a.kind == SA_FS_CONST && b.kind == SA_FS_CONST) return (SaFsVal){SA_FS_CONST, 0};
    return sa_fs_none();
}

static inline SaFsVal sa_fs_eval(const char *s, const char *e, const SaFsVal tag[256]) {
    sa_trim_span(&s, &e);
    sa_unwrap_call1(&s, &e, "as_u");
    sa_unwrap_call1(&s, &e, "as_f");
    sa_unwrap_call1(&s, &e, "saturate");
    if ((size_t)(e - s) > 7 && memcmp(s, "clamp(", 6) == 0 && sa_skip_parens(s + 5) == e) {
        const char *c1 = sa_find_top(s + 6, e - 1, ',');
        if (c1) return sa_fs_eval(s + 6, c1, tag);
    }
    SaFsVal atom = sa_fs_atom(s, e, tag);
    if (atom.kind != SA_FS_NONE) return atom;
    const char *div = sa_find_top(s, e, '/');
    if (div) {
        float num = 0.0f;
        SaFsVal dt = sa_fs_atom(div + 1, e, tag);
        if (sa_is_num_literal(s, div, &num) && fabsf(num - 1.0f) < 1e-6f) {
            if (dt.kind == SA_FS_W) return (SaFsVal){SA_FS_INV_W, dt.src};
            if (dt.kind == SA_FS_INV_W) return (SaFsVal){SA_FS_W, dt.src};
        }
        SaFsVal nt = sa_fs_atom(s, div, tag);
        if ((nt.kind == SA_FS_X || nt.kind == SA_FS_Y) &&
            (dt.kind == SA_FS_CONST || (dt.kind == SA_FS_W && (dt.src == TEX_UV_FRAGCOORD || dt.src == nt.src))))
            return nt;
        return sa_fs_none();
    }
    if ((size_t)(e - s) > 5 && memcmp(s, "fma(", 4) == 0 && sa_skip_parens(s + 3) == e) {
        const char *a0 = s + 4, *end = e - 1;
        const char *c1 = sa_find_top(a0, end, ',');
        const char *c2 = c1 ? sa_find_top(c1 + 1, end, ',') : NULL;
        if (c1 && c2) {
            SaFsVal m = sa_fs_combine_mul(sa_fs_atom(a0, c1, tag), sa_fs_atom(c1 + 1, c2, tag));
            if ((m.kind == SA_FS_X || m.kind == SA_FS_Y) && sa_fs_safe_bias(c2 + 1, end, tag)) return m;
            return sa_fs_none();
        }
    }
    const char *add = sa_find_top(s, e, '+');
    if (add) {
        SaFsVal ta = sa_fs_atom(s, add, tag);
        SaFsVal tb = sa_fs_atom(add + 1, e, tag);
        if ((ta.kind == SA_FS_X || ta.kind == SA_FS_Y) && sa_fs_safe_bias(add + 1, e, tag)) return ta;
        if ((tb.kind == SA_FS_X || tb.kind == SA_FS_Y) && sa_fs_safe_bias(s, add, tag)) return tb;
        return sa_fs_none();
    }
    const char *mul = sa_find_top(s, e, '*');
    if (mul) return sa_fs_combine_mul(sa_fs_atom(s, mul, tag), sa_fs_atom(mul + 1, e, tag));
    return sa_fs_none();
}

static inline uint8_t sa_tex_uv_source(const char *call_start, const char *le, const SaFsVal tag[256]) {
    const char *lp = strchr(call_start, '(');
    if (!lp || lp >= le) return TEX_UV_CONFLICT;
    const char *rp = sa_skip_parens(lp);
    if (!rp || rp > le) return TEX_UV_CONFLICT;
    const char *comma1 = sa_find_top(lp + 1, rp - 1, ',');
    if (!comma1) return TEX_UV_CONFLICT;
    const char *arg2_s = comma1 + 1;
    const char *comma2 = sa_find_top(arg2_s, rp - 1, ',');
    const char *arg2_e = comma2 ? comma2 : rp - 1;
    sa_trim_span(&arg2_s, &arg2_e);

    if ((size_t)(arg2_e - arg2_s) > 4 && memcmp(arg2_s, "uvb(", 4) == 0 && sa_skip_parens(arg2_s + 3) == arg2_e) {
        const char *uc = sa_find_top(arg2_s + 4, arg2_e - 1, ',');
        if (uc) { arg2_s += 4; arg2_e = uc; sa_trim_span(&arg2_s, &arg2_e); }
    }
    if ((size_t)(arg2_e - arg2_s) > 5 && memcmp(arg2_s, "vec2(", 5) == 0 && sa_skip_parens(arg2_s + 4) == arg2_e) {
        const char *c = sa_find_top(arg2_s + 5, arg2_e - 1, ',');
        if (!c) return TEX_UV_CONFLICT;
        SaFsVal tu = sa_fs_eval(arg2_s + 5, c, tag);
        SaFsVal tv = sa_fs_eval(c + 1, arg2_e - 1, tag);
        if (tu.kind == SA_FS_X && tv.kind == SA_FS_Y && tu.src == tv.src && tu.src != TEX_UV_UNKNOWN)
            return tu.src;
        return TEX_UV_CONFLICT;
    }
    if ((size_t)(arg2_e - arg2_s) > 6 && memcmp(arg2_s, "ivec2(", 6) == 0 && sa_skip_parens(arg2_s + 5) == arg2_e) {
        const char *in_s = arg2_s + 6, *in_e = arg2_e - 1;
        sa_trim_span(&in_s, &in_e);
        if ((size_t)(in_e - in_s) > 5 && (memcmp(in_s, "rscf(", 5) == 0 || memcmp(in_s, "rsc(", 4) == 0)) {
            const char *rlp = strchr(in_s, '(');
            const char *rc = rlp ? sa_find_top(rlp + 1, in_e - 1, ',') : NULL;
            if (rc) {
                const char *u2s = rlp + 1, *u2e = rc;
                sa_trim_span(&u2s, &u2e);
                if ((size_t)(u2e - u2s) > 6 && memcmp(u2s, "uint2(", 6) == 0 && sa_skip_parens(u2s + 5) == u2e) {
                    const char *c = sa_find_top(u2s + 6, u2e - 1, ',');
                    if (c) {
                        SaFsVal tu = sa_fs_eval(u2s + 6, c, tag);
                        SaFsVal tv = sa_fs_eval(c + 1, u2e - 1, tag);
                        if (tu.kind == SA_FS_X && tv.kind == SA_FS_Y && tu.src == tv.src && tu.src != TEX_UV_UNKNOWN)
                            return tu.src;
                    }
                }
            }
        }
    }
    return TEX_UV_CONFLICT;
}

static inline void shader_fs_tex_uv_sources(const char *fs_src, uint8_t out_src[64]) {
    memset(out_src, 0, 64);
    if (!fs_src || sa_has_unstructured_flow(fs_src)) return;
    const char *main_p = strstr(fs_src, "void main()");
    if (!main_p) return;

    SaFsVal tag[256];
    memset(tag, 0, sizeof tag);

    SaFlow flow = {0};
    for (const char *line = main_p; *line && !flow.overflow; ) {
        const char *le = sa_stmt_end(line);
        const char *p = sa_skip_ws(line);
        const char *next = sa_advance(p, le);
        bool in_branch = false;
        if (!sa_flow_step(&flow, &p, le, &in_branch)) { line = next; continue; }
        if (!in_branch && strncmp(p, "break", 5) == 0 && !sa_ident_char(p[5])) break;

        for (const char *q = p; q < le; q++) {
            if (*q == 't' && q[1] >= '0' && q[1] <= '9' && (q == p || !sa_ident_char(q[-1]))) {
                const char *np = q + 1;
                unsigned slot = 0;
                if (sa_parse_uint(&np, &slot) && slot < 64 && !sa_ident_char(*np)) {
                    if (q - p >= 12 && memcmp(q - 12, "textureSize(", 12) == 0) { q = np - 1; continue; }
                    const char *call = NULL;
                    if (q - p >= 8 && memcmp(q - 8, "texture(", 8) == 0) call = q - 8;
                    else if (q - p >= 11 && memcmp(q - 11, "textureLod(", 11) == 0) call = q - 11;
                    else if (q - p >= 11 && memcmp(q - 11, "texelFetch(", 11) == 0) call = q - 11;
                    uint8_t uv = call ? sa_tex_uv_source(call, le, tag) : TEX_UV_CONFLICT;
                    if (out_src[slot] == TEX_UV_UNKNOWN) out_src[slot] = uv;
                    else if (out_src[slot] != uv) out_src[slot] = TEX_UV_CONFLICT;
                    q = np - 1;
                }
            }
        }

        if (p < le && p[0] == 'r') {
            const char *q = p;
            unsigned rd = 0;
            if (sa_parse_reg(&q, &rd)) {
                q = sa_skip_ws(q);
                if (*q == '=' && q[1] != '=')
                    tag[rd] = in_branch ? sa_fs_none() : sa_fs_eval(q + 1, le, tag);
            }
        }
        line = next;
    }
    if (flow.overflow) memset(out_src, 0, 64);
}

static inline uint64_t shader_own_pixel_mask_from_info(const uint8_t tex_uv_source[64], int ntex, uint32_t clip_v_mask) {
    uint64_t mask = 0;
    for (int i = 0; i < ntex && i < 64; i++) {
        uint8_t s = tex_uv_source[i];
        if (s == TEX_UV_FRAGCOORD ||
            (s >= TEX_UV_VARYING_BASE && s < TEX_UV_VARYING_BASE + 32 &&
             (clip_v_mask & (1u << (s - TEX_UV_VARYING_BASE)))))
            mask |= 1ull << i;
    }
    return mask;
}

// ================================================================== 3. Structural rigid instanced VS culling verifier

enum {
    SA_RC_NONE = 0,
    SA_RC_POS,
    SA_RC_MAT,
    SA_RC_CB3,
    SA_RC_WORLD_PART,
    SA_RC_CLIP_PART,
};

typedef struct {
    uint8_t kind;
    uint8_t attr;
    uint8_t base;
    uint8_t mask;
} SaRcVal;

static inline SaRcVal sa_rc_none(void) { return (SaRcVal){SA_RC_NONE, 0, 0, 0}; }

static inline SaRcVal sa_rc_atom(const char *s, const char *e, const SaRcVal reg_val[256]) {
    sa_trim_span(&s, &e);
    sa_unwrap_call1(&s, &e, "as_u");
    sa_unwrap_call1(&s, &e, "as_f");
    if (s < e && s[0] == 'a' && s[1] >= '0' && s[1] <= '9') {
        const char *q = s + 1;
        unsigned a = 0, c = 0;
        if (sa_parse_uint(&q, &a) && *q == '[' && (q++, sa_parse_uint(&q, &c)) && *q == ']' && q + 1 == e) {
            if (a == 0 && c < 3) return (SaRcVal){SA_RC_POS, 0, 0, (uint8_t)c};
            if (a >= 1 && a < 16 && c < 4) return (SaRcVal){SA_RC_MAT, (uint8_t)a, 0, (uint8_t)c};
        }
    }
    if ((size_t)(e - s) >= 9 && memcmp(s, "cb3[", 4) == 0) {
        const char *q = s + 4;
        unsigned row = 0, c = 0;
        if (sa_parse_uint(&q, &row) && row <= 15 && *q == ']' && q[1] == '[' &&
            (q += 2, sa_parse_uint(&q, &c)) && c < 4 && *q == ']' && q + 1 == e) {
            return (SaRcVal){SA_RC_CB3, (uint8_t)row, 0, (uint8_t)c};
        }
    }
    unsigned r = 0;
    const char *p = s;
    if (sa_parse_reg(&p, &r) && p == e) return reg_val[r];
    return sa_rc_none();
}

static inline SaRcVal sa_rc_mul(SaRcVal a, SaRcVal b) {
    if (a.kind == SA_RC_POS && b.kind == SA_RC_MAT && a.mask == b.mask && a.mask < 3)
        return (SaRcVal){SA_RC_WORLD_PART, b.attr, 0, (uint8_t)(1u << a.mask)};
    if (b.kind == SA_RC_POS && a.kind == SA_RC_MAT && a.mask == b.mask && b.mask < 3)
        return (SaRcVal){SA_RC_WORLD_PART, a.attr, 0, (uint8_t)(1u << b.mask)};
    if (a.kind == SA_RC_WORLD_PART && a.mask == 0xFu && b.kind == SA_RC_CB3 && b.mask < 3 && a.attr > b.mask)
        return (SaRcVal){SA_RC_CLIP_PART, b.attr, (uint8_t)(a.attr - b.mask), (uint8_t)(1u << b.mask)};
    if (b.kind == SA_RC_WORLD_PART && b.mask == 0xFu && a.kind == SA_RC_CB3 && a.mask < 3 && b.attr > a.mask)
        return (SaRcVal){SA_RC_CLIP_PART, a.attr, (uint8_t)(b.attr - a.mask), (uint8_t)(1u << a.mask)};
    return sa_rc_none();
}

static inline SaRcVal sa_rc_add(SaRcVal a, SaRcVal b) {
    if (a.kind == SA_RC_MAT && a.mask == 3 && b.kind == SA_RC_WORLD_PART && a.attr == b.attr)
        a = (SaRcVal){SA_RC_WORLD_PART, a.attr, 0, 0x8u};
    if (b.kind == SA_RC_MAT && b.mask == 3 && a.kind == SA_RC_WORLD_PART && a.attr == b.attr)
        b = (SaRcVal){SA_RC_WORLD_PART, b.attr, 0, 0x8u};
    if (a.kind == SA_RC_WORLD_PART && b.kind == SA_RC_WORLD_PART && a.attr == b.attr && !(a.mask & b.mask))
        return (SaRcVal){SA_RC_WORLD_PART, a.attr, 0, (uint8_t)(a.mask | b.mask)};
    if (a.kind == SA_RC_CB3 && a.mask == 3 && b.kind == SA_RC_CLIP_PART && a.attr == b.attr)
        a = (SaRcVal){SA_RC_CLIP_PART, a.attr, b.base, 0x8u};
    if (b.kind == SA_RC_CB3 && b.mask == 3 && a.kind == SA_RC_CLIP_PART && a.attr == b.attr)
        b = (SaRcVal){SA_RC_CLIP_PART, b.attr, a.base, 0x8u};
    if (a.kind == SA_RC_CLIP_PART && b.kind == SA_RC_CLIP_PART &&
        a.attr == b.attr && a.base == b.base && !(a.mask & b.mask))
        return (SaRcVal){SA_RC_CLIP_PART, a.attr, a.base, (uint8_t)(a.mask | b.mask)};
    return sa_rc_none();
}

static inline SaRcVal sa_rc_eval(const char *s, const char *e, const SaRcVal reg_val[256]) {
    sa_trim_span(&s, &e);
    sa_unwrap_call1(&s, &e, "as_u");
    sa_unwrap_call1(&s, &e, "as_f");
    SaRcVal atom = sa_rc_atom(s, e, reg_val);
    if (atom.kind != SA_RC_NONE) return atom;
    if ((size_t)(e - s) > 5 && memcmp(s, "fma(", 4) == 0 && sa_skip_parens(s + 3) == e) {
        const char *a0 = s + 4, *end = e - 1;
        const char *c1 = sa_find_top(a0, end, ',');
        const char *c2 = c1 ? sa_find_top(c1 + 1, end, ',') : NULL;
        if (c1 && c2) {
            SaRcVal m = sa_rc_mul(sa_rc_atom(a0, c1, reg_val), sa_rc_atom(c1 + 1, c2, reg_val));
            return sa_rc_add(m, sa_rc_atom(c2 + 1, end, reg_val));
        }
    }
    const char *add = sa_find_top(s, e, '+');
    if (add) return sa_rc_add(sa_rc_atom(s, add, reg_val), sa_rc_atom(add + 1, e, reg_val));
    const char *mul = sa_find_top(s, e, '*');
    if (mul) return sa_rc_mul(sa_rc_atom(s, mul, reg_val), sa_rc_atom(mul + 1, e, reg_val));
    return sa_rc_none();
}

static inline uint8_t shader_rigid_cull_attr(const char *vs_src, uint8_t *out_cb3_row) {
    if (out_cb3_row) *out_cb3_row = 3;
    if (!vs_src || sa_has_unstructured_flow(vs_src)) return 0;
    const char *main_p = strstr(vs_src, "void main()");
    if (!main_p) return 0;

    SaRcVal reg_val[256];
    memset(reg_val, 0, sizeof reg_val);
    SaRcVal pos_out[4];
    memset(pos_out, 0, sizeof pos_out);

    SaFlow flow = {0};
    for (const char *line = main_p; *line && !flow.overflow; ) {
        const char *le = sa_stmt_end(line);
        const char *p = sa_skip_ws(line);
        const char *next = sa_advance(p, le);
        bool in_branch = false;
        if (!sa_flow_step(&flow, &p, le, &in_branch)) { line = next; continue; }
        if (!in_branch && strncmp(p, "break", 5) == 0 && !sa_ident_char(p[5])) break;
        if (p < le && strncmp(p, "gl_Position[", 12) == 0) {
            const char *q = p + 12;
            unsigned c = 0;
            if (sa_parse_uint(&q, &c) && c < 4 && strncmp(q, "] =", 3) == 0) {
                if (in_branch) return 0;
                pos_out[c] = sa_rc_eval(q + 3, le, reg_val);
            }
        } else if (p < le && p[0] == 'r') {
            const char *q = p;
            unsigned rd = 0;
            if (sa_parse_reg(&q, &rd)) {
                q = sa_skip_ws(q);
                if (*q == '=' && q[1] != '=')
                    reg_val[rd] = in_branch ? sa_rc_none() : sa_rc_eval(q + 1, le, reg_val);
            }
        }
        line = next;
    }
    if (flow.overflow) return 0;

    uint8_t base = pos_out[0].base;
    uint8_t row0 = pos_out[0].attr;
    if (base < 1 || base > 13 || row0 > 12) return 0;
    for (unsigned c = 0; c < 4; c++) {
        if (pos_out[c].kind != SA_RC_CLIP_PART || pos_out[c].attr != (uint8_t)(row0 + c) ||
            pos_out[c].base != base || pos_out[c].mask != 0xFu)
            return 0;
    }
    if (out_cb3_row) *out_cb3_row = row0;
    return base;
}
