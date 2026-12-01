// [XCDE] T-CPU-WRITERS: XCDE's character point writers run on the CPU (exec.c draw_, cw_draw).
//
// Each visible character costs a chain of one-vertex-per-point draws whose vertex shader only stores into guest memory:
// a position-history / morph chain (32-byte records indexed by a1.w) and per-vertex skinning matrices (48 bytes per
// point into one of two shared 384,000-byte arenas). Every one of them was its own render pass with a barrier on each
// side, the arena reuse between characters forced the passes into order, and in a crowded view they split the G-buffer
// pass dozens of times (user capture: 101 writer passes, 2.99 ms of GPU a frame at 4K). Their inputs are vertex streams
// and constant buffers the CPU wrote, so the worker runs the same instructions here (cpu_writers_gen.h, generated from
// the translator's GLSL of each fingerprinted program) and the draw is dropped from the command stream. exec.c then
// serves the vertex fetches of the written ranges from snapshots (cw_override) - see the T-CPU-WRITERS notes there.
#pragma once
#include <immintrin.h>
#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    const uint32_t *cb[18];   // guest constant buffers of the vertex stage (NULL: unbound)
    uint64_t cb_words[18];    // words bound (reads past them return 0, as the zero-filled GPU copy)
    uint32_t drv[0x210 / 4];  // c0: zeros plus the storage-buffer table at 0x110 (exec.c cbuf_info)
    float a0[4];
    uint32_t a1[4];
    uint32_t vid;
    uint32_t *heap;           // the guest heap (HEAP_BASE) as words
    uint64_t heap_words;
    uint64_t lo, hi;          // words stored: [lo, hi)
    bool bad;                 // an access outside the heap
} CwCtx;

typedef struct {
    uint64_t fingerprint;
    void (*run)(CwCtx *c), (*run_fma)(CwCtx *c);  // (run_fma: hardware FMA, as the GPU's fma; run: a * b + c)
    uint32_t attr_mask, uint_attr_mask;  // inputs; which of them are uvec4
    int sparse;                          // 1: 32-byte records indexed by a1.w, else 48 bytes per vertex
} CwProgram;

static inline uint32_t cw_fu(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float cw_uf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t cw_idu(uint32_t u) { return u; }
static inline float cw_idf(float f) { return f; }
#define CW_AS_U(x) _Generic((x), float: cw_fu, default: cw_idu)(x)
#define CW_AS_F(x) _Generic((x), float: cw_idf, default: cw_uf)(x)
#define CW_RSQ(x) (1.0f / sqrtf(x))
static inline uint32_t cw_f2u(float x) {  // uint(clamp(trunc(x), 0, 4294967040)) with NaN -> 0
    if (!(x > 0.0f)) return 0;
    if (x >= 4294967040.0f) return 4294967040u;
    return (uint32_t)truncf(x);
}
#define CW_F2U(x) cw_f2u(x)
static inline uint32_t cw_bfe_u(uint32_t v, uint32_t ctl) {
    uint32_t pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu;
    if (len == 0u || pos >= 32u) return 0u;
    if (len > 32u - pos) len = 32u - pos;
    return len == 32u ? v : (v >> pos) & ((1u << len) - 1u);
}
static inline uint32_t cw_cbw(const CwCtx *c, int n, uint32_t len, uint32_t vec, uint32_t comp) {
    if (vec > len - 1) vec = len - 1;  // (cbr clamps the vec4 index to the declared array)
    uint64_t w = (uint64_t)vec * 4 + comp;
    if (n == 0) return w < sizeof c->drv / 4 ? c->drv[w] : 0u;
    return c->cb[n] && w < c->cb_words[n] ? c->cb[n][w] : 0u;
}
#define CW_CB(c, n, len, vec, comp) cw_cbw(c, n, len, (uint32_t)(vec), comp)
#define CW_CBR(c, n, len, off) cw_cbw(c, n, len, (uint32_t)(off) >> 4, ((uint32_t)(off) >> 2) & 3u)
static inline uint32_t cw_ld(CwCtx *c, uint64_t w) {
    if (w >= c->heap_words) { c->bad = true; return 0u; }
    return c->heap[w];
}
static inline void cw_st(CwCtx *c, uint64_t w, uint32_t v) {
    if (w >= c->heap_words) { c->bad = true; return; }
    c->heap[w] = v;
    if (w < c->lo) c->lo = w;
    if (w + 1 > c->hi) c->hi = w + 1;
}
#define CW_LD(c, w) cw_ld(c, (uint64_t)(w))
#define CW_ST(c, w, v) cw_st(c, (uint64_t)(w), (v))

// x86-64-v2 (the build baseline) has no FMA instruction: fmaf() there is a slow library routine. The bodies are built
// twice - with the FMA instruction (used when the CPU has AVX2, whose CPUs all have FMA3) and with a * b + c.
#if defined(__x86_64__) || defined(_M_X64)
#define CW_FN(n) n##_fma
#define CW_FMA(a, b, c) __builtin_fmaf(a, b, c)
#define CW_ATTR __attribute__((target("fma")))
#else
#define CW_FN(n) n##_fma
#define CW_FMA(a, b, c) fmaf(a, b, c)
#define CW_ATTR
#endif
#include "cpu_writers_gen.h"
#undef CW_FN
#undef CW_FMA
#undef CW_ATTR
#define CW_FN(n) n
#define CW_FMA(a, b, c) ((a) * (b) + (c))
#define CW_ATTR
#define CW_EMIT_TABLE
#include "cpu_writers_gen.h"
#undef CW_EMIT_TABLE

static const CwProgram *cw_find(uint64_t fingerprint) {
    for (size_t i = 0; i < sizeof cw_programs / sizeof cw_programs[0]; i++)
        if (cw_programs[i].fingerprint == fingerprint) return &cw_programs[i];
    return NULL;
}

// One vertex attribute from guest memory, as the vertex fetch would give it: floats for the float / normalized /
// scaled formats, raw integers for the integer ones; missing components (0, 0, 0, 1). false: a format not handled here.
static inline float cw_h2f(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    if (e == 0) { float d = (float)m * 5.9604644775390625e-8f; return s ? -d : d; }
    if (e == 31) return cw_uf(s | 0x7F800000u | (m << 13));
    return cw_uf(s | ((e + 112u) << 23) | (m << 13));
}
static bool cw_fetch(VkFormat fmt, const uint8_t *p, bool want_uint, float f[4], uint32_t u[4]) {
    f[0] = f[1] = f[2] = 0.0f; f[3] = 1.0f;
    u[0] = u[1] = u[2] = 0u; u[3] = 1u;
    int n = 0, kind = 0;  // kind: 0 float32, 1 half, 2 unorm8, 3 snorm8, 4 uint8, 5 unorm16, 6 snorm16, 7 uint16, 8 uint32
    switch (fmt) {
    case VK_FORMAT_R32_SFLOAT: n = 1; kind = 0; break;
    case VK_FORMAT_R32G32_SFLOAT: n = 2; kind = 0; break;
    case VK_FORMAT_R32G32B32_SFLOAT: n = 3; kind = 0; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: n = 4; kind = 0; break;
    case VK_FORMAT_R16G16_SFLOAT: n = 2; kind = 1; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: n = 4; kind = 1; break;
    case VK_FORMAT_R8G8B8A8_UNORM: n = 4; kind = 2; break;
    case VK_FORMAT_R8G8_UNORM: n = 2; kind = 2; break;
    case VK_FORMAT_R8G8B8A8_SNORM: n = 4; kind = 3; break;
    case VK_FORMAT_R8G8B8A8_UINT: n = 4; kind = 4; break;
    case VK_FORMAT_R8G8_UINT: n = 2; kind = 4; break;
    case VK_FORMAT_R8_UINT: n = 1; kind = 4; break;
    case VK_FORMAT_R16G16B16A16_UNORM: n = 4; kind = 5; break;
    case VK_FORMAT_R16G16_UNORM: n = 2; kind = 5; break;
    case VK_FORMAT_R16G16B16A16_SNORM: n = 4; kind = 6; break;
    case VK_FORMAT_R16G16_SNORM: n = 2; kind = 6; break;
    case VK_FORMAT_R16G16B16A16_UINT: n = 4; kind = 7; break;
    case VK_FORMAT_R16G16_UINT: n = 2; kind = 7; break;
    case VK_FORMAT_R16_UINT: n = 1; kind = 7; break;
    case VK_FORMAT_R32_UINT: n = 1; kind = 8; break;
    case VK_FORMAT_R32G32_UINT: n = 2; kind = 8; break;
    case VK_FORMAT_R32G32B32A32_UINT: n = 4; kind = 8; break;
    default: return false;
    }
    bool is_uint = kind == 4 || kind == 7 || kind == 8;
    if (is_uint != want_uint) return false;
    for (int i = 0; i < n; i++) {
        switch (kind) {
        case 0: memcpy(&f[i], p + 4 * i, 4); break;
        case 1: { uint16_t h; memcpy(&h, p + 2 * i, 2); f[i] = cw_h2f(h); break; }
        case 2: f[i] = (float)p[i] / 255.0f; break;
        case 3: { float v = (float)(int8_t)p[i] / 127.0f; f[i] = v < -1.0f ? -1.0f : v; break; }
        case 4: u[i] = p[i]; break;
        case 5: { uint16_t h; memcpy(&h, p + 2 * i, 2); f[i] = (float)h / 65535.0f; break; }
        case 6: { int16_t h; memcpy(&h, p + 2 * i, 2); float v = (float)h / 32767.0f; f[i] = v < -1.0f ? -1.0f : v; break; }
        case 7: { uint16_t h; memcpy(&h, p + 2 * i, 2); u[i] = h; break; }
        case 8: memcpy(&u[i], p + 4 * i, 4); break;
        }
    }
    return true;
}
static uint32_t cw_format_bytes(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8_UINT: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R16_UINT: return 2;
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R32_UINT: return 4;
    case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32G32_UINT: return 8;
    case VK_FORMAT_R32G32B32_SFLOAT: return 12;
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: return 16;
    default: return 0;
    }
}

// ---- the points of one draw, split across helper threads (fork / join; the caller runs a share too). Points are
// independent on the GPU (each stores its own record), so any split gives the GPU's result.
typedef struct {
    void (*run)(CwCtx *c);
    const CwCtx *proto;        // constant buffers, c0, heap (lo / hi / bad: per thread)
    const uint8_t *src[2];
    VkFormat fmt[2];
    uint32_t stride[2], first, count;
} CwJob;
#define CW_CHUNK 64u
// cw_state: generation (24 bits) | chunks (20) | next chunk (20). A chunk is claimed by a CAS that checks the generation,
// so a helper that wakes late for a finished job claims nothing (and never uses what it copied of a later job).
static CwJob cw_job;
static _Atomic uint64_t cw_state;
static _Atomic uint32_t cw_job_done;
static _Atomic uint64_t cw_job_lo, cw_job_hi;
static _Atomic bool cw_job_bad;
static int cw_helpers = -1;
static pthread_mutex_t cw_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cw_cv = PTHREAD_COND_INITIALIZER;
#define CW_GEN(w) ((w) >> 40)
#define CW_CHUNKS(w) (((w) >> 20) & 0xFFFFFu)
#define CW_NEXT(w) ((w) & 0xFFFFFu)

static void cw_run_points(const CwJob *j, uint32_t v0, uint32_t v1, CwCtx *c) {
    uint32_t tu[4];
    float tf[4];
    c->a0[0] = c->a0[1] = c->a0[2] = 0.0f; c->a0[3] = 1.0f;  // (unbound inputs: (0, 0, 0, 1))
    c->a1[0] = c->a1[1] = c->a1[2] = 0u; c->a1[3] = 1u;
    for (uint32_t v = v0; v < v1; v++) {
        c->vid = j->first + v;
        if (j->src[0]) cw_fetch(j->fmt[0], j->src[0] + (uint64_t)c->vid * j->stride[0], false, c->a0, tu);
        if (j->src[1]) cw_fetch(j->fmt[1], j->src[1] + (uint64_t)c->vid * j->stride[1], true, tf, c->a1);
        j->run(c);
    }
}
static bool cw_claim(uint64_t gen, uint32_t *k) {
    uint64_t w = atomic_load_explicit(&cw_state, memory_order_acquire);
    for (;;) {
        if (CW_GEN(w) != gen || CW_NEXT(w) >= CW_CHUNKS(w)) return false;
        if (atomic_compare_exchange_weak_explicit(&cw_state, &w, w + 1, memory_order_acq_rel, memory_order_acquire)) {
            *k = (uint32_t)CW_NEXT(w);
            return true;
        }
    }
}
static void cw_take_chunks(uint64_t gen) {
    CwJob j = cw_job;  // (may be torn if the job is already over: then no claim below succeeds and it is not used)
    uint32_t k, done = 0;
    if (!cw_claim(gen, &k)) return;
    j = cw_job;        // (a claim succeeded: the job is live and its fields stay put until this chunk is counted)
    CwCtx c = *j.proto;
    c.lo = ~0ull; c.hi = 0; c.bad = false;
    do {
        uint32_t v0 = k * CW_CHUNK, v1 = v0 + CW_CHUNK < j.count ? v0 + CW_CHUNK : j.count;
        cw_run_points(&j, v0, v1, &c);
        done++;
    } while (cw_claim(gen, &k));
    uint64_t cur = atomic_load(&cw_job_lo);
    while (c.lo < cur && !atomic_compare_exchange_weak(&cw_job_lo, &cur, c.lo)) {}
    cur = atomic_load(&cw_job_hi);
    while (c.hi > cur && !atomic_compare_exchange_weak(&cw_job_hi, &cur, c.hi)) {}
    if (c.bad) atomic_store(&cw_job_bad, true);
    atomic_fetch_add_explicit(&cw_job_done, done, memory_order_release);
}
static void *cw_helper(void *arg) {
    (void)arg;
    uint64_t seen = 0;
    for (;;) {
        uint64_t g;
        int spins = 0;
        while ((g = CW_GEN(atomic_load_explicit(&cw_state, memory_order_acquire))) == seen) {
            if (++spins < 20000) { _mm_pause(); continue; }  // (a frame's writers come in bursts: stay awake ~0.1 ms)
            pthread_mutex_lock(&cw_mu);
            while (CW_GEN(atomic_load(&cw_state)) == seen) pthread_cond_wait(&cw_cv, &cw_mu);
            pthread_mutex_unlock(&cw_mu);
            spins = 0;
        }
        seen = g;
        cw_take_chunks(g);
    }
    return NULL;
}
// runs the job: out lo / hi / bad as one sequential run would leave them. Points are independent on the GPU (each
// stores its own record), so any split gives its result; the caller passes threads = false for read-modify-write.
static void cw_run_job(const CwJob *job, bool threads, uint64_t *lo, uint64_t *hi, bool *bad) {
    if (cw_helpers < 0) {
        const char *e = getenv("XCDE_CPU_WRITER_THREADS");
        int n = e ? atoi(e) : 3;
        cw_helpers = 0;
        for (int i = 0; i < n && i < 15; i++) {
            pthread_t t;
            if (pthread_create(&t, NULL, cw_helper, NULL)) break;
            pthread_detach(t);
            cw_helpers++;
        }
    }
    uint32_t chunks = (job->count + CW_CHUNK - 1) / CW_CHUNK;
    if (!threads || !cw_helpers || chunks < 2 || chunks > 0xFFFFFu) {
        CwCtx c = *job->proto;
        c.lo = ~0ull; c.hi = 0; c.bad = false;
        cw_run_points(job, 0, job->count, &c);
        *lo = c.lo; *hi = c.hi; *bad = c.bad;
        return;
    }
    cw_job = *job;
    atomic_store(&cw_job_done, 0);
    atomic_store(&cw_job_lo, ~0ull);
    atomic_store(&cw_job_hi, 0);
    atomic_store(&cw_job_bad, false);
    uint64_t gen = (CW_GEN(atomic_load(&cw_state)) + 1) & 0xFFFFFFu;
    if (!gen) gen = 1;
    pthread_mutex_lock(&cw_mu);
    atomic_store_explicit(&cw_state, gen << 40 | (uint64_t)chunks << 20, memory_order_release);
    pthread_cond_broadcast(&cw_cv);
    pthread_mutex_unlock(&cw_mu);
    cw_take_chunks(gen);
    while (atomic_load_explicit(&cw_job_done, memory_order_acquire) < chunks) _mm_pause();
    *lo = atomic_load(&cw_job_lo); *hi = atomic_load(&cw_job_hi); *bad = atomic_load(&cw_job_bad);
}
