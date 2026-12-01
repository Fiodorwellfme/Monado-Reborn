// [XCDE] T-LINUX-THREE: adapted from weeping-of-the-empire fe2345e8 (deferred command recording, see vkq.h).
// Copyright (c) 2026 daniel-madrid-07. MIT; third_party/weeping-of-the-empire/LICENSE.
// Ordered recording only; submission and descriptor ownership remain on the producer.
#include <SDL3/SDL_timer.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <immintrin.h>
#include "../../fast_sync.h"
#include "../../platform.h"
#include "vk.h"
#include "vkq.h"
// vkq_impl.h: deferred command recording (vkq.h), included once at the end of exec.c. The real Vulkan functions are
// called as "(vkCmdX)(...)", which the function-like macros of vkq.h leave alone.
// Ring: variable-size records (16-byte multiples) in one bounded buffer, monotonic byte counters q_w (published by the
// producer = whoever holds the backend lock and records, as before) and q_r (the record thread). Order is kept exactly,
// so the command buffers come out as if recorded inline. vkq_drain() waits for q_r to reach the producer's position.
// ring size: LARECOMP_VKQ_RING_MB (power of two, default 4): a ring larger than the caches makes every record a cold
// line on both threads
static uint64_t q_size = 4ull << 20;
#define Q_SIZE q_size
enum {
    QOP_WRAP, QOP_BEGIN, QOP_END, QOP_DRAW, QOP_DRAWIDX, QOP_DRAWIDX_IND, QOP_DRAWIDX_IND_COUNT, QOP_DISPATCH, QOP_PIPE, QOP_SETS, QOP_PUSH, QOP_VBUF, QOP_IBUF,
    QOP_POLYMODE, QOP_BLENDE, QOP_BLENDEQ, QOP_WMASK,
    QOP_VIEWPORT, QOP_SCISSOR, QOP_BLENDC, QOP_DBIAS, QOP_DBIAS_EN, QOP_DTEST, QOP_DWRITE, QOP_DCMP, QOP_STEST, QOP_SOP, QOP_SCMASK,
    QOP_SWMASK, QOP_SREF, QOP_CULL, QOP_FRONT, QOP_TOPO, QOP_RESTART, QOP_BEGINR, QOP_ENDR, QOP_BARRIER, QOP_CPBUF, QOP_CPIMG,
    QOP_CPB2I, QOP_CPI2B, QOP_BLIT, QOP_RESOLVE, QOP_CLRCOL, QOP_CLRDS, QOP_CLRATT, QOP_QRESET, QOP_TS, QOP_FBL, QOP_SUBMIT,
    QOP_VBUF2, QOP_SETW, QOP_QBEGIN, QOP_QEND, QOP_MARK, QOP_FILL, QOP_CHECKPOINT, QOP_PUSH_DESC, QOP_PUSH_DESC_COMPACT, QOP_DISPATCH_IND
};
typedef struct { uint32_t op, size; VkCommandBuffer cb; } QHdr;   // size: whole record, header included
static uint8_t *q_buf;
// [XCDE] Separate producer/consumer atomics onto distinct 64-byte cache lines to prevent false sharing.
static _Alignas(64) _Atomic uint64_t q_w;
static _Alignas(64) _Atomic uint64_t q_r;
static _Alignas(64) uint64_t q_wl, q_r_cached;  // producer-only write cursor & cached consumer read cursor
static QHdr *q_cur;
static _Alignas(64) _Atomic int q_sleeping;
static _Alignas(64) _Atomic int q_drain_wait;
static _Alignas(64) _Atomic int q_space_wait;
static FastMutex q_mu = FAST_MUTEX_INIT, q_dmu = FAST_MUTEX_INIT;
static FastCond q_cv = FAST_COND_INIT, q_dcv = FAST_COND_INIT;
static _Atomic int q_state = -1;         // -1 unknown, 0 off, 1 on
static uint64_t q_stat_recs, q_stat_drains, q_stat_drain_ns, q_stat_full_ns, q_stat_wakes;
static int q_spin = -1, q_batch = -1;   // LARECOMP_VKQ_SPIN (pause loops before the record thread sleeps, default 0),
                                        // LARECOMP_VKQ_BATCH (records per wake-up, default 64): d42_q1 spun 4000 = 62 % of a
                                        // core for 28 % of work, which costs clock under the Deck's 15 W cap
static _Atomic uint64_t q_stat_busy_ns; // [XCDE] elapsed recording time in nanoseconds

static void *q_main(void *arg);
int vkq_enabled(void) {
    if (q_state < 0) {
        const char *e = getenv("LARECOMP_VKQ");
        q_state = e ? *e == '1' : 1;  // [XCDE] on by default on Linux and Windows (LARECOMP_VKQ=0 disables)
        e = getenv("LARECOMP_VKQ_SPIN");
        q_spin = e ? atoi(e) : 0;   // (d51/d52: 0 vs 200 = same fps (58.1-58.8 both); 0 keeps the core idle when the frame is capped)
        e = getenv("LARECOMP_VKQ_BATCH");
        // (Windows default 512 since 2026-10-25, Kakariko 120 cap: wakes 4,194 -> 1,032 a frame, the render thread's
        // ntdll under draw_ 0.31 -> 0.08 ms, render -0.17 ms; elsewhere 64, unmeasured on the Deck)
#ifdef _WIN32
        q_batch = e && atoi(e) > 0 ? atoi(e) : 512;
#else
        q_batch = e && atoi(e) > 0 ? atoi(e) : 256;
#endif
        if (q_batch > 4096) q_batch = 4096;
        if (q_state) {
            e = getenv("LARECOMP_VKQ_RING_MB");
            if (e && atoi(e) > 0) { unsigned mb = (unsigned)atoi(e); if (mb > 64) mb = 64; q_size = 1ull << 20; while (q_size < (uint64_t)mb << 20) q_size <<= 1; }
            q_buf = malloc(Q_SIZE);
            if (!q_buf) q_state = 0;
            else {
                pthread_t t;
                if (pthread_create(&t, NULL, q_main, NULL)) { free(q_buf); q_buf = NULL; q_state = 0; }
                else pthread_detach(t);
                LOG("[vkq] deferred command recording on (record thread, ring %llu MB)\n", (unsigned long long)(q_size >> 20));
            }
        }
    }
    return q_state;
}
static inline void q_pause(void) {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#endif
}
static void q_wake(void);
// room for n more bytes after q_wl
static void q_wait_space(uint64_t n) {
    if (q_wl + n - q_r_cached <= Q_SIZE) return;
    q_r_cached = atomic_load_explicit(&q_r, memory_order_acquire);
    if (q_wl + n - q_r_cached <= Q_SIZE) return;
    uint64_t t0 = plat_now_ns();
    // Publish current writes so the record thread can drain and free space.
    atomic_store_explicit(&q_w, q_wl, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&q_sleeping, memory_order_acquire)) q_wake();
    fast_mutex_lock(&q_dmu);
    atomic_store_explicit(&q_space_wait, 1, memory_order_seq_cst);
    while (q_wl + n - (q_r_cached = atomic_load_explicit(&q_r, memory_order_seq_cst)) > Q_SIZE) {
        if (atomic_load_explicit(&q_sleeping, memory_order_acquire)) q_wake();
        fast_cond_wait(&q_dcv, &q_dmu);
    }
    atomic_store_explicit(&q_space_wait, 0, memory_order_release);
    fast_mutex_unlock(&q_dmu);
    q_stat_full_ns += plat_now_ns() - t0;
}
static void *q_alloc(uint32_t op, VkCommandBuffer cb, size_t payload) {
    uint64_t size = (sizeof(QHdr) + payload + 15) & ~15ull;
    if (size > Q_SIZE - sizeof(QHdr)) FATAL("[vkq] command record exceeds ring capacity\n");
    uint64_t pos = q_wl & (Q_SIZE - 1);
    if (pos + size > Q_SIZE) {   // no room before the end: a wrap record, then from 0
        q_wait_space(Q_SIZE - pos + size);
        QHdr *w = (QHdr *)(q_buf + pos);
        w->op = QOP_WRAP;
        w->size = (uint32_t)(Q_SIZE - pos);
        q_wl += Q_SIZE - pos;
        pos = 0;
    } else q_wait_space(size);
    q_cur = (QHdr *)(q_buf + pos);
    q_cur->op = op;
    q_cur->size = (uint32_t)size;
    q_cur->cb = cb;
    return q_cur + 1;
}
static void q_wake(void) {
    // [XCDE] Claim this wake once; repeated signals can otherwise starve the waking worker.
    if (!atomic_exchange_explicit(&q_sleeping, 0, memory_order_acq_rel)) return;
    q_stat_wakes++;
    fast_mutex_lock(&q_mu);
    fast_cond_signal(&q_cv);
    fast_mutex_unlock(&q_mu);
}
static void q_commit(void) {
    q_wl += q_cur->size;
    q_stat_recs++;
    // (release, not seq-cst: an xchg per record. A lost wake-up - the store passing the q_sleeping load - only delays the
    // replay to the next commit or drain; vkq_drain fences before its q_sleeping check, so it always wakes it)
    atomic_store_explicit(&q_w, q_wl, memory_order_release);
    // (the record thread sleeps only with the ring empty, so q_wl - q_r = what was queued since it slept)
    if (atomic_load(&q_sleeping) && q_wl - atomic_load_explicit(&q_r, memory_order_relaxed) >= (uint64_t)q_batch * 32) q_wake();
}
void vkq_drain(void) {
    if (q_state <= 0) return;
    uint64_t target = atomic_load_explicit(&q_w, memory_order_acquire);
    if (atomic_load(&q_r) >= target) return;
    // (fence: the q_w release store must be visible before q_sleeping is read, or the record thread can fall asleep
    // between them with work queued and both threads wait forever: the user's 2026-10-19 16:23 freeze, minidump)
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load(&q_sleeping)) q_wake();
    uint64_t t0 = SDL_GetTicksNS();
    uint64_t r_now = atomic_load_explicit(&q_r, memory_order_acquire);
    if (r_now < target && target - r_now <= 4096u) {
        for (int i = 0; i < 64 && atomic_load_explicit(&q_r, memory_order_acquire) < target; i++) q_pause();
    }
    if (atomic_load_explicit(&q_r, memory_order_acquire) < target) {
        fast_mutex_lock(&q_dmu);
        atomic_store(&q_drain_wait, 1);
        while (atomic_load(&q_r) < target) {
            if (atomic_load(&q_sleeping)) q_wake();   // (a record thread asleep with work queued would never broadcast)
            fast_cond_wait(&q_dcv, &q_dmu);
        }
        atomic_store(&q_drain_wait, 0);
        fast_mutex_unlock(&q_dmu);
    }
    q_stat_drains++;
    q_stat_drain_ns += SDL_GetTicksNS() - t0;
}
// stats for the "[vk]" line: records, drains + their wait, record-thread busy time; then reset
void vkq_stats(char *out, size_t n) {
    if (q_state <= 0) { if (n) out[0] = 0; return; }
    snprintf(out, n, " | vkq %llu recs, %llu wakes, %llu drains %.0f ms, full %.0f ms, rec busy %.0f ms", (unsigned long long)q_stat_recs,
             (unsigned long long)q_stat_wakes, (unsigned long long)q_stat_drains, q_stat_drain_ns / 1e6, q_stat_full_ns / 1e6,
             atomic_exchange(&q_stat_busy_ns, 0) / 1e6);
    q_stat_recs = q_stat_drains = q_stat_drain_ns = q_stat_full_ns = q_stat_wakes = 0;
}

// ---- records
#define QREC(OP, CB, T) T *a = (T *)q_alloc(OP, CB, sizeof(T))
#define QEXTRA(OP, CB, T, EXTRA) T *a = (T *)q_alloc(OP, CB, sizeof(T) + (EXTRA)); uint8_t *x_ = (uint8_t *)(a + 1); (void)x_
#define QCOPY(DST, SRC, N) do { if ((N) && (SRC)) { memcpy(x_, (SRC), (N)); } (DST) = (void *)x_; x_ += ((N) + 7) & ~(size_t)7; } while (0)

typedef struct { VkCommandBufferUsageFlags flags; } QBegin;
VkResult q_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    if (!vkq_enabled() || bi->pNext || bi->pInheritanceInfo) { vkq_drain(); return (vkBeginCommandBuffer)(cb, bi); }
    QREC(QOP_BEGIN, cb, QBegin); a->flags = bi->flags; q_commit();
    return VK_SUCCESS;
}
VkResult q_vkEndCommandBuffer(VkCommandBuffer cb) {
    if (!vkq_enabled()) return (vkEndCommandBuffer)(cb);
    q_alloc(QOP_END, cb, 0); q_commit();
    return VK_SUCCESS;
}
typedef struct { uint32_t a, b, c, d; int32_t e; uint32_t f; } QU6;
void q_vkCmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (!vkq_enabled()) { (vkCmdDraw)(cb, vc, ic, fv, fi); return; }
    QREC(QOP_DRAW, cb, QU6); a->a = vc; a->b = ic; a->c = fv; a->d = fi; q_commit();
}
void q_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) {
    if (!vkq_enabled()) { (vkCmdDrawIndexed)(cb, ic, inst, fi, vo, finst); return; }
    QREC(QOP_DRAWIDX, cb, QU6); a->a = ic; a->b = inst; a->c = fi; a->e = vo; a->f = finst; q_commit();
}
typedef struct { VkBuffer buf; VkDeviceSize off; uint32_t count, stride; } QDrawInd;
void q_vkCmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, uint32_t count, uint32_t stride) {
    if (!vkq_enabled()) { (vkCmdDrawIndexedIndirect)(cb, buf, off, count, stride); return; }
    QREC(QOP_DRAWIDX_IND, cb, QDrawInd); a->buf = buf; a->off = off; a->count = count; a->stride = stride; q_commit();
}
typedef struct {
    VkBuffer buf, count_buf;
    VkDeviceSize off, count_off;
    uint32_t capacity, stride;
} QDrawIndCount;
void q_vkCmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off,
                                    VkBuffer count_buf, VkDeviceSize count_off, uint32_t capacity, uint32_t stride) {
    if (!vkq_enabled()) {
        (vkCmdDrawIndexedIndirectCount)(cb, buf, off, count_buf, count_off, capacity, stride);
        return;
    }
    QREC(QOP_DRAWIDX_IND_COUNT, cb, QDrawIndCount);
    *a = (QDrawIndCount){buf, count_buf, off, count_off, capacity, stride};
    q_commit();
}
void q_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    if (!vkq_enabled()) { (vkCmdDispatch)(cb, x, y, z); return; }
    QREC(QOP_DISPATCH, cb, QU6); a->a = x; a->b = y; a->c = z; q_commit();
}
typedef struct { VkBuffer buf; VkDeviceSize off; } QDispInd;
void q_vkCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off) {
    if (!vkq_enabled()) { (vkCmdDispatchIndirect)(cb, buf, off); return; }
    QREC(QOP_DISPATCH_IND, cb, QDispInd); a->buf = buf; a->off = off; q_commit();
}
typedef struct { VkPipelineBindPoint bp; VkPipeline p; } QPipe;
void q_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (!vkq_enabled()) { (vkCmdBindPipeline)(cb, bp, p); return; }
    QREC(QOP_PIPE, cb, QPipe); a->bp = bp; a->p = p; q_commit();
}
typedef struct { VkPipelineBindPoint bp; VkPipelineLayout l; uint32_t first, n, ndyn; const VkDescriptorSet *sets; const uint32_t *dyn; } QSets;
void q_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                               const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn) {
    if (!vkq_enabled()) { (vkCmdBindDescriptorSets)(cb, bp, l, first, n, sets, ndyn, dyn); return; }
    QEXTRA(QOP_SETS, cb, QSets, n * sizeof *sets + ndyn * sizeof *dyn + 16);
    a->bp = bp; a->l = l; a->first = first; a->n = n; a->ndyn = ndyn;
    QCOPY(a->sets, sets, n * sizeof *sets);
    QCOPY(a->dyn, dyn, ndyn * sizeof *dyn);
    q_commit();
}
typedef struct {
    PFN_vkCmdPushDescriptorSetKHR fn;
    VkPipelineBindPoint bp;
    VkPipelineLayout l;
    uint32_t set, n, nbuf, nimg;
    VkWriteDescriptorSet *w;
    VkDescriptorBufferInfo *bi;
    VkDescriptorImageInfo *ii;
} QPushDesc;
typedef union {
    VkDescriptorBufferInfo bi;
    VkDescriptorImageInfo ii;
} QDescInfo;
void q_vkCmdPushDescriptorSetKHR(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp,
                                 VkPipelineLayout layout, uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
    if (!vkq_enabled()) { fn(cb, bp, layout, set, n, w); return; }
    // [XCDE] Perf: single-pass copy using unified 24B QDescInfo payload (sizeof BufferInfo == sizeof ImageInfo == 24).
    QEXTRA(QOP_PUSH_DESC, cb, QPushDesc, n * (sizeof(VkWriteDescriptorSet) + sizeof(QDescInfo)) + 16);
    a->fn = fn; a->bp = bp; a->l = layout; a->set = set; a->n = n; a->nbuf = 0; a->nimg = 0;
    QCOPY(a->w, w, n * sizeof(VkWriteDescriptorSet));
    QDescInfo *infos;
    QCOPY(infos, NULL, n * sizeof(QDescInfo));
    VkWriteDescriptorSet *dw = a->w;
    for (uint32_t i = 0; i < n; i++) {
        dw[i].dstSet = VK_NULL_HANDLE;
        dw[i].pNext = NULL;
        if (w[i].pBufferInfo) {
            infos[i].bi = *w[i].pBufferInfo;
            dw[i].pBufferInfo = &infos[i].bi;
        } else if (w[i].pImageInfo) {
            infos[i].ii = *w[i].pImageInfo;
            dw[i].pImageInfo = &infos[i].ii;
        }
    }
    q_commit();
}
typedef struct {
    uint32_t binding;
    VkDescriptorType type;
    QDescInfo info;
} QCompactDesc;
typedef struct {
    PFN_vkCmdPushDescriptorSetKHR fn;
    VkPipelineBindPoint bp;
    VkPipelineLayout l;
    uint32_t set, n;
    QCompactDesc *items;
} QPushDescCompact;
void q_vkCmdPushDescriptorSetCompact(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp,
                                     VkPipelineLayout layout, uint32_t set, uint32_t n,
                                     const uint32_t *bindings, const VkDescriptorType *types,
                                     const VkDescriptorBufferInfo *bi, const VkDescriptorImageInfo *ii) {
    if (!vkq_enabled()) {
        VkWriteDescriptorSet w[128];
        if (n > 128) n = 128;
        for (uint32_t i = 0; i < n; i++) {
            VkDescriptorType bt = types[i];
            int is_img = (bt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || bt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = bindings[i],
                                          .descriptorCount = 1, .descriptorType = bt,
                                          .pImageInfo = is_img ? &ii[i] : NULL, .pBufferInfo = is_img ? NULL : &bi[i]};
        }
        fn(cb, bp, layout, set, n, w);
        return;
    }
    // [XCDE] Wave 20: compact 32B/binding ring record (vs 88B/binding for full VkWriteDescriptorSet).
    QEXTRA(QOP_PUSH_DESC_COMPACT, cb, QPushDescCompact, n * sizeof(QCompactDesc) + 16);
    a->fn = fn; a->bp = bp; a->l = layout; a->set = set; a->n = n;
    QCOPY(a->items, NULL, n * sizeof(QCompactDesc));
    QCompactDesc *it = a->items;
    for (uint32_t i = 0; i < n; i++) {
        VkDescriptorType bt = types[i];
        it[i].binding = bindings[i];
        it[i].type = bt;
        if (bt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || bt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
            it[i].info.ii = ii[i];
        else
            it[i].info.bi = bi[i];
    }
    q_commit();
}
typedef struct { VkPipelineLayout l; VkShaderStageFlags st; uint32_t off, size; const void *data; } QPush;
void q_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *data) {
    if (!vkq_enabled()) { (vkCmdPushConstants)(cb, l, st, off, size, data); return; }
    QEXTRA(QOP_PUSH, cb, QPush, size + 8);
    a->l = l; a->st = st; a->off = off; a->size = size;
    QCOPY(a->data, data, size);
    q_commit();
}
typedef struct { uint32_t first, n; const VkBuffer *b; const VkDeviceSize *o; } QVbuf;
void q_vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o) {
    if (!vkq_enabled()) { (vkCmdBindVertexBuffers)(cb, first, n, b, o); return; }
    QEXTRA(QOP_VBUF, cb, QVbuf, n * (sizeof *b + sizeof *o) + 16);
    a->first = first; a->n = n;
    QCOPY(a->b, b, n * sizeof *b);
    QCOPY(a->o, o, n * sizeof *o);
    q_commit();
}
typedef struct { uint32_t first, n; const VkBuffer *b; const VkDeviceSize *o, *sizes, *strides; } QVbuf2;
void q_vkCmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b,
                              const VkDeviceSize *o, const VkDeviceSize *sizes, const VkDeviceSize *strides) {
    if (!vkq_enabled()) { (vkCmdBindVertexBuffers2)(cb, first, n, b, o, sizes, strides); return; }
    QEXTRA(QOP_VBUF2, cb, QVbuf2, n * (sizeof *b + 3 * sizeof *o) + 32);
    a->first = first; a->n = n;
    QCOPY(a->b, b, n * sizeof *b); QCOPY(a->o, o, n * sizeof *o);
    a->sizes = NULL; a->strides = NULL;
    if (sizes) { QCOPY(a->sizes, sizes, n * sizeof *sizes); }
    if (strides) { QCOPY(a->strides, strides, n * sizeof *strides); }
    q_commit();
}
typedef struct { VkBuffer b; VkDeviceSize o; VkIndexType t; } QIbuf;
void q_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    if (!vkq_enabled()) { (vkCmdBindIndexBuffer)(cb, b, o, t); return; }
    QREC(QOP_IBUF, cb, QIbuf); a->b = b; a->o = o; a->t = t; q_commit();
}
typedef struct { uint32_t first, n; const void *p; } QArr;
void q_vkCmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *v) {
    if (!vkq_enabled()) { (vkCmdSetViewport)(cb, first, n, v); return; }
    QEXTRA(QOP_VIEWPORT, cb, QArr, n * sizeof *v + 8); a->first = first; a->n = n; QCOPY(a->p, v, n * sizeof *v); q_commit();
}
void q_vkCmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *r) {
    if (!vkq_enabled()) { (vkCmdSetScissor)(cb, first, n, r); return; }
    QEXTRA(QOP_SCISSOR, cb, QArr, n * sizeof *r + 8); a->first = first; a->n = n; QCOPY(a->p, r, n * sizeof *r); q_commit();
}
typedef struct { float f[4]; } QF4;
void q_vkCmdSetBlendConstants(VkCommandBuffer cb, const float c[4]) {
    if (!vkq_enabled()) { (vkCmdSetBlendConstants)(cb, c); return; }
    QREC(QOP_BLENDC, cb, QF4); memcpy(a->f, c, 16); q_commit();
}
void q_vkCmdSetDepthBias(VkCommandBuffer cb, float c, float cl, float s) {
    if (!vkq_enabled()) { (vkCmdSetDepthBias)(cb, c, cl, s); return; }
    QREC(QOP_DBIAS, cb, QF4); a->f[0] = c; a->f[1] = cl; a->f[2] = s; q_commit();
}
typedef struct { uint32_t v[5]; } QV;   // small enum / flag / bool arguments
#define QSIMPLE1(NAME, OP, T) \
    void q_##NAME(VkCommandBuffer cb, T v0) { \
        if (!vkq_enabled()) { (NAME)(cb, v0); return; } \
        QREC(OP, cb, QV); a->v[0] = (uint32_t)v0; q_commit(); \
    }
QSIMPLE1(vkCmdSetDepthBiasEnable, QOP_DBIAS_EN, VkBool32)
QSIMPLE1(vkCmdSetDepthTestEnable, QOP_DTEST, VkBool32)
QSIMPLE1(vkCmdSetDepthWriteEnable, QOP_DWRITE, VkBool32)
QSIMPLE1(vkCmdSetDepthCompareOp, QOP_DCMP, VkCompareOp)
QSIMPLE1(vkCmdSetStencilTestEnable, QOP_STEST, VkBool32)
QSIMPLE1(vkCmdSetCullMode, QOP_CULL, VkCullModeFlags)
QSIMPLE1(vkCmdSetFrontFace, QOP_FRONT, VkFrontFace)
QSIMPLE1(vkCmdSetPrimitiveTopology, QOP_TOPO, VkPrimitiveTopology)
QSIMPLE1(vkCmdSetPrimitiveRestartEnable, QOP_RESTART, VkBool32)
void q_vkCmdSetStencilOp(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp) {
    if (!vkq_enabled()) { (vkCmdSetStencilOp)(cb, f, fail, pass, dfail, cmp); return; }
    QREC(QOP_SOP, cb, QV); a->v[0] = f; a->v[1] = fail; a->v[2] = pass; a->v[3] = dfail; a->v[4] = cmp; q_commit();
}
#define QSIMPLE2(NAME, OP) \
    void q_##NAME(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { \
        if (!vkq_enabled()) { (NAME)(cb, f, v); return; } \
        QREC(OP, cb, QV); a->v[0] = f; a->v[1] = v; q_commit(); \
    }
QSIMPLE2(vkCmdSetStencilCompareMask, QOP_SCMASK)
QSIMPLE2(vkCmdSetStencilWriteMask, QOP_SWMASK)
QSIMPLE2(vkCmdSetStencilReference, QOP_SREF)
void q_vkCmdSetPolygonModeEXT(VkCommandBuffer cb, VkPolygonMode pm) {
    if (!vkq_enabled()) { g_vk.cmd_set_polygon_mode(cb, pm); return; }
    QREC(QOP_POLYMODE, cb, QV); a->v[0] = (uint32_t)pm; q_commit();
}
typedef struct { uint32_t first, n; VkBool32 v[8]; } QBlendE;
void q_vkCmdSetColorBlendEnableEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBool32 *en) {
    if (!vkq_enabled()) { g_vk.cmd_set_color_blend_enable(cb, first, n, en); return; }
    if (n > 8) n = 8;
    QREC(QOP_BLENDE, cb, QBlendE); a->first = first; a->n = n; memcpy(a->v, en, n * sizeof(VkBool32)); q_commit();
}
typedef struct { uint32_t first, n; VkColorBlendEquationEXT eq[8]; } QBlendEq;
void q_vkCmdSetColorBlendEquationEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkColorBlendEquationEXT *eq) {
    if (!vkq_enabled()) { g_vk.cmd_set_color_blend_equation(cb, first, n, eq); return; }
    if (n > 8) n = 8;
    QREC(QOP_BLENDEQ, cb, QBlendEq); a->first = first; a->n = n; memcpy(a->eq, eq, n * sizeof(VkColorBlendEquationEXT)); q_commit();
}
typedef struct { uint32_t first, n; VkColorComponentFlags m[8]; } QWMask;
void q_vkCmdSetColorWriteMaskEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkColorComponentFlags *m) {
    if (!vkq_enabled()) { g_vk.cmd_set_color_write_mask(cb, first, n, m); return; }
    if (n > 8) n = 8;
    QREC(QOP_WMASK, cb, QWMask); a->first = first; a->n = n; memcpy(a->m, m, n * sizeof(VkColorComponentFlags)); q_commit();
}
typedef struct { VkRenderingInfo ri; } QBeginR;
// [XCDE] Unknown extension chains are recorded inline after draining; never retain caller pointers.
#define Q_CHAIN(pn) ((pn) != NULL)
void q_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    bool chain = ri->pNext || (ri->pDepthAttachment && Q_CHAIN(ri->pDepthAttachment->pNext)) || (ri->pStencilAttachment && Q_CHAIN(ri->pStencilAttachment->pNext));
    for (uint32_t i = 0; i < ri->colorAttachmentCount && !chain; i++) chain = Q_CHAIN(ri->pColorAttachments[i].pNext);
    if (!vkq_enabled() || chain) { vkq_drain(); g_vk.dispatch.begin_rendering(cb, ri); return; }
    size_t na = ri->colorAttachmentCount * sizeof(VkRenderingAttachmentInfo);
    QEXTRA(QOP_BEGINR, cb, QBeginR, na + 2 * sizeof(VkRenderingAttachmentInfo) + 24);
    a->ri = *ri;
    QCOPY(a->ri.pColorAttachments, ri->pColorAttachments, na);
    if (ri->pDepthAttachment) QCOPY(a->ri.pDepthAttachment, ri->pDepthAttachment, sizeof(VkRenderingAttachmentInfo));
    if (ri->pStencilAttachment) QCOPY(a->ri.pStencilAttachment, ri->pStencilAttachment, sizeof(VkRenderingAttachmentInfo));
    q_commit();
}
typedef struct { PFN_vkCmdSetAttachmentFeedbackLoopEnableEXT fn; VkImageAspectFlags m; } QFbl;
void q_set_fbl(PFN_vkCmdSetAttachmentFeedbackLoopEnableEXT fn, VkCommandBuffer cb, VkImageAspectFlags m) {
    if (!vkq_enabled()) { fn(cb, m); return; }
    QREC(QOP_FBL, cb, QFbl); a->fn = fn; a->m = m; q_commit();
}
typedef struct { PFN_vkCmdWriteBufferMarkerAMD fn; VkBuffer buf; VkDeviceSize off; VkPipelineStageFlagBits st; uint32_t v; } QMark;
void q_mark(PFN_vkCmdWriteBufferMarkerAMD fn, VkCommandBuffer cb, VkPipelineStageFlagBits st, VkBuffer buf, VkDeviceSize off, uint32_t v) {
    if (!vkq_enabled()) { fn(cb, st, buf, off, v); return; }
    QREC(QOP_MARK, cb, QMark); a->fn = fn; a->buf = buf; a->off = off; a->st = st; a->v = v; q_commit();
}
typedef struct { PFN_vkCmdSetCheckpointNV fn; const void *m; } QCheckpoint;
void q_checkpoint(PFN_vkCmdSetCheckpointNV fn, VkCommandBuffer cb, const void *marker) {
    if (!vkq_enabled()) { fn(cb, marker); return; }
    QREC(QOP_CHECKPOINT, cb, QCheckpoint); a->fn = fn; a->m = marker; q_commit();
}
void q_vkCmdEndRendering(VkCommandBuffer cb) {
    if (!vkq_enabled()) { g_vk.dispatch.end_rendering(cb); return; }
    q_alloc(QOP_ENDR, cb, 0); q_commit();
}
typedef struct { VkDependencyInfo di; } QBar;
void q_vkCmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    bool chain = di->pNext != NULL;
    for (uint32_t i = 0; i < di->memoryBarrierCount && !chain; i++) chain = di->pMemoryBarriers[i].pNext != NULL;
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount && !chain; i++) chain = di->pBufferMemoryBarriers[i].pNext != NULL;
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount && !chain; i++) chain = di->pImageMemoryBarriers[i].pNext != NULL;
    if (!vkq_enabled() || chain) { vkq_drain(); g_vk.dispatch.barrier2(cb, di); return; }
    size_t nm = di->memoryBarrierCount * sizeof(VkMemoryBarrier2), nb = di->bufferMemoryBarrierCount * sizeof(VkBufferMemoryBarrier2),
           ni = di->imageMemoryBarrierCount * sizeof(VkImageMemoryBarrier2);
    QEXTRA(QOP_BARRIER, cb, QBar, nm + nb + ni + 24);
    a->di = *di;
    QCOPY(a->di.pMemoryBarriers, di->pMemoryBarriers, nm);
    QCOPY(a->di.pBufferMemoryBarriers, di->pBufferMemoryBarriers, nb);
    QCOPY(a->di.pImageMemoryBarriers, di->pImageMemoryBarriers, ni);
    q_commit();
}
// copies / blits / clears: src, dst handles + layouts, region array
typedef struct { uint64_t src, dst; VkImageLayout sl, dl; uint32_t n, filter; const void *r; } QCopy;
void q_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r) {
    if (!vkq_enabled()) { (vkCmdCopyBuffer)(cb, s, d, n, r); return; }
    QEXTRA(QOP_CPBUF, cb, QCopy, n * sizeof *r + 8); a->src = (uint64_t)s; a->dst = (uint64_t)d; a->n = n; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
typedef struct { VkBuffer b; VkDeviceSize off, size; uint32_t v; } QFill;
void q_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize size, uint32_t v) {
    if (!vkq_enabled()) { (vkCmdFillBuffer)(cb, b, off, size, v); return; }
    QREC(QOP_FILL, cb, QFill); a->b = b; a->off = off; a->size = size; a->v = v; q_commit();
}
void q_vkCmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r) {
    if (!vkq_enabled()) { (vkCmdCopyImage)(cb, s, sl, d, dl, n, r); return; }
    QEXTRA(QOP_CPIMG, cb, QCopy, n * sizeof *r + 8);
    a->src = (uint64_t)s; a->dst = (uint64_t)d; a->sl = sl; a->dl = dl; a->n = n; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
void q_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout dl, uint32_t n, const VkBufferImageCopy *r) {
    if (!vkq_enabled()) { (vkCmdCopyBufferToImage)(cb, s, d, dl, n, r); return; }
    QEXTRA(QOP_CPB2I, cb, QCopy, n * sizeof *r + 8);
    a->src = (uint64_t)s; a->dst = (uint64_t)d; a->dl = dl; a->n = n; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
void q_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer d, uint32_t n, const VkBufferImageCopy *r) {
    if (!vkq_enabled()) { (vkCmdCopyImageToBuffer)(cb, s, sl, d, n, r); return; }
    QEXTRA(QOP_CPI2B, cb, QCopy, n * sizeof *r + 8);
    a->src = (uint64_t)s; a->dst = (uint64_t)d; a->sl = sl; a->n = n; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
void q_vkCmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r, VkFilter f) {
    if (!vkq_enabled()) { (vkCmdBlitImage)(cb, s, sl, d, dl, n, r, f); return; }
    QEXTRA(QOP_BLIT, cb, QCopy, n * sizeof *r + 8);
    a->src = (uint64_t)s; a->dst = (uint64_t)d; a->sl = sl; a->dl = dl; a->n = n; a->filter = f; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
void q_vkCmdResolveImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve *r) {
    if (!vkq_enabled()) { (vkCmdResolveImage)(cb, s, sl, d, dl, n, r); return; }
    QEXTRA(QOP_RESOLVE, cb, QCopy, n * sizeof *r + 8);
    a->src = (uint64_t)s; a->dst = (uint64_t)d; a->sl = sl; a->dl = dl; a->n = n; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
typedef struct { uint64_t img; VkImageLayout l; uint32_t n; VkClearValue v; const VkImageSubresourceRange *r; } QClr;
void q_vkCmdClearColorImage(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearColorValue *c, uint32_t n, const VkImageSubresourceRange *r) {
    if (!vkq_enabled()) { (vkCmdClearColorImage)(cb, img, l, c, n, r); return; }
    QEXTRA(QOP_CLRCOL, cb, QClr, n * sizeof *r + 8);
    a->img = (uint64_t)img; a->l = l; a->n = n; a->v.color = *c; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
void q_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearDepthStencilValue *c, uint32_t n,
                                   const VkImageSubresourceRange *r) {
    if (!vkq_enabled()) { (vkCmdClearDepthStencilImage)(cb, img, l, c, n, r); return; }
    QEXTRA(QOP_CLRDS, cb, QClr, n * sizeof *r + 8);
    a->img = (uint64_t)img; a->l = l; a->n = n; a->v.depthStencil = *c; QCOPY(a->r, r, n * sizeof *r); q_commit();
}
typedef struct { uint32_t n, nr; const VkClearAttachment *at; const VkClearRect *r; } QClrAtt;
void q_vkCmdClearAttachments(VkCommandBuffer cb, uint32_t n, const VkClearAttachment *at, uint32_t nr, const VkClearRect *r) {
    if (!vkq_enabled()) { (vkCmdClearAttachments)(cb, n, at, nr, r); return; }
    QEXTRA(QOP_CLRATT, cb, QClrAtt, n * sizeof *at + nr * sizeof *r + 16);
    a->n = n; a->nr = nr; QCOPY(a->at, at, n * sizeof *at); QCOPY(a->r, r, nr * sizeof *r); q_commit();
}
typedef struct { VkQueryPool p; uint32_t a, b; VkPipelineStageFlags2 st; } QQuery;
void q_vkCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool p, uint32_t first, uint32_t n) {
    if (!vkq_enabled()) { (vkCmdResetQueryPool)(cb, p, first, n); return; }
    QREC(QOP_QRESET, cb, QQuery); a->p = p; a->a = first; a->b = n; q_commit();
}
void q_vkCmdBeginQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags f) {
    if (!vkq_enabled()) { (vkCmdBeginQuery)(cb, p, q, f); return; }
    QREC(QOP_QBEGIN, cb, QQuery); a->p = p; a->a = q; a->b = f; q_commit();
}
void q_vkCmdEndQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q) {
    if (!vkq_enabled()) { (vkCmdEndQuery)(cb, p, q); return; }
    QREC(QOP_QEND, cb, QQuery); a->p = p; a->a = q; q_commit();
}
void q_vkCmdWriteTimestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 st, VkQueryPool p, uint32_t q) {
    if (!vkq_enabled()) { g_vk.dispatch.timestamp2(cb, st, p, q); return; }
    QREC(QOP_TS, cb, QQuery); a->p = p; a->a = q; a->st = st; q_commit();
}

// ---- record thread
static void q_exec(const QHdr *h) {
    VkCommandBuffer cb = h->cb;
    const void *p = h + 1;
    switch (h->op) {
    case QOP_BEGIN: {
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = ((const QBegin *)p)->flags};
        VK_CHECK((vkBeginCommandBuffer)(cb, &bi));
        break;
    }
    case QOP_END: VK_CHECK((vkEndCommandBuffer)(cb)); break;
    case QOP_DRAW: { const QU6 *a = p; (vkCmdDraw)(cb, a->a, a->b, a->c, a->d); break; }
    case QOP_DRAWIDX: { const QU6 *a = p; (vkCmdDrawIndexed)(cb, a->a, a->b, a->c, a->e, a->f); break; }
    case QOP_DRAWIDX_IND: { const QDrawInd *a = p; (vkCmdDrawIndexedIndirect)(cb, a->buf, a->off, a->count, a->stride); break; }
    case QOP_DRAWIDX_IND_COUNT: {
        const QDrawIndCount *a = p;
        (vkCmdDrawIndexedIndirectCount)(cb, a->buf, a->off, a->count_buf, a->count_off, a->capacity, a->stride);
        break;
    }
    case QOP_DISPATCH: { const QU6 *a = p; (vkCmdDispatch)(cb, a->a, a->b, a->c); break; }
    case QOP_DISPATCH_IND: { const QDispInd *a = p; (vkCmdDispatchIndirect)(cb, a->buf, a->off); break; }
    case QOP_PIPE: { const QPipe *a = p; (vkCmdBindPipeline)(cb, a->bp, a->p); break; }
    case QOP_SETS: {
        const QSets *a = p;
        const VkDescriptorSet *sets = a->sets;
        (vkCmdBindDescriptorSets)(cb, a->bp, a->l, a->first, a->n, sets, a->ndyn, a->ndyn ? a->dyn : NULL);
        break;
    }
    case QOP_PUSH: { const QPush *a = p; (vkCmdPushConstants)(cb, a->l, a->st, a->off, a->size, a->data); break; }
    case QOP_VBUF: { const QVbuf *a = p; (vkCmdBindVertexBuffers)(cb, a->first, a->n, a->b, a->o); break; }
    case QOP_VBUF2: { const QVbuf2 *a = p; (vkCmdBindVertexBuffers2)(cb, a->first, a->n, a->b, a->o, a->sizes, a->strides); break; }
    case QOP_IBUF: { const QIbuf *a = p; (vkCmdBindIndexBuffer)(cb, a->b, a->o, a->t); break; }
    case QOP_VIEWPORT: { const QArr *a = p; (vkCmdSetViewport)(cb, a->first, a->n, (const VkViewport *)a->p); break; }
    case QOP_SCISSOR: { const QArr *a = p; (vkCmdSetScissor)(cb, a->first, a->n, (const VkRect2D *)a->p); break; }
    case QOP_BLENDC: { const QF4 *a = p; (vkCmdSetBlendConstants)(cb, a->f); break; }
    case QOP_DBIAS: { const QF4 *a = p; (vkCmdSetDepthBias)(cb, a->f[0], a->f[1], a->f[2]); break; }
    case QOP_DBIAS_EN: (vkCmdSetDepthBiasEnable)(cb, ((const QV *)p)->v[0]); break;
    case QOP_DTEST: (vkCmdSetDepthTestEnable)(cb, ((const QV *)p)->v[0]); break;
    case QOP_DWRITE: (vkCmdSetDepthWriteEnable)(cb, ((const QV *)p)->v[0]); break;
    case QOP_DCMP: (vkCmdSetDepthCompareOp)(cb, (VkCompareOp)((const QV *)p)->v[0]); break;
    case QOP_STEST: (vkCmdSetStencilTestEnable)(cb, ((const QV *)p)->v[0]); break;
    case QOP_CULL: (vkCmdSetCullMode)(cb, ((const QV *)p)->v[0]); break;
    case QOP_FRONT: (vkCmdSetFrontFace)(cb, (VkFrontFace)((const QV *)p)->v[0]); break;
    case QOP_TOPO: (vkCmdSetPrimitiveTopology)(cb, (VkPrimitiveTopology)((const QV *)p)->v[0]); break;
    case QOP_RESTART: (vkCmdSetPrimitiveRestartEnable)(cb, ((const QV *)p)->v[0]); break;
    case QOP_SOP: {
        const QV *a = p;
        (vkCmdSetStencilOp)(cb, a->v[0], (VkStencilOp)a->v[1], (VkStencilOp)a->v[2], (VkStencilOp)a->v[3], (VkCompareOp)a->v[4]);
        break;
    }
    case QOP_SCMASK: (vkCmdSetStencilCompareMask)(cb, ((const QV *)p)->v[0], ((const QV *)p)->v[1]); break;
    case QOP_SWMASK: (vkCmdSetStencilWriteMask)(cb, ((const QV *)p)->v[0], ((const QV *)p)->v[1]); break;
    case QOP_SREF: (vkCmdSetStencilReference)(cb, ((const QV *)p)->v[0], ((const QV *)p)->v[1]); break;
    case QOP_POLYMODE: g_vk.cmd_set_polygon_mode(cb, (VkPolygonMode)((const QV *)p)->v[0]); break;
    case QOP_BLENDE: { const QBlendE *a = p; g_vk.cmd_set_color_blend_enable(cb, a->first, a->n, a->v); break; }
    case QOP_BLENDEQ: { const QBlendEq *a = p; g_vk.cmd_set_color_blend_equation(cb, a->first, a->n, a->eq); break; }
    case QOP_WMASK: { const QWMask *a = p; g_vk.cmd_set_color_write_mask(cb, a->first, a->n, a->m); break; }
    case QOP_BEGINR: g_vk.dispatch.begin_rendering(cb, &((const QBeginR *)p)->ri); break;
    case QOP_ENDR: g_vk.dispatch.end_rendering(cb); break;
    case QOP_BARRIER: g_vk.dispatch.barrier2(cb, &((const QBar *)p)->di); break;
    case QOP_CPBUF: { const QCopy *a = p; (vkCmdCopyBuffer)(cb, (VkBuffer)a->src, (VkBuffer)a->dst, a->n, (const VkBufferCopy *)a->r); break; }
    case QOP_CPIMG: { const QCopy *a = p; (vkCmdCopyImage)(cb, (VkImage)a->src, a->sl, (VkImage)a->dst, a->dl, a->n, (const VkImageCopy *)a->r); break; }
    case QOP_CPB2I: { const QCopy *a = p; (vkCmdCopyBufferToImage)(cb, (VkBuffer)a->src, (VkImage)a->dst, a->dl, a->n, (const VkBufferImageCopy *)a->r); break; }
    case QOP_CPI2B: { const QCopy *a = p; (vkCmdCopyImageToBuffer)(cb, (VkImage)a->src, a->sl, (VkBuffer)a->dst, a->n, (const VkBufferImageCopy *)a->r); break; }
    case QOP_BLIT: {
        const QCopy *a = p;
        (vkCmdBlitImage)(cb, (VkImage)a->src, a->sl, (VkImage)a->dst, a->dl, a->n, (const VkImageBlit *)a->r, (VkFilter)a->filter);
        break;
    }
    case QOP_RESOLVE: { const QCopy *a = p; (vkCmdResolveImage)(cb, (VkImage)a->src, a->sl, (VkImage)a->dst, a->dl, a->n, (const VkImageResolve *)a->r); break; }
    case QOP_CLRCOL: { const QClr *a = p; (vkCmdClearColorImage)(cb, (VkImage)a->img, a->l, &a->v.color, a->n, a->r); break; }
    case QOP_CLRDS: { const QClr *a = p; (vkCmdClearDepthStencilImage)(cb, (VkImage)a->img, a->l, &a->v.depthStencil, a->n, a->r); break; }
    case QOP_CLRATT: { const QClrAtt *a = p; (vkCmdClearAttachments)(cb, a->n, a->at, a->nr, a->r); break; }
    case QOP_QRESET: { const QQuery *a = p; (vkCmdResetQueryPool)(cb, a->p, a->a, a->b); break; }
    case QOP_TS: { const QQuery *a = p; g_vk.dispatch.timestamp2(cb, a->st, a->p, a->a); break; }
    case QOP_QBEGIN: { const QQuery *a = p; (vkCmdBeginQuery)(cb, a->p, a->a, a->b); break; }
    case QOP_QEND: { const QQuery *a = p; (vkCmdEndQuery)(cb, a->p, a->a); break; }
    case QOP_FBL: { const QFbl *a = p; a->fn(cb, a->m); break; }
    case QOP_MARK: { const QMark *a = p; a->fn(cb, a->st, a->buf, a->off, a->v); break; }
    case QOP_FILL: { const QFill *a = p; (vkCmdFillBuffer)(cb, a->b, a->off, a->size, a->v); break; }
    case QOP_CHECKPOINT: { const QCheckpoint *a = p; a->fn(cb, a->m); break; }
    case QOP_PUSH_DESC: { const QPushDesc *a = p; a->fn(cb, a->bp, a->l, a->set, a->n, a->w); break; }
    case QOP_PUSH_DESC_COMPACT: {
        const QPushDescCompact *a = p;
        VkWriteDescriptorSet w[128];
        uint32_t n = a->n > 128 ? 128 : a->n;
        const QCompactDesc *it = a->items;
        for (uint32_t i = 0; i < n; i++) {
            VkDescriptorType bt = it[i].type;
            int is_img = (bt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || bt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = it[i].binding,
                                          .descriptorCount = 1, .descriptorType = bt,
                                          .pImageInfo = is_img ? &it[i].info.ii : NULL,
                                          .pBufferInfo = is_img ? NULL : &it[i].info.bi};
        }
        a->fn(cb, a->bp, a->l, a->set, n, w);
        break;
    }
    default: FATAL("[vkq] bad record op %u\n", h->op);
    }
}
static void *q_main(void *arg) {
    (void)arg;
    plat_thread_name("vk-record");
    uint64_t r = 0;
    for (;;) {
        uint64_t w = atomic_load(&q_w);
        if (r == w) {
            atomic_thread_fence(memory_order_seq_cst);   // (the q_r release store before the q_drain_wait load: Dekker with vkq_drain)
            if (atomic_load(&q_drain_wait)) {
                fast_mutex_lock(&q_dmu);
                fast_cond_broadcast(&q_dcv);
                fast_mutex_unlock(&q_dmu);
            }
            for (int i = 0; i < q_spin && atomic_load(&q_w) == r; i++) q_pause();
            if (atomic_load(&q_w) == r) {
                fast_mutex_lock(&q_mu);
                for (;;) {
                    // Dekker with vkq_drain: publish q_sleeping=1 with seq_cst
                    // BEFORE checking q_w, and re-arm on every iteration (since
                    // q_wake clears q_sleeping on signal). Setting q_sleeping=1
                    // after checking q_w allowed vkq_drain to see q_sleeping==0
                    // and sleep on q_dcv right before q_main slept on q_cv.
                    atomic_store_explicit(&q_sleeping, 1, memory_order_seq_cst);
                    if (atomic_load_explicit(&q_w, memory_order_seq_cst) != r) break;
                    fast_cond_wait(&q_cv, &q_mu);
                }
                atomic_store_explicit(&q_sleeping, 0, memory_order_release);
                fast_mutex_unlock(&q_mu);
            }
            continue;
        }
        uint64_t t0 = plat_now_ns();
        uint32_t batch = 0;
        while (r != w) {
            const QHdr *h = (const QHdr *)(q_buf + (r & (Q_SIZE - 1)));
            if (h->op != QOP_WRAP) q_exec(h);
            r += h->size;
            if ((++batch & 31) == 0) {
                atomic_store_explicit(&q_r, r, memory_order_release);
                if (__builtin_expect(atomic_load_explicit(&q_space_wait, memory_order_acquire), 0)) {
                    fast_mutex_lock(&q_dmu);
                    fast_cond_broadcast(&q_dcv);
                    fast_mutex_unlock(&q_dmu);
                }
            }
        }
        atomic_store_explicit(&q_r, r, memory_order_release);
        if (__builtin_expect(atomic_load_explicit(&q_space_wait, memory_order_acquire), 0)) {
            fast_mutex_lock(&q_dmu);
            fast_cond_broadcast(&q_dcv);
            fast_mutex_unlock(&q_dmu);
        }
        atomic_fetch_add(&q_stat_busy_ns, plat_now_ns() - t0);
    }
    return NULL;
}
